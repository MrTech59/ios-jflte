/*
 * Samsung Galaxy S4 (GT-I9505, APQ8064) XNU loader.
 *
 * LK loads this stub as the BOOT "kernel" and jumps to it with the MMU off.
 * The stub reads the GPT through SDCC1, locates the "cache" partition, loads
 * the patched XNU payload written there by tools/mkxnu.py, publishes a small
 * partition/log mailbox at the physical address named in the payload header,
 * and jumps to the payload's trampoline (MMU/caches off).
 *
 * If anything fails it records status in the mailbox and bites the APQ8064
 * watchdog after setting restart_reason to recovery (0x77665502), so a
 * connected TWRP/stock recovery comes up instead of a silent hang.
 */
#include <stdint.h>

/* ---- SDCC1 (internal eMMC) on APQ8064, PL180-style MSM SDCC ---- */
#define SDCC1_PHYS       0x12400000UL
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

/* ---- GCC SDC1 clock on APQ8064 (0x00900000) ---- */
#define GCC_PHYS         0x00900000UL
#define GCC_SDC1_HCLK    (GCC_PHYS + 0x2820)
#define GCC_SDC1_MD      (GCC_PHYS + 0x2828)
#define GCC_SDC1_NS      (GCC_PHYS + 0x282c)
#define GCC_SDC1_RESET   (GCC_PHYS + 0x2830)
#define GCC_PLL_ENA_SC0  (GCC_PHYS + 0x34c0)
#define GCC_PLL8_STATUS  (GCC_PHYS + 0x3158)

/* ---- APQ8064 watchdog / restart reason ---- */
#define TMR0_PHYS        0x0208a000UL
#define WDT_RST          (TMR0_PHYS + 0x38)
#define WDT_EN           (TMR0_PHYS + 0x40)
#define WDT_STS          (TMR0_PHYS + 0x44)
#define WDT_BARK         (TMR0_PHYS + 0x4c)
#define WDT_BITE         (TMR0_PHYS + 0x5c)
#define IMEM_PHYS        0x2a03f000UL
#define RESTART_REASON   (IMEM_PHYS + 0x65c)
#define WDT_HZ           32768u

#define PINFO_MAGIC      0x4A465049u   /* "JFPI" */
#define HDR_MAGIC        "JFXNULDR"
#define HDR_VERSION      1u

struct xnu_header {
	uint8_t  magic[8];
	uint32_t version;
	uint32_t header_size;
	uint32_t payload_offset;
	uint32_t payload_size;
	uint32_t load_pa;
	uint32_t tramp_pa;
	uint32_t entry_pa;
	uint32_t boot_args_pa;
	uint32_t phys_base;
	uint32_t mem_size;
	uint32_t dt_pa;
	uint32_t dt_size;
	uint32_t pinfo_pa;
	uint32_t payload_crc32;
	uint32_t flags;
	uint32_t reserved[111];
};
_Static_assert(sizeof(struct xnu_header) == 512, "header must be one sector");

struct partinfo {
	uint32_t magic;
	uint32_t version;
	uint32_t status;            /* 0 = ok, else loader error stage */
	uint32_t cache_lba, cache_sectors;
	uint32_t system_lba, system_sectors;
	uint32_t userdata_lba, userdata_sectors;
	uint32_t log_lba;           /* cache LBA where the log was persisted */
	uint32_t log_len;
	char     log[384];
};

static struct partinfo info;
static uint32_t pinfo_dst;
static volatile uint32_t *const sdcc = (volatile uint32_t *)SDCC1_PHYS;
static uint32_t high_cap = 1;

extern uint32_t loader_entry_args[4];
extern void loader_jump(uint32_t tramp_pa) __attribute__((noreturn));

static inline void dsb(void) { __asm__ volatile("dsb sy" ::: "memory"); }
static inline uint32_t srd(uint32_t off) { dsb(); return sdcc[off >> 2]; }
static inline void swr(uint32_t off, uint32_t v) { sdcc[off >> 2] = v; dsb(); }
static inline uint32_t phys_rd(uint32_t pa) { dsb(); return *(volatile uint32_t *)(uintptr_t)pa; }
static inline void phys_wr(uint32_t pa, uint32_t v) { *(volatile uint32_t *)(uintptr_t)pa = v; dsb(); }

