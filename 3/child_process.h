#ifndef CHILD_PROCESS_H
#define CHILD_PROCESS_H

#include "shared_counter.h"

#ifndef _WIN32
#include <sys/types.h>
#endif

struct ChildProcess
{
#ifdef _WIN32
    HANDLE handle = NULL; // дескриптор запущенной копии, NULL означает отсутствие процесса
#else
    pid_t pid = 0; // идентификатор дочернего процесса, 0 означает отсутствие процесса
#endif
};

bool launch_child(SharedCounter& counter, const char* program, int number, ChildProcess& child); // проверяет предыдущую копию, запускает новую или пишет пропуск в лог
bool wait_child(ChildProcess& child); // ждёт завершения копии и освобождает данные процесса
int run_child(int number); // выполняет действия первой или второй копии

#endif
