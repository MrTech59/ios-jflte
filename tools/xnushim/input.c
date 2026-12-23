/*
 * APQ8064 / Samsung Galaxy S4 (GT-I9505) input bring-up for the iPhone4,1
 * iOS 9.3.5 XNU shim.
 *
 * Polls hardware keys (PM8921 GPIO via SSBI1 arbiter) and the Synaptics
 * S5000B/RMI4 touchscreen (GSBI3 QUP I2C), and publishes an input mailbox
 * the userspace HID bridge (ExyTouchd) reads through an external method.
 *
 * Everything here is polled from a kernel context (timer hook / external
 * method). No interrupts, no allocations, no libc, no VLAs.
 *
 * HARDWARE STATE: UNVERIFIED on a real S4. PM8921 SSBI timing, GSBI3 QUP
 * clock/pinmux left by LK, touch LDO state, and whether iOS 9 backboardd
 * accepts injected HID events all need device logs. Register offsets below
 * follow NOTES.md research and the MSM QUP/Synaptics sources; treat QUP
 * offsets as assumptions until a probe confirms them.
 */
#include <stdint.h>

typedef uintptr_t (*ml_io_map_t)(uintptr_t pa, uint32_t size);
#define ml_io_map ((ml_io_map_t)0x800c0bf5)   /* Thumb */

/* ---- PM8921 SSBI1 arbiter (PMIC) ---- */
#define PM8921_SSBI1_PA   0x00500000u
#define PM8921_SSBI_SIZE  0x1000u
#define SSBI_CMD_TRANS_DONE (1u << 27)
#define SSBI_CMD_DENIED     (1u << 26)
#define SSBI_READ_CMD(addr)  ((1u << 24) | (((addr) & 0x7fffu) << 8))
#define SSBI_WRITE_CMD(addr, val) ((((addr) & 0x7fffu) << 8) | ((val) & 0xffu))

/* PM8921 IRQ register block (offsets within the PMIC register space). */
#define PM8921_IRQ_BASE   0x1bu
#define PM8921_BLK_SEL    0x1c0u   /* block select */
#define PM8921_BLK_RT     0x1c3u   /* real-time status */

/* Keys: active-low, pulled up. Block = 24+(gpio-1)/8, bit = (gpio-1)%8. */
#define KEY_HOME_BIT      (1u << 5)   /* GPIO30 -> block 27 bit 5 */
#define KEY_VOLUP_BIT     (1u << 2)   /* GPIO35 -> block 28 bit 2 */
#define KEY_VOLDOWN_BIT   (1u << 4)   /* GPIO37 -> block 28 bit 4 */
#define KEY_POWER_BIT     (1u << 3)   /* block 6 bit 3 */
#define KEY_HOME_MASK     KEY_HOME_BIT
#define KEY_VOLUP_MASK    KEY_VOLUP_BIT
#define KEY_VOLDOWN_MASK  KEY_VOLDOWN_BIT
#define KEY_POWER_MASK    KEY_POWER_BIT

/* ---- GSBI3 QUP I2C master (touch) ---- */
#define GSBI3_QUP_PA      0x16280000u
#define GSBI3_QUP_SIZE    0x1000u
#define RMI4_I2C_ADDR     0x20u      /* 7-bit */
#define RMI4_MAX_PAGES    10u        /* pages 0..9 */
#define RMI4_PDT_START    0xe9u
#define RMI4_PDT_END      0x0au
#define RMI4_PDT_ENTRY_LEN 6u

/* QUP register offsets (MSM QUP v1.1.1 family; UNVERIFIED on jflte). */
#define QUP_STATE             0x0004u
#define QUP_IO_MODES          0x000cu
#define QUP_SW_RESET          0x0010u
#define QUP_CONFIG            0x0038u
#define QUP_MX_INPUT_COUNT    0x002cu
#define QUP_MX_OUTPUT_COUNT   0x0030u
#define QUP_I2C_CLK_CTL       0x0044u
#define QUP_I2C_SLAVE_ADDR    0x0048u
#define QUP_I2C_MASTER_STATUS 0x004cu
#define QUP_I2C_ERROR_STATUS  0x0050u
#define QUP_I2C_XFER          0x0054u
#define QUP_I2C_MRX_DATA      0x0058u
#define QUP_I2C_MTX_DATA      0x005cu
#define QUP_I2C_STOP          0x006cu
#define QUP_I2C_STATUS        0x0070u

#define QUP_INPUT_MODE  (1u << 0)
#define QUP_OUTPUT_MODE (1u << 1)
#define QUP_SW_RESET_VAL 1u

