#ifndef STORAGE_H
#define STORAGE_H

#include <cstddef>
#include <cstdint>

std::uint32_t checksum(const void* data, std::size_t size); // контрольная сумма обнаруживает неполную или повреждённую запись
bool read_record(const char* path, void* data, std::size_t size, bool& exists); // отсутствие файла отличается от ошибки чтения или неверного размера
bool save_record(const char* path, const void* data, std::size_t size); // сначала сохраняет временный файл, затем заменяет основной
bool sync_file(const char* path); // просит ос передать содержимое файла устройству хранения

#endif
