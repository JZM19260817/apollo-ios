/*
 * SMMU setup for the GMU's memory-region blocks.
 *
 * The GPU's SMMU (qcom,kgsl-smmu-v2 at 0x3da0000) is left unprogrammed: its context
 * bank registers read noise until written, and its global SCTLR has the enable bit
 * clear, so nothing translates and the firmware's memory-region addresses would pass
 * through to physical holes.
 *
 * This builds a four-level stage-1 table in the shim's own memory (the shim is
 * identity mapped, so a static array's address is its physical address), maps the
 * pages the firmware blocks need onto buffers here, and points context bank 0 at it.
 *
 * Register offsets are the vendor's (kgsl_iommu.c): SCTLR 0x00, TTBR0 0x20, TCR 0x30,
 * CONTEXTIDR 0x34, MAIR0 0x38, with the context banks at base + 0x8000.
 */

#define SMMU_BASE	0x3DA0000UL
#define SMMU_CB0	(SMMU_BASE + 0x8000UL)

#define SMMU_CB_SCTLR	0x00u
#define SMMU_CB_TTBR0	0x20u
#define SMMU_CB_TCR	0x30u
#define SMMU_CB_CIDR	0x34u
#define SMMU_CB_MAIR0	0x38u

/* Stage-1, 4 KB granule, 48-bit VA, 40-bit PA. */
#define SMMU_TCR_VAL	0x0000000200003510ull
/* attr0: normal write-back; attr1: device. */
#define SMMU_MAIR0_VAL	0x000000FFu

/* 4 KB page, normal memory, inner shareable, AF set. */
#define SMMU_PTE_FLAGS	0x0000000000000703ull

static uint64_t smmu_pt[8][512] __attribute__((aligned(4096)));
static uint8_t smmu_arena[256 * 1024] __attribute__((aligned(4096)));

static unsigned smmu_pt_next;

static uint64_t *
smmu_pt_alloc(void)
{
	if (smmu_pt_next >= 8) {
		return 0;
	}
	return smmu_pt[smmu_pt_next++];
}

static void
smmu_map_page(uint64_t va, uint64_t pa)
{
	uint64_t *t = smmu_pt[0];
	unsigned level;

	for (level = 0; level < 3; level++) {
		unsigned idx = (unsigned)((va >> (39 - 9 * level)) & 0x1ffu);

		if ((t[idx] & 3u) != 3u) {
			uint64_t *n = smmu_pt_alloc();

			if (!n) {
				return;
			}
			t[idx] = (uint64_t)(uintptr_t)n | 3u;
		}
		t = (uint64_t *)(uintptr_t)(t[idx] & ~0xfffull);
	}
	t[(unsigned)((va >> 12) & 0x1ffu)] = (pa & ~0xfffull) | SMMU_PTE_FLAGS;
}

/* Map [iova, iova+size) onto the arena and return where the data goes. */
static void *
smmu_map_range(uint64_t iova, unsigned size)
{
	static unsigned used;
	uint8_t *buf = &smmu_arena[used];
	unsigned page;

	used += (size + 0xfffu) & ~0xfffu;
	if (used > sizeof(smmu_arena)) {
		return 0;
	}
	for (page = 0; page < ((size + 0xfffu) & ~0xfffu); page += 0x1000u) {
		smmu_map_page(iova + page,
		    (uint64_t)(uintptr_t)(buf + page));
	}
	return buf;
}

static int
smmu_setup(void)
{
	uint64_t *root = smmu_pt[0];
	uint64_t ttbr;

	smmu_pt_next = 1;	/* smmu_pt[0] is the root */
	smmu_map_page(0x0u, 0x0u);	/* keep a valid descriptor at 0 */

	ttbr = (uint64_t)(uintptr_t)root;

	/* Context bank 0: table, translation parameters, attributes. */
	*(volatile uint32_t *)(SMMU_CB0 + SMMU_CB_TTBR0) = (uint32_t)ttbr;
	*(volatile uint32_t *)(SMMU_CB0 + SMMU_CB_TTBR0 + 4) =
	    (uint32_t)(ttbr >> 32);
	*(volatile uint32_t *)(SMMU_CB0 + SMMU_CB_TCR) = (uint32_t)SMMU_TCR_VAL;
	*(volatile uint32_t *)(SMMU_CB0 + SMMU_CB_TCR + 4) =
	    (uint32_t)(SMMU_TCR_VAL >> 32);
	*(volatile uint32_t *)(SMMU_CB0 + SMMU_CB_MAIR0) = SMMU_MAIR0_VAL;
	*(volatile uint32_t *)(SMMU_CB0 + SMMU_CB_CIDR) = 0;

	__asm__ volatile("dsb sy" ::: "memory");

	/* Enable this context bank. */
	*(volatile uint32_t *)(SMMU_CB0 + SMMU_CB_SCTLR) = 1u;
	__asm__ volatile("dsb sy" ::: "memory");

	return (*(volatile uint32_t *)(SMMU_CB0 + SMMU_CB_SCTLR) & 1u) != 0;
}