/* RMI4 function IDs. */
#define RMI4_F01 0x01u   /* device control */
#define RMI4_F12 0x12u   /* 2D touch */

/* ---- Input mailbox (fixed shim symbol, read by the HID bridge) ---- */
#define JF_INPUT_MAX_TOUCH 10u
#define JF_INPUT_MAGIC 0x4a494e42u   /* "JFIN" */

struct jf_input_touch {
    uint32_t valid;       /* 1 when this slot holds a live finger */
    uint32_t status;      /* raw finger record status byte */
    uint32_t x;           /* panel coords 0..1079 */
    uint32_t y;           /* panel coords 0..1919 */
    uint64_t ts;          /* DGT ticks at poll */
};

struct jf_input_mailbox {
    uint32_t magic;       /* JF_INPUT_MAGIC */
    uint32_t seq;         /* increments on every poll with any change */
    uint64_t ticks;       /* DGT ticks at last poll */
    uint32_t keys;        /* bit0 Home, bit1 Vol+, bit2 Vol-, bit3 Power (1=pressed) */
    uint32_t n_touch;     /* live finger count */
    struct jf_input_touch touch[JF_INPUT_MAX_TOUCH];
};

struct jf_input_mailbox jf_input_mailbox;
static uintptr_t jf_pm_va;
static uintptr_t jf_qup_va;
static uint32_t jf_input_qup_up;
static uint32_t jf_input_qup_ready;   /* RMI4 F01/F12 located + enabled */
static uint32_t jf_input_max_x = 1079u;
static uint32_t jf_input_max_y = 1919u;
static uint32_t jf_input_max_objects = 10u;

/* ---- tiny helpers ---- */
static inline uint32_t rd(uintptr_t a) { return *(volatile uint32_t *)a; }
static inline void wr(uintptr_t a, uint32_t v) { *(volatile uint32_t *)a = v; }
static inline void wr8(uintptr_t a, uint8_t v) { *(volatile uint8_t *)a = v; }
static inline void barrier(void) { __asm__ volatile("dsb" ::: "memory"); }

extern void jf_putc(char c);
static void log_hex_u32(uint32_t v);

static void log_s(const char *s) { while (*s) jf_putc(*s++); }

/* DGT ticks (shared with shim.c's RTC). */
static inline uint64_t input_ticks(void)
{
    extern uintptr_t jf_tmr_va;
    if (!jf_tmr_va)
        return 0;
    return rd(jf_tmr_va + 0x28);
}

/* ---- PM8921 SSBI ---- */

/* Issue one SSBI command word, poll TRANS_DONE, return 0 on success. */
static int ssbi_cmd(uint32_t cmd)
{
    if (!jf_pm_va)
        return -1;
    wr(jf_pm_va + 0, cmd);
    for (uint32_t n = 0; n < 200000u; n++) {
        uint32_t st = rd(jf_pm_va + 4);
        if (st & SSBI_CMD_TRANS_DONE)
            return (st & SSBI_CMD_DENIED) ? -2 : 0;
        barrier();
    }
    return -3; /* timeout */
}

static int ssbi_read(uint16_t addr, uint8_t *val)
{
    uint32_t cmd = SSBI_READ_CMD(addr);
    if (ssbi_cmd(cmd))
        return -1;
    if (!val)
        return -1;
    *val = (uint8_t)rd(jf_pm_va + 4); /* data low 8 bits at status reg per protocol */
    return 0;
}

static int ssbi_write(uint16_t addr, uint8_t val)
{
    uint32_t cmd = SSBI_WRITE_CMD(addr, val);
    return ssbi_cmd(cmd);
}

/* Read one PM8921 register (block select already set by caller). */
static int pm_read_byte(uint16_t reg, uint8_t *val)
{
    return ssbi_read(reg, val);
}

/* ---- keys ---- */

/* Select an IRQ block and return its real-time status byte. */
static int pm_irq_rt_status(uint8_t block, uint8_t *status)
{
    uint8_t v;
    int rc;
    rc = ssbi_write(PM8921_BLK_SEL, block);
    if (rc)
        return rc;
    barrier();
    rc = pm_read_byte(PM8921_BLK_RT, &v);
    if (rc)
        return rc;
    *status = v;
    return 0;
}

