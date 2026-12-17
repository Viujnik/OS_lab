# Курсовая работа по ОС · вариант 27

Мессенджер на C. Клиенты и сервер обмениваются сообщениями через общую память Linux (`shm_open` и `mmap`). Сервер
сохраняет личные сообщения и выполняет поиск по переписке двух пользователей.

## 1. Запуск в Docker

Для сборки и запуска требуется работающий Docker.
```bash
docker build -t os-lab-kp src_kp
docker run --init -d --name os-lab-kp -v os-lab-kp-data:/app/data os-lab-kp
docker logs --tail 10 os-lab-kp
```

Строка `Server started` в журнале подтверждает готовность сервера. Для повторного запуска остановленного контейнера
используется команда `docker start os-lab-kp`.

**Терминал Alice**

```bash
docker exec -it os-lab-kp client alice
```

**Терминал Bob**

```bash
docker exec -it os-lab-kp client bob
```

В каждом терминале после `Connected` можно вводить команды мессенджера. Оба клиента запускаются с помощью `docker exec`
**внутри контейнера сервера** и используют его объект общей памяти `/os_chat`. Каталог `/app/data` подключён как
отдельный том, там хранится `messages.dat`.

## 2. Цепочки вызовов для защиты

Для навигации по исходному коду предусмотрены метки `Поток чтения консоли и отправки запросов`,
`Поток приёма` и `Поток сервера`.

| Операция                                       | Файлы и функции                                                                                                                  |
|------------------------------------------------|----------------------------------------------------------------------------------------------------------------------------------|
| Чтение и разбор команды                        | [Клиентский main.c](src/client/main.c) → `run_client` → `handle_line`                                                            |
| Отправка запроса и ожидание ответа             | [client.c](src/client/client.c) → `send_request_and_wait` → `wait_for_command_response`                                          |
| Приём сообщения и уведомление основного потока | [client.c](src/client/client.c) → `client_receiver_thread` → `receive_client_messages` → `record_command_response`               |
| Обработка серверного запроса                   | [server.c](src/server/server.c) → `server_run` → `dispatch_client_command`                                                       |
| Запись и маршрутизация сообщения               | [server.c](src/server/server.c) → `deliver_private_message` · [history.c](src/server/history.c) → `history_append_message`       |
| Чтение и поиск по истории                      | [server.c](src/server/server.c) → `send_dialog_history` · [history.c](src/server/history.c) → `scan_dialog_records`              |
| Освобождение общей памяти                      | [client.c](src/client/client.c) → `close_client_connection` · [server.c](src/server/server.c) → `server_stop` → `server_destroy` |

### Запуск и подключение

**Сервер.** [Серверный main.c](src/server/main.c) вызывает `server_start`. Функция открывает файл через `history_open`,
создаёт общий объект через `shared_memory_create` и возвращает управление в `main`. После сообщения `Server started`
функция `server_run` читает общую очередь `requests`. [Реализация общей памяти](src/common/shared_memory.c)

**Клиент.** [Клиентский main.c](src/client/main.c) вызывает `client_connect`. Функция подключает общее отображение,
резервирует слот, запускает поток через `pthread_create` и отправляет `CMD_LOGIN`. Серверный `register_client` проверяет
логин и переводит слот в `ACTIVE`. Вход считается успешным после ответа `RESP_OK`.

### Alice вводит `/send bob Привет kp-demo-27`

| Кто                                                 | Что вызывает и что меняет                                                                                                                                                                                                                                                                                                                                                                                                           |
|-----------------------------------------------------|-------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| **Alice, поток чтения консоли и отправки запросов** | `run_client` вызывает `poll` и `read`, затем `finish_line → handle_line → client_execute_command → send_request_and_wait`. Клиент заполняет `Message`, устанавливает `pending_request_id` перед записью запроса в `requests` через `message_queue_push`. Затем `wait_for_command_response` ждёт итог на `response_changed`, отпуская `response_mutex` на время ожидания.                                                            |
| **Сервер**                                          | `server_run → message_queue_pop → dispatch_client_command → deliver_private_message`. Сервер получает логин отправителя из реестра, находит активный слот Bob, сохраняет сообщение через `history_append_message` и пытается добавить `EVENT_MESSAGE` в очередь Bob. Затем отправляет Alice `RESP_OK` с номером её запроса. Подтверждение `Saved and queued for recipient` означает, что событие добавлено во входящую очередь Bob. |
| **Bob, поток приёма**                               | `client_receiver_thread → receive_client_messages → message_queue_pop → print_chat_message`. Bob видит входящее сообщение, даже когда его основной поток ждёт ввода в терминале.                                                                                                                                                                                                                                                    |
| **Alice, поток приёма**                             | `client_receiver_thread → receive_client_messages → message_queue_pop → record_command_response`. Сверяет номер ответа с `pending_request_id`, ставит `response_finished = true` и вызывает `pthread_cond_signal`. Основной поток видит результат, сбрасывает ожидаемый номер и возвращается к чтению команд.                                                                                                                       |

Сервер добавляет событие в очередь Bob перед отправкой подтверждения Alice. Порядок чтения двумя потоками приёма зависит
от планировщика ОС.

### История, поиск и ожидание

Для `/history alice` и `/search alice kp-demo-27` у Bob основной поток ждёт по той же схеме. На сервере
`send_dialog_history` вызывает `history_read_dialog` или `history_search_dialog`. Обе функции используют
`scan_dialog_records`, которая читает записи по одной, проверяет пару логинов в обоих направлениях и для поиска
проверяет подстроку с учётом регистра.

