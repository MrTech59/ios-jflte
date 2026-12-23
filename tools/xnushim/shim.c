/*
 * APQ8064 / Samsung Galaxy S4 (GT-I9505) platform shim for the iPhone4,1
 * (A5) iOS 9.3.5 XNU kernelcache.
 *
 * The A5 kernel drives its timer through tbd_ops callbacks and the AIC
 * interrupt controller. Here the timer is APQ8064's GPT0 + DGT, delivered
 * through QGIC2 as a normal IRQ (non-secure world cannot take group-0 FIQ);
 * jf_irq_entry tail-jumps into XNU's own fleh_decirq. AIC register accesses
 * are translated to GIC distributor/CPU registers. Storage md0/md1 strategy
 * is in drivers.c over SDCC1 (polled PIO). Console output goes to a RAM log
 * and the MDP4 framebuffer console (disp.c).
 */
#include <stdint.h>

#define GICD_PA          0x02000000
#define GICC_PA          0x02002000
#define GPT_PA           0x0200a000
#define TMR0_PA          0x0208a000
#define GCC_PA           0x00900000
#define IMEM_PA          0x2a03f000
#define TIMER_PPI_ID     18u       /* GIC PPI 2 = GPT0 */

#define GICD_CTLR        0x000
#define GICD_TYPER       0x004
#define GICD_GROUP       0x080
#define GICD_ENABLE_SET  0x100
#define GICD_ENABLE_CLR  0x180
#define GICD_PENDING_SET 0x200
#define GICD_PENDING_CLR 0x280
#define GICD_PRIO        0x400
#define GICD_TARGET      0x800
#define GICD_SGIR        0xf00

#define GICC_CTLR        0x00
#define GICC_PMR         0x04
#define GICC_IAR         0x0c
#define GICC_EOIR        0x10
#define GICC_HPPIR       0x18

#define CPU_DATA_FROM_THREAD 0x5ac
#define CPU_DECREMENTER  0x70
#define CPU_IRQ_HANDLER  0xbc

typedef uintptr_t (*ml_io_map_t)(uintptr_t pa, uint32_t size);
#define ml_io_map ((ml_io_map_t)0x800c0bf5)   /* Thumb */
#define cpu_signal_handler ((void (*)(void))0x800bd86d)
void jf_input_init(void);
void jf_input_poll(void);

/* GPT0 event block at GPT_PA: match +0x4, count +0x8, enable +0xc, clear +0x10.
 * DGT block: match +0x24, count +0x28, enable +0x2c, clear +0x30, clkctl +0x34.
 * APQ8064 global DGT count lives in CPU0's TMR0 block at +0x28. */
uintptr_t jf_gicd, jf_gicc, jf_gpt_va, jf_tmr_va, jf_gcc_va, jf_imem_va;
uint32_t jf_pinfo_pa;         /* patched by mkxnu */
uint32_t jf_fb_pa;            /* patched by mkxnu */
uint32_t jf_phys_base, jf_mem_size;
uint32_t jf_system_lba, jf_system_sectors;
uint32_t jf_userdata_lba, jf_userdata_sectors;
uint32_t jf_var_lba, jf_var_sectors;  /* md1 window on USERDATA (<= 0x7ffff000 bytes) */
uint32_t jf_cache_lba, jf_cache_sectors;  /* cache partition from loader mailbox */
uint32_t jf_sdcc_up;          /* 1 when SDCC1 is usable (set by drivers.c) */

struct {
    uint32_t last;
    uint32_t hi;
} jf_tb_state;
uint32_t jf_deadline32;
uintptr_t jf_pinfo_va;

uint32_t jf_irq_count, jf_timer_irqs, jf_spurious_irqs, jf_sgir_count;

/* ---- tiny helpers ---- */
static inline uint32_t rd(uintptr_t a) { return *(volatile uint32_t *)a; }
static inline void wr(uintptr_t a, uint32_t v) { *(volatile uint32_t *)a = v; }
static inline void wr8(uintptr_t a, uint8_t v) { *(volatile uint8_t *)a = v; }
static inline void barrier(void) { __asm__ volatile("dsb" ::: "memory"); }