/* Map active-low key bits -> pressed=1 mask. */
static uint32_t input_read_keys(void)
{
    uint8_t st27, st28, st6;
    uint32_t keys = 0;

    if (pm_irq_rt_status(27, &st27) == 0) {
        if (!(st27 & KEY_HOME_BIT))
            keys |= KEY_HOME_MASK;
    }
    if (pm_irq_rt_status(28, &st28) == 0) {
        if (!(st28 & KEY_VOLUP_BIT))
            keys |= KEY_VOLUP_MASK;
        if (!(st28 & KEY_VOLDOWN_BIT))
            keys |= KEY_VOLDOWN_MASK;
    }
    if (pm_irq_rt_status(6, &st6) == 0) {
        if (!(st6 & KEY_POWER_BIT))
            keys |= KEY_POWER_MASK;
    }
    return keys;
}

/* ---- QUP I2C ---- */

static void qup_wr(uint32_t off, uint32_t v) { wr(jf_qup_va + off, v); barrier(); }
static uint32_t qup_rd(uint32_t off) { barrier(); return rd(jf_qup_va + off); }

/* Minimal polled I2C: write one register address byte, then read `len` bytes. */
static int qup_read_reg(uint8_t i2c_addr, uint8_t reg, uint8_t *buf, uint32_t len)
{
    uint32_t st;
    int rc;

    if (!jf_input_qup_up)
        return -1;
    /* Abort any pending xfer / clear errors. */
    qup_wr(QUP_I2C_STOP, 1);
    qup_wr(QUP_I2C_SLAVE_ADDR, i2c_addr);
    qup_wr(QUP_MX_OUTPUT_COUNT, 1);
    qup_wr(QUP_MX_INPUT_COUNT, len);
    qup_wr(QUP_IO_MODES, QUP_OUTPUT_MODE | QUP_INPUT_MODE);
    qup_wr(QUP_I2C_XFER, (1u << 0) | (1u << 1)); /* start + stop */

    /* Send register address byte. */
    qup_wr(QUP_I2C_MTX_DATA, reg);
    for (uint32_t n = 0; n < 200000u; n++) {
        st = qup_rd(QUP_I2C_MASTER_STATUS);
        if (!(st & (1u << 0)))   /* TX empty / xfer done (assumed bit) */
            break;
        barrier();
    }

    /* Switch to receive and clock out len bytes. */
    qup_wr(QUP_IO_MODES, QUP_INPUT_MODE);
    qup_wr(QUP_I2C_XFER, (1u << 1)); /* stop */
    for (uint32_t i = 0; i < len; i++) {
        for (uint32_t n = 0; n < 200000u; n++) {
            st = qup_rd(QUP_I2C_MASTER_STATUS);
            if (st & (1u << 1)) {   /* RX data available (assumed bit) */
                buf[i] = (uint8_t)qup_rd(QUP_I2C_MRX_DATA);
                break;
            }
            barrier();
        }
    }
    qup_wr(QUP_I2C_STOP, 1);
    rc = qup_rd(QUP_I2C_ERROR_STATUS);
    return rc ? -4 : 0;
}

static int qup_write_reg(uint8_t i2c_addr, uint8_t reg, uint8_t val)
{
    uint32_t st;
    if (!jf_input_qup_up)
        return -1;
    qup_wr(QUP_I2C_STOP, 1);
    qup_wr(QUP_I2C_SLAVE_ADDR, i2c_addr);
    qup_wr(QUP_MX_OUTPUT_COUNT, 2);
    qup_wr(QUP_MX_INPUT_COUNT, 0);
    qup_wr(QUP_IO_MODES, QUP_OUTPUT_MODE);
    qup_wr(QUP_I2C_XFER, (1u << 0) | (1u << 1));
    qup_wr(QUP_I2C_MTX_DATA, reg);
    qup_wr(QUP_I2C_MTX_DATA, val);
    for (uint32_t n = 0; n < 200000u; n++) {
        st = qup_rd(QUP_I2C_MASTER_STATUS);
        if (!(st & (1u << 0)))
            break;
        barrier();
    }
    qup_wr(QUP_I2C_STOP, 1);
    return qup_rd(QUP_I2C_ERROR_STATUS) ? -4 : 0;
}

/* ---- RMI4 ---- */

struct rmi4_fdt {
    uint8_t query;
    uint8_t cmd;
    uint8_t ctrl;
    uint8_t data;
    uint8_t intr_count;
    uint8_t fn_number;
} __attribute__((packed));

/* Scan RMI4 PDTs across pages 0..9, locate F01 and F12, return their query
 * base offsets. Returns 0 if both found. */
