#ifndef _STREAM_AUX_PROTO_H_
#define _STREAM_AUX_PROTO_H_

#include <stdint.h>

#define STREAM_AUX_MAGIC       0x52533937U /* 'RS97' */

#define STREAM_ENC_RLE16       2U
#define STREAM_ENC_PAL8_RLE    3U

/* 32 KB TCSM1 layout (AUX VA 0xF4000000, Physical 0x132C0000):
 *   0x0000..0x2FFF (12 KB): Firmware .text + .rodata + .data + .bss + stack
 *   0x3000..0x47FF ( 6 KB): CUR_STRIP  (up to 8 rows x 384 px x 2B, or 4 rows x 640 px)
 *   0x4800..0x5FFF ( 6 KB): PREV_STRIP (matching prev[] strip from DDR2)
 *   0x6000..0x7DFF (7.5KB): OUT_STAGE  (encoded stream staging before DMAGP1 flush)
 *   0x7F00..0x7F3F ( 64 B): GP1_DESC   (4-word 2D-DMA descriptor node)
 */
#define STREAM_CUR_OFF         0x3000U
#define STREAM_PREV_OFF        0x4800U
#define STREAM_OUT_OFF         0x6000U
#define STREAM_OUT_STAGE_SZ    0x1C00U /* 7168 bytes (multiple of 4) */
#define STREAM_DESC_OFF        0x7F00U

#define STREAM_TCSM1_VA        0xF4000000U
#define STREAM_TCSM1_PA        0x132C0000U
#define STREAM_SRAM_VA         0x132D0000U

#define STREAM_PAL8_HEADROOM   514U    /* 2 + 256*2 bytes reserved before row payloads */

/* Shared mailbox at start of 12 KB SRAM (0x132D0000).
 * First 4 words follow /proc/jz_aux_stat telemetry convention! */
typedef struct {
    volatile uint32_t magic;        /* +0x00: STREAM_AUX_MAGIC once AUX is alive */
    volatile uint32_t submit;       /* +0x04: Main CPU increments to start a frame job */
    volatile uint32_t done;         /* +0x08: AUX sets done = submit when finished */
    volatile uint32_t jobs;         /* +0x0C: Total frames processed */

    /* Input parameters (set by Main CPU before incrementing submit) */
    volatile uint32_t fb_phys;      /* Physical DDR2 addr of active framebuffer */
    volatile uint32_t fb_stride;    /* Source row stride in bytes (must be 4-byte aligned) */
    volatile uint32_t prev_phys;    /* Physical DDR2 addr of prev[] frame in bg_dma */
    volatile uint32_t out_phys;     /* Physical DDR2 addr of output buffer in bg_dma */
    volatile uint32_t width;        /* Output width in pixels (RGB565, <= 640, even) */
    volatile uint32_t height;       /* Output height in rows (<= 480) */
    volatile uint32_t x_step;       /* 1 or 2 */
    volatile uint32_t y_step;       /* 1 or 2 */
    volatile uint32_t force_kf;     /* 1 = encode all rows, 0 = dirty rows only */
    volatile uint32_t try_pal8;     /* 1 = try ENC_DIRTY_PAL8_RLE, 0 = ENC_DIRTY_RLE16 */
    volatile uint32_t out_cap;      /* Output buffer capacity in bytes */

    /* Output results (set by AUX before done = submit) */
    volatile uint32_t out_offset;   /* Byte offset within out_phys where payload starts */
    volatile uint32_t out_len;      /* Compressed payload length (0 = unchanged) */
    volatile uint32_t out_enc;      /* STREAM_ENC_PAL8_RLE (3) or STREAM_ENC_RLE16 (2) */
    volatile uint32_t dirty_rows;   /* Number of dirty rows encoded */
    volatile uint32_t pal_overflow; /* 1 if >255 colors hit (caller retries RLE16) */
} stream_aux_mb_t;

#endif /* _STREAM_AUX_PROTO_H_ */
