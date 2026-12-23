/*
 * APQ8064 storage + clock helpers for the Galaxy S4 (GT-I9505) XNU shim.
 *
 * SDCC1 (internal eMMC, PL180-style MSM SDCC at 0x12400000) is driven in
 * polled PIO mode. The loader stub already left the controller/card ready
 * (LK set power, clock and card state); md0 reads GPT SYSTEM and md1 reads/
 * writes a bounded window at the start of GPT USERDATA for /private/var.
 *
 * Compiled into the .drv region (AppleVXE380 __text) by mkxnu.py.
 */
#include <stdint.h>

typedef uintptr_t (*ml_io_map_t)(uintptr_t pa, uint32_t size);
#define ml_io_map ((ml_io_map_t)0x800c0bf5)   /* Thumb */

#define SDCC1_PA         0x12400000UL
#define R_POWER          0x000
#define R_CLK            0x004
#define R_ARG            0x008
#define R_CMD            0x00c
#define R_RESP           0x014
#define R_DTIMER         0x024
#define R_DLEN           0x028
#define R_DCTL           0x02c
#define R_DCNT           0x030
#define R_STATUS         0x034
#define R_CLEAR          0x038
#define R_MASK0          0x03c
#define R_MASK1          0x040
#define R_VERSION        0x050
#define R_FIFO           0x080

#define ST_CMDCRCFAIL    (1u << 0)
#define ST_DATACRCFAIL   (1u << 1)
#define ST_CMDTIMEOUT    (1u << 2)
#define ST_DATATIMEOUT   (1u << 3)
#define ST_TXUNDERRUN    (1u << 4)
#define ST_RXOVERRUN     (1u << 5)
#define ST_CMDRESPEND    (1u << 6)
#define ST_CMDSENT       (1u << 7)
#define ST_DATAEND       (1u << 8)
#define ST_CMDACTIVE     (1u << 11)
#define ST_RXFIFOHALFFULL (1u << 15)
#define ST_TXFIFOFULL    (1u << 16)
#define ST_RXDATAAVLBL   (1u << 21)

#define CMD_CPM_ENABLE   (1u << 10)
#define CMD_CPM_RESPONSE (1u << 6)
#define CMD_CPM_LONGRSP  (1u << 7)
#define CMD_CPM_DATCMD   (1u << 12)
#define CMD_CPM_MCIABORT (1u << 13)
#define DATA_ERRORS (ST_DATACRCFAIL | ST_DATATIMEOUT | ST_TXUNDERRUN | ST_RXOVERRUN)

extern uintptr_t jf_tmr_va;
extern uint32_t jf_system_lba, jf_system_sectors;
extern uint32_t jf_userdata_lba, jf_userdata_sectors;
extern uint32_t jf_var_lba, jf_var_sectors;
extern uint32_t jf_cache_lba, jf_cache_sectors;
extern uint32_t jf_sdcc_up;
void jf_putc(char c);
void jf_shim_log_flush(const char *msg, uint32_t tag);
void jf_shim_log_timer_init(void);
void jf_shim_log_timer_irq(void);
void jf_shim_log_irq_entry(void);

static uintptr_t sdcc_va;
static uint32_t high_cap = 1;

static inline uint32_t rd(uintptr_t a) { return *(volatile uint32_t *)a; }
static inline void wr(uintptr_t a, uint32_t v) { *(volatile uint32_t *)a = v; }
static inline void barrier(void) { __asm__ volatile("dsb sy" ::: "memory"); }
static inline uint32_t srd(uint32_t off) { barrier(); return rd(sdcc_va + off); }
static inline void swr(uint32_t off, uint32_t v) { wr(sdcc_va + off, v); barrier(); }
static void busy(uint32_t n) { while (n--) __asm__ volatile("nop"); }

static void log_s(const char *s) { while (*s) jf_putc(*s++); }
static void log_hex(uint32_t v)
{
    static const char d[] = "0123456789abcdef";
    log_s("0x");
    for (int i = 28; i >= 0; i -= 4)
        jf_putc(d[(v >> i) & 0xf]);
}

