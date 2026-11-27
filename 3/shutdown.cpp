#include "shutdown.h"
#include <csignal>
#include <thread>
#include <chrono>
#include <iostream>

#ifdef _WIN32
#include <windows.h>
#include <conio.h>
#else
#include <sys/select.h>
#include <unistd.h>
#include <cerrno>
#endif

using namespace std;

static_assert(ATOMIC_INT_LOCK_FREE == 2, "Signal flag must be lock-free");
static atomic<int> requested_signal{0}; // обработчик меняет только атомарный флаг без скрытой блокировки

static void on_signal(int signal)
{
    requested_signal.store(signal, memory_order_relaxed); // здесь нельзя использовать cout, файлы, строки и мьютексы
}

#ifdef _WIN32
static HANDLE cleanup_done = NULL;

static BOOL WINAPI on_console_event(DWORD event)
{
    if (event != CTRL_C_EVENT && event != CTRL_BREAK_EVENT && event != CTRL_CLOSE_EVENT
        && event != CTRL_LOGOFF_EVENT && event != CTRL_SHUTDOWN_EVENT)
    {
        return FALSE;
    }
    requested_signal.store(100 + event, memory_order_relaxed); // события windows отличаем от номеров сигналов с помощью смещения 100
    if (event == CTRL_CLOSE_EVENT || event == CTRL_LOGOFF_EVENT || event == CTRL_SHUTDOWN_EVENT)
    {
        WaitForSingleObject(cleanup_done, 4000); // при закрытии консоли даём обычному коду до четырёх секунд на очистку
    }
    return TRUE;
}
#endif

bool install_stop_handlers()
{
#ifdef _WIN32
    cleanup_done = CreateEventA(NULL, TRUE, FALSE, NULL);
    if (cleanup_done == NULL)
    {
        return false;
    }
    if (!SetConsoleCtrlHandler(on_console_event, TRUE) && GetLastError() != ERROR_INVALID_HANDLE)
    {
        return false;
    }
    SetConsoleCtrlHandler(NULL, FALSE); // разрешаем ctrl+c и для процесса, созданного как новая группа процессов
    return signal(SIGINT, on_signal) != SIG_ERR && signal(SIGTERM, on_signal) != SIG_ERR;
#else
    struct sigaction action = {};
    action.sa_handler = on_signal;
    sigemptyset(&action.sa_mask);
    int signals[] = {SIGINT, SIGTERM, SIGHUP, SIGQUIT, SIGPIPE};
    for (int signal : signals)
    {
        if (sigaction(signal, &action, nullptr) == -1)
        {
            return false;
        }
    }
    return true;
#endif
}

bool stop_requested()
{
    return requested_signal.load(memory_order_relaxed) != 0;
}

const char* stop_reason()
{
    switch (requested_signal.load(memory_order_relaxed))
    {
        case SIGINT: return "SIGINT";
        case SIGTERM: return "SIGTERM";
#ifdef _WIN32
        case 100 + CTRL_C_EVENT: return "CTRL_C";
        case 100 + CTRL_BREAK_EVENT: return "CTRL_BREAK";
        case 100 + CTRL_CLOSE_EVENT: return "CONSOLE_CLOSE";
        case 100 + CTRL_LOGOFF_EVENT: return "LOGOFF";
        case 100 + CTRL_SHUTDOWN_EVENT: return "SHUTDOWN";
#else
        case SIGHUP: return "SIGHUP";
        case SIGQUIT: return "SIGQUIT";
        case SIGPIPE: return "SIGPIPE";
#endif
        default: return "NONE";
    }
}

void finish_stop_handlers()
{
#ifdef _WIN32
    SetEvent(cleanup_done); // обработчик закрытия консоли может завершиться после освобождения файлов и блокировок
    // дескриптор события закроет ос при выходе, чтобы не закрыть его во время ожидания в обработчике
#endif
}

// вместо блокирующего getline используем короткие ожидания, чтобы выходить по сигналу без нажатия enter
bool read_command(string& command, const atomic<bool>& running)
{
    command.clear();
#ifdef _WIN32
    HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode;
    bool console = GetConsoleMode(input, &mode) != 0;
#endif
    while (running && !stop_requested())
    {
        char ch;
#ifdef _WIN32
        if (console)
        {
            if (!_kbhit())
            {
                this_thread::sleep_for(chrono::milliseconds(50));
                continue;
            }
            int key = _getch(); // получаем нажатие без ожидания целой строки
            if (key == 0 || key == 224)
            {
                _getch(); // пропускаем дополнительный код стрелки или функциональной клавиши
                continue;
            }
            if (key == 3) // ctrl+c также распознаём при чтении клавиш без обычного консольного ввода
            {
                requested_signal.store(100 + CTRL_C_EVENT, memory_order_relaxed);
                return false;
            }
            if (key == 26)
            {
                return !command.empty(); // ctrl+z завершает ввод
            }
            if (key == '\b')
            {
                if (!command.empty())
                {
                    command.pop_back();
                    cout << "\b \b" << flush;
                }
                continue;
            }
            ch = static_cast<char>(key);
            if (ch == '\r' || ch == '\n')
            {
                cout << endl;
                return true;
            }
            if (key < 32)
            {
                continue;
            }
            cout << ch << flush; // _getch не отображает символ, поэтому печатаем его сами
        }
        else
        {
            if (GetFileType(input) == FILE_TYPE_PIPE)
            {
                DWORD available;
                if (!PeekNamedPipe(input, NULL, 0, NULL, &available, NULL))
                {
                    return !command.empty();
                }
                if (available == 0)
                {
                    this_thread::sleep_for(chrono::milliseconds(50));
                    continue;
                }
            }
            DWORD count;
            if (!ReadFile(input, &ch, 1, &count, NULL) || count == 0)
            {
                return !command.empty();
            }
        }
#else
        fd_set input;
        FD_ZERO(&input);
        FD_SET(STDIN_FILENO, &input);
        timeval timeout = {0, 50000}; // select ждёт не дольше 50 мс, затем снова проверяем флаг
        int ready = select(STDIN_FILENO + 1, &input, nullptr, nullptr, &timeout);
        if (ready == -1)
        {
            if (errno == EINTR)
            {
                continue;
            }
            return false;
        }
        if (ready == 0)
        {
            continue;
        }
        ssize_t count = read(STDIN_FILENO, &ch, 1);
        if (count == -1 && errno == EINTR)
        {
            continue;
        }
        if (count <= 0)
        {
            return !command.empty();
        }
#endif
        if (ch == '\n')
        {
            return true;
        }
        if (ch != '\r')
        {
            command += ch;
        }
    }
    return false;
}
