// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Real-process tests for the production Flex helper controller. Small shell
 * children model normal exit, orderly SIGTERM cleanup, and a wedged child that
 * ignores SIGTERM; no CoreBluetooth or device access occurs.
 */
#import <Foundation/Foundation.h>
#import "BTUSBFlexProcess.h"
#include <stdatomic.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

static unsigned checks;
#define CHECK(x) do { ++checks; if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

static NSString *temporaryDirectory(void) {
    char path[] = "/tmp/bigsurf-flex-process-XXXXXX";
    CHECK(mkdtemp(path) != NULL);
    return [NSString stringWithUTF8String:path];
}

static NSString *script(NSString *directory, NSString *name, NSString *body) {
    NSString *path = [directory stringByAppendingPathComponent:name];
    NSError *error = nil;
    CHECK([body writeToFile:path atomically:YES encoding:NSUTF8StringEncoding error:&error]);
    CHECK(chmod(path.fileSystemRepresentation, 0700) == 0);
    return path;
}

static BOOL waitForFile(NSString *path) {
    for (unsigned i = 0; i < 200; ++i) {
        if ([[NSFileManager defaultManager] fileExistsAtPath:path])
            return YES;
        usleep(10000);
    }
    return NO;
}

struct result_state {
    dispatch_semaphore_t arrived;
    _Atomic unsigned count;
    _Atomic unsigned generation;
    _Atomic int result;
};

static BTUSBFlexProcess *process(NSString *path, dispatch_queue_t queue, struct result_state *state) {
    return [[BTUSBFlexProcess alloc] initWithHelperPath:path callbackQueue:queue
        completion:^(unsigned generation, int result) {
            atomic_store(&state->generation, generation);
            atomic_store(&state->result, result);
            atomic_fetch_add(&state->count, 1);
            dispatch_semaphore_signal(state->arrived);
        }];
}

static void completion_and_launch_rejection(NSString *directory, dispatch_queue_t callbackQueue) {
    NSString *normal = script(directory, @"normal", @"#!/bin/sh\nexit 0\n");
    struct result_state state = {.arrived = dispatch_semaphore_create(0)};
    BTUSBFlexProcess *p = process(normal, callbackQueue, &state);
    const uint8_t address[6] = {1, 2, 3, 4, 5, 0xc6};
    CHECK([p startAddress:address type:1 generation:7 timeoutMs:5000] == 0);
    CHECK(dispatch_semaphore_wait(state.arrived, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0);
    CHECK(atomic_load(&state.count) == 1 && atomic_load(&state.generation) == 7 && atomic_load(&state.result) == 0);
    CHECK(p.isIdle);

    struct result_state rejected = {.arrived = dispatch_semaphore_create(0)};
    p = process([directory stringByAppendingPathComponent:@"absent"], callbackQueue, &rejected);
    CHECK([p startAddress:address type:0 generation:8 timeoutMs:5000] == -1);
    CHECK(p.isIdle && atomic_load(&rejected.count) == 0);
}

static void cancellation_and_no_overlap(NSString *directory, dispatch_queue_t callbackQueue) {
    NSString *ready = [directory stringByAppendingPathComponent:@"term-ready"];
    NSString *orderly = script(directory, @"orderly",
        [NSString stringWithFormat:@"#!/bin/sh\ntrap 'rm -f %@; exit 42' TERM\ntouch %@\nwhile :; do :; done\n", ready, ready]);
    struct result_state state = {.arrived = dispatch_semaphore_create(0)};
    BTUSBFlexProcess *p = process(orderly, callbackQueue, &state);
    const uint8_t address[6] = {1, 2, 3, 4, 5, 0xc6};
    CHECK([p startAddress:address type:1 generation:10 timeoutMs:5000] == 0);
    CHECK(waitForFile(ready));
    [p cancelGeneration:9];
    CHECK(!p.isIdle);
    [p cancelGeneration:10];
    CHECK([p startAddress:address type:1 generation:11 timeoutMs:5000] == -1);
    CHECK([p waitUntilIdleMs:2500]);
    CHECK(dispatch_semaphore_wait(state.arrived, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC)) == 0);
    int result = atomic_load(&state.result);
    CHECK(atomic_load(&state.count) == 1 && atomic_load(&state.generation) == 10 &&
          (result == 42 || result == 128 + SIGTERM));
    CHECK(p.isIdle && ![[NSFileManager defaultManager] fileExistsAtPath:ready]);
}