/* Map SDCC1 once, make sure mask/clock/power are usable. */
void jf_sdcc_init_mem(void)
{
    if (sdcc_va)
        return;
    sdcc_va = ml_io_map(SDCC1_PA, 0x1000);
    if (!sdcc_va)
        return;
    swr(R_MASK0, 0);
    swr(R_MASK1, 0);
    uint32_t clk = srd(R_CLK);
    if (!(clk & (1u << 8)))
        swr(R_CLK, clk | (1u << 8));
    uint32_t pwr = srd(R_POWER);
    if (!(pwr & 3u))
        swr(R_POWER, 3);
    busy(20000);
    jf_sdcc_up = 1;
    log_s("JFLTE: SDCC1 mapped ver="); log_hex(srd(R_VERSION));
    log_s(" clk="); log_hex(srd(R_CLK));
    log_s(" pwr="); log_hex(srd(R_POWER)); log_s("\n");
}

static int sdcc_cmd(uint32_t index, uint32_t arg, unsigned resp, uint32_t out[4])
{
    uint32_t tmp[4];
    if (!out) out = tmp;
    for (uint32_t n = 0; n < 2000000u; n++) {
        uint32_t st = srd(R_STATUS);
        if (!(st & (ST_CMDCRCFAIL | ST_CMDTIMEOUT | ST_CMDRESPEND |
                    ST_CMDSENT | ST_CMDACTIVE)))
            break;
        swr(R_CLEAR, 0x7ff);
        busy(100);
    }
    swr(R_CLEAR, 0x7ff);
    swr(R_ARG, arg);
    uint32_t c = CMD_CPM_ENABLE | index;
    if (resp) c |= CMD_CPM_RESPONSE;
    if (resp == 2) c |= CMD_CPM_LONGRSP;
    if (index == 17 || index == 18 || index == 24 || index == 25)
        c |= CMD_CPM_DATCMD;
    if (index == 12) c |= CMD_CPM_MCIABORT;
    swr(R_CMD, c);
    for (uint32_t n = 0; n < 2000000u; n++) {
        uint32_t st = srd(R_STATUS);
        if (st & ST_CMDACTIVE) {
            busy(50);
            continue;
        }
        if (st & ST_CMDTIMEOUT)
            return 2;
        int no_crc = (resp == 2) || index == 1 || index == 41;
        if ((st & ST_CMDCRCFAIL) && !no_crc)
            return 1;
        if ((resp ? (st & ST_CMDRESPEND) : (st & ST_CMDSENT)) ||
            (st & ST_CMDCRCFAIL)) {
            out[0] = srd(R_RESP + 0);
            out[1] = srd(R_RESP + 4);
            out[2] = srd(R_RESP + 8);
            out[3] = srd(R_RESP + 12);
            return 0;
        }
        busy(50);
    }
    return 3;
}

static int sdcc_read_chunk(uint32_t lba, uint32_t count, void *buf)
{
    uint32_t r[4];
    uint32_t arg = high_cap ? lba : lba * 512u;
    uint32_t total_words = count * 128u, words = 0, st = 0;
    uint32_t *dst = (uint32_t *)buf;
    swr(R_DCTL, 0);
    swr(R_CLEAR, 0x7ff);
    swr(R_DTIMER, 0xffffffffu);
    swr(R_DLEN, count * 512u);
    swr(R_DCTL, 1u | 2u | (1u << 20) | (512u << 4));
    uint32_t cmd = count > 1 ? 18u : 17u;
    int rc = sdcc_cmd(cmd, arg, 1, r);
    if (rc == 0 && (r[0] & 0xfdffe008u))
        rc = 6;
    if (rc == 0) {
        for (uint32_t n = 0; n < 4000000u * count; n++) {
            st = srd(R_STATUS);
            if (st & DATA_ERRORS) {
                rc = (st & ST_DATATIMEOUT) ? 7u : 4u;
                break;
            }
            if (words < total_words) {
                if (st & ST_RXFIFOHALFFULL) {
                    for (uint32_t k = 0; k < 8u && words < total_words; k++)
                        dst[words++] = srd(R_FIFO);
                    continue;
                }
                if (st & ST_RXDATAAVLBL) {
                    dst[words++] = srd(R_FIFO);
                    continue;
                }
            }
            if (words == total_words && (st & ST_DATAEND))
                break;
            if (n == 4000000u * count - 1u)
                rc = 5;
        }
    }
    swr(R_DCTL, 0);
    if (count > 1) {
        uint32_t rr[4];
        int rs = sdcc_cmd(12, 0, 1, rr);
        if (rc == 0 && rs)
            rc = rs;
    }
    swr(R_CLEAR, 0x7ff);
    if (rc == 0 && words != total_words)
        rc = 8;
    return rc;
}

