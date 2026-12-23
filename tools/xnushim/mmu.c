/*
 * Minimal ARMv7-A short-descriptor MMU setup for MMIO regions.
 *
 * XNU runs with the MMU enabled, so physical addresses (SDCC1, MDP4,
 * GCC, GIC, FB) fault or hit wrong memory. We copy XNU's TTBR1 level-1
 * page table, add 1MB section descriptors for MMIO regions, and switch
 * TTBR1 to our copy. This unblocks MMIO access from XNU context.
 *
 * Compiled into the .drv region by mkxnu.py.
 */
#include <stdint.h>

#define TTBR1_READ() \
    ({ uint32_t v; __asm__ volatile("mrc p15, 0, %0, c2, c0, 2" : "=r"(v)); v; })

#define TTBR1_WRITE(v) \
    __asm__ volatile("mcr p15, 0, %0, c2, c0, 2" :: "r"(v))

#define DSB() __asm__ volatile("dsb sy" ::: "memory")
#define ISB() __asm__ volatile("isb sy")

/* Short-descriptor section entry:
 * [31:20] = physical base, type=0b10 (section), AP=0b11 (full priv),
 * domain=0, XN=1, C=0, B=0 (device, non-cacheable), nG=1 */
#define MMIO_SECTION(pa) \
    (((pa) & 0xFFF00000u) | 0x2u | (3u << 10) | (0u << 5) | (1u << 4) | (0u << 3) | (0u << 2) | 0x2u)

static uint32_t tt1_pt[4096] __attribute__((aligned(4096), section(".drv.data")));

void jf_mmu_init(void)
{
    uint32_t tt1_base = TTBR1_READ();
    if (!tt1_base)
        return;

    /* Copy existing TTBR1 table */
    for (uint32_t i = 0; i < 4096; i++)
        tt1_pt[i] = ((volatile uint32_t *)tt1_base)[i];

    /* Add 1MB section mappings for MMIO regions (index = pa >> 20) */
    tt1_pt[0x124] = MMIO_SECTION(0x12400000u); /* SDCC1 */
    tt1_pt[0x051] = MMIO_SECTION(0x05100000u); /* MDP4 */
    tt1_pt[0xb00] = MMIO_SECTION(0xb0020000u); /* FB */
    tt1_pt[0x034] = MMIO_SECTION(0x03400000u); /* GCC */
    tt1_pt[0x04a] = MMIO_SECTION(0x04a00000u); /* GICD/GICC */

    DSB();
    TTBR1_WRITE((uint32_t)tt1_pt);
    DSB();
    ISB();
}