static void busy(uint32_t n)
{
	while (n--)
		__asm__ volatile("nop");
}

static void log_ch(char c)
{
	if (info.log_len < sizeof(info.log) - 1)
		info.log[info.log_len++] = c;
	info.log[info.log_len] = 0;
}

static void log_s(const char *s)
{
	while (*s)
		log_ch(*s++);
}

static void log_hex(uint32_t v)
{
	static const char d[] = "0123456789abcdef";
	log_s("0x");
	for (int i = 28; i >= 0; i -= 4)
		log_ch(d[(v >> i) & 0xf]);
}

static void log_kv(const char *k, uint32_t v)
{
	log_s(k);
	log_ch('=');
	log_hex(v);
	log_ch(' ');
}

/* Persist log to cache partition; defined later. Returns 0 on success. */
static int log_flush(void);

static void publish(uint32_t pinfo_pa)
{
	volatile uint8_t *dst = (volatile uint8_t *)(uintptr_t)pinfo_pa;
	const uint8_t *src = (const uint8_t *)&info;
	for (uint32_t i = 0; i < sizeof(info); i++)
		dst[i] = src[i];
	dsb();
}


/* ---- CRC32 (IEEE) for payload verification ---- */
static uint32_t crc32_buf(const uint8_t *p, uint32_t len)
{
	uint32_t crc = 0xffffffffu;
	while (len--) {
		crc ^= *p++;
		for (int i = 0; i < 8; i++)
			crc = (crc >> 1) ^ (0xedb88320u & -(crc & 1u));
	}
	return crc ^ 0xffffffffu;
}

/* ---- MSM SDCC command/data helpers ---- */
static int sdcc_cmd(uint32_t index, uint32_t arg, unsigned resp, uint32_t out[4])
{
	uint32_t tmp[4];
	if (!out)
		out = tmp;
	for (unsigned n = 0; n < 2000000; n++) {
		uint32_t st = srd(R_STATUS);
		if (!(st & (ST_CMDCRCFAIL | ST_CMDTIMEOUT | ST_CMDRESPEND |
		            ST_CMDSENT | ST_CMDACTIVE)))
			break;
		swr(R_CLEAR, 0x7ff);
		busy(200);
	}
	swr(R_CLEAR, 0x7ff);
	swr(R_ARG, arg);
	uint32_t c = CMD_CPM_ENABLE | index;
	if (resp)
		c |= CMD_CPM_RESPONSE;
	if (resp == 2)
		c |= CMD_CPM_LONGRSP;
	if (index == 17 || index == 18 || index == 24 || index == 25)
		c |= CMD_CPM_DATCMD;
	if (index == 12)
		c |= CMD_CPM_MCIABORT;
	swr(R_CMD, c);

	for (unsigned n = 0; n < 2000000; n++) {
		uint32_t st = srd(R_STATUS);
		if (st & ST_CMDACTIVE) {
			busy(100);
			continue;
		}
		if (st & ST_CMDTIMEOUT)
			return 2;
		int no_crc = (resp == 2) || (index == 1) || (index == 41);
		if ((st & ST_CMDCRCFAIL) && !no_crc)
			return 1;
		if ((resp ? (st & ST_CMDRESPEND) : (st & ST_CMDSENT)) || (st & ST_CMDCRCFAIL)) {
			out[0] = srd(R_RESP + 0);
			out[1] = srd(R_RESP + 4);
			out[2] = srd(R_RESP + 8);
			out[3] = srd(R_RESP + 12);
			return 0;
		}
		busy(100);
	}
	return 3;
}

static int sdcc_wait_data(uint32_t *out, uint32_t total_words)
{
	uint32_t words = 0, st = 0;
	uint32_t *dst = out;
	for (unsigned n = 0; n < 2000000u; n++) {
		st = srd(R_STATUS);
		if (st & (ST_DATACRCFAIL | ST_DATATIMEOUT | ST_TXUNDERRUN | ST_RXOVERRUN))
			return 4;
		if (words < total_words) {
			if (st & ST_RXFIFOHALFFULL) {
				for (unsigned k = 0; k < 8 && words < total_words; k++)
					dst[words++] = srd(R_FIFO);
				continue;
			}
			if (st & ST_RXDATAAVLBL) {
				dst[words++] = srd(R_FIFO);
				continue;
			}
		}
		if (words == total_words && (st & ST_DATAEND))
			return 0;
	}
	return 5;
}

