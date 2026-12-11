/*
 * stream_aux_fw.c — JZ4760B 330 MHz AUX + DMAGP1 Live USB Video Capture Coprocessor
 *
 * Runs bare-metal from 0xF4000000 (1-cycle TCSM1 SRAM):
 *   1. Pulls framebuffer strips directly from DDR2 (IPU_Y_ADDR / fb0) at ~350 MB/s via DMAGP1
 *   2. Pulls matching prev[] strip from DDR2 via DMAGP1, diffs 32-bit words in 1-cycle TCSM1
 *   3. Encodes dirty rows as lossless ENC_DIRTY_PAL8_RLE (8-bit palette RLE, 1B/px!) or ENC_DIRTY_RLE16
 *   4. Pushes updated prev[] strip + compressed output packet back to DDR2 via DMAGP1
 *
 * Strictly obeys JZ4760B DMAGP1 bus safety rules:
 *   - NEVER writes 0x2 to GP_DCS
 *   - ALWAYS polls (GP_DCS & 0x4) before starting and after dummy read of GP_DHA
 */
#include <stdint.h>
#include "stream_aux_proto.h"

#define DMAGP1_DHA  (*(volatile uint32_t *)0x13220000U)
#define DMAGP1_DCS  (*(volatile uint32_t *)0x13220004U)

#define GP_STRD(tst, frm, tdt) \
    ((((uint32_t)(tst) & 0x3FFFU) << 16) | (((uint32_t)(frm) & 3U) << 14) | ((uint32_t)(tdt) & 0x3FFFU))
#define GP_UNIT(ul, trn, num) \
    ((((uint32_t)(ul) & 1U) << 31) | (((uint32_t)(trn) & 0x7FFFU) << 16) | ((uint32_t)(num) & 0xFFFFU))

#define CUR_VA      ((uint8_t  *)(STREAM_TCSM1_VA + STREAM_CUR_OFF))
#define CUR_PA      (STREAM_TCSM1_PA + STREAM_CUR_OFF)
#define PREV_VA     ((uint8_t  *)(STREAM_TCSM1_VA + STREAM_PREV_OFF))
#define PREV_PA     (STREAM_TCSM1_PA + STREAM_PREV_OFF)
#define OUT_VA      ((uint8_t  *)(STREAM_TCSM1_VA + STREAM_OUT_OFF))
#define OUT_PA      (STREAM_TCSM1_PA + STREAM_OUT_OFF)
#define DESC_VA     ((volatile uint32_t *)(STREAM_TCSM1_VA + STREAM_DESC_OFF))
#define DESC_PA     (STREAM_TCSM1_PA + STREAM_DESC_OFF)

static inline void gp1_xfer_2d(uint32_t src_pa, uint32_t dst_pa,
                               uint32_t src_strd, uint32_t dst_strd,
                               uint32_t row_bytes, uint32_t total_bytes)
{
    if (total_bytes == 0) return;
    while (!(DMAGP1_DCS & 4U)) {}
    DESC_VA[0] = src_pa;
    DESC_VA[1] = dst_pa;
    DESC_VA[2] = GP_STRD(src_strd, 0U, dst_strd);
    DESC_VA[3] = GP_UNIT(1U, row_bytes, total_bytes);
    DMAGP1_DHA = DESC_PA;
    DMAGP1_DCS = 1U;
    (void)DMAGP1_DHA; /* mandatory read barrier before polling ENDF */
    while (!(DMAGP1_DCS & 4U)) {}
}

/* 512-entry open-addressed direct-mapped RGB565 -> 8-bit palette map (2.5 KB in TCSM1 .bss) */
static uint16_t g_hkey[512];
static uint16_t g_hgen[512];
static uint8_t  g_hval[512];
static uint16_t g_cur_gen;
static uint16_t g_pal[256];
static uint32_t g_pal_count;
static uint8_t  g_pal_row[640];