static int sdcc_write_chunk(uint32_t lba, uint32_t count, const void *buf)
{
    uint32_t r[4];
    uint32_t arg = high_cap ? lba : lba * 512u;
    uint32_t total_words = count * 128u, words = 0, st = 0;
    const uint32_t *src = (const uint32_t *)buf;
    swr(R_DCTL, 0);
    swr(R_CLEAR, 0x7ff);
    swr(R_DTIMER, 0xffffffffu);
    swr(R_DLEN, count * 512u);
    swr(R_DCTL, 1u | (512u << 4));
    uint32_t cmd = count > 1 ? 25u : 24u;
    int rc = sdcc_cmd(cmd, arg, 1, r);
    if (rc == 0 && (r[0] & 0xfdffe008u))
        rc = 6;
    if (rc == 0) {
        for (uint32_t n = 0; n < 4000000u * count; n++) {
            st = srd(R_STATUS);
            if (st & DATA_ERRORS) {
                rc = (st & ST_DATATIMEOUT) ? 7u : 4u;
                break;
            }
            while (words < total_words && !(st & ST_TXFIFOFULL)) {
                swr(R_FIFO, src[words++]);
                st = srd(R_STATUS);
            }
            if (words == total_words && (st & ST_DATAEND))
                break;
            if (n == 4000000u * count - 1u)
                rc = 5;
        }
    }
    swr(R_DCTL, 0);
    if (count > 1) {
        uint32_t rr[4];
        int rs = sdcc_cmd(12, 0, 1, rr);
        if (rc == 0 && rs)
            rc = rs;
    }
    swr(R_CLEAR, 0x7ff);
    if (rc == 0 && words != total_words)
        rc = 8;
    return rc;
}

static int sdcc_rw(uint32_t lba, uint32_t sectors, void *buf, int write)
{
    uint32_t done = 0;
    while (done < sectors) {
        uint32_t chunk = sectors - done;
        if (chunk > 128u)
            chunk = 128u;
        int rc = write ? sdcc_write_chunk(lba + done, chunk,
                                          (const uint8_t *)buf + done * 512u)
                       : sdcc_read_chunk(lba + done, chunk,
                                         (uint8_t *)buf + done * 512u);
        if (rc)
            return rc;
        done += chunk;
    }
    return 0;
}

/* ---- shim-level persistent log to cache partition ---- */

/* Minimal log entry: magic "SHIM", seq, ticks, and a tag string. */
#define SHIM_LOG_MAGIC 0x5348494du   /* "SHIM" */

static struct {
    uint32_t magic;
    uint32_t seq;
    uint32_t ticks;
    uint32_t tag;
    char     msg[64];
} shim_log_entry __attribute__((aligned(16)));

static uint32_t shim_log_seq;

void jf_shim_log_flush(const char *msg, uint32_t tag)
{
    /* Self-initialize SDCC so we can log even before jf_timer_init() runs. */
    if (!jf_sdcc_up)
        jf_sdcc_init_mem();
    if (!jf_cache_lba || !jf_cache_sectors) {
        /* Fallback: cache LBAs from loader log (cache=0x0059f248, cache_n=0x0040b000) */
        jf_cache_lba = 5894216u;
        jf_cache_sectors = 4239360u;
    }

    /* Use second-to-last cache sector; last sector holds loader's JFPI mailbox. */
    uint32_t lba = jf_cache_lba + jf_cache_sectors - 2u;
    if (lba < jf_cache_lba || jf_cache_sectors < 2)
        return;

    shim_log_entry.magic = SHIM_LOG_MAGIC;
    shim_log_entry.seq = shim_log_seq++;
    shim_log_entry.ticks = 0;   /* no DGT reader available here without jf_tmr_va check */
    shim_log_entry.tag = tag;
    for (uint32_t i = 0; i < sizeof(shim_log_entry.msg) - 1 && msg[i]; i++)
        shim_log_entry.msg[i] = msg[i];
    shim_log_entry.msg[sizeof(shim_log_entry.msg) - 1] = 0;

    /* Zero-pad to a full sector */
    static uint8_t sector[512] __attribute__((aligned(16)));
    for (uint32_t i = 0; i < sizeof(sector); i++)
        sector[i] = 0;
    for (uint32_t i = 0; i < sizeof(shim_log_entry); i++)
        sector[i] = ((const uint8_t *)&shim_log_entry)[i];

    sdcc_write_chunk(lba, 1, sector);
}

