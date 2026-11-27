#include "storage.h"
#include <cstdio>
#include <cerrno>
#include <string>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

std::uint32_t checksum(const void* data, std::size_t size)
{
    auto bytes = static_cast<const unsigned char*>(data);
    std::uint32_t result = 2166136261u;
    for (std::size_t i = 0; i < size; ++i)
    {
        result = (result ^ bytes[i]) * 16777619u; // простая контрольная сумма fnv-1a, это не криптографическая защита
    }
    return result;
}

bool read_record(const char* path, void* data, std::size_t size, bool& exists)
{
    exists = false;
    FILE* file = std::fopen(path, "rb");
    if (file == nullptr)
    {
        return errno == ENOENT;
    }
    exists = true;
    bool success = std::fread(data, 1, size, file) == size
                   && std::fgetc(file) == EOF && !std::ferror(file);
    return std::fclose(file) == 0 && success;
}

bool sync_file(const char* path)
{
#ifdef _WIN32
    HANDLE file = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE)
    {
        return false;
    }
    bool success = FlushFileBuffers(file) != 0;
    return CloseHandle(file) != 0 && success;
#else
    int file = open(path, O_WRONLY | O_CLOEXEC);
    if (file == -1)
    {
        return false;
    }
    bool success = fsync(file) == 0;
    return close(file) == 0 && success;
#endif
}

// все вызовы выполняются под общей файловой блокировкой, поэтому временный файл имеет одно фиксированное имя
bool save_record(const char* path, const void* data, std::size_t size)
{
    std::string temporary = std::string(path) + ".tmp";
#ifdef _WIN32
    HANDLE file = CreateFileA(temporary.c_str(), GENERIC_WRITE, 0, NULL,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE)
    {
        return false;
    }
    DWORD written;
    bool success = WriteFile(file, data, static_cast<DWORD>(size), &written, NULL)
                   && written == size && FlushFileBuffers(file);
    bool closed = CloseHandle(file) != 0;
    if (!success || !closed)
    {
        std::fprintf(stderr, "Cannot save %s: Windows error %lu\n", path, GetLastError());
        return false;
    }
    for (int attempt = 0; attempt < 50; ++attempt)
    {
        if (MoveFileExA(temporary.c_str(), path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        {
            return true;
        }
        DWORD error = GetLastError();
        if (error != ERROR_SHARING_VIOLATION && error != ERROR_LOCK_VIOLATION && error != ERROR_ACCESS_DENIED)
        {
            break;
        }
        Sleep(10); // временно занятый файл повторно пробуем заменить, прежнее подтверждение пока остаётся целым
    }
    std::fprintf(stderr, "Cannot replace %s: Windows error %lu\n", path, GetLastError());
    return false;
#else
    int file = open(temporary.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (file == -1)
    {
        return false;
    }
    std::size_t written = 0;
    while (written < size)
    {
        ssize_t count = write(file, static_cast<const char*>(data) + written, size - written);
        if (count == -1 && errno == EINTR)
        {
            continue;
        }
        if (count <= 0)
        {
            close(file);
            return false;
        }
        written += count;
    }
    bool success = fsync(file) == 0;
    bool closed = close(file) == 0;
    if (!success || !closed || rename(temporary.c_str(), path) != 0)
    {
        return false;
    }
    int directory = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (directory == -1)
    {
        return false;
    }
    success = fsync(directory) == 0; // сохраняем также замену имени файла в каталоге
    return close(directory) == 0 && success;
#endif
}