static inline uint8_t *cpu_data_va(void)
{
    uintptr_t thread;
    __asm__ volatile("mrc p15, 0, %0, c13, c0, 4" : "=r"(thread));
    if (!thread)
        return 0;
    return *(uint8_t **)(thread + CPU_DATA_FROM_THREAD);
}

static inline uint32_t cur_cpu_id(void)
{
    uint32_t mpidr;
    __asm__ volatile("mrc p15, 0, %0, c0, c0, 5" : "=r"(mpidr));
    return mpidr & 3u;
}

/* ---- console RAM log ---- */
#define LOG_MAGIC 0x474f4c58  /* "XLOG" */
#define LOG_SIZE  0x20000     /* 128 KiB */
struct jf_log_s {
    uint32_t magic, pos;
    char buf[LOG_SIZE];
} jf_log __attribute__((aligned(32)));

int jf_disp_ready;
void jf_disp_init(void);
void jf_disp_putc(char c);
void jf_disp_replay(const char *buf, uint32_t len);
extern void jf_sdcc_init_mem(void);
extern void jf_mmu_init(void);
void jf_shim_log_flush(const char *msg, uint32_t tag);
void jf_shim_log_timer_init(void);
void jf_shim_log_timer_irq(void);
void jf_shim_log_irq_entry(void);

void jf_putc(char c)
{
    static uint32_t line_start, skip;
    if (skip) {
        skip = c != '\n';
        return;
    }
    uint32_t p = __sync_fetch_and_add(&jf_log.pos, 1u);
    char *slot = &jf_log.buf[p % LOG_SIZE];
    *slot = c;
    jf_log.magic = LOG_MAGIC;
    /* AppleKeyStore spam evicts useful early boot lines; drop "AppleKeyStore: o..." */
    if (c == 'o' && p - line_start == 16u &&
        jf_log.buf[(line_start + 1u) % LOG_SIZE] == 'A') {
        jf_log.pos = line_start;
        skip = 1;
        return;
    }
    if (c == '\n')
        line_start = p + 1u;
    if (jf_disp_ready)
        jf_disp_putc(c);
}

/* ---- GIC / AIC glue ---- */
#define AIC_INFO        0x0004
#define AIC_CONFIG      0x0010
#define AIC_WHOAMI      0x2000
#define AIC_IACK        0x2004
#define AIC_IPI_SET     0x2008
#define AIC_TARGET      0x3000
#define AIC_SW_SET      0x4000
#define AIC_SW_CLR      0x4080
#define AIC_MASK_SET    0x4100
#define AIC_MASK_CLR    0x4180
#define AIC_HW_STATE    0x4200
#define AIC_EXT_INTS    192
#define AIC_IACK_HW     (1u << 16)
#define AIC_IACK_IPI    (4u << 16)
#define AIC_IACK_OTHER  1u

static uint32_t jf_gic_words = 6;
static uint32_t aic_config;
struct {
    uint32_t reads, writes, iacks, last_iack, unk_rd, unk_wr, unk_val, hw;
} jf_aic_dbg __attribute__((aligned(16)));

static uint32_t aic_bits(uint32_t w, uint32_t v)
{
    if (w == 0 || w > jf_gic_words)  /* never touch SGIs/PPIs */
        return 0;
    return v;
}

static uint32_t jf_aic_iack(void)
{
    uintptr_t my_gicc = jf_gicc;
    for (;;) {
        uint32_t iar = rd(my_gicc + GICC_IAR), id = iar & 0x3ff;
        if (id == 1023)
            return 0;
        if (id == TIMER_PPI_ID) {
            wr(my_gicc + GICC_EOIR, iar);
            continue;
        }
        if (id < 16) {
            wr(my_gicc + GICC_EOIR, iar);
            return AIC_IACK_IPI | AIC_IACK_OTHER;
        }
        if (id < 32) {
            wr(my_gicc + GICC_EOIR, iar);
            continue;
        }
        wr(jf_gicd + GICD_ENABLE_CLR + 4 * (id / 32), 1u << (id % 32));
        wr(my_gicc + GICC_EOIR, iar);
        jf_aic_dbg.hw++;
        return AIC_IACK_HW | (id - 32);
    }
}

