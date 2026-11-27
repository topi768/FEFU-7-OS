#ifndef SHUTDOWN_H
#define SHUTDOWN_H

#include <atomic>
#include <string>

// SIGKILL и принудительное уничтожение процесса перехватить нельзя, при них системные блокировки освобождает ос
bool install_stop_handlers(); // подключает обработчики перед началом работы
bool stop_requested(); // сообщает, поступил ли запрос завершения
const char* stop_reason(); // возвращает название сигнала или события консоли
void finish_stop_handlers(); // сообщает windows, что обычная очистка закончилась
bool read_command(std::string& command, const std::atomic<bool>& running); // ждёт команду, проверяя остановку каждые 50 мс

#endif