static int sdcc_read_single(uint32_t lba, void *buf)
{
	uint32_t r[4];
	uint32_t arg = high_cap ? lba : lba * 512u;
	swr(R_DCTL, 0);
	swr(R_CLEAR, 0x7ff);
	swr(R_DTIMER, 0xffffffffu);
	swr(R_DLEN, 512);
	swr(R_DCTL, 1u | 2u | (1u << 20) | (512u << 4));
	int rc = sdcc_cmd(17, arg, 1, r);
	if (rc == 0 && (r[0] & 0xfdffe008u))
		rc = 6;
	if (rc == 0)
		rc = sdcc_wait_data((uint32_t *)buf, 128u);
	swr(R_DCTL, 0);
	if (rc)
		swr(R_CLEAR, 0x7ff);
	return rc;
}

static int sdcc_read_blocks(uint32_t lba, uint32_t count, void *buf)
{
	if (count == 1)
		return sdcc_read_single(lba, buf);
	uint32_t r[4];
	uint32_t arg = high_cap ? lba : lba * 512u;
	uint32_t total_words = count * 128u;
	swr(R_DCTL, 0);
	swr(R_CLEAR, 0x7ff);
	swr(R_DTIMER, 0xffffffffu);
	swr(R_DLEN, count * 512u);
	swr(R_DCTL, 1u | 2u | (1u << 20) | (512u << 4));
	int rc = sdcc_cmd(18, arg, 1, r);
	if (rc == 0 && (r[0] & 0xfdffe008u))
		rc = 6;
	if (rc == 0)
		rc = sdcc_wait_data((uint32_t *)buf, total_words);
	swr(R_DCTL, 0);
	uint32_t rr[4];
	int rs = sdcc_cmd(12, 0, 1, rr);
	if (rc == 0 && rs)
		rc = rs;
	swr(R_CLEAR, 0x7ff);
	return rc;
}

/* ---- SDCC write (persistent log target) ---- */

static int sdcc_write_blocks(uint32_t lba, uint32_t count, const void *buf)
{
	uint32_t r[4];
	uint32_t arg = high_cap ? lba : lba * 512u;
	uint32_t total_words = count * 128u;
	const uint32_t *src = buf;

	swr(R_DCTL, 0);
	swr(R_CLEAR, 0x7ff);
	swr(R_DTIMER, 0xffffffffu);
	swr(R_DLEN, count * 512u);
	swr(R_DCTL, 1u | (512u << 4));	/* write, block size 512 */
	int rc = sdcc_cmd(25, arg, 1, r);
	if (rc == 0 && (r[0] & 0xfdffe008u))
		rc = 6;
	if (rc == 0) {
		uint32_t words = 0;
		uint32_t st = 0;
		for (unsigned n = 0; n < 2000000u * count; n++) {
			st = srd(R_STATUS);
			if (st & (ST_DATACRCFAIL | ST_DATATIMEOUT | ST_TXUNDERRUN | ST_RXOVERRUN)) {
				rc = (st & ST_DATATIMEOUT) ? 7 : 4;
				break;
			}
			while (words < total_words && !(st & ST_TXFIFOFULL)) {
				swr(R_FIFO, src[words++]);
				st = srd(R_STATUS);
			}
			if (words == total_words && (st & ST_DATAEND))
				break;
			if (n == 2000000u * count - 1u)
				rc = 5;
		}
	}
	swr(R_DCTL, 0);
	uint32_t rr[4];
	int rs = sdcc_cmd(12, 0, 1, rr);
	if (rc == 0 && rs)
		rc = rs;
	swr(R_CLEAR, 0x7ff);
	return rc;
}

