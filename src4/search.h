#ifndef LAB678_SEARCH_H
#define LAB678_SEARCH_H

#include <stddef.h>

#define MAX_TEXT_LENGTH 100000000U

/* Вернувшуюся строку освобождает вызывающий код, NULL означает ошибку памяти */
char *find_substring(const char *text, size_t text_length,
                     const char *pattern, size_t pattern_length);

#endif
