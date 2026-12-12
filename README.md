# Лабораторные работы по операционным системам

| Работа | Исходники | Отчёт и материалы |
| --- | --- | --- |
| [ЛР1. Трассировка системных вызовов](lab1/) | — | [report](lab1/report/) |
| [ЛР2. Конвейер процессов через pipe](lab2/) | [src](lab2/src/) | [report](lab2/report/) |
| [ЛР3. Многопоточная фильтрация матрицы](lab3/) | [src](lab3/src/) | [report](lab3/report/) |
| [ЛР4. Межпроцессный обмен через mmap](lab4/) | [src](lab4/src/) | [report](lab4/report/) |
| [ЛР5. Динамические библиотеки](lab5/) | [src](lab5/src/) | [report](lab5/report/) |
| [ЛР6–8. Управляющий и вычислительные процессы](lab6-8/) | [src](lab6-8/src/) | [report](lab6-8/report/) |

## Сборка и запуск

В ЛР2 и ЛР4 родитель `main` запускает `./child1` и `./child2`. Для запуска перейдите в каталог сборки. Повторите команды с `lab4` вместо `lab2` для ЛР4.

```sh
cmake -S lab2/src -B build-lab2
cmake --build build-lab2
(cd build-lab2 && printf 'Hello World\n' | ./main)
```

Для ЛР3 пример использует матрицу и ядро 3 × 3. Скрипт замеров сравнивает разное число потоков на квадратных матрицах четырёх размеров. Таблица результатов и ручная проверка приведены в [отчёте ЛР3](lab3/report/).

```sh
cmake -S lab3/src -B build-lab3 -DCMAKE_BUILD_TYPE=Release
cmake --build build-lab3
./build-lab3/main -t 2 < lab3/src/example.txt
python3 lab3/src/benchmark.py build-lab3/main
```

В ЛР5 программа `lab5_linked` связывается с первой библиотекой при сборке, а `lab5_runtime` загружает библиотеку при запуске и меняет реализацию по команде `0`. Приложение Б в [отчёте ЛР5](lab5/report/) показывает загрузку обеими программами. Полные журналы лежат рядом с PDF.

```sh
cmake -S lab5/src -B build-lab5
cmake --build build-lab5
(cd build-lab5 && ./lab5_linked)
(cd build-lab5 && ./lab5_runtime)
```

Для ЛР6–8 нужны заголовки и библиотека ZeroMQ. Для запуска теста нужен Python 3.

```sh
cmake -S lab6-8/src -B build-lab678
cmake --build build-lab678
ctest --test-dir build-lab678 --output-on-failure
./build-lab678/lab678
```
