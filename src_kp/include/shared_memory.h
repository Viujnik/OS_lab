#ifndef CHAT_SHARED_MEMORY_H
#define CHAT_SHARED_MEMORY_H

#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>

#include "message_queue.h"

// Увеличивается при несовместимом изменении структуры общей памяти
#define CHAT_SHARED_MEMORY_LAYOUT_VERSION 2u

// Состояния клиентского слота
typedef enum {
    CLIENT_SLOT_FREE = 0,
    CLIENT_SLOT_RESERVED,
    CLIENT_SLOT_ACTIVE,
    CLIENT_SLOT_CLOSING
} ClientSlotState;

// Информация об одном клиентском подключении
typedef struct {
    ClientSlotState state;

    pid_t pid;           // Идентификатор процесса клиента
    uint64_t session_id; // Идентификатор текущего подключения

    char login[CHAT_MAX_LOGIN_BYTES + 1];

    // Очередь сообщений, ответов и событий для данного клиента
    MessageQueue inbox;
} ClientSlot;

// Структура, непосредственно размещаемая в общей памяти
typedef struct {
    // Ноль означает, что объект не готов к использованию
    uint32_t layout_version;

    // Защищает running, next_session_id и служебные поля клиентов
    // Сами очереди защищены собственными мьютексами
    pthread_mutex_t registry_mutex;

    bool running;

    // Следующий идентификатор клиентского подключения
    uint64_t next_session_id;

    // Общая очередь запросов от всех клиентов к серверу
    MessageQueue requests;

    // Слоты подключений с индивидуальными входящими очередями
    ClientSlot clients[CHAT_MAX_CLIENTS];
} SharedMemory;

// Локальная информация процесса об отображении общей памяти
// Эта структура не размещается внутри общей памяти
typedef struct {
    int fd;
    SharedMemory *data;
    bool is_server;
} SharedMemoryMapping;

// Начальное состояние до создания или подключения к общей памяти
#define SHARED_MEMORY_MAPPING_INITIALIZER \
    { .fd = -1, .data = NULL, .is_server = false }

// Все функции возвращают 0 при успехе
// или положительный код ошибки

// Создаёт объект общей памяти и инициализирует его содержимое
// Вызывается сервером при запуске
int shared_memory_create(SharedMemoryMapping *mapping);

// Открывает и отображает существующий объект общей памяти
// Проверяет размер, версию и готовность сервера
// Вызывается клиентом до регистрации логина
int shared_memory_attach(SharedMemoryMapping *mapping);

// Восстанавливаемый захват межпроцессного мьютекса реестра
int shared_memory_lock_registry(SharedMemory *shared);

// Под мьютексом реестра клиент занимает блокировку своего слота до close(fd)
int shared_memory_claim_client_slot(SharedMemoryMapping *mapping, size_t index);

// Под мьютексом реестра и блокировкой слота очищает оставшиеся сообщения
int shared_memory_clear_client_slot(ClientSlot *slot);

// Сервер освобождает слоты, чьи процессы уже закрыли дескриптор
int shared_memory_reap_clients(SharedMemoryMapping *mapping);

// Безопасно читает состояние сервера под мьютексом реестра
int shared_memory_is_running(SharedMemory *shared,
                             bool *running);

// Переводит сервер в состояние остановки
// Не уничтожает общую память и примитивы синхронизации
int shared_memory_stop(SharedMemoryMapping *mapping);

// Удаляет локальное отображение клиента и закрывает дескриптор
// Вызывается после прекращения всех операций клиента с памятью
int shared_memory_detach(SharedMemoryMapping *mapping);

// Уничтожает общую память со стороны сервера
// Сервер должен быть остановлен, его рабочие потоки завершены
// Возвращает EBUSY, если клиенты ещё используют объект,
// сохраняя отображение сервера для повторной попытки
int shared_memory_destroy(SharedMemoryMapping *mapping);

#endif // CHAT_SHARED_MEMORY_H
