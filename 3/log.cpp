#include "log.h"
#include "storage.h"
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <chrono>
#include <ctime>
#include <iomanip>
#include <sstream>

#ifndef _WIN32
#include <unistd.h> // getpid возвращает идентификатор процесса в linux
#endif

using namespace std;

constexpr int row_count = 25;
constexpr int row_size = 128; // размер каждой записи в байтах вместе с завершающим переводом строки
constexpr int header_size = 8; // заголовок next=00 и один перевод строки, индекс занимает две цифры от 00 до 24

struct LogJournal
{
    std::uint32_t magic;
    std::uint32_t next;
    std::uint32_t active;
    char row[row_size];
    std::uint32_t check;
};
static_assert(sizeof(LogJournal) == 144, "Unexpected journal layout");

static bool save_journal(LogJournal& journal)
{
    journal.check = checksum(&journal, offsetof(LogJournal, check));
    return save_record("counter.log.journal", &journal, sizeof(journal));
}

// повторное применение одной записи безопасно, поэтому после аварии можно завершить оборванную операцию
static bool apply_journal(fstream& log, LogJournal& journal)
{
    int previous = (journal.next + row_count - 1) % row_count;
    auto previous_position = header_size + previous * row_size;
    log.clear();
    log.seekg(previous_position); // находим предыдущую запись без просмотра остальных строк
    char marker = ' ';
    log.get(marker);
    if (marker == '>') // старые записи без маркера оставляем без изменений
    {
        log.seekp(previous_position);
        log.put(' '); // снимаем отметку с предыдущей актуальной строки
    }
    log.seekp(header_size + journal.next * row_size); // сразу переходим к нужной ячейке по её номеру
    log.write(journal.row, row_size);
    log.seekp(0);
    log << "next=" << setfill('0') << setw(2) << (journal.next + 1) % row_count << '\n'; // восстанавливаем весь заголовок, если предыдущая запись оборвалась посередине
    log.flush(); // перед освобождением блокировки передаём данные из буфера потока в файл
    if (!log || !sync_file("counter.log"))
    {
        return false; // активный журнал остаётся на диске и будет применён при следующем доступе
    }
    journal.active = 0;
    return save_journal(journal); // только после сохранения лога подтверждаем завершение записи
}

// записываем одну строку по индексу из заголовка, весь файл при обычной записи не перечитываем и не сдвигаем
bool write_log_record(const string& line, bool once)
{
    if (line.size() + 2 >= row_size)
    {
        return false; // слишком длинную запись не обрезаем молча
    }
    LogJournal journal = {};
    bool exists;
    if (!read_record("counter.log.journal", &journal, sizeof(journal), exists))
    {
        return false;
    }
    if (exists && (journal.magic != 0x31474F4Cu || journal.next >= row_count || journal.active > 1
                   || journal.check != checksum(&journal, offsetof(LogJournal, check))))
    {
        return false; // повреждение журнала нельзя маскировать удалением прежних записей
    }

    fstream log("counter.log", ios::in | ios::out | ios::binary); // двоичный режим сохраняет одинаковые размеры строк в windows и linux
    log.seekg(0, ios::end);
    auto size = log.tellg();
    if (!log || size != header_size + row_count * row_size)
    {
        log.close();
        string contents = "next=00\n";
        string empty_row(row_size - 1, ' ');
        empty_row += '\n';
        for (int i = 0; i < row_count; ++i)
        {
            contents += empty_row; // заранее выделяем место для всех 25 записей
        }
        if (!save_record("counter.log", contents.data(), contents.size()))
        {
            return false;
        }
        log.open("counter.log", ios::in | ios::out | ios::binary);
        if (!log)
        {
            return false;
        }
    }
    if (exists && journal.active && !apply_journal(log, journal))
    {
        return false;
    }

    log.seekg(0);
    char header[header_size] = {};
    log.read(header, header_size);
    bool valid = log && string(header, 5) == "next=" && header[5] >= '0' && header[5] <= '9'
                 && header[6] >= '0' && header[6] <= '9' && header[7] == '\n'
                 && (header[5] - '0') * 10 + header[6] - '0' < row_count; // проверяем только заголовок и размер файла, а не все записи
    if (!valid)
    {
        return false; // без корректного журнала повреждённый заголовок автоматически не обнуляем
    }
    int next = (header[5] - '0') * 10 + header[6] - '0'; // преобразуем две цифры в индекс следующей ячейки
    string row = "> " + line; // отмечаем последнюю запись, два символа префикса входят в прежний размер ячейки
    row.resize(row_size - 1, ' '); // короткую запись дополняем пробелами, чтобы не осталось текста от предыдущей
    row += '\n'; // одна запись занимает одну строку
    if (once)
    {
        char previous[row_size];
        int last = (next + row_count - 1) % row_count;
        log.seekg(header_size + last * row_size);
        log.read(previous, row_size);
        if (!log)
        {
            return false;
        }
        if (memcmp(previous, row.data(), row_size) == 0)
        {
            return true; // процесс мог погибнуть после записи события, но до подтверждения её доставки
        }
    }
    journal = {};
    journal.magic = 0x31474F4Cu;
    journal.next = next;
    journal.active = 1;
    memcpy(journal.row, row.data(), row_size);
    if (!save_journal(journal)) // сначала сохраняем намерение записать строку и только затем меняем кольцевой файл
    {
        return false;
    }
    bool success = apply_journal(log, journal);
    log.close(); // закрываем файл под блокировкой и проверяем, не возникла ли ошибка при закрытии
    return success && !log.fail();
}

// формирование строки отделено от записи, чтобы сохранять точный текст события в подтверждении счётчика
string format_log_record(const string& event)
{
    auto now = chrono::system_clock::now(); // для даты в логе нужны системные часы, а для интервалов таймера используем монотонные
    auto seconds = chrono::time_point_cast<chrono::seconds>(now);
    auto milliseconds = chrono::duration_cast<chrono::milliseconds>(now - seconds).count(); // остаток текущей секунды в миллисекундах
    time_t raw_time = chrono::system_clock::to_time_t(seconds);
    tm local_time = {};
#ifdef _WIN32
    bool time_ready = localtime_s(&local_time, &raw_time) == 0; // преобразуем время в местные дату и часы
    auto pid = GetCurrentProcessId();
#else
    bool time_ready = localtime_r(&raw_time, &local_time) != nullptr;
    auto pid = getpid();
#endif
    if (!time_ready)
    {
        return "";
    }
    ostringstream record;
    record << put_time(&local_time, "%Y-%m-%d %H:%M:%S")
           << '.' << setfill('0') << setw(3) << milliseconds
           << " | PID=" << pid << " | " << event;
    return record.str();
}

// вызываем без уже захваченной файловой блокировки, при наличии нескольких потоков дополнительно используем их общий мьютекс
bool write_log(SharedCounter& counter, const string& event)
{
    if (!lock_counter(counter)) // используем ту же блокировку, чтобы строки разных процессов не перемешивались
    {
        return false;
    }
    bool success = false;
    try
    {
        string record = format_log_record(event);
        success = !record.empty() && write_log_record(record);
    }
    catch (...) // ошибка выделения памяти не должна оставлять общую блокировку занятой
    {
    }
    bool unlocked = unlock_counter(counter); // освобождаем блокировку и при успехе записи, и при ошибке
    return success && unlocked;
}
