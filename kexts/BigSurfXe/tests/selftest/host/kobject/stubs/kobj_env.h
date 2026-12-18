/* SPDX-License-Identifier: MIT */
/*
 * Host fake for the A57 kobject unwind test (../kobject_unwind.c): just enough of LinuxKPI's kernel, kref, list,
 * slab and spinlock headers, and of the sysctl tree, for the real linux/kobject.h, linux/sysfs.h and
 * linux_kobject.c to compile on the host. The sysctl fake keeps the tree semantics of the shim's
 * bsdcompat/src/nmx_sysctl.c (add at the head of the parent list; remove_locked recurses into the children and then
 * frees the oid), but it never frees an oid during a case: it counts each free and flags a second free or a use of
 * a freed oid, which is what the kernel's free() of a freed M_SYSCTLOID block panics on.
 */
#ifndef BSXE_KOBJ_ENV_H
#define BSXE_KOBJ_ENV_H

#include <errno.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/stat.h>

/* linux/kernel.h, linux/slab.h, linux/mm.h, linux/stringify.h */
#define container_of(p, t, m) ((t *)(void *)((char *)(p) - offsetof(t, m)))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define KASSERT(e, m) do { if (!(e)) abort(); } while (0)
#ifndef PAGE_SIZE
#define PAGE_SIZE 4096
#endif
#define offset_in_page(p) ((uintptr_t)(p) & (PAGE_SIZE - 1))
#define pr_warn(...) fprintf(stderr, __VA_ARGS__)
#define vscnprintf vsnprintf
#define GFP_KERNEL 0
#define __stringify_1(x) #x
#define __stringify(x) __stringify_1(x)
typedef int64_t loff_t;
struct linux_file;
static inline void *kzalloc(size_t n, int flags) { (void)flags; return calloc(1, n); }
static inline void kfree(const void *p) { free((void *)(uintptr_t)p); }
static inline unsigned long get_zeroed_page(int flags) { (void)flags; return (unsigned long)calloc(1, PAGE_SIZE); }
static inline void free_page(unsigned long p) { free((void *)p); }

/* linux/kref.h (LinuxKPI: kref_put returns 1 when it ran the release) */
struct kref { int refcount; };
static inline void kref_init(struct kref *k) { k->refcount = 1; }
static inline void kref_get(struct kref *k) { k->refcount++; }
static inline int kref_put(struct kref *k, void (*rel)(struct kref *))
{
	if (--k->refcount == 0) {
		rel(k);
		return (1);
	}
	return (0);
}

/* linux/list.h, linux/spinlock.h (single-threaded test) */
struct list_head { struct list_head *next, *prev; };
static inline void INIT_LIST_HEAD(struct list_head *h) { h->next = h->prev = h; }
static inline void list_add_tail(struct list_head *n, struct list_head *h)
{
	n->prev = h->prev;
	n->next = h;
	h->prev->next = n;
	h->prev = n;
}
static inline void list_del_init(struct list_head *e)
{
	e->prev->next = e->next;
	e->next->prev = e->prev;
	INIT_LIST_HEAD(e);
}
typedef int spinlock_t;
#define spin_lock_init(l) (*(l) = 0)
#define spin_lock(l) ((void)(l))
#define spin_unlock(l) ((void)(l))

/* sys/sysctl.h */
struct sysctl_oid;
struct sysctl_oid_list {
	struct sysctl_oid *first;
	struct sysctl_oid *owner;   /* the node whose children these are (NULL: the top) */
};
struct sysctl_oid {
	struct sysctl_oid_list *oid_parent;
	struct sysctl_oid *oid_next;
	struct sysctl_oid_list oid_children;
	const char *oid_name;
	void *oid_arg1;
	intptr_t oid_arg2;
	int oid_kind;
	int frees;                  /* times freed: must end at exactly 1 */
};
struct sysctl_req {
	void *newptr;
	size_t oldidx, newidx, newlen;
};
#define SYSCTL_HANDLER_ARGS struct sysctl_oid *oidp, void *arg1, intptr_t arg2, struct sysctl_req *req
#define SYSCTL_CHILDREN(o) (&(o)->oid_children)
#define SYSCTL_FOREACH(o, l) for ((o) = (l)->first; (o) != NULL; (o) = (o)->oid_next)
#define OID_AUTO (-1)
#define CTLFLAG_RD 0x1
#define CTLFLAG_WR 0x2
#define CTLFLAG_RW (CTLFLAG_RD | CTLFLAG_WR)
#define CTLFLAG_MPSAFE 0
#define CTLTYPE 0xf0
#define CTLTYPE_NODE 0x10
#define CTLTYPE_STRING 0x20
#define CTLTYPE_OPAQUE 0x30
struct sysctl_oid *kobj_fake_add(struct sysctl_oid_list *parent, const char *name, int kind, void *arg1,
    intptr_t arg2);
#define SYSCTL_ADD_NODE(ctx, parent, nbr, name, access, handler, descr) \
	kobj_fake_add((parent), (name), CTLTYPE_NODE | (access), NULL, 0)
#define SYSCTL_ADD_OID(ctx, parent, nbr, name, kind, a1, a2, handler, fmt, descr) \
	kobj_fake_add((parent), (name), (kind), (a1), (a2))
int sysctl_remove_oid(struct sysctl_oid *oidp, int del, int recurse);
int sysctl_remove_name(struct sysctl_oid *parent, const char *name, int del, int recurse);
static inline int sysctl_handle_string(struct sysctl_oid *o, void *b, size_t n, struct sysctl_req *r)
{ (void)o; (void)b; (void)n; (void)r; return (0); }
static inline int sysctl_handle_opaque(struct sysctl_oid *o, void *b, size_t n, struct sysctl_req *r)
{ (void)o; (void)b; (void)n; (void)r; return (0); }

#endif
