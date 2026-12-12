#ifndef CHAT_CONFIG_H
#define CHAT_CONFIG_H

// Имя объекта общей памяти, по которому клиенты находят сервер
#define CHAT_SHARED_MEMORY_NAME "/os_chat"

// Максимальное количество одновременно подключённых клиентов
#define CHAT_MAX_CLIENTS 16

// Количество сообщений, которые может одновременно хранить одна очередь
#define CHAT_QUEUE_CAPACITY 64

// Максимальная длина логина в байтах без завершающего символа '\0'
#define CHAT_MAX_LOGIN_BYTES 32

// Максимальная длина текста сообщения в байтах без символа '\0'
#define CHAT_MAX_MESSAGE_BYTES 1024

#endif // CHAT_CONFIG_H
