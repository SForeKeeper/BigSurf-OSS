// A texture-retire worker can be waiting for the mutex held by the submitter. Exercise the
// production deadline with that worker occupied, and then with all earlier releases finished.
// Compile with -fobjc-arc -framework Foundation.
#import <Foundation/Foundation.h>
#include "../plugin/nvmtl_retire_wait.h"
#include <assert.h>

int main(void)
{
    dispatch_queue_t queue = dispatch_queue_create("test.texture-retire", DISPATCH_QUEUE_SERIAL);
    dispatch_semaphore_t release = dispatch_semaphore_create(0);
    dispatch_async(queue, ^{
        assert(dispatch_semaphore_wait(release, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0);
    });
    assert(tpark_retire_late_for_exec(queue));
    dispatch_semaphore_signal(release);
    assert(!tpark_retire_late_for_exec(queue));
    puts("busy and idle texture retirement passed");
    return 0;
}
