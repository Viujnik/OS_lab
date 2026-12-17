#define _GNU_SOURCE

#include "shared_memory.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

// Проверяет, что объект отображения ещё не используется
static bool mapping_is_empty(const SharedMemoryMapping *mapping) {
    return mapping != NULL && mapping->fd == -1 &&
           mapping->data == NULL && !mapping->is_server;
}

// Проверяет наличие открытого дескриптора и отображения
static bool mapping_is_open(const SharedMemoryMapping *mapping) {
    return mapping != NULL && mapping->fd >= 0 &&
           mapping->data != NULL && mapping->data != MAP_FAILED;
}

// Устанавливает или снимает файловую блокировку
// Повторяет вызов после прерывания сигналом
static int change_shared_memory_file_lock(int fd, int operation) {
    while (flock(fd, operation) == -1) {
        if (errno == EINTR) {
            continue;
        }

        return errno == EWOULDBLOCK ? EBUSY : errno;
    }

    return 0;
}

// flock управляет всем отображением, F_OFD_SETLK - жизнью конкретного слота
static int change_client_slot_lock(int fd, size_t index, short type) {
    struct flock lock = {
        .l_type = type,
        .l_whence = SEEK_SET,
        .l_start = (off_t)index,
        .l_len = 1
    };

    while (fcntl(fd, F_OFD_SETLK, &lock) == -1) {
        if (errno == EINTR) {
            continue;
        }

        return errno == EAGAIN || errno == EACCES ? EBUSY : errno;
    }

    return 0;
}

int shared_memory_lock_registry(SharedMemory *shared) {
    int result = pthread_mutex_lock(&shared->registry_mutex);

    if (result == EOWNERDEAD) {
        // Незавершённое подключение обнаруживается по снятой блокировке слота
        result = pthread_mutex_consistent(&shared->registry_mutex);

        if (result != 0) {
            pthread_mutex_unlock(&shared->registry_mutex);
        }
    }

    return result;
}

int shared_memory_claim_client_slot(SharedMemoryMapping *mapping, size_t index) {
    if (!mapping_is_open(mapping) || mapping->is_server ||
        index >= CHAT_MAX_CLIENTS) {
        return EINVAL;
    }

    return change_client_slot_lock(mapping->fd, index, F_WRLCK);
}

int shared_memory_clear_client_slot(ClientSlot *slot) {
    slot->state = CLIENT_SLOT_CLOSING;

    int result = message_queue_clear(&slot->inbox);

    if (result != 0) {
        return result;
    }

    slot->pid = 0;
    slot->session_id = 0;
    slot->login[0] = '\0';
    slot->state = CLIENT_SLOT_FREE;

    return 0;
}

int shared_memory_reap_clients(SharedMemoryMapping *mapping) {
    if (!mapping_is_open(mapping) || !mapping->is_server) {
        return EINVAL;
    }

    SharedMemory *shared = mapping->data;
    int result = shared_memory_lock_registry(shared);

    if (result != 0) {
        return result;
    }

    for (size_t i = 0; i < CHAT_MAX_CLIENTS; i++) {
        ClientSlot *slot = &shared->clients[i];

        if (slot->state == CLIENT_SLOT_FREE) {
            continue;
        }

        result = change_client_slot_lock(mapping->fd, i, F_WRLCK);

        if (result == EBUSY) {
            result = 0;
            continue;
        }

        if (result != 0) {
            break;
        }

        // Блокировку больше никто не держит, поэтому очередь можно очистить
        result = shared_memory_clear_client_slot(slot);
        int unlock_error = change_client_slot_lock(mapping->fd, i, F_UNLCK);

        if (result == 0) {
            result = unlock_error;
        }

        if (result != 0) {
            break;
        }
    }

    int unlock_error = pthread_mutex_unlock(&shared->registry_mutex);
    return unlock_error != 0 ? unlock_error : result;
}

// Уничтожает только успешно созданные очереди и мьютекс реестра
// Серверная очередь и мьютекс к этому моменту уже инициализированы
static int destroy_shared_data(
    SharedMemory *shared,
    size_t initialized_inboxes
) {
    int first_error = 0;

    // Освобождаем клиентские очереди в обратном порядке
    while (initialized_inboxes > 0) {
        initialized_inboxes--;

        int result = message_queue_destroy(
            &shared->clients[initialized_inboxes].inbox
        );

        if (first_error == 0) {
            first_error = result;
        }
    }

    int result = message_queue_destroy(&shared->requests);

    if (first_error == 0) {
        first_error = result;
    }

    result = pthread_mutex_destroy(&shared->registry_mutex);

    if (first_error == 0) {
        first_error = result;
    }

    return first_error;
}