static inline void pal_reset(void)
{
    g_cur_gen++;
    if (g_cur_gen == 0) {
        for (int i = 0; i < 512; i++) g_hgen[i] = 0;
        g_cur_gen = 1;
    }
    g_pal_count = 0;
}

static int pal_map_row(const uint16_t *src, uint32_t w, uint8_t *dst)
{
    uint16_t cg = g_cur_gen;
    uint16_t last_px = 0;
    uint8_t  last_idx = 0;
    int have_last = 0;

    for (uint32_t x = 0; x < w; x++) {
        uint16_t px = src[x];
        if (have_last && px == last_px) {
            dst[x] = last_idx;
            continue;
        }
        uint32_t h = ((uint32_t)px ^ ((uint32_t)px >> 7)) & 511U;
        uint8_t idx;
        for (;;) {
            if (g_hgen[h] != cg) {
                if (g_pal_count >= 255U) return -1;
                idx = (uint8_t)g_pal_count;
                g_pal[g_pal_count++] = px;
                g_hkey[h] = px;
                g_hval[h] = idx;
                g_hgen[h] = cg;
                break;
            }
            if (g_hkey[h] == px) {
                idx = g_hval[h];
                break;
            }
            h = (h + 1U) & 511U;
        }
        dst[x] = idx;
        last_px = px;
        last_idx = idx;
        have_last = 1;
    }
    return 0;
}

static uint32_t rle8_encode(const uint8_t *src, uint32_t w, uint8_t *dst, uint32_t max_out)
{
    uint32_t out = 0;
    uint32_t i = 0;
    while (i < w) {
        uint8_t px = src[i];
        uint32_t run = 1;
        while (i + run < w && run < 129U && src[i + run] == px) run++;
        if (run >= 3U) {
            if (out + 2U > max_out) return 0;
            dst[out++] = (uint8_t)(0x80U | (run - 2U));
            dst[out++] = px;
            i += run;
        } else {
            uint32_t lit_start = i;
            i += run;
            uint32_t lit = run;
            while (i < w && lit < 128U) {
                uint8_t c = src[i];
                if (i + 2U < w && c == src[i + 1U] && c == src[i + 2U]) break;
                i++;
                lit++;
            }
            if (out + 1U + lit > max_out) return 0;
            dst[out++] = (uint8_t)(lit - 1U);
            for (uint32_t k = 0; k < lit; k++) dst[out++] = src[lit_start + k];
        }
    }
    return out;
}

static uint32_t rle16_encode(const uint16_t *src, uint32_t w, uint8_t *dst, uint32_t max_out)
{
    uint32_t out = 0;
    uint32_t i = 0;
    while (i < w) {
        uint16_t px = src[i];
        uint32_t run = 1;
        while (i + run < w && run < 129U && src[i + run] == px) run++;
        if (run >= 3U) {
            if (out + 3U > max_out) return 0;
            dst[out++] = (uint8_t)(0x80U | (run - 2U));
            dst[out++] = (uint8_t)(px & 0xFFU);
            dst[out++] = (uint8_t)(px >> 8);
            i += run;
        } else {
            uint32_t lit_start = i;
            i += run;
            uint32_t lit = run;
            while (i < w && lit < 128U) {
                uint16_t c = src[i];
                if (i + 2U < w && c == src[i + 1U] && c == src[i + 2U]) break;
                i++;
                lit++;
            }
            uint32_t need = 1U + lit * 2U;
            if (out + need > max_out) return 0;
            dst[out++] = (uint8_t)(lit - 1U);
            for (uint32_t k = 0; k < lit; k++) {
                uint16_t v = src[lit_start + k];
                dst[out++] = (uint8_t)(v & 0xFFU);
                dst[out++] = (uint8_t)(v >> 8);
            }
        }
    }
    return out;
}