/* Convenience callers with fixed tags. */
void jf_shim_log_timer_init(void)
{
    jf_shim_log_flush("timer_init", 0x54494d49); /* "TIMI" */
}

void jf_shim_log_timer_irq(void)
{
    jf_shim_log_flush("timer_irq", 0x54495251); /* "TIRQ" */
}

void jf_shim_log_irq_entry(void)
{
    jf_shim_log_flush("irq_entry", 0x49525145); /* "IRQE" */
}

/* ---- XNU buf KPI (same A5 kernelcache addresses as m0xnu) ---- */
typedef void *buf_t;
#define buf_map       ((int (*)(buf_t, void **))0x800dad01)
#define buf_unmap     ((int (*)(buf_t))0x800dad55)
#define buf_biodone   ((void (*)(buf_t))0x800db15d)
#define buf_seterror  ((void (*)(buf_t, int))0x800da991)
#define buf_setresid  ((void (*)(buf_t, uint32_t))0x800daa0d)
#define buf_count     ((uint32_t (*)(buf_t))0x800da9f9)
#define buf_blkno     ((int64_t (*)(buf_t))0x800dac91)
#define buf_flags     ((int32_t (*)(buf_t))0x800da9cd)
#define buf_device    ((uint32_t (*)(buf_t))0x800dacb9)
#define mdevstrategy  ((void (*)(buf_t))0x800d4461)
#define MDEV_SECSIZE(minor) (*(uint32_t *)(0x8043d2bc + 0x24 * (minor) + 0x10))
#define B_READ        0x1

#define MDEV(minor)       ((uint32_t *)(0x8043d2bc + 0x24 * (minor)))
#define MDEV_BMAJOR       (*(int *)0x80403be0)
#define devfs_make_node   ((void *(*)(uint32_t, int, uint32_t, uint32_t, int, const char *, ...))0x80111c35)
static const char md_node_fmt[] = "md%d";

#define shim_iolock_alloc   ((void *(*)(void))0x8032969d)
#define shim_iolock_mach    ((void *(*)(void *))0x80329749)
#define shim_lck_mtx_lock   ((void (*)(void *))0x800c2ae9)
#define shim_lck_mtx_unlock ((void (*)(void *))0x800c2b79)
static void *volatile jf_emmc_mtx;
static volatile uint32_t jf_md1_done;

static void md1_add(void)
{
    uint32_t *md = MDEV(1);
    if (jf_md1_done || !jf_var_lba || (md[3] & 1))
        return;
    if (__sync_lock_test_and_set(&jf_md1_done, 1u))
        return;
    md[0] = md[1] = 0;
    md[2] = jf_var_sectors >> 3;      /* 4 KiB pages */
    md[4] = 512;
    md[5] = 1 | (uint32_t)MDEV_BMAJOR << 24;
    md[7] = (uint32_t)devfs_make_node(md[5], 1 /* DEVFS_BLOCK */, 0,
                                      5 /* operator */, 0600, md_node_fmt, 1);
    __asm__ volatile("dmb ish" ::: "memory");
    md[3] |= 1;                       /* mdInited */
}

