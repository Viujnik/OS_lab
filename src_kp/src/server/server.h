#ifndef CHAT_SERVER_H
#define CHAT_SERVER_H

#include <signal.h>

#include "shared_memory.h"
#include "history.h"

// Локальное состояние серверного процесса
typedef struct {
    SharedMemoryMapping mapping;
    History history;
} Server;

#define SERVER_INITIALIZER \
    { .mapping = SHARED_MEMORY_MAPPING_INITIALIZER, \
      .history = HISTORY_INITIALIZER }

// Все функции возвращают 0 при успехе
// или положительный код ошибки

// Открывает историю и создаёт общую память сервера
int server_start(Server *server, const char *history_path);

// Последовательно получает и выполняет запросы клиентов
// Завершается при установке флага остановки или ошибке транспорта
int server_run(Server *server,
               const volatile sig_atomic_t *stop_requested);

// Запрещает новые подключения и начинает остановку сервера
int server_stop(Server *server);

// Освобождает ресурсы остановленного сервера
// При EBUSY клиенты ещё используют общую память
int server_destroy(Server *server);

#endif // CHAT_SERVER_H
