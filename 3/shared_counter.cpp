#include "shared_counter.h"
#include "storage.h"
#include "log.h"
#include <cstring>
#include <cstddef>
#include <cstdint> 

#ifndef _WIN32
#include <fcntl.h> // open, fcntl и константы для открытия файлов и установки блокировок
#include <unistd.h> // close и ftruncate для закрытия файла и изменения его размера
#include <sys/stat.h> // fstat и структура stat для получения размера открытого файла
#include <cerrno> // errno содержит код ошибки, EINTR обозначает прерывание вызова сигналом
#endif

// получаем блокировку участка файла, в котором хранится счётчик сначала получаем блокировку, затем читаем или изменяем *counter.value bool сообщает об успехе операции, а не о том, был ли файл занят до вызова
static bool native_lock(SharedCounter& counter)
{
#ifdef _WIN32
    OVERLAPPED position = {}; // структура передаёт windows позицию начала блокируемого участка {} обнуляет поля, поэтому смещение Offset и OffsetHigh равно нулю
    return LockFileEx(counter.file, LOCKFILE_EXCLUSIVE_LOCK, 0, // Блокируем первые sizeof(int) байт файла. При занятости ждём. sizeof(int) даёт размер целого числа в байтах флаг LOCKFILE_EXCLUSIVE_LOCK запрашивает исключительную блокировку флаг немедленного отказа не задан, поэтому при занятом участке вызов ждёт первый 0 является зарезервированным параметром и должен оставаться нулём sizeof(int) и следующий 0 задают младшую и старшую части длины участка &position передаёт адрес структуры с начальным смещением windows возвращает ненулевое значение при успехе, сравнение превращает его в bool
                      sizeof(int), 0, &position) != 0;
#else
    struct flock lock = {}; // структура flock описывает тип блокировки и участок файла {} обнуляет все поля, включая начальное смещение l_start
    lock.l_type = F_WRLCK; // значение F_WRLCK задаёт исключительную блокировку для записи
    lock.l_whence = SEEK_SET; // значение SEEK_SET означает, что смещение отсчитывается от начала файла
    lock.l_len = sizeof(int); // защищаем участок размером в одно целое число

    int result;
    do // do выполняет тело хотя бы один раз, а затем проверяет условие повторения
    {
        result = fcntl(counter.file, F_SETLKW, &lock); // команда F_SETLKW устанавливает блокировку с ожиданием, если участок занят fcntl возвращает -1 при ошибке, причину ошибки можно узнать через errno
    }
    while (result == -1 && errno == EINTR); // если ожидание прервано сигналом, повторяем вызов при успехе или другой ошибке повторять его не нужно
    return result != -1;
#endif
}

// освобождаем тот же участок, который ранее заблокировали в lock_counter блокировки относятся к файлу, а не к переменной-указателю в текущем процессе
static bool native_unlock(SharedCounter& counter)
{
#ifdef _WIN32
    OVERLAPPED position = {}; // нулевые смещения снова указывают на начало файла
    return UnlockFileEx(counter.file, 0, sizeof(int), 0, &position) != 0; // передаём тот же дескриптор, начальное смещение и длину участка != 0 означает, что windows успешно сняла блокировку
#else
    struct flock lock = {};
    lock.l_type = F_UNLCK; // значение F_UNLCK означает снятие блокировки с указанного участка
    lock.l_whence = SEEK_SET;
    lock.l_len = sizeof(int);
    return fcntl(counter.file, F_SETLK, &lock) != -1; // команда F_SETLK применяет операцию без ожидания, для снятия блокировки ждать не требуется
#endif
}

// отдельный участок блокировки удерживает ведущий до закрытия файла, при завершении процесса ос освобождает его автоматически
bool try_become_leader(SharedCounter& counter, bool& leader)
{
#ifdef _WIN32
    OVERLAPPED position = {};
    position.Offset = sizeof(int); // блокировка роли начинается после участка блокировки счётчика и не меняет содержимое файла
    leader = LockFileEx(counter.file, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                        0, 1, 0, &position) != 0; // не ждём, если роль уже занята другим экземпляром
    if (leader)
    {
        return true;
    }
    return GetLastError() == ERROR_LOCK_VIOLATION; // занятая роль является нормальной ситуацией, остальные причины считаем ошибкой
#else
    struct flock lock = {};
    lock.l_type = F_WRLCK;
    lock.l_whence = SEEK_SET;
    lock.l_start = sizeof(int);
    lock.l_len = 1;
    leader = fcntl(counter.file, F_SETLK, &lock) != -1; // F_SETLK проверяет доступность роли без ожидания
    if (leader)
    {
        return true;
    }
    return errno == EACCES || errno == EAGAIN; // другой процесс держит блокировку, продолжим работать обычным экземпляром
#endif
}