static int rmi4_locate(uint32_t *f01_query, uint32_t *f12_query)
{
    uint8_t page;
    uint8_t buf[RMI4_PDT_ENTRY_LEN];
    int found01 = 0, found12 = 0;

    if (!jf_input_qup_up)
        return -1;

    /* Select data page 0 (PDT base address 0xE9 on page 0). */
    qup_write_reg(RMI4_I2C_ADDR, 0x00, 0x00);
    barrier();

    for (page = 0; page < RMI4_MAX_PAGES && !(found01 && found12); page++) {
        uint32_t off = RMI4_PDT_START;
        uint8_t reg_page = page; /* data select register (assumed 0x00) */
        qup_write_reg(RMI4_I2C_ADDR, reg_page, page);
        barrier();
        while (off >= RMI4_PDT_END) {
            if (qup_read_reg(RMI4_I2C_ADDR, (uint8_t)off, buf, RMI4_PDT_ENTRY_LEN))
                break;
            {
                struct rmi4_fdt *e = (struct rmi4_fdt *)buf;
                if (e->fn_number == RMI4_F01) { *f01_query = off; found01 = 1; }
                if (e->fn_number == RMI4_F12) { *f12_query = off; found12 = 1; }
            }
            if (off == 0)
                break;
            off -= RMI4_PDT_ENTRY_LEN;
        }
    }
    return (found01 && found12) ? 0 : -1;
}

/* Read `len` bytes from an F12 control/data register offset. */
static int rmi4_f12_read(uint32_t f12_query, uint8_t offset, uint8_t *buf, uint32_t len)
{
    uint32_t reg = f12_query + offset;
    return qup_read_reg(RMI4_I2C_ADDR, (uint8_t)(reg & 0xffu), buf, len);
}

/* Enable touch: set F12 ctrl[ctrl+28] |= 0x1F, set F01 ctrl[0] |= 0x80. */
static int rmi4_enable(uint32_t f01_query, uint32_t f12_query)
{
    uint8_t ctrl[4];
    uint8_t b;
    int rc;

    /* query+5 bytes give control presence; query+8 byte0 = data0_is_present. */
    if (rmi4_f12_read(f12_query, 8, &b, 1))
        return -1;
    log_s("JFLTE: RMI4 F12 data0_present=");
    jf_putc('0' + ((b >> 0) & 1u));
    jf_putc('\n');

    /* ctrl8: bytes hold max X (low/high) and max Y (low/high). */
    if (rmi4_f12_read(f12_query, 8, ctrl, 4))
        return -1;
    jf_input_max_x = ctrl[0] | (ctrl[1] << 8);
    jf_input_max_y = ctrl[2] | (ctrl[3] << 8);
    log_s("JFLTE: RMI4 max X=");
    log_hex_u32(jf_input_max_x);
    log_s(" max Y=");
    log_hex_u32(jf_input_max_y);
    jf_putc('\n');

    /* ctrl23 byte1 = max reported objects. */
    if (rmi4_f12_read(f12_query, 23, ctrl, 2))
        return -1;
    jf_input_max_objects = ctrl[1] ? ctrl[1] : JF_INPUT_MAX_TOUCH;
    if (jf_input_max_objects > JF_INPUT_MAX_TOUCH)
        jf_input_max_objects = JF_INPUT_MAX_TOUCH;
    log_s("JFLTE: RMI4 max objects=");
    jf_putc('0' + jf_input_max_objects);
    jf_putc('\n');

    /* Enable control offset + ctrl28: write 0x1F to ctrl[ctrl28]. */
    rc = rmi4_f12_read(f12_query, 5, ctrl, 1);
    if (rc)
        return rc;
    {
        uint32_t ctrl_off = ctrl[0];
        if (qup_write_reg(RMI4_I2C_ADDR, (uint8_t)((f12_query + ctrl_off + 28) & 0xffu), 0x1fu))
            return -1;
    }
    /* Set F01 ctrl bit 0x80 (device control enable). */
    if (qup_write_reg(RMI4_I2C_ADDR, (uint8_t)((f01_query + 0) & 0xffu), 0x80u))
        return -1;
    return 0;
}

static void log_hex_u32(uint32_t v)
{
    static const char d[] = "0123456789abcdef";
    for (int i = 28; i >= 0; i -= 4)
        jf_putc(d[(v >> i) & 0xf]);
}

/* Poll one 5-byte finger record {status, x_lsb, x_msb, y_lsb, y_msb}. */
static int rmi4_read_finger(uint32_t f12_query, uint32_t data0_offset,
                            uint32_t idx, struct jf_input_touch *t)
{
    uint8_t rec[5];
    uint32_t reg = f12_query + data0_offset + idx * 5u;
    if (qup_read_reg(RMI4_I2C_ADDR, (uint8_t)(reg & 0xffu), rec, 5))
        return -1;
    t->status = rec[0];
    t->x = rec[1] | (rec[2] << 8);
    t->y = rec[3] | (rec[4] << 8);
    t->valid = 1;
    t->ts = input_ticks();
    return 0;
}