/* Persist the current log buffer to the cache partition so it survives a
 * watchdog reboot. Writes to cache_lba + cache_sectors - 1 (the last sector
 * of cache), i.e. just past where the XNU payload ends. Returns 0 on success. */
static int log_flush(void)
{
	uint32_t lba = info.cache_lba + info.cache_sectors - 1u;
	if (lba < info.cache_lba)   /* overflow guard */
		return 1;
	/* Pad the log struct to a full sector so it can be dd'd directly. */
	static uint8_t sector_buf2[512] __attribute__((aligned(16)));
	for (uint32_t i = 0; i < sizeof(sector_buf2); i++)
		sector_buf2[i] = 0;
	uint32_t copy_len = sizeof(info);
	if (copy_len > sizeof(sector_buf2))
		copy_len = sizeof(sector_buf2);
	for (uint32_t i = 0; i < copy_len; i++)
		sector_buf2[i] = ((const uint8_t *)&info)[i];
	int rc = sdcc_write_blocks(lba, 1, sector_buf2);
	if (rc == 0)
		info.log_lba = lba;
	return rc;
}


/* Configure APQ8064 GCC SDC1 to 400 kHz (MD 0x0001000f / NS 0x00100b5b)
 * for identification, or 48 MHz (MD 0x000100fd / NS 0x00fe0b5b). */
static void sdcc_gcc_rate(int fast)
{
	/* PLL8 = 384 MHz; vote enable in BB_PLL_ENA_SC0 bit 8. */
	uint32_t ena = phys_rd(GCC_PLL_ENA_SC0);
	if (!(ena & (1u << 8)))
		phys_wr(GCC_PLL_ENA_SC0, ena | (1u << 8));
	for (unsigned n = 0; n < 200000u; n++)
		if (phys_rd(GCC_PLL8_STATUS) & (1u << 16))
			break;
	/* SDC1 HCLK branch enable (bit 4), hardware gating off (bit 6). */
	uint32_t h = phys_rd(GCC_SDC1_HCLK);
	phys_wr(GCC_SDC1_HCLK, (h | (1u << 4)) & ~(1u << 6));
	srd(R_CLK);
	phys_wr(GCC_SDC1_MD, fast ? 0x000100fdu : 0x0001000fu);
	phys_wr(GCC_SDC1_NS, fast ? 0x00fe0b5bu : 0x00100b5bu);
	busy(200000);
	(void)GCC_SDC1_RESET;
}

static int sdcc_init_card(void)
{
	uint32_t r[4];
	log_s("SDCC1: init card\n");
	sdcc_gcc_rate(0);
	swr(R_MASK0, 0);
	swr(R_MASK1, 0);
	swr(R_POWER, 0x03);
	swr(R_CLK, 0x100u | 0x1000u);	/* enable, flow enable, 1-bit */
	busy(1000000);

	if (sdcc_cmd(0, 0, 0, 0))
		return 10;
	/* eMMC SEND_OP_COND: HCS + sector mode + 3.2-3.4V OCR. */
	int ready = 0;
	high_cap = 1;
	for (unsigned n = 0; n < 2000u; n++) {
		int rc = sdcc_cmd(1, 0x40ff8080u, 1, r);
		if (rc == 0 && (r[0] & 0x80000000u)) {
			ready = 1;
			high_cap = (r[0] & 0x40000000u) ? 1 : 0;
			break;
		}
		busy(200000);
	}
	if (!ready)
		return 11;
	if (sdcc_cmd(2, 0, 2, r))
		return 12;
	uint32_t rca = 0;
	if (sdcc_cmd(3, 0, 1, r))
		return 13;
	rca = r[0] & 0xffff0000u;
	if (sdcc_cmd(9, rca, 2, r))
		return 14;
	if (sdcc_cmd(7, rca, 1, r))
		return 15;
	if (!high_cap && sdcc_cmd(16, 512, 1, r))
		return 16;
	sdcc_gcc_rate(1);
	swr(R_CLK, 0x100u | 0x1000u);
	busy(100000);
	return 0;
}

static void sdcc_setup(void)
{
	swr(R_MASK0, 0);
	swr(R_MASK1, 0);
	uint32_t clk = srd(R_CLK);
	if (!(clk & (1u << 8)))
		swr(R_CLK, clk | (1u << 8));
	uint32_t pwr = srd(R_POWER);
	if (!(pwr & 3u))
		swr(R_POWER, 3);
	busy(20000);
}

