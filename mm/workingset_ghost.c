/*
 * Page cache "ghost" cache: refault detection for kernels without the
 * mainline (3.15+) radix tree shadow entry workingset code.
 *
 * When page reclaim evicts a clean file page we remember its identity
 * (hash of mapping pointer and index) together with the value of a per-zone
 * "non-resident age" clock in a fixed-size table. When a page is read into
 * the page cache we look it up again. The difference between the clock now
 * and at eviction time is the refault distance, which has the same meaning
 * as in mainline mm/workingset.c: if it is not larger than the active file
 * list, the page would have stayed resident had the active list been
 * smaller, so it is activated, and a task that waits for it is stalled by
 * thrashing (reported to PSI by mm/filemap.c).
 *
 * Differences to mainline:
 *  - nothing is stored in the page cache radix tree, so no change to
 *    lookup, truncate, shmem or node shrinking code;
 *  - the history is bounded by the table (a hashed set of 4-way buckets,
 *    oldest entry is replaced), not by shadow node reclaim;
 *  - entries are not removed when a file is truncated or deleted, so a
 *    recycled mapping address and index can cause a rare false refault
 *    (only while the entry is younger than the active list size).
 *
 * Design for reclaim context:
 *  - static storage, no allocation, no locks;
 *  - every entry is one 64-bit word updated with atomic64 ops; a lookup
 *    consumes the entry with cmpxchg so that two racing faults of the same
 *    page cannot both count it;
 *  - losing an insert race (two evictions in the same bucket) only loses
 *    history, which is acceptable.
 *
 * Entry layout (0 = empty):
 *   63..32  age:  value of the zone clock at eviction time
 *   31..7   tag:  25 bits of the identity hash (the bucket gives 15+ more)
 *    6..2   zslot: node * MAX_NR_ZONES + zone index of the evicted page
 *       1   ws:   page was part of the working set (PG_workingset)
 *       0   valid
 * The 32-bit age wraps; distances use unsigned 32-bit subtraction, which is
 * exact across wrap-around as long as the real distance is below 2^31.
 */
#include <linux/atomic.h>
#include <linux/bug.h>
#include <linux/cache.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/mmzone.h>
#include <linux/pagemap.h>
#include <linux/vmstat.h>
#include <linux/workingset_ghost.h>

#define GHOST_WAYS		4
#define GHOST_ENTRIES		(1UL << CONFIG_WORKINGSET_GHOST_ORDER)
#define GHOST_BUCKETS		(GHOST_ENTRIES / GHOST_WAYS)

#define GHOST_VALID		0x1ULL
#define GHOST_WS		0x2ULL
#define GHOST_ZSLOT_SHIFT	2
#define GHOST_ZSLOT_MASK	0x1fULL
#define GHOST_TAG_SHIFT		7
#define GHOST_TAG_BITS		25
#define GHOST_AGE_SHIFT		32
/* bits that identify a page: tag and valid, but not zone and ws */
#define GHOST_MATCH_MASK	0xffffff81ULL

#define GHOST_NR_ZSLOTS		(MAX_NUMNODES * MAX_NR_ZONES)

static atomic64_t ghost_tab[GHOST_ENTRIES] __cacheline_aligned;
static atomic_t ghost_age[GHOST_NR_ZSLOTS] __cacheline_aligned;
static int ghost_disabled __read_mostly;

static int __init ghost_ws_setup(char *str)
{
	if (!strcmp(str, "0") || !strcmp(str, "off"))
		ghost_disabled = 1;
	return 1;
}
__setup("ghostws=", ghost_ws_setup);

static inline unsigned int zone_to_zslot(struct zone *zone)
{
	return zone_to_nid(zone) * MAX_NR_ZONES + zone_idx(zone);
}

static inline struct zone *zslot_to_zone(unsigned int zslot)
{
	int nid = zslot / MAX_NR_ZONES;

	if (!node_online(nid) || !NODE_DATA(nid))
		return NULL;
	return &NODE_DATA(nid)->node_zones[zslot % MAX_NR_ZONES];
}

static inline u64 ghost_hash(struct address_space *mapping, unsigned long index)
{
	u64 x = (u64)index * 0x9e3779b97f4a7c15ULL;

	x ^= ((u64)(unsigned long)mapping) * 0xc2b2ae3d27d4eb4fULL;
	/* murmur3 finalizer */
	x ^= x >> 33;
	x *= 0xff51afd7ed558ccdULL;
	x ^= x >> 33;
	x *= 0xc4ceb9fe1a85ec53ULL;
	x ^= x >> 33;
	return x;
}

static inline atomic64_t *ghost_bucket(u64 hash)
{
	return &ghost_tab[(hash % GHOST_BUCKETS) * GHOST_WAYS];
}