// блокировка живёт столько же, сколько вторая копия, и автоматически снимается ос при её гибели
bool try_copy2_lock(SharedCounter& counter, bool& acquired)
{
#ifdef _WIN32
    OVERLAPPED position = {};
    position.Offset = sizeof(int) + 1;
    acquired = LockFileEx(counter.file, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                          0, 1, 0, &position) != 0;
    return acquired || GetLastError() == ERROR_LOCK_VIOLATION;
#else
    struct flock lock = {};
    lock.l_type = F_WRLCK;
    lock.l_whence = SEEK_SET;
    lock.l_start = sizeof(int) + 1;
    lock.l_len = 1;
    acquired = fcntl(counter.file, F_SETLK, &lock) != -1;
    return acquired || errno == EACCES || errno == EAGAIN;
#endif
}

bool release_copy2_lock(SharedCounter& counter)
{
#ifdef _WIN32
    OVERLAPPED position = {};
    position.Offset = sizeof(int) + 1;
    return UnlockFileEx(counter.file, 0, 1, 0, &position) != 0;
#else
    struct flock lock = {};
    lock.l_type = F_UNLCK;
    lock.l_whence = SEEK_SET;
    lock.l_start = sizeof(int) + 1;
    lock.l_len = 1;
    return fcntl(counter.file, F_SETLK, &lock) != -1;
#endif
}

struct CounterState
{
    std::uint32_t magic;
    std::int32_t value;
    std::uint32_t pending;
    char event[128];
    std::uint32_t check;
};
static_assert(sizeof(CounterState) == 144 && sizeof(int) == 4, "Expected 32-bit counter");

// подтверждённое событие доставляем до следующей операции с данными, повторное восстановление не создаёт вторую строку
static bool deliver_counter_event(CounterState& state)
{
    if (state.event[0] == '\0')
    {
        return true;
    }
    if (!write_log_record(state.event, true))
    {
        return false;
    }
    memset(state.event, 0, sizeof(state.event));
    state.check = checksum(&state, offsetof(CounterState, check));
    return save_record("counter.state", &state, sizeof(state));
}

// подтверждение операции сохраняем отдельно, чтобы после гибели процесса не принять незавершённое изменение памяти
static bool save_counter_state(SharedCounter& counter, const std::string& event = "")
{
    if (counter.state_ready && *counter.value == counter.saved_value
        && counter.pending_double == counter.saved_pending && event.empty())
    {
        return true;
    }
    CounterState state = {};
    state.magic = 0x32525443u;
    state.value = *counter.value;
    state.pending = counter.pending_double ? 1u : 0u;
    if (!event.empty())
    {
        std::string record = format_log_record(event);
        if (record.empty() || record.size() + 2 >= sizeof(state.event))
        {
            return false;
        }
        memcpy(state.event, record.data(), record.size());
    }
    state.check = checksum(&state, offsetof(CounterState, check));
    if (!save_record("counter.state", &state, sizeof(state)))
    {
        *counter.value = counter.saved_value;
        counter.pending_double = counter.saved_pending;
        return false;
    }
    counter.saved_value = *counter.value;
    counter.saved_pending = counter.pending_double;
    counter.state_ready = true;
    return deliver_counter_event(state);
}