static void input_poll_touch(void)
{
    static uint32_t f01_query, f12_query;
    static uint32_t data0_offset;
    static uint32_t located;
    uint8_t ctrl[4];
    uint32_t i;

    if (!jf_input_qup_up)
        return;

    if (!located) {
        if (rmi4_locate(&f01_query, &f12_query) != 0) {
            log_s("JFLTE: RMI4 F01/F12 not found\n");
            return;
        }
        if (rmi4_enable(f01_query, f12_query) != 0) {
            log_s("JFLTE: RMI4 enable failed\n");
            return;
        }
        /* query+8: byte0 data0_is_present; data0 offset = ctrl[5] (control presence). */
        rmi4_f12_read(f12_query, 5, ctrl, 1);
        data0_offset = ctrl[0];
        located = 1;
        jf_input_qup_ready = 1;
        log_s("JFLTE: RMI4 touch enabled\n");
    }

    /* Determine finger count from data0 status byte (object count bits). */
    uint8_t data0;
    if (rmi4_f12_read(f12_query, data0_offset, &data0, 1))
        return;
    /* Low bits report number of objects (assumed; Synaptics encoding varies). */
    uint32_t n = data0 & 0xfu;
    if (n > jf_input_max_objects)
        n = jf_input_max_objects;
    if (n > JF_INPUT_MAX_TOUCH)
        n = JF_INPUT_MAX_TOUCH;

    jf_input_mailbox.n_touch = n;
    for (i = 0; i < n; i++) {
        rmi4_read_finger(f12_query, data0_offset + 1, i, &jf_input_mailbox.touch[i]);
        /* Clamp to panel max. */
        if (jf_input_mailbox.touch[i].x > jf_input_max_x)
            jf_input_mailbox.touch[i].x = jf_input_max_x;
        if (jf_input_mailbox.touch[i].y > jf_input_max_y)
            jf_input_mailbox.touch[i].y = jf_input_max_y;
    }
    for (i = n; i < JF_INPUT_MAX_TOUCH; i++)
        jf_input_mailbox.touch[i].valid = 0;
}

/* ---- public ---- */

/* Call from a kernel context (timer hook or external method) at a fixed poll
 * interval. Reads keys + touch, updates the mailbox, logs changes. */
void jf_input_poll(void)
{
    uint32_t keys = input_read_keys();
    uint32_t changed = keys ^ jf_input_mailbox.keys;
    int touch_changed = 0;

    if (changed) {
        jf_input_mailbox.keys = keys;
        log_s("JFLTE: keys=");
        log_hex_u32(keys);
        jf_putc('\n');
    }

    input_poll_touch();
    if (jf_input_mailbox.n_touch)
        touch_changed = 1;

    if (changed || touch_changed) {
        jf_input_mailbox.seq++;
        jf_input_mailbox.ticks = input_ticks();
    }
}

/* One-time init: map PM8921 SSBI1 and GSBI3 QUP. Call from shim timer_init
 * context (or early boot). Does not enable PMIC LDOs (unverified). */
void jf_input_init(void)
{
    jf_input_mailbox.magic = JF_INPUT_MAGIC;
    jf_input_mailbox.seq = 0;
    jf_input_mailbox.ticks = 0;
    jf_input_mailbox.keys = 0;
    jf_input_mailbox.n_touch = 0;
    for (uint32_t i = 0; i < JF_INPUT_MAX_TOUCH; i++)
        jf_input_mailbox.touch[i].valid = 0;

    jf_pm_va = ml_io_map(PM8921_SSBI1_PA, PM8921_SSBI_SIZE);
    if (jf_pm_va)
        log_s("JFLTE: input: PM8921 SSBI1 mapped\n");
    else
        log_s("JFLTE: input: PM8921 SSBI1 map FAILED\n");

    jf_qup_va = ml_io_map(GSBI3_QUP_PA, GSBI3_QUP_SIZE);
    if (jf_qup_va) {
        jf_input_qup_up = 1;
        qup_wr(QUP_SW_RESET, QUP_SW_RESET_VAL);
        barrier();
        qup_wr(QUP_CONFIG, 0);
        qup_wr(QUP_IO_MODES, 0);
        log_s("JFLTE: input: GSBI3 QUP mapped\n");
    } else {
        log_s("JFLTE: input: GSBI3 QUP map FAILED\n");
    }
}