uint32_t jf_aic_read(void *self, uint32_t off)
{
    (void)self;
    uint32_t v = 0, w = (off & 0x7f) / 4 + 1;
    jf_aic_dbg.reads++;
    if (off == AIC_INFO)
        v = AIC_EXT_INTS;             /* ncpus - 1 = 0 */
    else if (off == AIC_CONFIG)
        v = aic_config;
    else if (off == AIC_WHOAMI)
        v = cur_cpu_id();
    else if (off == AIC_IACK) {
        v = jf_aic_iack();
        jf_aic_dbg.iacks++;
        jf_aic_dbg.last_iack = v;
    } else if (off >= AIC_TARGET && off < AIC_TARGET + 4 * AIC_EXT_INTS) {
        uint32_t id = (off - AIC_TARGET) / 4 + 32;
        v = id < 32 * jf_gic_words ?
            *(volatile uint8_t *)(jf_gicd + GICD_TARGET + id) : 0;
    } else if (off >= AIC_MASK_SET && off < AIC_MASK_CLR + 0x80)
        v = w < jf_gic_words ? ~rd(jf_gicd + GICD_ENABLE_SET + 4 * w) : ~0u;
    else if ((off >= AIC_HW_STATE && off < AIC_HW_STATE + 0x80) ||
             (off >= AIC_SW_SET && off < AIC_SW_CLR + 0x80))
        v = w < jf_gic_words ? rd(jf_gicd + GICD_PENDING_SET + 4 * w) : 0;
    else
        jf_aic_dbg.unk_rd = off;
    return v;
}

void jf_aic_write(void *self, uint32_t off, uint32_t v)
{
    (void)self;
    uint32_t w = (off & 0x7f) / 4 + 1;
    jf_aic_dbg.writes++;
    if (off == AIC_CONFIG)
        aic_config = v;
    else if (off == AIC_IPI_SET) {
        uint32_t mask = v & 0x0fu;
        if (!mask || (v & 0x80000000u))
            mask |= 1u << cur_cpu_id();
        jf_sgir_count++;
        barrier();
        wr(jf_gicd + GICD_SGIR, (mask << 16) | (1u << 15) | 0u);
    } else if (off >= AIC_TARGET && off < AIC_TARGET + 4 * AIC_EXT_INTS) {
        uint32_t id = (off - AIC_TARGET) / 4 + 32;
        if (id < 32 * jf_gic_words)
            wr8(jf_gicd + GICD_TARGET + id, v & 0xff);
    } else if (off >= AIC_SW_SET && off < AIC_SW_SET + 0x80) {
        uint32_t b = aic_bits(w, v);
        if (b) wr(jf_gicd + GICD_PENDING_SET + 4 * w, b);
    } else if (off >= AIC_SW_CLR && off < AIC_SW_CLR + 0x80) {
        uint32_t b = aic_bits(w, v);
        if (b) wr(jf_gicd + GICD_PENDING_CLR + 4 * w, b);
    } else if (off >= AIC_MASK_SET && off < AIC_MASK_SET + 0x80) {
        uint32_t b = aic_bits(w, v);
        if (b) wr(jf_gicd + GICD_ENABLE_CLR + 4 * w, b);
    } else if (off >= AIC_MASK_CLR && off < AIC_MASK_CLR + 0x80) {
        /* Apple drivers' DT interrupt numbers are A5 sources, so no SPIs enabled yet. */
        (void)0;
    } else if (off != 0x200c && !(off >= 0x5000 && off < 0x6000)) {
        jf_aic_dbg.unk_wr = off;
        jf_aic_dbg.unk_val = v;
    }
}

