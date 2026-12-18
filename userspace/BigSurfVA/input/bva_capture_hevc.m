/* SPDX-License-Identifier: MIT
 * One completed ScreenCaptureKit snapshot, encoded repeatedly by hevcencode.
 * No pixel mapping, copy or conversion here. Not a live capture/encode loop.
 */
#import <Foundation/Foundation.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <IOSurface/IOSurface.h>
#include <errno.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;
static pid_t encoder;
static BOOL spawned;
static void fail(NSString *why)
{
    fprintf(stderr, "#461 capture: %s\n", why.UTF8String);
    exit(1);
}
static void write_reference(CMSampleBufferRef sample)
{
    const char *path = getenv("BIGSURF_VA_REFERENCE_BGRA");
    if (!path) return;
    CVPixelBufferRef pixels = CMSampleBufferGetImageBuffer(sample);
    if (CVPixelBufferLockBaseAddress(pixels, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess)
        fail(@"post-encode reference lock failed");
    size_t w = CVPixelBufferGetWidth(pixels), h = CVPixelBufferGetHeight(pixels);
    size_t pitch = CVPixelBufferGetBytesPerRow(pixels);
    const unsigned char *base = CVPixelBufferGetBaseAddress(pixels);
    if (!base || w > SIZE_MAX / 4 || pitch < w * 4 ||
        h > IOSurfaceGetAllocSize(CVPixelBufferGetIOSurface(pixels)) / pitch)
        fail(@"post-encode reference layout invalid");
    FILE *f = fopen(path, "wbx");
    if (!f) fail(@"post-encode reference file exists or cannot be created");
    for (size_t y = 0; y < h; ++y)
        if (fwrite(base + y * pitch, 1, w * 4, f) != w * 4)
            fail(@"post-encode reference write failed");
    if (fclose(f)) fail(@"post-encode reference close failed");
    if (CVPixelBufferUnlockBaseAddress(pixels, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess)
        fail(@"post-encode reference unlock failed");
    fprintf(stderr, "#461 validation reference_cpu_readback_bytes=%zu after_encoder_exit=1 encode_input_cpu_pixel_copies=0\\n", w * h * 4);
}
static void encode(CMSampleBufferRef sample, const char *exe, const char *output)
{
    if (!CMSampleBufferDataIsReady(sample)) fail(@"screenshot sample is not complete");
    CVPixelBufferRef pixels = CMSampleBufferGetImageBuffer(sample);
    IOSurfaceRef surface = pixels ? CVPixelBufferGetIOSurface(pixels) : NULL;
    if (!surface || CVPixelBufferGetPixelFormatType(pixels) != kCVPixelFormatType_32BGRA)
        fail(@"screenshot did not deliver a BGRA IOSurface");
    fprintf(stderr, "#461 capture snapshots=1 fourcc=BGRA width=%zu height=%zu pitch=%zu allocation=%zu plane0-offset=0 cpu_pixel_copies=0\n",
        IOSurfaceGetWidth(surface), IOSurfaceGetHeight(surface),
        IOSurfaceGetBytesPerRow(surface), IOSurfaceGetAllocSize(surface));
    int fds[2];
    if (pipe(fds)) fail(@"completion pipe failed");
    char id[32], fd[32];
    snprintf(id, sizeof(id), "%u", IOSurfaceGetID(surface));
    snprintf(fd, sizeof(fd), "%d", fds[0]);
    unsetenv("BIGSURF_VA_USERPTR");
    if (setenv("BIGSURF_VA_IOSURFACE_ID", id, 1) || setenv("BIGSURF_VA_IOSURFACE_READY_FD", fd, 1))
        fail(@"completion environment failed");
    char *args[] = {(char *)exe, "--display", "drm", "-w", "1920", "-h", "1088", "-n", "300", "-o", (char *)output,
        "--rcmode", "CQP", "--initialqp", "26", "--intra_period", "30", "--idr_period", "30",
        "--ip_period", "1", "--p2b", "0", "--lowpower", "0", "--syncmode", NULL};
    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions) || posix_spawn_file_actions_addclose(&actions, fds[1]))
        fail(@"spawn file actions failed");
    int error = posix_spawn(&encoder, exe, &actions, NULL, args, environ);
    posix_spawn_file_actions_destroy(&actions);
    if (error) fail([NSString stringWithFormat:@"posix_spawn: %s", strerror(error)]);
    spawned = YES;
    close(fds[0]);
    const unsigned char complete = 1;
    if (write(fds[1], &complete, 1) != 1) fail(@"completion signal failed");
    close(fds[1]);
    /* Holding the sample retains its CVPixelBuffer/pool slot until the child
     * exits, including VA release. Screenshot completion is the producer fence.
     */
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        int status;
        pid_t result;
        do { result = waitpid(encoder, &status, 0); } while (result < 0 && errno == EINTR);
        if (result < 0) fail(@"waitpid failed");
        if (WIFEXITED(status) && WEXITSTATUS(status) == 0) write_reference(sample);
        CFRelease(sample);
        exit(WIFEXITED(status) ? WEXITSTATUS(status) : 1);
    });
}
int main(int argc, const char **argv)
{
    @autoreleasepool {
        if (argc < 3 || argc > 4) fail(@"usage: capture-hevc /absolute/path/hevcencode output.h265 [display-index]");
        if (argv[1][0] != '/') fail(@"encoder path must be absolute");
        unsigned long index = 0;
        if (argc == 4) {
            char *end;
            errno = 0; index = strtoul(argv[3], &end, 10);
            if (errno || !*argv[3] || *end || argv[3][0] == '-') fail(@"invalid display index");
        }
        signal(SIGPIPE, SIG_IGN);
        /* Both terminal states are bounded, not an indefinite capture wait. */
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
            if (!spawned) fail(@"capture exceeded 20 seconds (check Screen Recording permission)");
        });
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 120 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
            if (spawned) kill(encoder, SIGKILL);
            fail(@"snapshot encode exceeded 120 seconds");
        });
        [SCShareableContent getShareableContentExcludingDesktopWindows:NO onScreenWindowsOnly:YES
            completionHandler:^(SCShareableContent *content, NSError *error) {
            if (error || index >= content.displays.count)
                fail(error ? error.localizedDescription : @"display index not found");
            SCContentFilter *filter = [[SCContentFilter alloc] initWithDisplay:content.displays[index] excludingWindows:@[]];
            SCStreamConfiguration *config = [SCStreamConfiguration new];
            config.width = 1920; config.height = 1088;
            config.pixelFormat = kCVPixelFormatType_32BGRA;
            config.colorSpaceName = kCGColorSpaceSRGB;
            config.showsCursor = NO;
            [SCScreenshotManager captureSampleBufferWithFilter:filter configuration:config
                completionHandler:^(CMSampleBufferRef sample, NSError *captureError) {
                if (captureError || !sample)
                    fail(captureError ? captureError.localizedDescription : @"no screenshot sample");
                CFRetain(sample);
                dispatch_async(dispatch_get_main_queue(), ^{ encode(sample, argv[1], argv[2]); });
            }];
        }];
        dispatch_main();
    }
}
