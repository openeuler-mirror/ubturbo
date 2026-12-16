/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: SMAP page flags helpers — freq counter & sentinel in LAST_CPUPID field
 */

#ifndef _SRC_SMAP_PAGE_FLAGS_H
#define _SRC_SMAP_PAGE_FLAGS_H

#include <linux/mm.h>
#include <linux/page-flags.h>
#include <linux/page-flags-layout.h>
#include <linux/page_idle.h>
#include <asm/cmpxchg.h>

/*
 * Guard: LAST_CPUPID must reside in page->flags.
 * REQUIRES CONFIG_NUMA_BALANCING=y: with it disabled LAST_CPUPID_WIDTH
 * becomes 0 and LAST_CPUPID_PGSHIFT collapses to 0, so SMAP's bits
 * would land in the FLAGS region (PG_locked & friends) at the bottom
 * of the word. (Same if the field ever fails to fit and moves
 * out-of-line, i.e. LAST_CPUPID_NOT_IN_PAGE_FLAGS.)
 */
#if !defined(CONFIG_NUMA_BALANCING) || LAST_CPUPID_WIDTH == 0
#error "smap page flags require CONFIG_NUMA_BALANCING and LAST_CPUPID in page->flags"
#endif

/* L3 cold-period counters occupy bit[14..19] of LAST_CPUPID. */
#if LAST_CPUPID_WIDTH < 20
#error "smap cold-period counters require all 20 bits of the LAST_CPUPID field"
#endif

/* ---- Frequency field layout (relative to LAST_CPUPID_PGSHIFT) ----
 *
 * bit[0..7]  freq counter    8 bits, value 0..255
 * bit[8]     recycled/liveness  1 bit,  1 = "page freed/recycled"
 * bit[9..13] reserved        5 bits
 * bit[14..19] cold period    6 bits, L3 cold duration in SECONDS (one add per
 *            scan cycle, value ceil-rounded), 0..MAX_L3_COLD_THRESHOLD.
 *            all-1s 0x3F = invalid marker (page free resets the whole
 *            LAST_CPUPID field to all-1s, the same write the liveness bit
 *            relies on): smap_page_cold_period_add() restarts from a fresh
 *            value when it reads the marker, so a freed-then-reused page
 *            starts counting over.
 *
 * bit[8] is set ONLY by the kernel: page_cpupid_reset_last() writes
 * all-ones into LAST_CPUPID on free (free_pages_prepare), setting
 * bit[8]=1 and counter=0xFF. SMAP clears bit[8] on the first post-alloc
 * inc/add and NEVER sets it itself, so at migrate time:
 *   bit[8]==0 -> page alive since SMAP scanned it (migrate)
 *   bit[8]==1 -> page freed/recycled since scan      (skip)
 *
 * "freq consumed (already reported)" is expressed by clearing the
 * counter to 0 (smap_page_freq_read_clear), NOT by setting bit[8],
 * so the liveness signal survives the read->migrate decision window.
 */

/*
 * Pin the folio of @page. The folio is re-checked after pinning (the page may
 * have been freed and reused in another folio meanwhile); while pinned it
 * cannot be freed or split, so the folio_put(page_folio(page)) of the callers
 * drops the reference on the same folio.
 */
static inline bool smap_page_freq_try_get(struct page *page)
{
	struct folio *folio;

	if (!page)
		return false;
	folio = page_folio(page);
	if (!folio_try_get(folio))
		return false;
	if (unlikely(page_folio(page) != folio)) {
		folio_put(folio);
		return false;
	}
	return true;
}