/* Buffered DMAGP1 output writer: accumulates in 1-cycle TCSM1 OUT_VA and flushes 4B-aligned chunks */
typedef struct {
    uint32_t dst_base_pa;
    uint32_t dst_written;
    uint32_t dst_cap;
    uint32_t stg_len;
    int      overflow;
} out_writer_t;

static void ow_init(out_writer_t *ow, uint32_t dst_pa, uint32_t cap)
{
    ow->dst_base_pa = dst_pa;
    ow->dst_written = 0;
    ow->dst_cap     = cap;
    ow->stg_len     = 0;
    ow->overflow    = 0;
}

static void ow_flush_aligned(out_writer_t *ow)
{
    uint32_t aligned = ow->stg_len & ~3U;
    if (aligned == 0) return;
    if (ow->dst_written + aligned > ow->dst_cap) {
        ow->overflow = 1;
        ow->stg_len = 0;
        return;
    }
    gp1_xfer_2d(OUT_PA, ow->dst_base_pa + ow->dst_written,
                aligned, aligned, aligned, aligned);
    ow->dst_written += aligned;
    uint32_t rem = ow->stg_len - aligned;
    for (uint32_t i = 0; i < rem; i++) OUT_VA[i] = OUT_VA[aligned + i];
    ow->stg_len = rem;
}

static void ow_flush_final(out_writer_t *ow)
{
    if (ow->stg_len == 0) return;
    uint32_t padded = (ow->stg_len + 3U) & ~3U;
    while (ow->stg_len < padded) OUT_VA[ow->stg_len++] = 0;
    if (ow->dst_written + padded <= ow->dst_cap) {
        gp1_xfer_2d(OUT_PA, ow->dst_base_pa + ow->dst_written,
                    padded, padded, padded, padded);
    } else {
        ow->overflow = 1;
    }
    /* Note: caller tracks exact byte total separately from padded DMA length */
    ow->stg_len = 0;
}

static uint32_t ow_total_bytes(const out_writer_t *ow)
{
    return ow->dst_written + ow->stg_len;
}