// вызываем только под файловой блокировкой, подтверждённое состояние важнее возможных незавершённых изменений отображения
static bool restore_counter_state(SharedCounter& counter)
{
    CounterState state = {};
    bool exists;
    if (!read_record("counter.state", &state, sizeof(state), exists))
    {
        return false;
    }
    if (exists)
    {
        if (state.magic != 0x32525443u || state.pending > 1
            || memchr(state.event, 0, sizeof(state.event)) == nullptr
            || state.check != checksum(&state, offsetof(CounterState, check)))
        {
            return false; // повреждённое подтверждение не заменяем молча нулём
        }
        if (!deliver_counter_event(state))
        {
            return false;
        }
        *counter.value = state.value;
        counter.pending_double = state.pending != 0;
    }
    counter.saved_value = *counter.value;
    counter.saved_pending = counter.pending_double;
    counter.state_ready = exists;
    if (counter.pending_double && !counter.owns_copy2)
    {
        bool acquired;
        if (!try_copy2_lock(counter, acquired))
        {
            return false;
        }
        if (acquired) // умножение осталось незавершённым, а блокировка копии уже свободна
        {
            int before = *counter.value;
            *counter.value /= 2;
            counter.pending_double = false;
            bool saved = save_counter_state(counter, "RECOVER CHILD2 DIVIDE 2: " + std::to_string(before)
                                             + " -> " + std::to_string(*counter.value)); // деление, снятие признака и событие сохраняем одним подтверждением
            bool released = release_copy2_lock(counter);
            if (!saved || !released)
            {
                return false;
            }
        }
    }
    return true;
}

bool lock_counter(SharedCounter& counter)
{
    if (!native_lock(counter))
    {
        return false;
    }
    try
    {
        if (counter.value == nullptr || restore_counter_state(counter))
        {
            return true;
        }
    }
    catch (...) // ошибка выделения памяти или файлового потока не должна оставить файловую блокировку занятой
    {
    }
    native_unlock(counter);
    return false;
}

bool unlock_counter(SharedCounter& counter, const std::string& event)
{
    bool saved = false;
    try
    {
        saved = counter.value == nullptr || save_counter_state(counter, event);
    }
    catch (...)
    {
    }
    bool released = native_unlock(counter); // освобождаем блокировку также при ошибке сохранения
    return saved && released;
}