static void timeout_and_escalation(NSString *directory, dispatch_queue_t callbackQueue) {
    NSString *ready = [directory stringByAppendingPathComponent:@"ignore-ready"];
    NSString *ignoresTerm = script(directory, @"ignore-term",
        [NSString stringWithFormat:@"#!/bin/sh\ntrap '' TERM\ntouch %@\nwhile :; do :; done\n", ready]);
    struct result_state state = {.arrived = dispatch_semaphore_create(0)};
    BTUSBFlexProcess *p = process(ignoresTerm, callbackQueue, &state);
    const uint8_t address[6] = {1, 2, 3, 4, 5, 0xc6};
    CHECK([p startAddress:address type:0 generation:20 timeoutMs:500] == 0);
    CHECK(waitForFile(ready));
    CHECK([p waitUntilIdleMs:2000]);
    CHECK(dispatch_semaphore_wait(state.arrived, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC)) == 0);
    CHECK(atomic_load(&state.generation) == 20 && atomic_load(&state.result) == 128 + SIGKILL);
    CHECK(p.isIdle);
}

static void teardown_and_stale_callback(NSString *directory) {
    dispatch_queue_t callbackQueue = dispatch_queue_create("org.bigsurf.flex-process-test.suspended", DISPATCH_QUEUE_SERIAL);
    dispatch_suspend(callbackQueue);
    NSString *normal = [directory stringByAppendingPathComponent:@"normal"];
    NSString *ready = [directory stringByAppendingPathComponent:@"teardown-ready"];
    NSString *orderly = script(directory, @"teardown",
        [NSString stringWithFormat:@"#!/bin/sh\ntrap 'rm -f %@; exit 43' TERM\ntouch %@\nwhile :; do :; done\n", ready, ready]);
    struct result_state state = {.arrived = dispatch_semaphore_create(0)};
    BTUSBFlexProcess *p = process(normal, callbackQueue, &state);
    const uint8_t address[6] = {1, 2, 3, 4, 5, 0xc6};
    CHECK([p startAddress:address type:1 generation:30 timeoutMs:5000] == 0);
    CHECK([p waitUntilIdleMs:2000]);
    CHECK([p startAddress:address type:1 generation:31 timeoutMs:5000] == 0);
    CHECK([p waitUntilIdleMs:2000]);
    dispatch_resume(callbackQueue);
    CHECK(dispatch_semaphore_wait(state.arrived, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC)) == 0);
    CHECK(dispatch_semaphore_wait(state.arrived, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC)) == 0);
    CHECK(atomic_load(&state.count) == 2 && atomic_load(&state.generation) == 31);

    struct result_state teardown = {.arrived = dispatch_semaphore_create(0)};
    p = process(orderly, callbackQueue, &teardown);
    CHECK([p startAddress:address type:1 generation:32 timeoutMs:5000] == 0);
    CHECK(waitForFile(ready));
    [p cancelAll];
    CHECK([p waitUntilIdleMs:2500]);
    CHECK(dispatch_semaphore_wait(teardown.arrived, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC)) == 0);
    int result = atomic_load(&teardown.result);
    CHECK((result == 43 || result == 128 + SIGTERM) && p.isIdle &&
          ![[NSFileManager defaultManager] fileExistsAtPath:ready]);
}

int main(void) {
    @autoreleasepool {
        NSString *directory = temporaryDirectory();
        dispatch_queue_t callbackQueue = dispatch_queue_create("org.bigsurf.flex-process-test", DISPATCH_QUEUE_SERIAL);
        completion_and_launch_rejection(directory, callbackQueue);
        cancellation_and_no_overlap(directory, callbackQueue);
        timeout_and_escalation(directory, callbackQueue);
        teardown_and_stale_callback(directory);
        CHECK([[NSFileManager defaultManager] removeItemAtPath:directory error:nil]);
        printf("BTUSBFlexProcessTests: %u checks passed\n", checks);
    }
    return 0;
}
