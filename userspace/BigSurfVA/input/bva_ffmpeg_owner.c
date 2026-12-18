/* SPDX-License-Identifier: MIT */
#include "bva_ffmpeg.h"
#include <stdlib.h>
#include <stdio.h>
static void release_input(void *opaque, uint8_t *data)
{
    (void)opaque;
    bva_input *input = (bva_input *)data;
    if (bva_input_close(input) != BVA_OK) {
        fputs("#781 input cleanup failed; retaining GPU ownership until process exit\n", stderr);
        abort();
    }
    free(input);
}
AVBufferRef *bva_ffmpeg_owner(bva_input *input)
{
    AVBufferRef *ref = av_buffer_create((uint8_t *)input, sizeof(*input), release_input, NULL, 0);
    if (!ref) release_input(NULL, (uint8_t *)input);
    return ref;
}