/* Fallback IRQ service installed into cpu_data before IOKit starts. */
void jf_irq(void *target, void *refcon, void *nub, int source)
{
    (void)target; (void)refcon; (void)nub; (void)source;
    jf_irq_count++;
    for (uint32_t ev; (ev = jf_aic_iack()); )
        if (ev == (AIC_IACK_IPI | AIC_IACK_OTHER))
            cpu_signal_handler();
}

void jf_cpu_signal(void *source, void *target)
{
    (void)source; (void)target;
    uint32_t mask = 1u << cur_cpu_id();
    jf_sgir_count++;
    barrier();
    wr(jf_gicd + GICD_SGIR, (mask << 16) | (1u << 15) | 0u);
}

/* Called from jf_irq_entry (ARM) before tail-jumping to XNU. */
uint32_t jf_irq_dispatch_c(void)
{
    jf_shim_log_flush("SHIM irq_entry", 0xFD);
    jf_shim_log_irq_entry();
    uint32_t hppir = rd(jf_gicc + GICC_HPPIR);
    uint32_t id = hppir & 0x3ff;
    if (id == 1023) {
        jf_spurious_irqs++;
        return 2;
    }
    if (id == TIMER_PPI_ID) {
        uint32_t iar = rd(jf_gicc + GICC_IAR);
        wr(jf_gicc + GICC_EOIR, iar);
        wr(jf_gpt_va + 0x0c, 0);          /* stop GPT0 */
        wr(jf_tmr_va + 0x38, 1);          /* pet WDT */
        uint8_t *cpu = cpu_data_va();
        if (cpu)
            *(volatile uint32_t *)(cpu + CPU_DECREMENTER) = 0xffffffffu;
        jf_timer_irqs++;
        jf_input_poll();                  /* polled input at each timer tick */
        jf_shim_log_timer_irq();
        return 1;
    }
    return 0;
}

