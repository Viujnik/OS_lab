#include "search.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char *data;
    size_t length;
    size_t capacity;
} SearchResult;

/* Заполняет таблицу длин совпадающих начала и конца для каждого начального куска
   образца */
static void build_prefix(const char *pattern, size_t length, uint32_t *prefix)
{
    prefix[0] = 0;
    for (size_t i = 1, matched = 0; i < length; ++i) {
        while (matched > 0 && pattern[i] != pattern[matched]) {
            matched = prefix[matched - 1];
        }
        if (pattern[i] == pattern[matched]) {
            ++matched;
        }
        prefix[i] = (uint32_t)matched;
    }
}

/* Дописывает позицию к строке, добавляет разделитель и увеличивает буфер при
   необходимости */
static int append_position(SearchResult *result, size_t position)
{
    char number[16];
    size_t length = (size_t)snprintf(number, sizeof number, "%s%zu",
                                     result->length == 0 ? "" : ";", position);
    size_t needed = result->length + length + 1;
    if (needed > result->capacity) {
        size_t capacity = result->capacity == 0 ? 32 : result->capacity * 2;
        char *data = realloc(result->data, capacity);
        if (data == NULL) {
            return -1;
        }
        result->data = data;
        result->capacity = capacity;
    }
    memcpy(result->data + result->length, number, length + 1);
    result->length += length;
    return 0;
}

/* Ищет все вхождения с перекрытиями и возвращает выделенную строку позиций или −1 */
char *find_substring(const char *text, size_t text_length,
                     const char *pattern, size_t pattern_length)
{
    if (pattern_length == 0 || pattern_length > text_length) {
        return strdup("-1");
    }

    uint32_t *prefix = malloc(pattern_length * sizeof *prefix);
    if (prefix == NULL) {
        return NULL;
    }
    build_prefix(pattern, pattern_length, prefix);

    SearchResult result = {0};
    for (size_t i = 0, matched = 0; i < text_length; ++i) {
        while (matched > 0 && text[i] != pattern[matched]) {
            matched = prefix[matched - 1];
        }
        if (text[i] == pattern[matched]) {
            ++matched;
        }
        if (matched == pattern_length) {
            if (append_position(&result, i + 1 - pattern_length) < 0) {
                free(result.data);
                free(prefix);
                return NULL;
            }
            /* После aa в aaaa последняя a уже может начать следующее совпадение */
            matched = prefix[matched - 1];
        }
    }
    free(prefix);
    return result.data == NULL ? strdup("-1") : result.data;
}
