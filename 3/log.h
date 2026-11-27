#ifndef LOG_H
#define LOG_H

#include <string>
#include "shared_counter.h"

bool write_log(SharedCounter& counter, const std::string& event); // записывает событие в кольцевой лог на 25 записей, самостоятельно получает и освобождает файловую блокировку
std::string format_log_record(const std::string& event); // готовит строку со временем и pid без изменения файлов
bool write_log_record(const std::string& record, bool once = false); // вызывается только под уже полученной блокировкой, once не дублирует последнюю восстановленную запись

#endif
