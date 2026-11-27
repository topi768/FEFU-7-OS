#include <iostream>
#include <cstring> // strcmp сравнивает строки: результат 0 - равенство
#include <string>
#include <limits>
#include <thread> // отдельный поток для таймера
#include <chrono> // измерение интервалов времени
#include <mutex> // блокировка между потоками одного процесса
#include <atomic> // флаг остановки, доступный обоим потокам
#include <sstream> // разбор команды установки значения
#include "shared_counter.h"
#include "log.h"
#include "child_process.h"
#include "shutdown.h"

using namespace std;

int run_program(int argc, char* argv[]) // напрмиер пользвоатель если написал counter.exe --child1, то argv[0] — имя программы counter.exe а argv[1] — строка --child1 
{
    // Без аргументов запускается обычный экземпляр программы.
    if (argc == 1)
    {
        cout << "Main program" << endl;
        SharedCounter counter;
        if (!open_counter(counter)) // open_counter - функция с "shared_counter.h". проверяет получилось ли провести подготовку к работе или нет
        {
            cerr << "Cannot open shared counter" << endl; // cout — обычные результаты и сообщения программы. cerr — сообщения об ошибках
            return 1;
        }

        if (!write_log(counter, "START")) // запись содержит время запуска и идентификатор текущего процесса
        {
            cerr << "Cannot write startup log" << endl;
            close_counter(counter);
            return 1;
        }

        mutex counter_mutex; // counter_mutex - это имя замка. файловая блокировка защищает между процессами, этот мьютекс между потоками
        atomic<bool> running = true; // атомарный флаг можно безопасно читать и менять из разных потоков
        int timer_result = 0; // основной поток прочитает результат только после завершения таймера
        ChildProcess children[2]; // отдельно сохраняем состояние первой и второй копии

        thread timer([&]() // [&] позволяет коду потока обращаться к переменным текущей функции по ссылке
        {
            auto next_tick = chrono::steady_clock::now() + chrono::milliseconds(300); // монотонные часы не зависят от перевода системного времени
            auto next_log = chrono::steady_clock::now() + chrono::seconds(1);
            auto next_spawn = chrono::steady_clock::now() + chrono::seconds(3);
            bool leader = false; // роль получает только один процесс, остальные периодически пробуют занять её после его выхода
            if (!try_become_leader(counter, leader))
            {
                timer_result = 1;
                running = false;
                return;
            }
            while (running && !stop_requested())
            {
                auto next_event = next_tick < next_log ? next_tick : next_log; // просыпаемся к ближайшему увеличению счётчика или записи лога
                if (next_spawn < next_event)
                {
                    next_event = next_spawn;
                }
                this_thread::sleep_until(next_event); // спим до очередного момента увеличения, не занимая процессор ожиданием
                if (!running || stop_requested())
                {
                    break;
                }
                auto now = chrono::steady_clock::now();
                bool tick_due = now >= next_tick;
                bool log_due = now >= next_log;
                bool spawn_due = now >= next_spawn;
                if (tick_due)
                {
                    next_tick += chrono::milliseconds(300); // следующий срок отсчитываем от предыдущего, чтобы не накапливать задержки обработки
                }
                if (log_due)
                {
                    next_log += chrono::seconds(1);
                }
                if (spawn_due)
                {
                    next_spawn += chrono::seconds(3);
                }
                // Захватывает мьютекс, если он свободен Если он занят другим потоком - ждёт освобождения
                lock_guard<mutex> guard(counter_mutex); // мьютекс освобождается автоматически при выходе из текущего блока
                bool was_leader = leader;
                if (!leader && !try_become_leader(counter, leader)) // при занятой роли функция возвращает успех, но оставляет leader равным false
                {
                    cerr << "Cannot check leader lock" << endl;
                    timer_result = 1;
                    running = false;
                    break;
                }
                if (!was_leader && leader)
                {
                    next_spawn = now + chrono::seconds(3); // новый ведущий начинает свой цикл запуска копий
                    spawn_due = false;
                }
                if (!lock_counter(counter))
                {
                    cerr << "Timer: cannot lock shared counter" << endl;
                    timer_result = 1;
                    running = false;
                    break;
                }
                if (tick_due && *counter.value < numeric_limits<int>::max())
                {
                    ++(*counter.value);
                }
                int value = *counter.value; // сохраняем значение для записи после освобождения файловой блокировки
                if (!unlock_counter(counter))
                {
                    cerr << "Timer: cannot unlock shared counter" << endl;
                    timer_result = 1;
                    running = false;
                    break;
                }
                if (leader && log_due && !write_log(counter, "COUNTER value=" + to_string(value))) // write_log сама получает файловую блокировку, мьютекс потоков здесь ещё удерживается
                {
                    cerr << "Cannot write counter log" << endl;
                    timer_result = 1;
                    running = false;
                    break;
                }
                if (leader && spawn_due && !stop_requested())
                {
                    for (int i = 0; i < 2; ++i)
                    {
                        if (!launch_child(counter, argv[0], i + 1, children[i])) // launch_child сама проверяет, завершилась ли предыдущая копия этого типа
                        {
                            cerr << "Cannot launch or check child " << i + 1 << endl;
                            timer_result = 1;
                            running = false;
                            break;
                        }
                    }
                    if (!running)
                    {
                        break;
                    }
                }
            }
        });

        cout << "Commands: +, show, set <integer>, exit" << endl;
        string command;
        int result = 0;
        while (read_command(command, running)) // цикл ждёт команды пользователя, выполняет их и выводит значение общего счётчика. читает из консоли целую строку до нажатия Enter и сохраняет её в переменную command
        {
            if (command == "exit")
                break;
            if (!running) // если таймер завершился с ошибкой, после ввода прекращаем работу
            {
                break;
            }
            bool set_value = false;
            int new_value = 0;
            if (command != "+" && command != "show") // Отбрасываем неизвестные команды
            {
                istringstream input(command); // разбираем строку вида set 100 или set -25
                string action;
                char extra;
                if (!(input >> action >> new_value) || action != "set" || (input >> extra)) // требуем целое число в диапазоне int и отсутствие лишних символов
                {
                    cout << "Commands: +, show, set <integer>, exit" << endl;
                    continue;
                }
                set_value = true;
            }

            int value;
            {
                lock_guard<mutex> guard(counter_mutex); // сначала блокировка потоков, затем блокировка процессов, как и в таймере
                // Читаем и изменяем счётчик только под общей блокировкой.
                if (!lock_counter(counter)) //lock_counter функция, которая пытается получить исключительный доступ к счётчику. Если другой процесс уже держит блокировку, функция ждёт её освобождения. Когда блокировка получена, возвращает true
                //Другие экземпляры программы тоже обязаны захватывать эту блокировку перед обращением к счётчику. Благодаря этому они работают с ним по очереди
                {
                    cerr << "Cannot lock shared counter" << endl;
                    result = 1;
                    break;
                }
                if (command == "+" && *counter.value < numeric_limits<int>::max()) // numeric_limits<int>::max()  возвращает максимальное значение типа int
                {
                    ++(*counter.value); // counter.value - указатель, а не значение
                }

                if (set_value)
                {
                    *counter.value = new_value;
                }
                value = *counter.value;
                if (!unlock_counter(counter))
                {
                    cerr << "Cannot unlock shared counter" << endl;
                    result = 1;
                    break;
                }
            } // здесь автоматически освобождается мьютекс потоков

            // Выводим локальную копию, уже не удерживая блокировку.
            cout << "Counter = " << value << endl;
        }

        running = false; // просим поток таймера закончить работу
        timer.join(); // ждём его завершения перед отключением общей памяти, обычно не дольше 300 мс
        if (timer_result != 0)
        {
            result = timer_result;
        }
        if (stop_requested() && !write_log(counter, string("STOP ") + stop_reason())) // записываем причину в обычном потоке, когда таймер уже завершён
        {
            result = 1;
        }
        for (int i = 0; i < 2; ++i)
        {
            if (!wait_child(children[i])) // роль ведущего ещё занята, пока его копии завершают работу
            {
                result = 1;
            }
        }
        if (!write_log(counter, result == 0 ? "EXIT" : "EXIT ERROR"))
        {
            result = 1;
        }
        close_counter(counter);
        return result;
    }

    // Тот же исполняемый файл будет запускаться как одна из двух копий.
    // каждый дочерний режим изменяет общий счётчик, пишет события в лог и завершается
    if (argc == 2) // argc — количество аргументов командной строки, включая имя самой программы. Его значение передаёт среда запуска при вызове main
    {
        if (strcmp(argv[1], "--child1") == 0) // Это условие проверяет передал ли пользователь аргумент --child1 при запуске программы
        {
            return run_child(1);
        }

        if (strcmp(argv[1], "--child2") == 0)
        {
            return run_child(2);
        }
    }

    cerr << "Usage: counter [--child1|--child2]" << endl;
    return 1;
}

// обработчики подключаем до открытия файлов, а об окончании очистки сообщаем после возврата из любого режима
int main(int argc, char* argv[])
{
    if (!install_stop_handlers())
    {
        cerr << "Cannot install stop handlers" << endl;
        return 1;
    }
    int result = run_program(argc, argv);
    finish_stop_handlers();
    return result;
}
