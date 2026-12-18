#include "client.h"
#include <string.h>

enum client_mode client_parse(int argc, const char *const *argv)
{
    if (argc != 2 || !argv || !argv[1]) return MODE_INVALID;
    if (!strcmp(argv[1], "--help")) return MODE_HELP;
    if (!strcmp(argv[1], "--wait")) return MODE_WAIT;
    if (!strcmp(argv[1], "--die")) return MODE_DIE;
    return MODE_INVALID;
}

int client_capture_empty(int read_error, const char *data, size_t size)
{
    return read_error == 0 && data && size == 1 && data[0] == '\0';
}