Каждая найденная запись приходит отдельным `RESP_HISTORY_ITEM`. Поток приёма печатает её, увеличивает
`response_progress` и уведомляет основной поток. Основной поток обнаруживает изменение счётчика, обновляет срок ожидания
и продолжает ожидание.
Команду завершает `RESP_HISTORY_END`, который приходит и при нуле совпадений.

### Порядок завершения потоков и процессов

Команда `/exit` выводит основной поток из `run_client`. Затем `client_disconnect` при работающем соединении запрашивает
`CMD_LOGOUT`. `close_client_connection` ставит `stop_receiver = true` и ждёт поток приёма через `pthread_join`. Только
после этого клиент освобождает слот и отсоединяет память. `receiver_stopped` и `receiver_error` публикует сам поток
приёма при выходе из своего цикла.

При `docker stop` сервер обрабатывает `SIGTERM`. `server_stop` сбрасывает общий флаг `running` и пытается уведомить
клиентов. Если уведомление не поместилось в очередь, поток приёма всё равно проверяет `running`. Сервер освобождает
общий объект после отключения клиентов.

## 3. Обычные команды

Команды этого раздела выполняются в консоли соответствующего клиента после сообщения `Connected`.

1. **Alice.** Вывести справку.

   ```text
   /help
   ```

2. **Alice.** Запрос списка подключённых пользователей. Ожидаются строки `alice` и `bob`.

   ```text
   /users
   ```

3. **Alice.** Отправка сообщения. Ожидаемый вывод у Bob — `alice -> bob: Привет kp-demo-27`.

   ```text
   /send bob Привет kp-demo-27
   ```

4. **Bob.** Отправка ответа. Ожидаемый вывод у Alice — `bob -> alice: Ответ kp-demo-27`.

   ```text
   /send alice Ответ kp-demo-27
   ```

5. **Bob.** Просмотр обеих записей диалога в порядке сохранения.

   ```text
   /history alice
   ```

6. **Bob.** Поиск по подстроке. В новой истории ожидается одна запись — «Привет kp-demo-27».

   ```text
   /search alice Привет kp-demo-27
   ```

## 4. Краевые случаи

### В обычном терминале, пока Alice и Bob подключены

**Логин пропущен.** Клиент печатает `Usage: … <login>` и завершает запуск с кодом 1.

```bash
docker exec os-lab-kp client
```

**Логин передан пустой строкой.** Кавычки передают один аргумент нулевой длины. Клиент печатает
`Connect: Invalid argument` и завершает запуск с кодом 1.

```bash
docker exec os-lab-kp client ''
```

**Недопустимый логин.** При наличии пробела в логине сервер возвращает `Server: Invalid login`.

```bash
docker exec os-lab-kp client 'bad login'
```

**Повторный логин.** Второе подключение под `alice` получает `Server: Login is already connected`. Первая Alice остаётся
подключённой.

```bash
docker exec os-lab-kp client alice
```

**Граница длины текста.** Первый запрос отправляет 1024 ASCII-байта и принимается, второй отправляет 1025 и печатает
`/send: Message too long`. Ввод идёт через стандартный вход отдельного клиента `boundary`. Bob должен оставаться
подключённым.

```bash
printf '/send bob %01024d\n/exit\n' 0 | docker exec -i os-lab-kp client boundary
```

```bash
printf '/send bob %01025d\n/exit\n' 0 | docker exec -i os-lab-kp client boundary
```

### Внутри клиента Alice

**Несуществующий адресат.** В тесте используется логин, отсутствующий в списке `/users`.
Сервер возвращает `Server: Recipient is offline`. Сообщение не сохраняется в истории.

```text
/send no-such-user-kp27 Не должно сохраниться
```

**Пустой адресат.** Клиент покажет `Usage: /send <login> <text>`.

```text
/send
```

**Пустой текст при заданном адресате.** Клиент покажет ту же подсказку и продолжит принимать команды.

```text
/send bob
```

**Поиск без совпадений.** В новой истории клиент выведет `-- End --` без записей.

```text
/search bob no-match-kp27-z9
```

## 5. Проверка сохранения после перезапуска

Исходное состояние теста — сообщения из раздела 3 сохранены, оба клиента подключены. Команда остановки сервера
выполняется в отдельном терминале. Оба клиента должны завершиться без команд со стороны пользователей.

```bash
docker stop -t 15 os-lab-kp
```

Контейнер запускается повторно. Новая строка `Server started` в журнале подтверждает готовность сервера.

```bash
docker start os-lab-kp
docker logs --tail 5 os-lab-kp
```

После перезапуска повторно подключается только Alice.

```bash
docker exec -it os-lab-kp client alice
```

**Alice.** При отсутствии других подключений `/users` возвращает только `alice`. Реестр подключений формируется
заново при каждом запуске сервера.

```text
/users
```

**Alice.** Ожидаемый результат `/history bob` — сообщения в обоих направлениях, сохранённые до перезапуска.

```text
/history bob
```

**Alice.** Завершение сеанса клиента.

```text
/exit
```

В обычном терминале:

```bash
docker stop -t 15 os-lab-kp
```

Том `os-lab-kp-data` сохраняет файл при штатном перезапуске и при создании нового контейнера с тем же томом.