static inline u64 ghost_tag(u64 hash)
{
	return ((hash >> (64 - GHOST_TAG_BITS)) << GHOST_TAG_SHIFT) | GHOST_VALID;
}

static inline u32 ghost_entry_distance(u64 e)
{
	unsigned int zs = (e >> GHOST_ZSLOT_SHIFT) & GHOST_ZSLOT_MASK;

	if (zs >= GHOST_NR_ZSLOTS)
		return U32_MAX;
	return (u32)atomic_read(&ghost_age[zs]) - (u32)(e >> GHOST_AGE_SHIFT);
}

/**
 * ghost_ws_evict - remember a page cache page that reclaim is evicting
 *
 * Called with mapping->tree_lock held and irqs off, the page locked and frozen.
 */
void ghost_ws_evict(struct address_space *mapping, struct page *page)
{
	struct zone *zone = page_zone(page);
	unsigned int zslot = zone_to_zslot(zone);
	u64 hash, tag, e;
	atomic64_t *b;
	u32 worst = 0;
	int victim = -1;
	int i;

	BUILD_BUG_ON(GHOST_NR_ZSLOTS > GHOST_ZSLOT_MASK + 1);

	if (unlikely(ghost_disabled))
		return;
	if (WARN_ON_ONCE(zslot >= GHOST_NR_ZSLOTS))
		return;

	hash = ghost_hash(mapping, page->index);
	tag = ghost_tag(hash);
	b = ghost_bucket(hash);

	e = (u64)(u32)atomic_inc_return(&ghost_age[zslot]) << GHOST_AGE_SHIFT;
	e |= tag | ((u64)zslot << GHOST_ZSLOT_SHIFT);
	if (PageWorkingset(page))
		e |= GHOST_WS;

	for (i = 0; i < GHOST_WAYS; i++) {
		u64 old = atomic64_read(&b[i]);
		u32 dist;

		if (!old || ((old ^ e) & GHOST_MATCH_MASK) == 0) {
			/* free slot or an older record of the same page */
			victim = i;
			break;
		}
		dist = ghost_entry_distance(old);
		if (victim < 0 || dist > worst) {
			victim = i;
			worst = dist;
		}
	}
	atomic64_set(&b[victim], e);
}

/**
 * ghost_ws_refault - a page is being added to the page cache
 * @mapping, @index: where the page goes
 * @page: the new, locked page (not yet on the LRU)
 *
 * Returns true if the page was recently evicted and its refault distance is
 * not larger than the active file list: the caller should then add it to the
 * active list. PG_workingset is set here if the evicted page had it.
 */
bool ghost_ws_refault(struct address_space *mapping, unsigned long index,
		      struct page *page)
{
	struct zone *zone;
	unsigned int zslot;
	u64 hash, tag, e = 0;
	atomic64_t *b;
	int i;

	if (unlikely(ghost_disabled))
		return false;

	hash = ghost_hash(mapping, index);
	tag = ghost_tag(hash);
	b = ghost_bucket(hash);

	for (i = 0; i < GHOST_WAYS; i++) {
		u64 old = atomic64_read(&b[i]);

		if (!old || ((old ^ tag) & GHOST_MATCH_MASK))
			continue;
		/* consume it; whoever wins the race counts the refault */
		if (atomic64_cmpxchg(&b[i], old, 0) == old) {
			e = old;
			break;
		}
	}
	if (!e)
		return false;

	zslot = (e >> GHOST_ZSLOT_SHIFT) & GHOST_ZSLOT_MASK;
	if (zslot >= GHOST_NR_ZSLOTS)
		return false;
	zone = zslot_to_zone(zslot);
	if (!zone)
		return false;

	count_vm_event(WORKINGSET_REFAULT);

	/*
	 * Same test as mainline: pages whose distance is larger than the
	 * active file list could not have stayed resident even if all of it
	 * had been available to the page cache.
	 */
	if (ghost_entry_distance(e) > zone_page_state(zone, NR_ACTIVE_FILE))
		return false;

	atomic_inc(&ghost_age[zslot]);
	count_vm_event(WORKINGSET_ACTIVATE);
	if (e & GHOST_WS)
		SetPageWorkingset(page);
	return true;
}

/**
 * ghost_ws_activation - an inactive page is being activated
 *
 * Activations also age the non-resident clock, because they shrink the
 * inactive list as an eviction would.
 */
void ghost_ws_activation(struct page *page)
{
	unsigned int zslot = zone_to_zslot(page_zone(page));

	if (likely(zslot < GHOST_NR_ZSLOTS))
		atomic_inc(&ghost_age[zslot]);
}
