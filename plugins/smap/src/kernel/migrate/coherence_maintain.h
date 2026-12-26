/* SPDX-License-Identifier: GPL-2.0 */
/*
 */

#ifndef HAM_COHERENCE_MAINTAIN_H
#define HAM_COHERENCE_MAINTAIN_H
#include <linux/mm.h>
#include <linux/mm_types.h>

/*
 * Kernels with the generic cache maintenance framework no longer export
 * hisi_soc_cache_maintain(); use cpu_cache_invalidate_memregion() instead.
 */
#if defined(CONFIG_GENERIC_CPU_CACHE_MAINTENANCE) && \
	defined(CONFIG_ARCH_HAS_CPU_CACHE_INVALIDATE_MEMREGION)
#include <linux/memregion.h>
#define HAM_CACHE_MAINT_BY_MEMREGION 1
#else
#define HAM_CACHE_MAINT_BY_MEMREGION 0
#endif

#ifdef __cplusplus
extern "C" {
#endif

enum coherence_maintain_action {
	CM_SUSPEND = 0,
	CM_RESUME = 1,
};

enum hisi_soc_cache_maint_type {
	HISI_CACHE_MAINT_CLEANSHARED,
	HISI_CACHE_MAINT_CLEANINVALID,
	HISI_CACHE_MAINT_MAKEINVALID,

	HISI_CACHE_MAINT_MAX
};

/* task_pgtable_set_cacheable only returns 0 currently */
int task_pgtable_within_mm_set_cacheable(struct mm_struct *mm,
					 unsigned long start,
					 unsigned long size, bool cacheable);

int task_pgtable_within_pid_set_cacheable(pid_t pid, unsigned long start,
					  unsigned long size, bool cacheable);

int kernel_pgtable_within_mm_set_valid(struct mm_struct *mm,
				       unsigned long start, unsigned long size,
				       bool valid);

int kernel_pgtable_within_pid_set_valid(pid_t pid, unsigned long start,
					unsigned long size, bool valid);

int set_pid_pgtable_cacheable(pid_t pid, unsigned long start,
			      unsigned long size);

static inline int kernel_pgtable_within_pa_set_cacheable(unsigned long start,
							 unsigned long size,
							 bool cacheable)
{
	pr_info("HAM: Start modify kernel pgtable, size:0x%lx\n", size);
	return set_linear_mapping_nc(start >> PAGE_SHIFT,
				     (start + size) >> PAGE_SHIFT, !cacheable);
}

int flush_cache_by_pa(phys_addr_t addr, size_t size,
		      enum hisi_soc_cache_maint_type maint_type);

#if HAM_CACHE_MAINT_BY_MEMREGION

static inline bool ham_cache_maint_supported(void)
{
	return cpu_cache_has_invalidate_memregion();
}

/*
 * The generic framework only provides write-back + invalidate of a physical
 * address range. That is a safe superset of the cleaning/invalidation
 * variants, so it is used for every maintenance type.
 */
static inline int
ham_cache_maint_by_pa(phys_addr_t addr, size_t size,
		      enum hisi_soc_cache_maint_type maint_type)
{
	(void)maint_type;

	return cpu_cache_invalidate_memregion(addr, size);
}

/* cpu_cache_invalidate_all() documents "range unknown" as (0, -1). */
static inline int flush_cache_global(enum hisi_soc_cache_maint_type maint_type)
{
	(void)maint_type;

	return cpu_cache_invalidate_all();
}

#else /* !HAM_CACHE_MAINT_BY_MEMREGION */

extern int hisi_soc_cache_maintain(phys_addr_t addr, size_t size,
				   enum hisi_soc_cache_maint_type mnt_type);

static inline bool ham_cache_maint_supported(void)
{
	return true;
}

static inline int
ham_cache_maint_by_pa(phys_addr_t addr, size_t size,
		      enum hisi_soc_cache_maint_type maint_type)
{
	return hisi_soc_cache_maintain(addr, size, maint_type);
}

static inline int flush_cache_global(enum hisi_soc_cache_maint_type maint_type)
{
	return hisi_soc_cache_maintain(0, ~((size_t)0), maint_type);
}

#endif /* HAM_CACHE_MAINT_BY_MEMREGION */

#ifdef __cplusplus
}
#endif
#endif /* HAM_COHERENCE_MAINTAIN_H */