// Подготавливает содержимое нового объекта под LOCK_EX
static int initialize_shared_data(SharedMemory *shared) {
    shared->layout_version = 0;
    shared->running = false;
    shared->next_session_id = 1;

    // Создаём межпроцессный мьютекс реестра клиентов
    pthread_mutexattr_t attributes;
    int result = pthread_mutexattr_init(&attributes);

    if (result != 0) {
        return result;
    }

    result = pthread_mutexattr_setpshared(
        &attributes,
        PTHREAD_PROCESS_SHARED
    );

    if (result == 0) {
        result = pthread_mutexattr_setrobust(
            &attributes,
            PTHREAD_MUTEX_ROBUST
        );
    }

    if (result == 0) {
        result = pthread_mutex_init(
            &shared->registry_mutex,
            &attributes
        );
    }

    pthread_mutexattr_destroy(&attributes);

    if (result != 0) {
        return result;
    }

    // Создаём общую очередь запросов к серверу
    result = message_queue_init(&shared->requests);

    if (result != 0) {
        pthread_mutex_destroy(&shared->registry_mutex);
        return result;
    }

    // Подготавливаем клиентские слоты и их входящие очереди
    for (size_t i = 0; i < CHAT_MAX_CLIENTS; i++) {
        ClientSlot *slot = &shared->clients[i];

        slot->state = CLIENT_SLOT_FREE;
        slot->pid = 0;
        slot->session_id = 0;
        slot->login[0] = '\0';

        result = message_queue_init(&slot->inbox);

        if (result != 0) {
            destroy_shared_data(shared, i);
            return result;
        }
    }

    // Публикуем готовность только после создания всех ресурсов
    shared->running = true;
    shared->layout_version = CHAT_SHARED_MEMORY_LAYOUT_VERSION;

    return 0;
}

// Удаляет локальное отображение и закрывает дескриптор
// После вызова mapping больше не используется как открытый объект
static int unmap_and_close(SharedMemoryMapping *mapping) {
    int result = 0;

    if (munmap(mapping->data, sizeof(SharedMemory)) == -1) {
        result = errno;
    }

    if (close(mapping->fd) == -1 && result == 0) {
        result = errno;
    }

    *mapping = (SharedMemoryMapping)
        SHARED_MEMORY_MAPPING_INITIALIZER;

    return result;
}

int shared_memory_create(SharedMemoryMapping *mapping) {
    if (!mapping_is_empty(mapping)) {
        return EINVAL;
    }

    // O_EXCL не позволяет второму серверу открыть существующий объект
    int fd = shm_open(
        CHAT_SHARED_MEMORY_NAME,
        O_CREAT | O_EXCL | O_RDWR,
        0600
    );

    if (fd == -1) {
        return errno;
    }

    // До изменения размера и инициализации запрещаем подключение
    int result = change_shared_memory_file_lock(fd, LOCK_EX);

    if (result != 0) {
        goto remove_created_object;
    }

    if (ftruncate(fd, sizeof(SharedMemory)) == -1) {
        result = errno;
        goto remove_created_object;
    }

    // Отображаем объект в виртуальное адресное пространство сервера
    SharedMemory *shared = mmap(
        NULL,
        sizeof(SharedMemory),
        PROT_READ | PROT_WRITE,
        MAP_SHARED,
        fd,
        0
    );

    if (shared == MAP_FAILED) {
        result = errno;
        goto remove_created_object;
    }

    result = initialize_shared_data(shared);

    if (result != 0) {
        goto unmap_created_object;
    }

    // Все ресурсы готовы: разрешаем подключение клиентов
    result = change_shared_memory_file_lock(fd, LOCK_UN);

    if (result != 0) {
        shared->layout_version = 0;
        destroy_shared_data(shared, CHAT_MAX_CLIENTS);
        goto unmap_created_object;
    }

    mapping->fd = fd;
    mapping->data = shared;
    mapping->is_server = true;

    return 0;

unmap_created_object:
    munmap(shared, sizeof(SharedMemory));

remove_created_object:
    shm_unlink(CHAT_SHARED_MEMORY_NAME);
    close(fd);

    return result;
}

