/*
 * APQ8064 MDP4 framebuffer console for Galaxy S4 (GT-I9505).
 *
 * Allocates a 1080x1920 RGBX8888 framebuffer outside XNU's RAM (jf_fb_pa,
 * patched by mkxnu.py), maps it through ml_io_map and points MDP4 mixer0's
 * RGB1 base pipe + overlayproc0 directout at it. The bootloader has already
 * powered the AMOLED panel and configured the DSI video timing; this only
 * replaces the scanned-out frame. No GPU/iOS IOMobileFramebuffer bridge yet.
 *
 * Compiled into the .drv region by mkxnu.py.
 */
#include <stdint.h>
#include "font.h"

typedef uintptr_t (*ml_io_map_t)(uintptr_t pa, uint32_t size);
#define ml_io_map ((ml_io_map_t)0x800c0bf5)   /* Thumb */

#define MDP4_PA          0x05100000UL
#define MDP4_SIZE        0x00100000u
#define FB_W             1080
#define FB_H             1920
#define FB_STRIDE        (FB_W * 4)
#define FB_BYTES         (FB_STRIDE * FB_H)
#define FB_SCALE         2
#define FB_COLS          (FB_W / (8 * FB_SCALE))
#define FB_ROWS          ((FB_H - 32) / (16 * FB_SCALE + 6))

extern uint32_t jf_fb_pa;
extern int jf_disp_ready;
void jf_putc(char c);

static volatile uint32_t *fb;
static uintptr_t mdp;
static int row, col;

static inline uint32_t rd(uintptr_t a) { return *(volatile uint32_t *)a; }
static inline void wr(uintptr_t a, uint32_t v) { *(volatile uint32_t *)a = v; }
static inline void barrier(void) { __asm__ volatile("dsb sy" ::: "memory"); }

static void fill_rect(int x0, int y0, int w, int h, uint32_t c)
{
    for (int y = y0; y < y0 + h && y < FB_H; y++) {
        volatile uint32_t *p = fb + y * FB_W + x0;
        for (int x = 0; x < w && x0 + x < FB_W; x++)
            p[x] = c;
    }
}

static void clear_screen(void)
{
    for (int i = 0; i < FB_W * FB_H; i++)
        fb[i] = 0;
}

static void draw_char(char c)
{
    if (c == '\n' || col >= FB_COLS) {
        col = 0;
        row++;
        if (row >= FB_ROWS) {
            clear_screen();
            row = 0;
        }
        if (c == '\n')
            return;
    }
    if (c == '\r')
        return;
    if (c < 0x20 || c > 0x7e)
        c = '?';
    const unsigned char *g = font8x16[c - 0x20];
    int x0 = 8 + col * 8 * FB_SCALE;
    int y0 = 8 + row * (16 * FB_SCALE + 6);
    fill_rect(x0, y0, 8 * FB_SCALE, 16 * FB_SCALE, 0);
    for (int gy = 0; gy < 16; gy++) {
        for (int gx = 0; gx < 8; gx++) {
            if (g[gy] & (0x80 >> gx))
                fill_rect(x0 + gx * FB_SCALE, y0 + gy * FB_SCALE,
                          FB_SCALE, FB_SCALE, 0x00ffffffu);
        }
    }
    col++;
}

void jf_disp_putc(char c)
{
    if (!jf_disp_ready || !fb)
        return;
    draw_char(c);
}

void jf_disp_replay(const char *buf, uint32_t len)
{
    if (!jf_disp_ready || !fb)
        return;
    for (uint32_t i = 0; i < len; i++) {
        char c = buf[i];
        if (c == '\0')
            continue;
        draw_char(c);
    }
}

static void mdp_cfg_setup(uint16_t r, uint16_t g, uint16_t b, uint16_t a)
{
    /* RGB1 base pipe at MDP4_RGB_BASE + 0x0 = 0x40000 */
    uintptr_t rgb = mdp + 0x40000;
    wr(rgb + 0x00, ((uint32_t)FB_H << 16) | FB_W);   /* SRC_SIZE */
    wr(rgb + 0x04, 0);                               /* SRC_XY */
    wr(rgb + 0x08, ((uint32_t)FB_H << 16) | FB_W);   /* DST_SIZE */
    wr(rgb + 0x0c, 0);                               /* DST_XY */
    wr(rgb + 0x10, jf_fb_pa);                        /* SRCP0_ADDR */
    wr(rgb + 0x40, FB_STRIDE);                       /* SRC_YSTRIDE1 */
    /* SRC_FORMAT: 4 bpp, tight unpack, 3 count, alpha/r/g/b 8-bit fields */
    uint32_t fmt = (3u << 13) | ((4u - 1u) << 9) |
                   ((uint32_t)a << 6) | ((uint32_t)r << 4) |
                   ((uint32_t)b << 2) | (uint32_t)g | (1u << 17);
    wr(rgb + 0x50, fmt);
    /* unpack pattern: element3<<24 | element2<<16 | element1<<8 | element0 */
    uint32_t pattern = (3u << 24) | (1u << 16) | (0u << 8) | 2u;
    wr(rgb + 0x54, pattern);
    wr(rgb + 0x58, 0);                               /* OP_MODE: no scale/flip */
    wr(rgb + 0x5c, 0x20000000u);                     /* phasex */
    wr(rgb + 0x60, 0x20000000u);                     /* phasey */

    /* overlayproc0 directout at 0x10000 */
    wr(mdp + 0x10008, ((uint32_t)FB_H << 16) | FB_W);
    wr(mdp + 0x1000c, jf_fb_pa);
    wr(mdp + 0x10010, FB_STRIDE);
    wr(mdp + 0x10004, 0x01);                         /* directout */

    /* mixer0 input: base stage (1) for RGB1 (pipe_num 2) */
    wr(mdp + 0x10100, 0x100);
    wr(mdp + 0x18000, 0x11);                         /* flush RGB1 + mixer */
    barrier();
}

void jf_disp_init(void)
{
    if (!jf_fb_pa)
        return;
    if (!mdp) {
        mdp = ml_io_map(MDP4_PA, MDP4_SIZE);
        if (!mdp)
            return;
    }
    fb = (volatile uint32_t *)ml_io_map(jf_fb_pa, FB_BYTES);
    if (!fb)
        return;
    clear_screen();
    row = col = 0;

    /* MDP4 mixer0/RGB1 output: expect RGBX8888 source; a,b,a bits 3 */
    mdp_cfg_setup(3, 3, 3, 3);

    /*
     * Log a few MDP/DSI registers into the RAM console for diagnostics; we
     * deliberately do not reprogram DSI timing or MDP_DISP_INTF_SEL because
     * the bootloader already left the panel scanning its splash frame.
     */
    uint32_t intf = rd(mdp + 0x38);
    uint32_t dsi_en = rd(mdp + 0xE0000);
    jf_disp_ready = 1;
    const char *s = "\nJFLTE: MDP4 console";
    while (*s) jf_putc(*s++);
    (void)intf; (void)dsi_en;
    const char *t = " (MDP4 scanout configured)\n";
    while (*t) jf_putc(*t++);
}
