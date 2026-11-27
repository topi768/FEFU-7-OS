#include "child_process.h"
#include "log.h"
#include "shutdown.h"
#include <string>
#include <thread>
#include <chrono>
#include <limits>

#ifndef _WIN32
#include <spawn.h>
#include <sys/wait.h>
#include <cerrno>
extern char** environ; // переменные окружения, которые передаём новой копии
#endif

using namespace std;

// проверяем завершение без ожидания, завершившийся процесс убираем из структуры
static bool child_running(ChildProcess& child, bool& running)
{
    running = false;
#ifdef _WIN32
    if (child.handle == NULL)
    {
        return true;
    }
    DWORD state = WaitForSingleObject(child.handle, 0); // нулевое время ожидания позволяет сразу продолжить работу таймера
    if (state == WAIT_TIMEOUT)
    {
        running = true;
        return true;
    }
    if (state != WAIT_OBJECT_0)
    {
        return false;
    }
    CloseHandle(child.handle);
    child.handle = NULL;
#else
    if (child.pid == 0)
    {
        return true;
    }
    int status;
    pid_t result;
    do
    {
        result = waitpid(child.pid, &status, WNOHANG); // WNOHANG не ждёт завершения, а только проверяет состояние
    }
    while (result == -1 && errno == EINTR);
    if (result == -1)
    {
        return false;
    }
    if (result == 0)
    {
        running = true;
        return true;
    }
    child.pid = 0; // waitpid забрал сведения о завершении, зомби-процесс не остаётся
#endif
    return true;
}

// запускать эту функцию может только ведущий экземпляр
bool launch_child(SharedCounter& counter, const char* program, int number, ChildProcess& child)
{
    string name = "CHILD" + to_string(number);
    bool running;
    if (!child_running(child, running))
    {
        write_log(counter, name + " CHECK_ERROR");
        return false;
    }
    if (running)
    {
        return write_log(counter, name + " SKIP still running");
    }
    if (number == 2)
    {
        bool acquired;
        if (!try_copy2_lock(counter, acquired))
        {
            return false;
        }
        if (!acquired)
        {
            return write_log(counter, name + " SKIP still running"); // учитываем также копию, оставшуюся после гибели прежнего ведущего
        }
        if (!release_copy2_lock(counter))
        {
            return false;
        }
    }

    const char* mode = number == 1 ? "--child1" : "--child2";
#ifdef _WIN32
    char path[32768];
    DWORD length = GetModuleFileNameA(NULL, path, sizeof(path)); // получаем путь именно к текущему исполняемому файлу
    if (length == 0 || length >= sizeof(path))
    {
        return false;
    }
    string command = "\"" + string(path) + "\" " + mode; // кавычки сохраняют путь с пробелами одним аргументом
    STARTUPINFOA startup = {};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION info = {};
    if (!CreateProcessA(path, command.data(), NULL, NULL, FALSE,
                        CREATE_NO_WINDOW, NULL, NULL, &startup, &info)) // копия наследует рабочую папку, но не системные дескрипторы родителя
    {
        write_log(counter, name + " SPAWN_ERROR");
        return false;
    }
    child.handle = info.hProcess;
    CloseHandle(info.hThread); // дескриптор начального потока для проверки завершения процесса не нужен
#else
    char* args[] = {const_cast<char*>(program), const_cast<char*>(mode), nullptr};
    pid_t pid;
    if (posix_spawnp(&pid, program, nullptr, nullptr, args, environ) != 0) // p разрешает поиск программы через PATH, если путь не содержит слешей
    {
        write_log(counter, name + " SPAWN_ERROR");
        return false;
    }
    child.pid = pid;
#endif
    return write_log(counter, name + " SPAWN");
}

// при выходе ведущего дожидаемся его копий до освобождения роли
bool wait_child(ChildProcess& child)
{
    bool running;
    do
    {
        if (!child_running(child, running))
        {
            return false;
        }
        if (running)
        {
            this_thread::sleep_for(chrono::milliseconds(10));
        }
    }
    while (running);
    return true;
}

// дочерние режимы не запускают таймер, ввод команд и новые копии
int run_child(int number)
{
    SharedCounter counter;
    if (!open_counter(counter))
    {
        return 1;
    }
    string name = "CHILD" + to_string(number);
    if (number == 2)
    {
        bool acquired;
        if (!try_copy2_lock(counter, acquired))
        {
            close_counter(counter);
            return 1;
        }
        if (!acquired)
        {
            bool logged = write_log(counter, name + " SKIP already active");
            close_counter(counter);
            return logged ? 0 : 1;
        }
        counter.owns_copy2 = true;
    }
    bool success = write_log(counter, name + " START");
    if (success)
    {
        success = lock_counter(counter);
        if (success)
        {
            int before = *counter.value; // сохраняем значение до операции под блокировкой
            long long value = before; // промежуточный тип шире int, поэтому проверяем переполнение до записи результата
            if (number == 1)
            {
                value += 10;
            }
            else
            {
                value *= 2;
            }
            success = value >= numeric_limits<int>::min() && value <= numeric_limits<int>::max();
            if (success)
            {
                *counter.value = static_cast<int>(value);
                if (number == 2)
                {
                    counter.pending_double = true; // признак и новое число подтверждаются вместе в unlock_counter
                }
            }
            string event;
            if (success)
            {
                string operation = number == 1 ? " ADD 10: " : " MULTIPLY 2: ";
                event = name + operation + to_string(before) + " -> " + to_string(value);
            }
            bool unlocked = unlock_counter(counter, event); // число и событие подтверждаем до освобождения блокировки
            success = success && unlocked;
        }
    }

    if (success && number == 2)
    {
        // во время ожидания блокировка свободна и остальные процессы могут менять счётчик
        auto finish = chrono::steady_clock::now() + chrono::seconds(2);
        while (!stop_requested() && chrono::steady_clock::now() < finish)
        {
            this_thread::sleep_for(chrono::milliseconds(50)); // при сигнале прекращаем ожидание и выполняем деление перед выходом
        }
        success = lock_counter(counter);
        if (success)
        {
            int before = *counter.value;
            *counter.value /= 2; // делим текущее общее значение, а не сохранённое при запуске копии
            counter.pending_double = false;
            int after = *counter.value; // результат тоже сохраняем под блокировкой
            success = unlock_counter(counter, name + " DIVIDE 2: " + to_string(before) + " -> " + to_string(after));
        }
    }

    if (stop_requested() && !write_log(counter, name + " STOP " + stop_reason()))
    {
        success = false;
    }
    bool exit_logged = write_log(counter, name + (success ? " EXIT" : " EXIT ERROR"));
    close_counter(counter);
    return success && exit_logged ? 0 : 1;
}