int shared_memory_attach(SharedMemoryMapping *mapping) {
    if (!mapping_is_empty(mapping)) {
        return EINVAL;
    }

    int fd = shm_open(CHAT_SHARED_MEMORY_NAME, O_RDWR, 0);

    if (fd == -1) {
        return errno;
    }

    // Удерживаем LOCK_SH до отключения клиента от памяти
    int result = change_shared_memory_file_lock(
        fd,
        LOCK_SH | LOCK_NB
    );

    if (result != 0) {
        goto close_client_fd;
    }

    // Проверяем размер объекта до создания отображения
    struct stat info;

    if (fstat(fd, &info) == -1) {
        result = errno;
        goto close_client_fd;
    }

    if (info.st_size == 0) {
        result = EAGAIN;
        goto close_client_fd;
    }

    if (info.st_size != (off_t)sizeof(SharedMemory)) {
        result = EPROTO;
        goto close_client_fd;
    }

    SharedMemory *shared = mmap(
        NULL,
        sizeof(SharedMemory),
        PROT_READ | PROT_WRITE,
        MAP_SHARED,
        fd,
        0
    );

    if (shared == MAP_FAILED) {
        result = errno;
        goto close_client_fd;
    }

    // Не обращаемся к мьютексам до проверки готовности структуры
    if (shared->layout_version == 0) {
        result = EAGAIN;
        goto unmap_client_object;
    }

    if (shared->layout_version != CHAT_SHARED_MEMORY_LAYOUT_VERSION) {
        result = EPROTO;
        goto unmap_client_object;
    }

    bool running;

    result = shared_memory_is_running(shared, &running);

    if (result != 0) {
        goto unmap_client_object;
    }

    if (!running) {
        result = ESHUTDOWN;
        goto unmap_client_object;
    }

    mapping->fd = fd;
    mapping->data = shared;
    mapping->is_server = false;

    return 0;

unmap_client_object:
    munmap(shared, sizeof(SharedMemory));

close_client_fd:
    close(fd);

    return result;
}

int shared_memory_is_running(SharedMemory *shared, bool *running) {
    if (shared == NULL || running == NULL) {
        return EINVAL;
    }

    int result = shared_memory_lock_registry(shared);

    if (result != 0) {
        return result;
    }

    bool server_running = shared->running;

    result = pthread_mutex_unlock(&shared->registry_mutex);

    if (result == 0) {
        *running = server_running;
    }

    return result;
}

int shared_memory_stop(SharedMemoryMapping *mapping) {
    if (!mapping_is_open(mapping) || !mapping->is_server) {
        return EINVAL;
    }

    SharedMemory *shared = mapping->data;

    int result = shared_memory_lock_registry(shared);

    if (result != 0) {
        return result;
    }

    shared->running = false;

    return pthread_mutex_unlock(&shared->registry_mutex);
}

int shared_memory_detach(SharedMemoryMapping *mapping) {
    if (!mapping_is_open(mapping) || mapping->is_server) {
        return EINVAL;
    }

    // close освобождает LOCK_SH и блокировку клиентского слота
    return unmap_and_close(mapping);
}

int shared_memory_destroy(SharedMemoryMapping *mapping) {
    if (!mapping_is_open(mapping) || !mapping->is_server) {
        return EINVAL;
    }

    // Пока хотя бы один клиент удерживает LOCK_SH, не трогаем очереди
    int result = change_shared_memory_file_lock(
        mapping->fd,
        LOCK_EX | LOCK_NB
    );

    if (result != 0) {
        return result;
    }

    SharedMemory *shared = mapping->data;
    bool running;

    result = shared_memory_is_running(shared, &running);

    if (result != 0) {
        goto unlock_server_fd;
    }

    if (running) {
        result = EBUSY;
        goto unlock_server_fd;
    }

    // Удаляем имя до уничтожения ресурсов, чтобы новые клиенты
    // не могли открыть объект. При ошибке сохраняем его для повтора
    if (shm_unlink(CHAT_SHARED_MEMORY_NAME) == -1) {
        result = errno;
        goto unlock_server_fd;
    }

    // Ранее открытый fd ещё может ссылаться на старый объект
    // Нулевая версия не позволит такому клиенту использовать мьютексы
    shared->layout_version = 0;

    result = destroy_shared_data(shared, CHAT_MAX_CLIENTS);

    int close_result = unmap_and_close(mapping);

    return result != 0 ? result : close_result;

unlock_server_fd:
    {
        int unlock_result = change_shared_memory_file_lock(
            mapping->fd,
            LOCK_UN
        );

        return unlock_result != 0 ? unlock_result : result;
    }
}
