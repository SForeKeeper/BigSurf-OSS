#include "bsxe_json.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void bsxe_json_init(struct bsxe_json *j)
{
    memset(j, 0, sizeof(*j));
    j->first[0] = 1;
}

void bsxe_json_free(struct bsxe_json *j)
{
    free(j->buf);
    memset(j, 0, sizeof(*j));
}

static void put(struct bsxe_json *j, const char *text, size_t n)
{
    if (j->failed)
        return;
    if (j->len + n + 1 > j->cap) {
        size_t cap = j->cap ? j->cap : 1024;
        while (cap < j->len + n + 1)
            cap *= 2;
        char *buf = realloc(j->buf, cap);
        if (!buf) {
            j->failed = 1;
            return;
        }
        j->buf = buf;
        j->cap = cap;
    }
    memcpy(j->buf + j->len, text, n);
    j->len += n;
    j->buf[j->len] = '\0';
}

static void puts_(struct bsxe_json *j, const char *text)
{
    put(j, text, strlen(text));
}

static void quoted(struct bsxe_json *j, const char *s)
{
    put(j, "\"", 1);
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        char esc[8];
        if (*p == '"' || *p == '\\') {
            esc[0] = '\\';
            esc[1] = (char)*p;
            put(j, esc, 2);
        } else if (*p < 0x20 || *p >= 0x7f) {
            snprintf(esc, sizeof(esc), "\\u%04x", *p);
            puts_(j, esc);
        } else {
            put(j, (const char *)p, 1);
        }
    }
    put(j, "\"", 1);
}

static void key_(struct bsxe_json *j, const char *key)
{
    if (!j->first[j->depth])
        put(j, ",", 1);
    j->first[j->depth] = 0;
    if (key) {
        quoted(j, key);
        put(j, ":", 1);
    }
}

static void open_(struct bsxe_json *j, const char *key, const char *bracket)
{
    if (j->len || j->depth)
        key_(j, key);
    puts_(j, bracket);
    if (j->depth + 1 >= BSXE_JSON_DEPTH) {
        j->failed = 1;
        return;
    }
    j->first[++j->depth] = 1;
}

static void close_(struct bsxe_json *j, const char *bracket)
{
    if (j->depth == 0) {
        j->failed = 1;
        return;
    }
    j->depth--;
    puts_(j, bracket);
}

void bsxe_json_begin_object(struct bsxe_json *j, const char *key)
{
    open_(j, key, "{");
}

void bsxe_json_end_object(struct bsxe_json *j)
{
    close_(j, "}");
}

void bsxe_json_begin_array(struct bsxe_json *j, const char *key)
{
    open_(j, key, "[");
}

void bsxe_json_end_array(struct bsxe_json *j)
{
    close_(j, "]");
}

void bsxe_json_string(struct bsxe_json *j, const char *key, const char *value)
{
    key_(j, key);
    quoted(j, value ? value : "");
}

void bsxe_json_int(struct bsxe_json *j, const char *key, int64_t value)
{
    char text[32];
    snprintf(text, sizeof(text), "%" PRId64, value);
    key_(j, key);
    puts_(j, text);
}

void bsxe_json_uint(struct bsxe_json *j, const char *key, uint64_t value)
{
    char text[32];
    snprintf(text, sizeof(text), "%" PRIu64, value);
    key_(j, key);
    puts_(j, text);
}

void bsxe_json_hex(struct bsxe_json *j, const char *key, uint64_t value)
{
    char text[32];
    snprintf(text, sizeof(text), "0x%" PRIx64, value);
    bsxe_json_string(j, key, text);
}

void bsxe_json_bool(struct bsxe_json *j, const char *key, int value)
{
    key_(j, key);
    puts_(j, value ? "true" : "false");
}

const char *bsxe_json_finish(struct bsxe_json *j)
{
    if (j->failed || j->depth != 0 || !j->buf)
        return NULL;
    return j->buf;
}