/* ---- GPT parsing ---- */
static int utf16_name_eq(const uint8_t *name, const char *ascii)
{
	for (int i = 0; ascii[i]; i++) {
		uint8_t lo = name[i * 2], hi = name[i * 2 + 1];
		char c = ascii[i];
		if (c >= 'a' && c <= 'z')
			c = (char)(c - 'a' + 'A');
		if (lo >= 'a' && lo <= 'z')
			lo = (uint8_t)(lo - 'a' + 'A');
		if (hi != 0 || lo != (uint8_t)c)
			return 0;
	}
	return 1;
}

static uint8_t gpt_buf[16384] __attribute__((aligned(16)));

static int gpt_find(const char *name, uint32_t *lba, uint32_t *sectors)
{
	uint8_t hdr[512] __attribute__((aligned(16)));
	if (sdcc_read_single(1, hdr))
		return 20;
	if (hdr[0] != 'E' || hdr[1] != 'F' || hdr[2] != 'I' || hdr[3] != ' ' ||
	    hdr[4] != 'P' || hdr[5] != 'A' || hdr[6] != 'R' || hdr[7] != 'T')
		return 21;
	uint32_t num = *(volatile uint32_t *)(hdr + 80);
	uint32_t esz = *(volatile uint32_t *)(hdr + 84);
	uint32_t elba = *(volatile uint32_t *)(hdr + 72);
	if (esz < 128 || esz > 512 || num == 0 || num > 256)
		return 22;
	uint32_t need = num * esz;
	uint32_t secs = (need + 511u) / 512u;
	if (secs * 512u > sizeof(gpt_buf))
		return 23;
	if (sdcc_read_blocks(elba, secs, gpt_buf))
		return 24;
	for (uint32_t i = 0; i < num; i++) {
		uint8_t *e = gpt_buf + i * esz;
		if (utf16_name_eq(e + 56, name)) {
			uint32_t fl = *(volatile uint32_t *)(e + 32);
			uint32_t ll = *(volatile uint32_t *)(e + 40);
			*lba = fl;
			*sectors = ll >= fl ? (ll - fl + 1u) : 0;
			return 0;
		}
	}
	return 25;
}

static void fail(uint32_t stage)
{
	info.status = stage;
	log_s("FAIL stage=");
	log_hex(stage);
	log_s("\n");
	info.magic = PINFO_MAGIC;
	info.version = 1;
	if (pinfo_dst)
		publish(pinfo_dst);
	(void)log_flush();
	phys_wr(RESTART_REASON, 0x77665502u);
	phys_wr(WDT_BARK, 60u * WDT_HZ);   /* 60 s bark */
	phys_wr(WDT_BITE, 65u * WDT_HZ);   /* 65 s bite */
	phys_wr(WDT_EN, 1);
	phys_wr(WDT_RST, 1);
	for (;;)
		__asm__ volatile("nop");
}

/* ---- payload loading ---- */
static uint8_t sector_buf[512] __attribute__((aligned(16)));

static int magic_ok(const uint8_t *m)
{
	static const char want[8] = HDR_MAGIC;
	for (int i = 0; i < 8; i++)
		if (m[i] != (uint8_t)want[i])
			return 0;
	return 1;
}