/* ---- timer init (replaces pe_arm_init_timer's three AIC timer stores) ---- */
uintptr_t jf_timer_init(uintptr_t aic_unused)
{
    (void)aic_unused;
    jf_mmu_init();
    jf_gicd = ml_io_map(GICD_PA, 0x1000);
    jf_gicc = ml_io_map(GICC_PA, 0x1000);
    jf_gpt_va = ml_io_map(GPT_PA, 0x1000);
    jf_tmr_va = ml_io_map(TMR0_PA, 0x1000);
    jf_gcc_va = ml_io_map(GCC_PA, 0x4000);
    jf_imem_va = ml_io_map(IMEM_PA, 0x1000);

    /* Map and read the loader's partition/log mailbox. */
    if (jf_pinfo_pa) {
        volatile uint32_t *pi = (volatile uint32_t *)ml_io_map(jf_pinfo_pa, 0x1000);
        if (pi && pi[0] == 0x4A465049u) {
            jf_pinfo_va = (uintptr_t)pi;
            jf_system_lba = pi[5];
            jf_system_sectors = pi[6];
            jf_userdata_lba = pi[7];
            jf_userdata_sectors = pi[8];
            jf_var_lba = jf_userdata_lba;
            jf_var_sectors = jf_userdata_sectors;
            if (jf_var_sectors > 0x3ffff8u)   /* 0x7ffff000 bytes / 512 */
                jf_var_sectors = 0x3ffff8u;
            jf_cache_lba = pi[3];
            jf_cache_sectors = pi[4];
        }
    }

    /* MDP4 display console and framebuffer mapping. */
    jf_disp_init();

    /* Text console banner goes to RAM log and, if MDP4 took effect, the panel. */
    if (jf_disp_ready)
        jf_disp_replay(jf_log.buf, jf_log.pos);

    const char *ban = "\nJFLTE: APQ8064 shim, GPT0 timer, SDCC1 root\n";
    while (*ban) jf_putc(*ban++);
    if (jf_pinfo_va) {
        volatile uint32_t *pi = (volatile uint32_t *)jf_pinfo_va;
        uint32_t n = pi[9];
        if (n > 383) n = 383;
        const char *l = "\nJFLTE loader log:\n";
        while (*l) jf_putc(*l++);
        volatile char *p = (volatile char *)(jf_pinfo_va + 40);
        for (uint32_t i = 0; i < n; i++) {
            char c = p[i];
            if (c == '\n') jf_putc('\r');
            jf_putc(c);
        }
    }

    /* DGT free-running timebase at 27 MHz / 4 = 6.75 MHz. APQ8064's DGT
     * control/count aliases live at TMR0+0x24 and TMR+0x24; write both
     * spellings to be safe. */
    wr(jf_tmr_va + 0x24, 0xffffffffu);
    wr(jf_tmr_va + 0x2c, 1);
    wr(jf_tmr_va + 0x34, 3);
    wr(jf_gpt_va + 0x24, 0xffffffffu);
    wr(jf_gpt_va + 0x2c, 1);
    wr(jf_gpt_va + 0x34, 3);
    barrier();

    /* GPT0: match far away, timer stopped until set_decrementer. */
    wr(jf_gpt_va + 0x04, 0xffffffffu);
    wr(jf_gpt_va + 0x0c, 0);

    /* QGIC2: non-secure GICv2 view; all interrupts group 1 (IRQ). */
    wr(jf_gicd + GICD_CTLR, 0);
    uint32_t typer = rd(jf_gicd + GICD_TYPER);
    uint32_t words = (typer & 0x1f) + 1;
    if (words > 8) words = 8;
    if (words < 2) words = 2;
    jf_gic_words = words;
    for (uint32_t i = 0; i < words; i++) {
        wr(jf_gicd + GICD_ENABLE_CLR + 4 * i, ~0u);
        wr(jf_gicd + GICD_PENDING_CLR + 4 * i, ~0u);
        wr(jf_gicd + GICD_GROUP + 4 * i, ~0u);   /* group 1 */
    }
    for (uint32_t i = 0; i < 8 * words; i++)
        wr(jf_gicd + GICD_PRIO + 4 * i, 0x80808080u);
    wr8(jf_gicd + GICD_PRIO + TIMER_PPI_ID, 0x00);
    for (uint32_t i = 32; i < 32 * words; i += 4)
        wr(jf_gicd + GICD_TARGET + i, 0x01010101u);
    wr(jf_gicd + GICD_ENABLE_SET, (1u << TIMER_PPI_ID) | 1u); /* timer + SGI0 */
    /* Log before GIC enable so we know timer_init reached this far even if
     * IRQs never fire. */
    jf_shim_log_flush("SHIM pre-GIC", 0xFE);
    wr(jf_gicd + GICD_CTLR, 1);              /* EnableGrp1 (NS view) */
    wr(jf_gicc + GICC_PMR, 0xf0);
    wr(jf_gicc + GICC_CTLR, 1);              /* EnableGrp1 */

    /* APQ8064 watchdog: enable expiry in GCC, set 30 s bark / 33 s bite. */
    if (jf_gcc_va)
        wr(jf_gcc_va + 0x3820, 1);
    wr(jf_tmr_va + 0x4c, 30u * 32768u);
    wr(jf_tmr_va + 0x5c, 33u * 32768u);
    wr(jf_tmr_va + 0x38, 1);
    wr(jf_tmr_va + 0x40, 1);

    jf_sdcc_init_mem();

    /* Persistent log markers: shim start and timer_init reached. */
    jf_shim_log_flush("SHIM start", 0xFF);
    jf_shim_log_timer_init();

    /* Initialize input (PM8921 keys + GSBI3/RMI4 touch) once; polled from the
     * timer tick below. No PMIC LDO writes (unverified). */
    jf_input_init();

    uint8_t *cpu = cpu_data_va();
    if (cpu && !*(void **)(cpu + CPU_IRQ_HANDLER))
        *(void **)(cpu + CPU_IRQ_HANDLER) = (void *)jf_irq;

    return jf_tmr_va;
}

/* ---- RTC hooks (simple monotonic epoch; no PM8921 RTC driver yet) ---- */
extern uint32_t jf_rtc_read_epoch(void);
extern void jf_rtc_write_epoch(uint32_t sec);

