/* A one-line JSON writer for bsxe-xe's result record. Keys are emitted in call order; an allocation failure makes
 * bsxe_json_finish return NULL and the caller prints a fixed fallback record. */
#ifndef BSXE_JSON_H
#define BSXE_JSON_H

#include <stddef.h>
#include <stdint.h>

#define BSXE_JSON_DEPTH 8

struct bsxe_json {
    char *buf;
    size_t len, cap;
    int failed;
    unsigned depth;
    int first[BSXE_JSON_DEPTH];
};

void bsxe_json_init(struct bsxe_json *j);
void bsxe_json_free(struct bsxe_json *j);
/* key NULL inside an array */
void bsxe_json_begin_object(struct bsxe_json *j, const char *key);
void bsxe_json_end_object(struct bsxe_json *j);
void bsxe_json_begin_array(struct bsxe_json *j, const char *key);
void bsxe_json_end_array(struct bsxe_json *j);
void bsxe_json_string(struct bsxe_json *j, const char *key, const char *value);
void bsxe_json_int(struct bsxe_json *j, const char *key, int64_t value);
void bsxe_json_uint(struct bsxe_json *j, const char *key, uint64_t value);
void bsxe_json_hex(struct bsxe_json *j, const char *key, uint64_t value);   /* as a "0x..." string */
void bsxe_json_bool(struct bsxe_json *j, const char *key, int value);
/* The finished text (no newline), or NULL after an allocation failure or unbalanced nesting. */
const char *bsxe_json_finish(struct bsxe_json *j);

#endif
