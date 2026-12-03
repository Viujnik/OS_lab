#include "controller.h"
#include "worker.h"

#include <stdio.h>
#include <string.h>

/* Выбирает роль по аргументам запуска и возвращает код завершения выбранного режима */
int main(int argc, char *argv[])
{
    if (argc == 1) {
        return run_controller(argv[0]);
    }
    int id;
    int next_id;
    if (argc == 5 && strcmp(argv[1], "--worker") == 0 &&
        parse_id(argv[3], &id) == 0 && parse_id(argv[4], &next_id) == 0) {
        return run_worker(argv[2], id, next_id);
    }
    fprintf(stderr, "Usage: %s\n", argv[0]);
    return 1;
}