static void process_frame(stream_aux_mb_t *mb)
{
    uint32_t fb_phys   = mb->fb_phys;
    uint32_t fb_stride = mb->fb_stride;
    uint32_t prev_phys = mb->prev_phys;
    uint32_t out_phys  = mb->out_phys;
    uint32_t w         = mb->width;
    uint32_t h         = mb->height;
    uint32_t x_step    = mb->x_step;
    uint32_t y_step    = mb->y_step;
    uint32_t force_kf  = mb->force_kf;
    uint32_t try_pal8  = mb->try_pal8;
    uint32_t out_cap   = mb->out_cap;

    uint32_t row_bytes = w * 2U;
    uint32_t src_row_bytes = (x_step == 2U) ? (w * 4U) : row_bytes;
    uint32_t src_step_stride = fb_stride * y_step;

    /* Max rows that fit in 6 KB CUR_VA (and 6 KB PREV_VA) */
    uint32_t strip_rows = 6144U / src_row_bytes;
    if (strip_rows > 8U) strip_rows = 8U;
    if (strip_rows == 0U) strip_rows = 1U;

    /* Reserve 516 bytes (4-byte aligned!) before row payload when trying PAL8 */
    const uint32_t pal_reserve = 516U;
    out_writer_t ow;
    if (try_pal8) {
        pal_reset();
        ow_init(&ow, out_phys + pal_reserve, (out_cap > pal_reserve) ? (out_cap - pal_reserve) : 0);
    } else {
        ow_init(&ow, out_phys, out_cap);
    }

    uint32_t dirty_rows = 0;
    uint32_t pal_ovf = 0;
    uint32_t exact_rows_bytes = 0;

    for (uint32_t y0 = 0; y0 < h; y0 += strip_rows) {
        uint32_t rows = h - y0;
        if (rows > strip_rows) rows = strip_rows;

        /* 1. Pull current strip from DDR2 framebuffer (2D strided DMAGP1 skips y_step rows in HW!) */
        uint32_t src_pa = fb_phys + (y0 * y_step) * fb_stride;
        gp1_xfer_2d(src_pa, CUR_PA, src_step_stride, src_row_bytes,
                    src_row_bytes, src_row_bytes * rows);

        /* Compact 2x horizontally in-place inside 1-cycle TCSM1 if x_step == 2 */
        if (x_step == 2U) {
            for (uint32_t r = 0; r < rows; r++) {
                const uint16_t *s16 = (const uint16_t *)(CUR_VA + r * src_row_bytes);
                uint16_t *d16 = (uint16_t *)(CUR_VA + r * row_bytes);
                for (uint32_t x = 0; x < w; x++) d16[x] = s16[x * 2U];
            }
        }

        /* 2. Pull matching prev[] strip from DDR2 (unless keyframe) */
        uint32_t prv_pa = prev_phys + y0 * row_bytes;
        if (!force_kf) {
            gp1_xfer_2d(prv_pa, PREV_PA, row_bytes, row_bytes,
                        row_bytes, row_bytes * rows);
        }

        int strip_changed = 0;
        uint32_t words_per_row = row_bytes >> 2;

        for (uint32_t r = 0; r < rows; r++) {
            uint32_t y = y0 + r;
            uint32_t *c32 = (uint32_t *)(CUR_VA  + r * row_bytes);
            uint32_t *p32 = (uint32_t *)(PREV_VA + r * row_bytes);
            int dirty = (int)force_kf;

            if (!dirty) {
                for (uint32_t wi = 0; wi < words_per_row; wi++) {
                    if (c32[wi] != p32[wi]) {
                        dirty = 1;
                        break;
                    }
                }
            }
            if (!dirty) continue;

            strip_changed = 1;
            dirty_rows++;

            /* Ensure enough headroom in OUT_VA staging buffer before encoding this row */
            if (ow.stg_len + 4U + row_bytes > STREAM_OUT_STAGE_SZ) {
                ow_flush_aligned(&ow);
            }

            uint8_t *p = OUT_VA + ow.stg_len;
            const uint16_t *row16 = (const uint16_t *)c32;

            if (try_pal8) {
                if (pal_map_row(row16, w, g_pal_row) < 0) {
                    pal_ovf = 1;
                    break;
                }
                uint32_t rlen = rle8_encode(g_pal_row, w, p + 4U, (w * 9U) / 10U);
                p[0] = (uint8_t)(y & 0xFFU);
                p[1] = (uint8_t)(y >> 8);
                if (rlen > 0U) {
                    p[2] = (uint8_t)(rlen & 0xFFU);
                    p[3] = (uint8_t)((rlen >> 8) & 0x7FU);
                    ow.stg_len += 4U + rlen;
                } else {
                    uint16_t lf = (uint16_t)(0x8000U | w);
                    p[2] = (uint8_t)(lf & 0xFFU);
                    p[3] = (uint8_t)(lf >> 8);
                    for (uint32_t x = 0; x < w; x++) p[4U + x] = g_pal_row[x];
                    ow.stg_len += 4U + w;
                }
            } else {
                uint32_t rlen = rle16_encode(row16, w, p + 4U, (row_bytes * 9U) / 10U);
                p[0] = (uint8_t)(y & 0xFFU);
                p[1] = (uint8_t)(y >> 8);
                if (rlen > 0U) {
                    p[2] = (uint8_t)(rlen & 0xFFU);
                    p[3] = (uint8_t)((rlen >> 8) & 0x7FU);
                    ow.stg_len += 4U + rlen;
                } else {
                    uint16_t lf = (uint16_t)(0x8000U | row_bytes);
                    p[2] = (uint8_t)(lf & 0xFFU);
                    p[3] = (uint8_t)(lf >> 8);
                    const uint8_t *rb = (const uint8_t *)row16;
                    for (uint32_t bi = 0; bi < row_bytes; bi++) p[4U + bi] = rb[bi];
                    ow.stg_len += 4U + row_bytes;
                }
            }
        }

        if (pal_ovf) break;

        /* 3. Push updated CUR_VA back into prev_phys if any row in this strip changed */
        if (strip_changed) {
            gp1_xfer_2d(CUR_PA, prv_pa, row_bytes, row_bytes,
                        row_bytes, row_bytes * rows);
        }
    }

    if (pal_ovf) {
        mb->pal_overflow = 1U;
        mb->out_offset   = 0U;
        mb->out_len      = 0U;
        mb->out_enc      = STREAM_ENC_RLE16;
        mb->dirty_rows   = 0U;
        return;
    }

    exact_rows_bytes = ow_total_bytes(&ow);
    ow_flush_final(&ow);

    if (dirty_rows == 0U || ow.overflow) {
        mb->pal_overflow = 0U;
        mb->out_offset   = 0U;
        mb->out_len      = 0U;
        mb->out_enc      = try_pal8 ? STREAM_ENC_PAL8_RLE : STREAM_ENC_RLE16;
        mb->dirty_rows   = 0U;
        return;
    }

    if (try_pal8) {
        /* Write [u16 ncolors][u16 pal[ncolors]] directly before out_phys + pal_reserve! */
        uint32_t pal_bytes = 2U + g_pal_count * 2U;
        uint32_t pal_off = pal_reserve - pal_bytes;
        /* DMAGP1 requires 4-byte aligned destination; if pal_off is 2 mod 4, pad 2 leading bytes */
        uint32_t dma_off = pal_off & ~3U;
        uint32_t lead = pal_off - dma_off; /* 0 or 2 */
        uint8_t *hdr = OUT_VA;
        if (lead == 2U) {
            hdr[0] = 0; hdr[1] = 0;
        }
        hdr[lead + 0U] = (uint8_t)(g_pal_count & 0xFFU);
        hdr[lead + 1U] = (uint8_t)((g_pal_count >> 8) & 0xFFU);
        for (uint32_t i = 0; i < g_pal_count; i++) {
            uint16_t c = g_pal[i];
            hdr[lead + 2U + i * 2U] = (uint8_t)(c & 0xFFU);
            hdr[lead + 3U + i * 2U] = (uint8_t)(c >> 8);
        }
        uint32_t dma_len = lead + pal_bytes; /* always exact multiple of 4 since pal_reserve=516! */
        gp1_xfer_2d(OUT_PA, out_phys + dma_off, dma_len, dma_len, dma_len, dma_len);

        mb->pal_overflow = 0U;
        mb->out_offset   = pal_off;
        mb->out_len      = pal_bytes + exact_rows_bytes;
        mb->out_enc      = STREAM_ENC_PAL8_RLE;
        mb->dirty_rows   = dirty_rows;
    } else {
        mb->pal_overflow = 0U;
        mb->out_offset   = 0U;
        mb->out_len      = exact_rows_bytes;
        mb->out_enc      = STREAM_ENC_RLE16;
        mb->dirty_rows   = dirty_rows;
    }
}

void aux_main(void)
{
    stream_aux_mb_t *mb = (stream_aux_mb_t *)STREAM_SRAM_VA;

    mb->submit = 0U;
    mb->done   = 0U;
    mb->jobs   = 0U;
    g_cur_gen  = 0U;
    for (int i = 0; i < 512; i++) g_hgen[i] = 0;

    __asm__ __volatile__("sync" ::: "memory");
    mb->magic = STREAM_AUX_MAGIC;

    for (;;) {
        uint32_t sub = mb->submit;
        if (sub != mb->done) {
            process_frame(mb);
            mb->jobs++;
            __asm__ __volatile__("sync" ::: "memory");
            mb->done = sub;
        }
    }
}