#define SMAP_FREQ_VAL_SHIFT LAST_CPUPID_PGSHIFT
#define SMAP_FREQ_VAL_WIDTH 8
#define SMAP_FREQ_VAL_MASK ((1UL << SMAP_FREQ_VAL_WIDTH) - 1)
#define SMAP_FREQ_SENT_SHIFT (SMAP_FREQ_VAL_SHIFT + SMAP_FREQ_VAL_WIDTH)
#define SMAP_FREQ_SENT_BIT (1UL << SMAP_FREQ_SENT_SHIFT)
#define SMAP_FREQ_FIELD_MASK (SMAP_FREQ_VAL_MASK << SMAP_FREQ_VAL_SHIFT)
#define SMAP_FREQ_MAX ((1UL << SMAP_FREQ_VAL_WIDTH) - 1)
#define SMAP_COLD_PERIOD_WIDTH 6
#define SMAP_COLD_PERIOD_MASK ((1UL << SMAP_COLD_PERIOD_WIDTH) - 1)
#define SMAP_COLD_PERIOD_SHIFT (LAST_CPUPID_PGSHIFT + 14)
#define SMAP_COLD_FIELD_MASK (SMAP_COLD_PERIOD_MASK << SMAP_COLD_PERIOD_SHIFT)

#define MIN_L3_COLD_THRESHOLD 1UL
#define MAX_L3_COLD_THRESHOLD (SMAP_COLD_PERIOD_MASK - 1)
#define DEFAULT_L3_COLD_THRESHOLD 30

/* Read current freq value; returns 0 when recycled (sentinel set) or
 * already consumed (counter cleared to 0 by a prior read_clear).
 */
static inline u8 smap_page_freq_get(struct page *page)
{
	unsigned long flags;
	u8 v;

	if (!smap_page_freq_try_get(page))
		return 0;

	flags = READ_ONCE(page->flags);
	if (flags & SMAP_FREQ_SENT_BIT)
		v = 0;
	else
		v = (u8)((flags >> SMAP_FREQ_VAL_SHIFT) & SMAP_FREQ_VAL_MASK);
	folio_put(page_folio(page));
	return v;
}

/* Liveness check for the migrate path. True => the page has been
 * freed/recycled since SMAP last scanned it. Reliable because bit[8]
 * is set ONLY by the kernel (page_cpupid_reset_last all-ones write on
 * free); SMAP never sets it, so a set bit is an unambiguous "recycled"
 * signal at migration time.
 *
 * Caller must hold a folio reference so that the page cannot be freed
 * while its flags are read (e.g. pinned by folio_try_get() in
 * smap_add_page_for_migration before calling). No folio_try_get/put
 * is done here because with the caller's reference held it can never
 * fail and would only add a pair of useless atomics per page. A
 * standalone (unpinned) caller must pin the folio itself first and
 * treat pin failure as recycled=true.
 */
static inline bool smap_page_freq_is_recycled(struct page *page)
{
	return !!(READ_ONCE(page->flags) & SMAP_FREQ_SENT_BIT);
}

/* Atomically read freq and consume it (counter->0). Returns 0 when the
 * page is recycled (freed; sentinel set) so callers do not re-report a
 * consumed or dead page.
 *
 * Must NOT set SMAP_FREQ_SENT_BIT: that bit is a kernel-exclusive
 * liveness marker (set on free via the all-ones write). Consuming the
 * freq is expressed by clearing the counter to 0, which keeps bit[8]
 * at 0 (alive) so a later smap_page_freq_is_recycled() still works
 * across the read->migrate decision window.
 */
static inline u8 smap_page_freq_read_clear(struct page *page)
{
	unsigned long old, nv;
	u8 v;

	if (!smap_page_freq_try_get(page))
		return 0;

	do {
		old = READ_ONCE(page->flags);
		if (old & SMAP_FREQ_SENT_BIT) {
			v = 0;
			nv = old;		/* recycled: leave kernel state */
		} else {
			v = (u8)((old >> SMAP_FREQ_VAL_SHIFT) &
				 SMAP_FREQ_VAL_MASK);
			nv = old & ~SMAP_FREQ_FIELD_MASK;	/* consume */
		}
	} while (unlikely(cmpxchg(&page->flags, old, nv) != old));
	folio_put(page_folio(page));
	return v;
}

