/* Host stub: the subset of LinuxKPI list.h that linux_devres.c uses (same semantics). */
#ifndef STUB_LINUX_LIST_H
#define STUB_LINUX_LIST_H
#include <stddef.h>
struct list_head { struct list_head *next, *prev; };
static inline void INIT_LIST_HEAD(struct list_head *h) { h->next = h; h->prev = h; }
static inline void list_add(struct list_head *n, struct list_head *h)
{ n->next = h->next; n->prev = h; h->next->prev = n; h->next = n; }
static inline void list_del_init(struct list_head *e)
{ e->prev->next = e->next; e->next->prev = e->prev; INIT_LIST_HEAD(e); }
static inline int list_empty_careful(const struct list_head *h) { return h->next == h && h->prev == h; }
#define container_of(ptr, type, member) ((type *)(void *)((char *)(ptr) - offsetof(type, member)))
#define list_entry(ptr, type, member) container_of(ptr, type, member)
#define list_for_each_entry_safe(p, n, h, field)                                   \
    for (p = list_entry((h)->next, __typeof__(*p), field),                       \
         n = list_entry((p)->field.next, __typeof__(*p), field);                 \
         &(p)->field != (h); p = n, n = list_entry(n->field.next, __typeof__(*n), field))
#endif
