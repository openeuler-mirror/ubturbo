/* SPDX-License-Identifier: GPL-2.0 */
/*
 * DT stub of kernel include/linux/page_idle.h
 *
 * young/idle bits land in folio->flags for observability:
 *   PG_young = bit0, PG_idle = bit1 (bit2 is LRU, see page-flags.h)
 * Only used by the DT test environment; the real kernel build uses the
 * kernel tree header.
 */

#ifndef PAGE_IDLE_H
#define PAGE_IDLE_H

#include <linux/page-flags.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DT_PG_YOUNG_BIT	0
#define DT_PG_IDLE_BIT	1

static inline bool folio_test_young(struct folio *folio)
{
	return folio && test_bit(DT_PG_YOUNG_BIT, &folio->flags);
}

static inline void folio_set_young(struct folio *folio)
{
	if (folio)
		__set_bit(DT_PG_YOUNG_BIT, &folio->flags);
}

static inline bool folio_test_clear_young(struct folio *folio)
{
	bool young = folio_test_young(folio);

	if (folio)
		clear_bit(DT_PG_YOUNG_BIT, &folio->flags);
	return young;
}

static inline bool folio_test_idle(struct folio *folio)
{
	return folio && test_bit(DT_PG_IDLE_BIT, &folio->flags);
}

static inline void folio_set_idle(struct folio *folio)
{
	if (folio)
		__set_bit(DT_PG_IDLE_BIT, &folio->flags);
}

static inline void folio_clear_idle(struct folio *folio)
{
	if (folio)
		clear_bit(DT_PG_IDLE_BIT, &folio->flags);
}

static inline bool page_is_young(struct page *page)
{
	return folio_test_young(page_folio(page));
}

static inline void set_page_young(struct page *page)
{
	folio_set_young(page_folio(page));
}

static inline bool test_and_clear_page_young(struct page *page)
{
	return folio_test_clear_young(page_folio(page));
}

static inline bool page_is_idle(struct page *page)
{
	return folio_test_idle(page_folio(page));
}

static inline void set_page_idle(struct page *page)
{
	folio_set_idle(page_folio(page));
}

#ifdef __cplusplus
}
#endif

#endif /* PAGE_IDLE_H */