/* Increment freq by 1; resets to 1 when sentinel is set. */
static inline u8 smap_page_freq_inc(struct page *page)
{
	unsigned long old, nv;
	u8 v;

	if (!smap_page_freq_try_get(page))
		return 0;

	do {
		old = READ_ONCE(page->flags);
		if (old & SMAP_FREQ_SENT_BIT) {
			v = 1;
			nv = old & ~(SMAP_FREQ_FIELD_MASK | SMAP_FREQ_SENT_BIT);
			nv |= 1UL << SMAP_FREQ_VAL_SHIFT;
		} else {
			v = (u8)((old >> SMAP_FREQ_VAL_SHIFT) &
				 SMAP_FREQ_VAL_MASK);
			if (v < SMAP_FREQ_MAX)
				v++;
			nv = old & ~SMAP_FREQ_FIELD_MASK;
			nv |= (unsigned long)v << SMAP_FREQ_VAL_SHIFT;
		}
	} while (unlikely(cmpxchg(&page->flags, old, nv) != old));
	folio_put(page_folio(page));
	return v;
}

/* Add val to freq; caps at SMAP_FREQ_MAX. */
static inline u8 smap_page_freq_add(struct page *page, u8 val)
{
	unsigned long old, nv;
	u8 v;

	if (!smap_page_freq_try_get(page))
		return 0;

	do {
		old = READ_ONCE(page->flags);
		if (old & SMAP_FREQ_SENT_BIT) {
			v = min_t(u8, val, SMAP_FREQ_MAX);
			nv = old & ~(SMAP_FREQ_FIELD_MASK | SMAP_FREQ_SENT_BIT);
			nv |= (unsigned long)v << SMAP_FREQ_VAL_SHIFT;
		} else {
			u16 sum = (u16)((old >> SMAP_FREQ_VAL_SHIFT) &
					SMAP_FREQ_VAL_MASK) +
				  val;
			v = (u8)min_t(u16, sum, SMAP_FREQ_MAX);
			nv = old & ~SMAP_FREQ_FIELD_MASK;
			nv |= (unsigned long)v << SMAP_FREQ_VAL_SHIFT;
		}
	} while (unlikely(cmpxchg(&page->flags, old, nv) != old));
	folio_put(page_folio(page));
	return v;
}

/* Clear cold-period to 0. */
static inline void smap_page_cold_periods_reset(struct page *page)
{
	unsigned long old, nv;

	do {
		old = READ_ONCE(page->flags);
		nv = old & ~SMAP_COLD_FIELD_MASK;
	} while (unlikely(cmpxchg(&page->flags, old, nv) != old));
}

/* Saturates at MAX_L3_COLD_THRESHOLD. */
static inline u8 smap_page_cold_period_add(struct page *page, unsigned long val)
{
	unsigned long old, nv;
	unsigned long period;

	if (val > MAX_L3_COLD_THRESHOLD)
		val = MAX_L3_COLD_THRESHOLD;

	do {
		old = READ_ONCE(page->flags);
		period = (old >> SMAP_COLD_PERIOD_SHIFT) &
			 SMAP_COLD_PERIOD_MASK;
		if (period == SMAP_COLD_PERIOD_MASK)
			period = val;
		else if (period + val > MAX_L3_COLD_THRESHOLD)
			period = MAX_L3_COLD_THRESHOLD;
		else
			period += val;
		nv = old & ~SMAP_COLD_FIELD_MASK;
		nv |= period << SMAP_COLD_PERIOD_SHIFT;
	} while (unlikely(cmpxchg(&page->flags, old, nv) != old));

	return (u8)period;
}

/* ---- Page classification helpers ---- */

static inline bool is_file_or_shared_page(struct page *page)
{
	struct folio *folio = page_folio(page);

	return !folio_test_anon(folio) || folio_test_ksm(folio) ||
	       page_mapcount(page) > 1 || folio_test_swapcache(folio);
}

static inline bool is_shared_file_page(struct page *page)
{
	struct folio *folio = page_folio(page);

	return !folio_test_anon(folio) && page_mapcount(page) > 1;
}

#endif /* _SRC_SMAP_PAGE_FLAGS_H */