void loader_main(void)
{
	info.magic = PINFO_MAGIC;
	info.version = 1;
	info.status = 0;
	info.log_len = 0;
	info.log[0] = 0;
	log_s("JFLTE loader begin\n");
	log_kv("arg0", loader_entry_args[0]);
	log_kv("arg1", loader_entry_args[1]);
	log_kv("arg2", loader_entry_args[2]);
	log_kv("sdcc ver", srd(R_VERSION));
	log_kv("sdcc pwr", srd(R_POWER));
	log_kv("sdcc clk", srd(R_CLK));
	log_kv("sdcc st", srd(R_STATUS));

	/* Safety: any watchdog reset from here lands in recovery/TWRP. */
	phys_wr(RESTART_REASON, 0x77665502u);
	/* Keep the APQ8064 watchdog alive with a 45 s bark / 48 s bite while
	 * loading; XNU's timer shim pets it from set_decrementer and the
	 * timer IRQ once running. */
	phys_wr(WDT_BARK, 45u * WDT_HZ);
	phys_wr(WDT_BITE, 48u * WDT_HZ);
	phys_wr(WDT_RST, 1);
	phys_wr(WDT_EN, 1);

	sdcc_setup();
	int rc = gpt_find("cache", &info.cache_lba, &info.cache_sectors);
	if (rc) {
		log_s("direct GPT read rc="); log_hex((uint32_t)rc); log_s("; retrying init\n");
		rc = sdcc_init_card();
		if (rc)
			fail(100u + (uint32_t)rc);
		sdcc_setup();
		rc = gpt_find("cache", &info.cache_lba, &info.cache_sectors);
		if (rc)
			fail(110u + (uint32_t)rc);
	}
	if (gpt_find("system", &info.system_lba, &info.system_sectors))
		info.system_lba = info.system_sectors = 0;
	if (gpt_find("userdata", &info.userdata_lba, &info.userdata_sectors))
		info.userdata_lba = info.userdata_sectors = 0;
	log_kv("cache", info.cache_lba); log_kv("cache_n", info.cache_sectors); log_s("\n");
	log_kv("system", info.system_lba); log_kv("system_n", info.system_sectors); log_s("\n");
	log_kv("userdata", info.userdata_lba); log_kv("userdata_n", info.userdata_sectors); log_s("\n");
	if (!info.cache_sectors)
		fail(30);

	/* Read the one-sector payload header from the start of CACHE. */
	if (sdcc_read_single(info.cache_lba, sector_buf))
		fail(31);
	const struct xnu_header *h = (const struct xnu_header *)sector_buf;
	if (!magic_ok(h->magic) || h->version != HDR_VERSION ||
	    h->header_size < 64 || h->payload_offset > info.cache_sectors * 512u ||
	    (h->payload_offset & 511u) || !h->payload_size)
		fail(32);
	uint32_t load_pa = h->load_pa;
	uint32_t payload_size = h->payload_size;
	uint32_t payload_lba = info.cache_lba + (h->payload_offset >> 9);
	uint32_t mem_end = h->phys_base + h->mem_size;
	if (load_pa < h->phys_base || payload_size > mem_end - load_pa ||
	    (load_pa & 3u))
		fail(33);
	if (payload_size > info.cache_sectors * 512u - h->payload_offset)
		fail(34);
	pinfo_dst = h->pinfo_pa;
	log_kv("load_pa", load_pa); log_kv("payload_size", payload_size); log_s("\n");
	log_kv("tramp", h->tramp_pa); log_kv("pinfo", pinfo_dst); log_s("\n");

	/* Copy payload sectors directly into RAM. */
	uint32_t sectors = (payload_size + 511u) >> 9;
	uint32_t done = 0;
	while (done < sectors) {
		uint32_t chunk = sectors - done;
		if (chunk > 128u)
			chunk = 128u;
		uint32_t pa = load_pa + done * 512u;
		rc = sdcc_read_blocks(payload_lba + done, chunk, (void *)(uintptr_t)pa);
		if (rc) {
			log_s("payload read rc="); log_hex((uint32_t)rc);
			log_s(" at sec="); log_hex(done); log_s("\n");
			fail(40u + (uint32_t)rc);
		}
		done += chunk;
	}
	uint32_t crc = crc32_buf((const uint8_t *)(uintptr_t)load_pa, payload_size);
	if (h->payload_crc32 && crc != h->payload_crc32) {
		log_kv("crc", crc); log_kv("want", h->payload_crc32); log_s("\n");
		fail(35);
	}
	log_kv("payload_crc", crc); log_s(" ok\n");
	info.magic = PINFO_MAGIC;
	info.version = 1;
	info.status = 0;
	publish(pinfo_dst);
	(void)log_flush();

	/* Make sure the loader's own RAM writes are visible and XNU starts with
	 * the MMU and caches off. */
	loader_jump(h->tramp_pa);
}