// открываем файл и подключаем его содержимое к памяти текущего процесса это файл данных счётчика, а не текстовый лог новый файл получает начальное значение 0, существующий сохраняет прежнее число предполагается, что переданная структура ещё не содержит открытых ресурсов
bool open_counter(SharedCounter& counter)
{
#ifdef _WIN32
    counter.file = CreateFileA("counter.dat", GENERIC_READ | GENERIC_WRITE, // Все экземпляры должны запускаться из одной рабочей папки. относительное имя counter.dat отсчитывается от рабочей папки процесса сочетание GENERIC_READ | GENERIC_WRITE разрешает чтение и запись символ | объединяет отдельные флаги в одно значение сочетание FILE_SHARE_READ | FILE_SHARE_WRITE позволяет другим процессам открыть тот же файл разрешение совместного открытия не заменяет блокировку доступа к счётчику первый NULL задаёт стандартные параметры безопасности режим OPEN_ALWAYS открывает существующий файл или создаёт новый, не стирая старые данные значение FILE_ATTRIBUTE_NORMAL задаёт обычные атрибуты файла последний NULL означает отсутствие файла-шаблона
                               FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                               OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (counter.file == INVALID_HANDLE_VALUE)
    {
        return false;
    }
#else
    counter.file = open("counter.dat", O_RDWR | O_CREAT | O_CLOEXEC, 0600); // флаг O_RDWR разрешает чтение и запись, O_CREAT создаёт файл при его отсутствии 0600 записано в восьмеричной системе и задаёт владельцу право чтения и записи права учитываются при создании файла, существующий файл здесь не обнуляется
    // флаг O_CLOEXEC закрывает дескриптор родителя при запуске нового исполняемого файла в дочернем процессе
    if (counter.file == -1)
    {
        return false;
    }
#endif

    if (!lock_counter(counter)) // Создание и первоначальная запись тоже защищены от других процессов. сам файл уже открыт, теперь защищаем проверку размера и подготовку его содержимого блокировать участок можно и у пока пустого файла
    {
        close_counter(counter);
        return false;
    }

#ifdef _WIN32
    LARGE_INTEGER size; // тип LARGE_INTEGER позволяет получить размер файла как 64-разрядное целое число
    if (!GetFileSizeEx(counter.file, &size)) // сначала получаем размер, при ошибке сразу закрываем файл и выходим
    {
        close_counter(counter); // закрытие файла также освобождает его блокировку
        return false;
    }
    if (size.QuadPart != 0 && size.QuadPart != sizeof(int)) // допускаем только пустой файл или файл размером в один int
    {
        close_counter(counter);
        return false;
    }
    bool empty = size.QuadPart == 0; // запоминаем, был ли файл пустым до создания отображения

    counter.mapping = CreateFileMappingA(counter.file, NULL, PAGE_READWRITE, // создаём объект отображения файла, пока ещё без указателя на его данные режим PAGE_READWRITE разрешает читать и изменять отображённую память 0 и sizeof(int) задают старшую и младшую части размера отображения если файл пустой, windows расширяет его до этого размера первый NULL задаёт стандартную безопасность, последний отсутствие имени объекта
                                         0, sizeof(int), NULL);
    if (counter.mapping == NULL) // если объект отображения не создан, дальше идти нельзя
    {
        close_counter(counter);
        return false;
    }

    counter.value = static_cast<int*>(MapViewOfFile( // подключаем участок файла к виртуальной памяти текущего процесса флаг FILE_MAP_ALL_ACCESS здесь позволяет читать и записывать данные два нуля задают смещение от начала файла, sizeof(int) длину участка функция возвращает общий указатель void*, static_cast<int*> приводит его к int* приведение указателя не копирует число и не создаёт новый счётчик
        counter.mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(int)));
#else
    struct stat size; // stat содержит сведения о файле, поле st_size хранит его размер в байтах
    if (fstat(counter.file, &size) != 0) // получаем сведения о файле, при ошибке сразу выходим
    {
        close_counter(counter);
        return false;
    }
    if (size.st_size != 0 && size.st_size != sizeof(int)) // проверяем тот же допустимый размер, что и в windows
    {
        close_counter(counter);
        return false;
    }
    bool empty = size.st_size == 0; // сохраняем признак нового пустого файла

    if (empty && ftruncate(counter.file, sizeof(int)) != 0) // пустой файл расширяем до одного int, существующий не изменяем
    {
        close_counter(counter);
        return false;
    }

    void* memory = mmap(nullptr, sizeof(int), PROT_READ | PROT_WRITE, // nullptr позволяет системе самой выбрать адрес отображения сочетание PROT_READ | PROT_WRITE разрешает чтение и запись через этот адрес флаг MAP_SHARED делает изменения общими для отображений того же файла counter.file задаёт файл, последний 0 смещение от его начала
                        MAP_SHARED, counter.file, 0);
    if (memory != MAP_FAILED) // при ошибке оставляем counter.value равным nullptr
    {
        counter.value = static_cast<int*>(memory); // сохраняем адрес общей памяти как указатель на int
    }
#endif

    if (counter.value == nullptr) // одинаковая проверка результата подключения памяти для обеих ос
    {
        close_counter(counter);
        return false;
    }
    if (empty) // обнуляем только новый файл, существующий счётчик сохраняет своё значение
    {
        *counter.value = 0;
    }
    if (!restore_counter_state(counter)) // при запуске восстанавливаем последнее подтверждённое значение
    {
        native_unlock(counter);
        close_counter(counter);
        return false;
    }
    if (!unlock_counter(counter)) // подготовка закончена, разрешаем другим процессам обращаться к счётчику
    {
        close_counter(counter);
        return false;
    }
    return true; // все этапы выполнены успешно, счётчик готов к работе
}

// завершаем работу текущего процесса с общими данными файл не удаляется, другие экземпляры могут продолжать с ним работать отключение отображения не означает обязательную немедленную запись на физический диск
void close_counter(SharedCounter& counter)
{
#ifdef _WIN32
    if (counter.value != nullptr) // сначала отключаем участок памяти, чтобы больше не обращаться к нему
        UnmapViewOfFile(counter.value);
    if (counter.mapping != NULL) // затем закрываем дескриптор объекта отображения и дескриптор самого файла проверяем каждый отдельно, потому что открытие могло завершиться частично
        CloseHandle(counter.mapping);
    if (counter.file != INVALID_HANDLE_VALUE)
        CloseHandle(counter.file);
#else
    if (counter.value != nullptr) // munmap отключает ранее подключённый участок заданной длины
        munmap(counter.value, sizeof(int));
    if (counter.file != -1) // close освобождает файловый дескриптор текущего процесса
        close(counter.file);
#endif
    counter = SharedCounter{}; // создаём пустую структуру с начальными значениями полей и присваиваем её counter указатель снова станет nullptr, а дескрипторы получат значения отсутствия ресурса
}