/* Replaces mdevbdevsw.d_strategy. */
void jf_md_strategy(buf_t bp)
{
    uint32_t minor = buf_device(bp) & 0xffffff;
    md1_add();
    if (!jf_sdcc_up || !jf_system_lba || minor > 1 ||
        (minor == 1 && !jf_var_lba)) {
        if (minor == 0) {
            static uint32_t told;
            if (!told) {
                told = 1;
                log_s("JFLTE: no eMMC root (md0 fallback)\n");
            }
        }
        mdevstrategy(bp);
        return;
    }
    uint32_t count = buf_count(bp), err = 0;
    uint32_t base = minor ? jf_var_lba : jf_system_lba;
    int64_t blkno = buf_blkno(bp);
    uint32_t sec_sz = MDEV_SECSIZE(minor);
    uint64_t limit = minor ? (uint64_t)jf_var_sectors << 9
                           : (uint64_t)MDEV(0)[2] << 12;
    if (!minor && jf_system_sectors) {
        uint64_t part = (uint64_t)jf_system_sectors << 9;
        if (limit > part)
            limit = part;
    }
    uint64_t off = (blkno >= 0) ? ((uint64_t)blkno * sec_sz) : 0ull;
    int write = !(buf_flags(bp) & B_READ);
    void *va = 0;
    int map_err = 0;
    if (write && minor == 0)
        err = 30;                      /* EROFS */
    else if (blkno < 0 || !sec_sz || (uint64_t)blkno > limit / sec_sz ||
             ((off | count) & 511u) || off > limit || (uint64_t)count > limit - off)
        err = 22;                      /* EINVAL */
    else if (count && (map_err = buf_map(bp, &va)) == 0) {
        uint32_t lba = base + (uint32_t)(off >> 9);
        uint32_t sectors = count >> 9;
        uint32_t cpsr = 0, lock_mode = 0;
        void *mtx = jf_emmc_mtx;
        if (!mtx) {
            void *l = shim_iolock_alloc();
            void *m = l ? shim_iolock_mach(l) : 0;
            if (m) {
                __asm__ volatile("mrs %0, cpsr\ncpsid if" : "=r"(cpsr) :: "memory");
                if (!jf_emmc_mtx)
                    jf_emmc_mtx = m;
                __asm__ volatile("msr cpsr_c, %0" :: "r"(cpsr) : "memory");
                mtx = jf_emmc_mtx;
            }
        }
        if (mtx) {
            shim_lck_mtx_lock(mtx);
            lock_mode = 1;
        } else {
            __asm__ volatile("mrs %0, cpsr\ncpsid if" : "=r"(cpsr) :: "memory");
            lock_mode = 2;
        }
        int rc = sdcc_rw(lba, sectors, va, write);
        if (rc) {
            err = 5;                   /* EIO */
            static uint32_t first_err;
            if (!first_err) {
                first_err = 1;
                log_s("JFLTE: md"); jf_putc('0' + minor);
                log_s(write ? " write err " : " read err ");
                log_hex((uint32_t)rc);
                log_s(" lba="); log_hex(lba);
                log_s(" n="); log_hex(sectors); log_s("\n");
            }
        }
        if (lock_mode == 1)
            shim_lck_mtx_unlock(mtx);
        else
            __asm__ volatile("msr cpsr_c, %0" :: "r"(cpsr) : "memory");
        buf_unmap(bp);
    } else if (count) {
        err = map_err ? map_err : 5;
    }
    if (err)
        buf_seterror(bp, err);
    buf_setresid(bp, err ? count : 0);
    buf_biodone(bp);
}

/* ---- RTC hook: monotonic epoch based on the DGT timebase ---- */
static uint32_t rtc_base_epoch = 1766400000u;
static uint64_t rtc_tb0;
static uint32_t rtc_have_tb0, rtc_last, rtc_hi;

static uint64_t rtc_now_ticks(void)
{
    if (!jf_tmr_va)
        return 0;
    uint32_t now = rd(jf_tmr_va + 0x28);
    if (!rtc_have_tb0) {
        rtc_last = now;
        rtc_hi = 0;
        rtc_tb0 = now;
        rtc_have_tb0 = 1;
    } else if (now < rtc_last) {
        rtc_hi++;
        rtc_last = now;
    } else {
        rtc_last = now;
    }
    return ((uint64_t)rtc_hi << 32) | now;
}

uint32_t jf_rtc_read_epoch(void)
{
    uint64_t now = rtc_now_ticks();
    return rtc_base_epoch + (uint32_t)((now - rtc_tb0) / 6750000ull);
}

void jf_rtc_write_epoch(uint32_t sec)
{
    uint64_t now = rtc_now_ticks();
    rtc_base_epoch = sec;
    rtc_tb0 = now;
}