uint32_t jf_gmt_time(void) { return jf_rtc_read_epoch(); }
void jf_set_gmt_time(uint32_t sec) { jf_rtc_write_epoch(sec); }
int jf_get_utc_time(void *self, uint32_t *sec, uint32_t *usec)
{
    (void)self;
    if (sec) *sec = jf_rtc_read_epoch();
    if (usec) *usec = 0;
    return 0;
}
void jf_set_utc_time(void *self, uint32_t sec, uint32_t usec)
{
    (void)self; (void)usec;
    jf_rtc_write_epoch(sec);
}

/* PEHaltRestart: reset through the APQ8064 watchdog; restart_reason goes to
 * recovery (0x77665502) so a TWRP/stock recovery can show the log or let a
 * new boot happen. */
int jf_halt_restart(unsigned type)
{
    if (type != 0 && type != 1 && type != 3)
        return 0;
    const char *msg = "\nJFLTE: restarting via watchdog (recovery reason)\n";
    while (*msg) jf_putc(*msg++);
    if (jf_imem_va)
        wr(jf_imem_va + 0x65c, 0x77665502u);
    if (jf_tmr_va) {
        wr(jf_tmr_va + 0x4c, 1);
        wr(jf_tmr_va + 0x5c, 1);
        wr(jf_tmr_va + 0x38, 1);
        wr(jf_tmr_va + 0x40, 1);
    }
    for (;;)
        __asm__ volatile("wfi");
}

/* AppleARMCPU vtable hooks: stay single-core. */
void jf_cpu_quiesce(void *self) { (void)self; }
int jf_cpu_start(void *self, uint32_t start_paddr, uint32_t arg_paddr)
{
    (void)self; (void)start_paddr; (void)arg_paddr;
    return 0;
}

/* ---- AMFI trust cache hook (mkxnu --trust-cache) ---- */
void *jf_tc_head;
void jf_amfi_init_tc(void **head)
{
    *head = jf_tc_head;
}

/* ---- user abort log ---- */
#define vm_fault_internal ((uint32_t (*)(void *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t))0x800792c5)
#define fault_selfpid ((int (*)(void))0x802a72c9)
#define fault_task ((uint8_t *(*)(void))0x8003f97d)
struct {
    uint32_t count, pad[7];
    uint32_t ring[16][8];
} jf_fault_log __attribute__((aligned(32)));

uint32_t jf_user_vm_fault_c(void *map, uint32_t va, uint32_t prot, uint32_t wiring,
                            uint32_t a4, uint32_t a5, uint32_t a6, uint32_t a7,
                            const uint32_t *ss)
{
    uint32_t kr = vm_fault_internal(map, va, prot, wiring, a4, a5, a6, a7);
    if (kr && kr != 14) {
        uint32_t *r = jf_fault_log.ring[jf_fault_log.count++ % 16];
        r[0] = (uint32_t)fault_selfpid();
        r[1] = kr;
        r[2] = va;
        r[3] = ss ? ss[0x3c / 4] : 0;
        r[4] = ss ? ss[0x38 / 4] : 0;
        uint8_t *sr = *(uint8_t **)(fault_task() + 0x208);
        r[5] = sr ? *(uint32_t *)(sr + 0x68) : ~0u;
    }
    return kr;
}

__attribute__((naked)) uint32_t jf_user_vm_fault(void)
{
    __asm__ volatile(
        "push {r4, lr}\n"
        "sub sp, sp, #24\n"
        "ldr r12, [sp, #32]\n"
        "str r12, [sp]\n"
        "ldr r12, [sp, #36]\n"
        "str r12, [sp, #4]\n"
        "ldr r12, [sp, #40]\n"
        "str r12, [sp, #8]\n"
        "ldr r12, [sp, #44]\n"
        "str r12, [sp, #12]\n"
        "ldr r12, [sp, #144]\n"
        "str r12, [sp, #16]\n"
        "bl jf_user_vm_fault_c\n"
        "add sp, sp, #24\n"
        "pop {r4, pc}\n");
}
