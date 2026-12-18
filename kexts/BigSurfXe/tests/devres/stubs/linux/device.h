/* Host stub: struct device with the fields linux_devres.c touches, a refcount and a release hook modelled on
 * LinuxKPI (kobject_get/put; lkpi_pci_dev_release clears dev->release when it ran). */
#ifndef STUB_LINUX_DEVICE_H
#define STUB_LINUX_DEVICE_H
#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/slab.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct { int held; } spinlock_t;
static inline void spin_lock(spinlock_t *l) { assert(!l->held); l->held = 1; }
static inline void spin_unlock(spinlock_t *l) { assert(l->held); l->held = 0; }
#define assert_spin_locked(l) assert((l)->held)
struct device {
    struct list_head devres_head;
    spinlock_t devres_lock;
    int kref;
    void (*release)(struct device *);
};
#define dev_warn(dev, ...) fprintf(stderr, __VA_ARGS__)
void *lkpi_devres_alloc(void (*release)(struct device *, void *), size_t size, gfp_t gfp);
void lkpi_devres_free(void *p);
void lkpi_devres_add(struct device *dev, void *p);
void lkpi_devres_release_free_list(struct device *dev);
int lkpi_devm_add_action(struct device *dev, void (*action)(void *), void *data);
#define devres_add(d, p) lkpi_devres_add(d, p)
#ifdef __cplusplus
}
#endif
#endif
