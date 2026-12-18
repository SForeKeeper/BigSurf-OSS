/* SPDX-License-Identifier: MIT */
/* Isolated FFmpeg VA-API capture-and-encode receiver (#781).
 * All ScreenCaptureKit work stays inside the authorized SurfaceGUI process,
 * which transfers each captured IOSurface over an authenticated private Mach
 * channel and waits for a synchronous ACK after GPU conversion/encode drain.
 */
#include "bva_capture_transport.h"
#include "bva_ffmpeg.h"
#include "bva_iosurface.h"
#include <CoreMedia/CoreMedia.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static unsigned accepted;

static int producer_complete(void *unused)
{
    (void)unused;
    return 0;
}

static int consume(IOSurfaceRef surface, int64_t value, int32_t scale, void *context)
{
    bva_encoder *encoder = context;
    CMTime pts = CMTimeMake(value, scale);
    fprintf(stderr, "#781 capture_frame index=%u pts_ns=%lld pts_value=%lld pts_scale=%d\n",
            accepted,
            (long long)CMTimeConvertScale(pts, 1000000000, kCMTimeRoundingMethod_Default).value,
            (long long)value, scale);
    bva_encoder_source(encoder, &bva_iosurface_ops,
                       &(bva_iosurface){surface, producer_complete, NULL});
    ++accepted;
    return 0; /* ACK is emitted only after synchronous conversion/submit/drain. */
}

int main(int argc, const char **argv)
{
    if (argc != 5 || strcmp(argv[4], "--surface-stream-v1") ||
        strcmp(argv[1], "/dev/dri/renderD128") ||
        (strcmp(argv[3], "40") && strcmp(argv[3], "80"))) {
        fprintf(stderr, "#781 receiver: device output.h264 40|80 --surface-stream-v1 required\n");
        return 1;
    }
    signal(SIGPIPE, SIG_IGN);
    /* Foundation maps the two pipes to stdin/stdout. Duplicate the ACK pipe
     * here and redirect stdout to stderr so diagnostic library writes never
     * corrupt the binary ACK stream. */
    int acknowledgments = fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 3);
    if (acknowledgments < 0 || dup2(STDERR_FILENO, STDOUT_FILENO) < 0)
        return 1;

    double deadline = bva_capture_now() + 20;
    bva_capture_channel channel;
    if (bva_capture_child_connect(&channel, deadline)) {
        fprintf(stderr, "#781 private Mach check-in failed: %s\n", strerror(errno));
        return 1;
    }
    int64_t remaining = (int64_t)((deadline - bva_capture_now()) * NSEC_PER_SEC);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, remaining > 0 ? remaining : 0),
                   dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        fprintf(stderr, "#781 receiver exceeded 20s (startup/stream/encode/flush)\n");
        _exit(1);
    });

    bva_encoder *encoder = bva_encoder_open(argv[1], argv[2], atoi(argv[3]), 0);
    if (bva_capture_receive(STDIN_FILENO, acknowledgments, &channel, deadline, consume, encoder)) {
        fprintf(stderr, "#781 receiver stream failed: %s accepted=%u\n", strerror(errno), accepted);
        /* Fatal paths retain any GPU-owned encoder resources until exit. */
        return 1;
    }
    if (bva_encoder_flush(encoder) < 0) {
        fputs("#781 receiver flush failed\n", stderr);
        return 1;
    }
    bva_encoder_stats stats = {0};
    bva_encoder_get_stats(encoder, &stats);
    if (stats.cpu_copies != 0 || stats.imports != accepted) {
        fprintf(stderr, "#781 receiver zero-copy invariant violated: accepted=%u imports=%u cpu_copies=%u\n",
                accepted, stats.imports, stats.cpu_copies);
        return 1;
    }
    bva_encoder_close(encoder);
    bva_capture_channel_close(&channel);
    close(acknowledgments);
    fprintf(stderr,
            "#781 receiver accepted=%u imports=%u vpp=%u wait_calls=%llu wait_total_ns=%llu wait_max_ns=%llu cpu_pixel_copies=0\n",
            accepted, stats.imports, stats.vpp_passes,
            (unsigned long long)stats.wait_calls,
            (unsigned long long)stats.total_wait_ns,
            (unsigned long long)stats.max_wait_ns);
    return 0;
}
