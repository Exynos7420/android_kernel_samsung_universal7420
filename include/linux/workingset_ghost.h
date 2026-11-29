#ifndef _LINUX_WORKINGSET_GHOST_H
#define _LINUX_WORKINGSET_GHOST_H

#include <linux/types.h>

struct address_space;
struct page;

#ifdef CONFIG_WORKINGSET_GHOST
/*
 * ghost_ws_evict()      page reclaim is dropping a clean file page; remember it.
 *                       Any context, tree_lock/irqs-off safe, never allocates.
 * ghost_ws_refault()    a page is being (re)inserted; true if it was evicted
 *                       recently enough that it should start active.
 * ghost_ws_activation() an inactive page got activated (ages the clock).
 */
void ghost_ws_evict(struct address_space *mapping, struct page *page);
bool ghost_ws_refault(struct address_space *mapping, unsigned long index,
		      struct page *page);
void ghost_ws_activation(struct page *page);
#else
static inline void ghost_ws_evict(struct address_space *mapping,
				  struct page *page) {}
static inline bool ghost_ws_refault(struct address_space *mapping,
				    unsigned long index, struct page *page)
{
	return false;
}
static inline void ghost_ws_activation(struct page *page) {}
#endif

#endif /* _LINUX_WORKINGSET_GHOST_H */
