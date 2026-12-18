#ifndef XE_TIMEOUT_CLIENT_H
#define XE_TIMEOUT_CLIENT_H
#include <stddef.h>
enum client_mode { MODE_INVALID, MODE_HELP, MODE_WAIT, MODE_DIE };
enum client_mode client_parse(int argc, const char *const *argv);
/* sysctl's empty string is one NUL, not whitespace or a zero-byte reply. */
int client_capture_empty(int read_error, const char *data, size_t size);
#endif
