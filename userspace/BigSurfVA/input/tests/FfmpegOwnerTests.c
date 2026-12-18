/* SPDX-License-Identifier: MIT */
#include "bva_ffmpeg.h"
#include <assert.h>
#include <stdlib.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
static unsigned closed, pool_released;
static int fail_close;
bva_result bva_input_close(bva_input *input)
{
    assert(input->active); ++closed;
    return fail_close ? BVA_VA_FAILED : BVA_OK;
}
static void pool_free(void *opaque, uint8_t *data)
{ (void)opaque; ++pool_released; free(data); }
int main(void)
{
    AVFrame *frame = av_frame_alloc(); assert(frame);
    frame->format = AV_PIX_FMT_VAAPI; frame->width = 1920; frame->height = 1080;
    frame->buf[0] = av_buffer_create(calloc(1,1),1,pool_free,NULL,0); assert(frame->buf[0]);
    bva_input *input = calloc(1,sizeof(*input)); assert(input); input->active=1;
    frame->buf[1] = bva_ffmpeg_owner(input); assert(frame->buf[1]);
    AVBufferRef *original_pool = frame->buf[0];
    AVFrame *clone = av_frame_clone(frame); assert(clone);
    AVFrame *ref = av_frame_alloc(); assert(ref && av_frame_ref(ref,frame)==0);
    assert(frame->buf[0] == original_pool && av_buffer_get_ref_count(original_pool)==3);
    av_frame_free(&frame); av_frame_free(&clone);
    assert(!closed && !pool_released); /* encoder-style retained reference */
    av_frame_free(&ref); assert(closed==1 && pool_released==1);
    pid_t child=fork(); assert(child>=0);
    if (!child) {
        fail_close=1;
        input=calloc(1,sizeof(*input)); assert(input); input->active=1;
        AVBufferRef *owner=bva_ffmpeg_owner(input); assert(owner);
        av_buffer_unref(&owner); _exit(2); /* failed teardown must not continue */
    }
    int status; assert(waitpid(child,&status,0)==child);
    assert(WIFSIGNALED(status) && WTERMSIG(status)==SIGABRT);
    return 0;
}
