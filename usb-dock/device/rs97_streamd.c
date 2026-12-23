/*
 * rs97_streamd.c v4 — Unified USB Video Streamer (:9700) + Zero-Bloat HTTP Web Portal (:80)
 * for RS-97 Plus (JZ4760B, RetroFW 2.3+)
 *
 * Uses 0.0% CPU while idle (single poll() sleeping on :9700 and :80).
 * Native stream (:9700): low-latency RLE16 dirty-row stream + 5ms 'b' backlight toggle.
 * Web portal (:80):
 *   GET  /                              -> /home/retrofw/share/dock/index.html
 *   GET  /api/status                    -> JSON live telemetry (clock, battery, mem, aux, gc200)
 *   POST /api/backlight                 -> toggle LCD backlight (0 <-> saved)
 *   GET  /api/stream?fps=60&down=1      -> binary RS97 RLE16 live video stream for <canvas>
 *   GET  /api/ls?path=/media/RETROFW    -> JSON directory listing
 *   GET  /api/file?path=...             -> stream file download
 *   POST /api/upload?path=...           -> stream raw binary upload directly to SD
 *   POST /api/mkdir?path=...            -> create directory (under /media/ or /home/retrofw/)
 *   POST /api/rm?path=...               -> delete file/empty dir (under /media/ or /home/retrofw/)
 *   GET  /download/<file>               -> download companion dock packages from /home/retrofw/share/dock/
 */

#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <linux/soundcard.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "aux/jz_aux_uapi.h"
#include "aux/stream_aux_proto.h"
#include "aux/stream_aux_fw.h"

#define STREAM_PORT       9700
#define AUDIO_PORT        9702
#define HTTP_PORT         80
#define DOCK_SHARE_DIR      "/home/retrofw/share/dock"
#define DOCK_SYS_DIR        "/usr/share/retrofw-plus/dock"
#define STUDIO_SHARE_DIR    "/media/RETROFW/apps/ereader-studio"
#define EREADER_STUDIO_DIR  "/media/RETROFW/.ereader-plus/studio"

static int resolve_dock_file(const char *name, char *out, size_t out_sz) {
    snprintf(out, out_sz, "%s/%s", DOCK_SHARE_DIR, name);
    if (access(out, R_OK) == 0) return 0;
    snprintf(out, out_sz, "%s/%s", DOCK_SYS_DIR, name);
    if (access(out, R_OK) == 0) return 0;
    return -1;
}

#define FRAME_MAGIC       0x37395352U /* 'R','S','9','7' LE */
#define AUDIO_MAGIC       0x41373952U /* 'R','9','7','A' LE */
#define AUDIO_FLAG_MUTED  (1U << 0)
#define ENC_FULL_RAW        0
#define ENC_DIRTY_RAW       1
#define ENC_DIRTY_RLE16     2
#define ENC_DIRTY_PAL8_RLE  3
#define FMT_RGB565          1
#define FMT_XRGB8888        2

#define FLAG_IPU_SRC      (1U << 0)
#define FLAG_BL_OFF       (1U << 1)
#define FLAG_DOWNSCALED   (1U << 2)
#define FLAG_AUX_ENC      (1U << 3)

#define LCD_PHYS_BASE     0x13050000UL
#define IPU_PHYS_BASE     0x13080000UL
#define DMAC_PHYS_BASE    0x13420000UL
#define AIC_PHYS_BASE     0x10020000UL
#define MMIO_MAP_SIZE     0x1000UL

#define DMAC_CH6_OFF      0x100U
#define AIC_CR_OFF        0x04U
#define ICDC_RGADW_OFF    0xA4U
#define ICDC_RGDATA_OFF   0xA8U

#define LCD_OSDCTRL_OFF   0x104
#define LCD_OSDCTRL_IPU   (1U << 15)

#define IPU_CTRL_OFF      0x00
#define IPU_D_FMT_OFF     0x08
#define IPU_Y_ADDR_OFF    0x0C
#define IPU_IN_FM_GS_OFF  0x18
#define IPU_Y_STRIDE_OFF  0x1C

#define IPU_CTRL_CE       (1U << 0)
#define IPU_CTRL_RUN      (1U << 1)
#define IPU_CTRL_CSC_EN   (1U << 4)
#define IPU_CTRL_SPAGE    (1U << 12)

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint16_t width;
    uint16_t height;
    uint8_t  fmt;
    uint8_t  encoding;
    uint16_t flags;
    uint32_t payload_len;
} rs97_frame_hdr_t;

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint32_t rate;
    uint8_t  channels;
    uint8_t  flags;
    uint16_t reserved;
    uint32_t payload_len;
} rs97_audio_hdr_t;

static volatile sig_atomic_t g_stop = 0;
static pthread_mutex_t g_bl_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_mute_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_cap_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_bl_off = 0;
static int g_saved_bl = 50;
static int g_spk_muted = 0;
static int g_saved_vol = 0x5050;

static void on_sig(int sig) {
    (void)sig;
    g_stop = 1;
}

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000);
}

static int read_small_file(const char *path, char *buf, size_t sz) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, sz - 1);
    close(fd);
    if (n <= 0) return -1;
    buf[n] = '\0';
    return (int)n;
}

static int read_backlight(void) {
    char buf[32];
    if (read_small_file("/proc/jz/backlight", buf, sizeof(buf)) < 0) return -1;
    return atoi(buf);
}

static void write_backlight(int val) {
    if (val < 0) return;
    int fd = open("/proc/jz/backlight", O_WRONLY);
    if (fd < 0) return;
    char buf[16];
    int len = snprintf(buf, sizeof(buf), "%d\n", val);
    if (len > 0) (void)write(fd, buf, (size_t)len);
    close(fd);
}

static int toggle_backlight_global(void) {
    pthread_mutex_lock(&g_bl_lock);
    if (!g_bl_off) {
        int cur = read_backlight();
        if (cur > 0) g_saved_bl = cur;
        write_backlight(0);
        g_bl_off = 1;
    } else {
        write_backlight(g_saved_bl > 0 ? g_saved_bl : 50);
        g_bl_off = 0;
    }
    int st = g_bl_off;
    pthread_mutex_unlock(&g_bl_lock);
    return st;
}

/* mode: -1 = toggle, 0 = unmute (restore saved volume), 1 = mute handheld speaker */
static int set_speaker_mute_global(int mode) {
    pthread_mutex_lock(&g_mute_lock);
    int want = (mode < 0) ? (!g_spk_muted) : (mode ? 1 : 0);
    int mfd = open("/dev/mixer", O_RDWR);
    if (mfd >= 0) {
        if (want && !g_spk_muted) {
            int cur = 0;
            if (ioctl(mfd, SOUND_MIXER_READ_VOLUME, &cur) == 0 && (cur & 0xFF) > 0) {
                g_saved_vol = cur;
            }
            int zero = 0;
            (void)ioctl(mfd, SOUND_MIXER_WRITE_VOLUME, &zero);
            g_spk_muted = 1;
        } else if (!want && g_spk_muted) {
            int vol = ((g_saved_vol & 0xFF) > 0) ? g_saved_vol : 0x5050;
            (void)ioctl(mfd, SOUND_MIXER_WRITE_VOLUME, &vol);
            g_spk_muted = 0;
        }
        close(mfd);
    }
    int st = g_spk_muted;
    pthread_mutex_unlock(&g_mute_lock);
    return st;
}

static int send_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    while (len > 0 && !g_stop) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        p += (size_t)n;
        len -= (size_t)n;
    }
    return len == 0 ? 0 : -1;
}

/* Single-pass 32-bit word diff & in-place update: reads uncached FB0/IPU exactly once! */
static inline int diff_and_copy_row_u32(uint8_t *dst_prev, const uint8_t *src, size_t nbytes) {
    uint32_t *dp = (uint32_t *)dst_prev;
    const uint32_t *sp = (const uint32_t *)src;
    size_t words = nbytes >> 2;
    int changed = 0;
    for (size_t i = 0; i < words; i++) {
        uint32_t v = sp[i];
        if (dp[i] != v) {
            dp[i] = v;
            changed = 1;
        }
    }
    if (nbytes & 3U) {
        size_t off = words << 2;
        for (size_t i = off; i < nbytes; i++) {
            uint8_t b = src[i];
            if (dst_prev[i] != b) {
                dst_prev[i] = b;
                changed = 1;
            }
        }
    }
    return changed;
}

static inline int row_diff_u32(const uint8_t *a, const uint8_t *b, size_t nbytes) {
    const uint32_t *pa = (const uint32_t *)a;
    const uint32_t *pb = (const uint32_t *)b;
    size_t words = nbytes >> 2;
    for (size_t i = 0; i < words; i++) {
        if (pa[i] != pb[i]) return 1;
    }
    if (nbytes & 3U) {
        size_t off = words << 2;
        for (size_t i = off; i < nbytes; i++) {
            if (a[i] != b[i]) return 1;
        }
    }
    return 0;
}

static size_t rle16_encode_row(const uint16_t *src, uint16_t w, uint8_t *dst, size_t max_out) {
    size_t out = 0;
    uint16_t i = 0;
    while (i < w) {
        uint16_t px = src[i];
        uint16_t run = 1;
        while (i + run < w && run < 129 && src[i + run] == px) run++;
        if (run >= 3) {
            if (out + 3 > max_out) return 0;
            dst[out++] = (uint8_t)(0x80U | (run - 2U));
            dst[out++] = (uint8_t)(px & 0xFFU);
            dst[out++] = (uint8_t)(px >> 8);
            i += run;
        } else {
            uint16_t lit_start = i;
            i += run;
            uint16_t lit = run;
            while (i < w && lit < 128) {
                uint16_t c = src[i];
                if (i + 2 < w && c == src[i + 1] && c == src[i + 2]) break;
                i++;
                lit++;
            }
            size_t need = 1 + (size_t)lit * 2;
            if (out + need > max_out) return 0;
            dst[out++] = (uint8_t)(lit - 1U);
            memcpy(dst + out, src + lit_start, (size_t)lit * 2);
            out += (size_t)lit * 2;
        }
    }
    return out;
}

/* Direct-mapped 1024-slot generation-tagged RGB565 -> 8-bit palette map (0 memset/frame) */
typedef struct {
    uint16_t key[1024];
    uint16_t gen[1024];
    uint8_t  val[1024];
    uint16_t cur_gen;
    uint16_t pal[256];
    int      count;
} pal_map_t;

static inline void pal_map_reset(pal_map_t *pm) {
    pm->cur_gen++;
    if (pm->cur_gen == 0) {
        memset(pm->gen, 0, sizeof(pm->gen));
        pm->cur_gen = 1;
    }
    pm->count = 0;
}

/* Returns 0 on success, -1 if >255 unique RGB565 colors in this frame */
static int pal_map_row(pal_map_t *pm, const uint16_t *src, uint16_t w, uint8_t *idx_out) {
    uint16_t cur_gen = pm->cur_gen;
    uint16_t last_px = 0;
    uint8_t  last_idx = 0;
    int have_last = 0;

    for (uint16_t x = 0; x < w; x++) {
        uint16_t px = src[x];
        if (have_last && px == last_px) {
            idx_out[x] = last_idx;
            continue;
        }
        uint32_t h = ((uint32_t)px ^ ((uint32_t)px >> 6)) & 1023U;
        uint8_t idx;
        for (;;) {
            if (pm->gen[h] != cur_gen) {
                if (pm->count >= 255) return -1;
                idx = (uint8_t)pm->count;
                pm->pal[pm->count++] = px;
                pm->key[h] = px;
                pm->val[h] = idx;
                pm->gen[h] = cur_gen;
                break;
            }
            if (pm->key[h] == px) {
                idx = pm->val[h];
                break;
            }
            h = (h + 1U) & 1023U;
        }
        idx_out[x] = idx;
        last_px = px;
        last_idx = idx;
        have_last = 1;
    }
    return 0;
}

static size_t rle8_encode_row(const uint8_t *src, uint16_t w, uint8_t *dst, size_t max_out) {
    size_t out = 0;
    uint16_t i = 0;
    while (i < w) {
        uint8_t px = src[i];
        uint16_t run = 1;
        while (i + run < w && run < 129 && src[i + run] == px) run++;
        if (run >= 3) {
            if (out + 2 > max_out) return 0;
            dst[out++] = (uint8_t)(0x80U | (run - 2U));
            dst[out++] = px;
            i += run;
        } else {
            uint16_t lit_start = i;
            i += run;
            uint16_t lit = run;
            while (i < w && lit < 128) {
                uint8_t c = src[i];
                if (i + 2 < w && c == src[i + 1] && c == src[i + 2]) break;
                i++;
                lit++;
            }
            size_t need = 1 + (size_t)lit;
            if (out + need > max_out) return 0;
            dst[out++] = (uint8_t)(lit - 1U);
            memcpy(dst + out, src + lit_start, lit);
            out += lit;
        }
    }
    return out;
}

typedef struct {
    uint8_t *map;
    uint32_t phys_page;
    size_t   len;
} ipu_map_slot_t;

#define IPU_MAP_SLOTS 4

typedef struct {
    int fb_fd;
    uint8_t *fb_map;
    size_t fb_map_len;
    unsigned long fb_smem_start;

    int mem_fd_mmio;
    int mem_fd_ram;
    volatile uint8_t *lcd_mmio;
    volatile uint8_t *ipu_mmio;

    ipu_map_slot_t ipu_slots[IPU_MAP_SLOTS];
    int ipu_slot_next;
} cap_ctx_t;

static cap_ctx_t g_cap;

static void cap_close_ipu_fb(cap_ctx_t *c) {
    for (int i = 0; i < IPU_MAP_SLOTS; i++) {
        if (c->ipu_slots[i].map && c->ipu_slots[i].map != MAP_FAILED) {
            munmap(c->ipu_slots[i].map, c->ipu_slots[i].len);
        }
        c->ipu_slots[i].map = NULL;
        c->ipu_slots[i].phys_page = 0;
        c->ipu_slots[i].len = 0;
    }
    c->ipu_slot_next = 0;
}

static int cap_init(cap_ctx_t *c) {
    memset(c, 0, sizeof(*c));
    c->fb_fd = open("/dev/fb0", O_RDONLY);
    if (c->fb_fd < 0) return -1;
    struct fb_fix_screeninfo finfo;
    if (ioctl(c->fb_fd, FBIOGET_FSCREENINFO, &finfo) < 0) {
        close(c->fb_fd);
        return -1;
    }
    c->fb_map_len = finfo.smem_len;
    c->fb_smem_start = finfo.smem_start;
    c->fb_map = (uint8_t *)mmap(NULL, c->fb_map_len, PROT_READ, MAP_SHARED, c->fb_fd, 0);
    if (c->fb_map == MAP_FAILED) {
        c->fb_map = NULL;
        close(c->fb_fd);
        return -1;
    }
    c->mem_fd_mmio = open("/dev/mem", O_RDONLY | O_SYNC);
    c->mem_fd_ram  = open("/dev/mem", O_RDONLY);
    if (c->mem_fd_mmio >= 0) {
        void *lm = mmap(NULL, MMIO_MAP_SIZE, PROT_READ, MAP_SHARED, c->mem_fd_mmio, LCD_PHYS_BASE);
        void *im = mmap(NULL, MMIO_MAP_SIZE, PROT_READ, MAP_SHARED, c->mem_fd_mmio, IPU_PHYS_BASE);
        if (lm != MAP_FAILED) c->lcd_mmio = (volatile uint8_t *)lm;
        if (im != MAP_FAILED) c->ipu_mmio = (volatile uint8_t *)im;
    }
    return 0;
}

static void cap_fini(cap_ctx_t *c) {
    cap_close_ipu_fb(c);
    if (c->lcd_mmio) munmap((void *)c->lcd_mmio, MMIO_MAP_SIZE);
    if (c->ipu_mmio) munmap((void *)c->ipu_mmio, MMIO_MAP_SIZE);
    if (c->mem_fd_mmio >= 0) close(c->mem_fd_mmio);
    if (c->mem_fd_ram >= 0) close(c->mem_fd_ram);
    if (c->fb_map) munmap(c->fb_map, c->fb_map_len);
    if (c->fb_fd >= 0) close(c->fb_fd);
}

typedef struct {
    const uint8_t *base;
    uint32_t phys_addr;
    uint16_t width;
    uint16_t height;
    uint32_t stride;
    uint8_t  fmt;
    uint8_t  bpp_bytes;
    uint8_t  is_ipu;
} frame_view_t;

/* Caller holds g_cap_lock */
static int cap_acquire_view_locked(cap_ctx_t *c, frame_view_t *v) {
    if (c->lcd_mmio && c->ipu_mmio && c->mem_fd_mmio >= 0) {
        uint16_t osdctrl = *(volatile uint16_t *)(c->lcd_mmio + LCD_OSDCTRL_OFF);
        if (osdctrl & LCD_OSDCTRL_IPU) {
            uint32_t ipu_ctrl = *(volatile uint32_t *)(c->ipu_mmio + IPU_CTRL_OFF);
            if ((ipu_ctrl & (IPU_CTRL_CE | IPU_CTRL_RUN)) == (IPU_CTRL_CE | IPU_CTRL_RUN) &&
                !(ipu_ctrl & IPU_CTRL_SPAGE)) {
                uint32_t gs     = *(volatile uint32_t *)(c->ipu_mmio + IPU_IN_FM_GS_OFF);
                uint32_t stride = *(volatile uint32_t *)(c->ipu_mmio + IPU_Y_STRIDE_OFF) & 0x3FFFU;
                uint32_t phys   = *(volatile uint32_t *)(c->ipu_mmio + IPU_Y_ADDR_OFF);
                uint32_t d_fmt  = *(volatile uint32_t *)(c->ipu_mmio + IPU_D_FMT_OFF);
                uint32_t w = (gs >> 16) & 0xFFFU;
                uint32_t h = gs & 0xFFFU;
                uint32_t in_fmt = d_fmt & 0x3U;

                if (w >= 64 && w <= 800 && h >= 64 && h <= 600 &&
                    phys > 0 && phys < 0x08000000U && stride >= w * 2 &&
                    (!(ipu_ctrl & IPU_CTRL_CSC_EN) || in_fmt == 3)) {
                    uint8_t bpp_bytes = (stride >= w * 4 && in_fmt != 3) ? 4 : 2;
                    size_t needed = (size_t)stride * h;
                    uint32_t page = phys & ~0xFFFU;
                    uint32_t page_off = phys & 0xFFFU;
                    size_t map_len = (page_off + needed + 0xFFFU) & ~0xFFFU;

                    if (page + map_len <= 0x08000000U) {
                        if (c->fb_map && c->fb_smem_start &&
                            phys >= c->fb_smem_start &&
                            (phys - c->fb_smem_start) + needed <= c->fb_map_len) {
                            v->base      = c->fb_map + (phys - c->fb_smem_start);
                            v->phys_addr = phys;
                            v->width     = (uint16_t)w;
                            v->height    = (uint16_t)h;
                            v->stride    = stride;
                            v->fmt       = (bpp_bytes == 4) ? FMT_XRGB8888 : FMT_RGB565;
                            v->bpp_bytes = bpp_bytes;
                            v->is_ipu    = 1;
                            return 0;
                        }
                        uint8_t *mapped = NULL;
                        for (int i = 0; i < IPU_MAP_SLOTS; i++) {
                            if (c->ipu_slots[i].map &&
                                c->ipu_slots[i].phys_page == page &&
                                c->ipu_slots[i].len >= map_len) {
                                mapped = c->ipu_slots[i].map;
                                break;
                            }
                        }
                        if (!mapped) {
                            int slot = c->ipu_slot_next;
                            c->ipu_slot_next = (c->ipu_slot_next + 1) % IPU_MAP_SLOTS;
                            if (c->ipu_slots[slot].map && c->ipu_slots[slot].map != MAP_FAILED) {
                                munmap(c->ipu_slots[slot].map, c->ipu_slots[slot].len);
                                c->ipu_slots[slot].map = NULL;
                            }
                            /* Use O_SYNC fd so cached MIPS L1 lines never go stale across triple-buffer flips */
                            int fd = (c->mem_fd_mmio >= 0) ? c->mem_fd_mmio : c->mem_fd_ram;
                            void *m = mmap(NULL, map_len, PROT_READ, MAP_SHARED, fd, page);
                            if (m != MAP_FAILED) {
                                c->ipu_slots[slot].map = (uint8_t *)m;
                                c->ipu_slots[slot].phys_page = page;
                                c->ipu_slots[slot].len = map_len;
                                mapped = (uint8_t *)m;
                            }
                        }
                        if (mapped) {
                            v->base      = mapped + page_off;
                            v->phys_addr = phys;
                            v->width     = (uint16_t)w;
                            v->height    = (uint16_t)h;
                            v->stride    = stride;
                            v->fmt       = (bpp_bytes == 4) ? FMT_XRGB8888 : FMT_RGB565;
                            v->bpp_bytes = bpp_bytes;
                            v->is_ipu    = 1;
                            return 0;
                        }
                    }
                }
            }
        }
    }

    struct fb_var_screeninfo vinfo;
    struct fb_fix_screeninfo finfo;
    if (ioctl(c->fb_fd, FBIOGET_VSCREENINFO, &vinfo) < 0 ||
        ioctl(c->fb_fd, FBIOGET_FSCREENINFO, &finfo) < 0) {
        return -1;
    }
    if (finfo.smem_len > c->fb_map_len) {
        munmap(c->fb_map, c->fb_map_len);
        c->fb_map_len = finfo.smem_len;
        c->fb_smem_start = finfo.smem_start;
        c->fb_map = (uint8_t *)mmap(NULL, c->fb_map_len, PROT_READ, MAP_SHARED, c->fb_fd, 0);
        if (c->fb_map == MAP_FAILED) {
            c->fb_map = NULL;
            return -1;
        }
    }
    uint8_t bpp_bytes = (vinfo.bits_per_pixel == 32) ? 4 : 2;
    size_t off = (size_t)vinfo.yoffset * finfo.line_length + (size_t)vinfo.xoffset * bpp_bytes;
    if (off + (size_t)vinfo.yres * finfo.line_length > c->fb_map_len) off = 0;
    v->base      = c->fb_map + off;
    v->phys_addr = (uint32_t)(c->fb_smem_start + off);
    v->width     = (uint16_t)vinfo.xres;
    v->height    = (uint16_t)vinfo.yres;
    v->stride    = finfo.line_length;
    v->fmt       = (bpp_bytes == 4) ? FMT_XRGB8888 : FMT_RGB565;
    v->bpp_bytes = bpp_bytes;
    v->is_ipu    = 0;
    return 0;
}

static void extract_row(uint8_t *dst, const uint8_t *src, uint16_t out_w,
                        uint8_t bpp_bytes, int x_step) {
    if (x_step == 1) {
        memcpy(dst, src, (size_t)out_w * bpp_bytes);
    } else if (bpp_bytes == 2) {
        const uint16_t *s = (const uint16_t *)src;
        uint16_t *d = (uint16_t *)dst;
        for (uint16_t x = 0; x < out_w; x++) d[x] = s[x * 2];
    } else {
        const uint32_t *s = (const uint32_t *)src;
        uint32_t *d = (uint32_t *)dst;
        for (uint16_t x = 0; x < out_w; x++) d[x] = s[x * 2];
    }
}

/* Async ping-pong TCP sender so CPU capture/encode overlaps 100% with PIO USB TX */
#define PAL8_HEADROOM  (sizeof(rs97_frame_hdr_t) + 2 + 256 * 2)

typedef struct {
    uint8_t *buf;
    size_t   cap;
    const uint8_t *send_ptr;
    size_t   send_len;
} tx_slot_t;

typedef struct {
    int cfd;
    tx_slot_t slots[2];
    pthread_mutex_t lock;
    pthread_cond_t  cond;
    int sending_idx;
    int ready_idx;
    int err;
    int quit;
} async_tx_t;

static void *async_tx_thread(void *arg) {
    async_tx_t *tx = (async_tx_t *)arg;
    for (;;) {
        pthread_mutex_lock(&tx->lock);
        while (tx->ready_idx < 0 && !tx->quit && !tx->err) {
            pthread_cond_wait(&tx->cond, &tx->lock);
        }
        if (tx->quit || tx->err) {
            pthread_mutex_unlock(&tx->lock);
            break;
        }
        int idx = tx->ready_idx;
        tx->ready_idx = -1;
        tx->sending_idx = idx;
        const uint8_t *ptr = tx->slots[idx].send_ptr;
        size_t len = tx->slots[idx].send_len;
        pthread_cond_broadcast(&tx->cond);
        pthread_mutex_unlock(&tx->lock);

        int rc = send_all(tx->cfd, ptr, len);

        pthread_mutex_lock(&tx->lock);
        tx->sending_idx = -1;
        if (rc < 0) tx->err = 1;
        pthread_cond_broadcast(&tx->cond);
        pthread_mutex_unlock(&tx->lock);
        if (rc < 0) break;
    }
    return NULL;
}

static int async_tx_acquire_slot(async_tx_t *tx, size_t need_cap) {
    pthread_mutex_lock(&tx->lock);
    while (!tx->err && tx->ready_idx >= 0) {
        pthread_cond_wait(&tx->cond, &tx->lock);
    }
    if (tx->err) {
        pthread_mutex_unlock(&tx->lock);
        return -1;
    }
    int idx = (tx->sending_idx == 0) ? 1 : 0;
    pthread_mutex_unlock(&tx->lock);

    if (need_cap > tx->slots[idx].cap) {
        uint8_t *nb = (uint8_t *)realloc(tx->slots[idx].buf, need_cap);
        if (!nb) return -1;
        tx->slots[idx].buf = nb;
        tx->slots[idx].cap = need_cap;
    }
    return idx;
}

static int async_tx_submit(async_tx_t *tx, int idx, const uint8_t *ptr, size_t len) {
    pthread_mutex_lock(&tx->lock);
    if (tx->err) {
        pthread_mutex_unlock(&tx->lock);
        return -1;
    }
    tx->slots[idx].send_ptr = ptr;
    tx->slots[idx].send_len = len;
    tx->ready_idx = idx;
    pthread_cond_broadcast(&tx->cond);
    pthread_mutex_unlock(&tx->lock);
    return 0;
}

/* ==================== Yieldable 330 MHz AUX + DMAGP1 Capture Client ==================== */

#define AUX_DMA_BYTES     (512U * 1024U)
#define AUX_PREV_OFF      0U
#define AUX_PREV_MAX      (256U * 1024U)
#define AUX_OUT_OFF       (256U * 1024U)
#define AUX_OUT_CAP       (256U * 1024U)

typedef struct {
    int fd;
    stream_aux_mb_t *mb;
    uint8_t *dma_virt;
    uint32_t dma_phys;
    uint32_t dma_size;
    uint32_t dma_slot;
    int active;
    uint64_t next_retry_us;

    /* SCHED_IDLE (policy = 5) anti-idle guard armed ONLY while an AUX job is in flight */
    pthread_t guard_tid;
    pthread_mutex_t guard_lock;
    pthread_cond_t  guard_cond;
    volatile int    aux_busy;
    volatile int    guard_quit;
    int             guard_started;
} stream_aux_t;

#ifndef SCHED_IDLE
#define SCHED_IDLE 5
#endif

static void *aux_idle_guard_thread(void *arg) {
    stream_aux_t *a = (stream_aux_t *)arg;
    struct sched_param sp;
    sp.sched_priority = 0;
    (void)sched_setscheduler(0, SCHED_IDLE, &sp);
    for (;;) {
        pthread_mutex_lock(&a->guard_lock);
        while (!a->aux_busy && !a->guard_quit) {
            pthread_cond_wait(&a->guard_cond, &a->guard_lock);
        }
        int quit = a->guard_quit;
        pthread_mutex_unlock(&a->guard_lock);
        if (quit) break;
        /* Only runs when NO normal-priority task (like fceux or audio) wants Core 0;
         * keeps Core 0 out of Linux cpu_idle() MIPS wait while AUX is actively computing. */
        while (a->aux_busy && !a->guard_quit) {
            __asm__ __volatile__("" ::: "memory");
        }
    }
    return NULL;
}

static void stream_aux_guard_init(stream_aux_t *a) {
    if (a->guard_started) return;
    pthread_mutex_init(&a->guard_lock, NULL);
    pthread_cond_init(&a->guard_cond, NULL);
    a->aux_busy = 0;
    a->guard_quit = 0;
    if (pthread_create(&a->guard_tid, NULL, aux_idle_guard_thread, a) == 0) {
        a->guard_started = 1;
    }
}

static void stream_aux_guard_fini(stream_aux_t *a) {
    if (!a->guard_started) return;
    pthread_mutex_lock(&a->guard_lock);
    a->aux_busy = 0;
    a->guard_quit = 1;
    pthread_cond_broadcast(&a->guard_cond);
    pthread_mutex_unlock(&a->guard_lock);
    pthread_join(a->guard_tid, NULL);
    pthread_mutex_destroy(&a->guard_lock);
    pthread_cond_destroy(&a->guard_cond);
    a->guard_started = 0;
}

static inline void stream_aux_guard_set(stream_aux_t *a, int busy) {
    if (!a->guard_started) return;
    if (busy) {
        pthread_mutex_lock(&a->guard_lock);
        a->aux_busy = 1;
        pthread_cond_signal(&a->guard_cond);
        pthread_mutex_unlock(&a->guard_lock);
    } else {
        a->aux_busy = 0;
        __sync_synchronize();
    }
}

static void stream_aux_close(stream_aux_t *a) {
    if (a->dma_virt && a->dma_virt != MAP_FAILED) {
        munmap(a->dma_virt, a->dma_size);
    }
    if (a->mb && (void *)a->mb != MAP_FAILED) {
        munmap((void *)a->mb, 12288U);
    }
    if (a->fd >= 0) {
        close(a->fd);
    }
    a->fd = -1;
    a->mb = NULL;
    a->dma_virt = NULL;
    a->dma_phys = 0;
    a->dma_size = 0;
    a->dma_slot = 0;
    a->active = 0;
}

static int stream_aux_try_open(stream_aux_t *a) {
    a->fd = open(JZ_AUX_DEV_PATH, O_RDWR | O_NONBLOCK);
    if (a->fd < 0) return -1;

    struct jz_aux_dma_alloc dreq;
    memset(&dreq, 0, sizeof(dreq));
    dreq.size  = AUX_DMA_BYTES;
    dreq.flags = JZ_AUX_DMA_CACHED;
    if (ioctl(a->fd, JZ_AUX_IOC_DMA_ALLOC, &dreq) < 0) {
        stream_aux_close(a);
        return -1;
    }
    a->dma_phys = dreq.phys_addr;
    a->dma_size = dreq.alloc_size;
    a->dma_slot = dreq.slot;

    a->mb = (stream_aux_mb_t *)mmap(NULL, 12288U, PROT_READ | PROT_WRITE,
                                    MAP_SHARED, a->fd, JZ_AUX_MMAP_SRAM);
    if ((void *)a->mb == MAP_FAILED) {
        a->mb = NULL;
        stream_aux_close(a);
        return -1;
    }

    a->dma_virt = (uint8_t *)mmap(NULL, a->dma_size, PROT_READ | PROT_WRITE,
                                  MAP_SHARED, a->fd, dreq.mmap_offset);
    if (a->dma_virt == MAP_FAILED) {
        a->dma_virt = NULL;
        stream_aux_close(a);
        return -1;
    }

    /* Zero mailbox magic before loading firmware */
    a->mb->magic = 0U;
    __sync_synchronize();

    struct jz_aux_load_req lreq;
    lreq.fw_ptr      = (uint32_t)(uintptr_t)g_stream_aux_fw;
    lreq.fw_size     = (uint32_t)sizeof(g_stream_aux_fw);
    lreq.clear_tcsm0 = 0U;
    lreq.auto_start  = 1U;
    if (ioctl(a->fd, JZ_AUX_IOC_LOAD, &lreq) < 0) {
        stream_aux_close(a);
        return -1;
    }

    /* Wait up to 20 ms for AUX core to signal STREAM_AUX_MAGIC (using sched_yield to avoid cpu_idle) */
    uint64_t t0 = now_us();
    while (a->mb->magic != STREAM_AUX_MAGIC) {
        if (now_us() - t0 > 20000ULL) {
            stream_aux_close(a);
            return -1;
        }
        sched_yield();
    }
    a->active = 1;
    return 0;
}

/* Returns: 1 = frame encoded into (out_ptr, out_len, out_enc), 0 = unchanged, -1 = AUX preempted/fallback */
static int stream_aux_encode(stream_aux_t *a,
                             uint32_t fb_phys, uint32_t fb_stride,
                             uint16_t out_w, uint16_t out_h,
                             int x_step, int y_step, int force_kf, int try_pal8,
                             uint8_t **out_ptr, uint32_t *out_len, uint8_t *out_enc,
                             int *pal_overflow) {
    stream_aux_mb_t *mb = a->mb;
    mb->fb_phys   = fb_phys;
    mb->fb_stride = fb_stride;
    mb->prev_phys = a->dma_phys + AUX_PREV_OFF;
    mb->out_phys  = a->dma_phys + AUX_OUT_OFF;
    mb->width     = out_w;
    mb->height    = out_h;
    mb->x_step    = (uint32_t)x_step;
    mb->y_step    = (uint32_t)y_step;
    mb->force_kf  = (uint32_t)(force_kf ? 1 : 0);
    mb->try_pal8  = (uint32_t)(try_pal8 ? 1 : 0);
    mb->out_cap   = AUX_OUT_CAP - 64U;
    __sync_synchronize();

    /* Arm SCHED_IDLE anti-idle guard, submit job to AUX, and sleep cleanly (0% Core 0 CPU!) */
    stream_aux_guard_set(a, 1);
    uint32_t ticket = mb->submit + 1U;
    mb->submit = ticket;
    __sync_synchronize();

    uint64_t t0 = now_us();
    while (mb->done != ticket) {
        if (now_us() - t0 > 35000ULL) {
            stream_aux_guard_set(a, 0);
            return -1;
        }
        usleep(1000); /* HZ=250 -> 3.85ms sleep; yields Core 0 cleanly to emulator */
    }
    stream_aux_guard_set(a, 0);
    __sync_synchronize();

    *pal_overflow = (int)mb->pal_overflow;
    uint32_t olen = mb->out_len;
    uint32_t ooff = mb->out_offset;
    uint8_t  oenc = (uint8_t)mb->out_enc;

    /* Verify we still own AUX (returns -EBUSY if preempted) and invalidate L1 D$ for compressed bytes */
    struct jz_aux_dma_sync sreq;
    sreq.slot   = a->dma_slot;
    sreq.offset = AUX_OUT_OFF + (ooff & ~31U);
    sreq.size   = (olen > 0U) ? (((ooff & 31U) + olen + 63U) & ~31U) : 64U;
    if (sreq.offset + sreq.size > a->dma_size) sreq.size = a->dma_size - sreq.offset;
    sreq.dir    = JZ_AUX_SYNC_TO_CPU;
    if (ioctl(a->fd, JZ_AUX_IOC_DMA_SYNC, &sreq) < 0) {
        return -1; /* Preempted by foreground app */
    }

    if (*pal_overflow) return 0;
    if (olen == 0U || ooff + olen > AUX_OUT_CAP) {
        *out_len = 0U;
        return 0;
    }

    *out_ptr = a->dma_virt + AUX_OUT_OFF + ooff;
    *out_len = olen;
    *out_enc = oenc;
    return 1;
}

/* Shared video streaming loop used by both native :9700 and HTTP /api/stream */
static void run_video_stream(int cfd, int is_http, int init_fps, int init_down) {
    int one = 1;
    int sndbuf = 131072;
    setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    setsockopt(cfd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));

    /* Keep normal nice(0) so Linux CFS never starves 60Hz wakeups (AUX does 95% of work!) */
    stream_aux_t aux;
    memset(&aux, 0, sizeof(aux));
    aux.fd = -1;
    stream_aux_guard_init(&aux);
    (void)stream_aux_try_open(&aux);

    async_tx_t tx;
    memset(&tx, 0, sizeof(tx));
    tx.cfd = cfd;
    tx.sending_idx = -1;
    tx.ready_idx = -1;
    pthread_mutex_init(&tx.lock, NULL);
    pthread_cond_init(&tx.cond, NULL);

    pthread_t tx_tid;
    if (pthread_create(&tx_tid, NULL, async_tx_thread, &tx) != 0) {
        pthread_mutex_destroy(&tx.lock);
        pthread_cond_destroy(&tx.cond);
        return;
    }

    uint8_t *prev = NULL;
    size_t prev_cap = 0;
    uint8_t row_tmp[3200] __attribute__((aligned(4)));
    uint8_t pal_row[1024];
    uint16_t dirty_ys[768];
    pal_map_t pal_map;
    memset(&pal_map, 0, sizeof(pal_map));

    uint16_t prev_w = 0, prev_h = 0;
    uint8_t prev_fmt = 0;
    int force_keyframe = 1;
    int target_fps = init_fps > 0 ? init_fps : 60;
    int use_rle = 1;
    int fast_downscale = init_down ? 1 : 0;
    int bl_turned_off_here = 0;
    int was_ipu = 0;
    int ipu_miss_streak = 0;
    int pal_cooldown = 0;
    int idle_streak = 0;
    uint32_t last_ipu_phys = 0;
    int ipu_flip_count = 0;
    uint64_t last_flip_us = 0;
    uint64_t next_tick = now_us();
    uint64_t last_send_us = next_tick;

    while (!g_stop) {
        uint64_t t_now = now_us();

        if (!is_http) {
            char cmd;
            errno = 0;
            while (recv(cfd, &cmd, 1, MSG_DONTWAIT) == 1) {
                if (cmd == 'K') force_keyframe = 1;
                else if (cmd == '3') { target_fps = 30; next_tick = t_now; }
                else if (cmd == '6') { target_fps = 60; next_tick = t_now; }
                else if (cmd == 'R') { use_rle = !use_rle; force_keyframe = 1; }
                else if (cmd == 'D') { fast_downscale = !fast_downscale; force_keyframe = 1; }
                else if (cmd == 'B') { bl_turned_off_here = toggle_backlight_global(); }
                else if (cmd == 'Q') goto disconnect;
            }
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != 0) {
                char peek;
                if (recv(cfd, &peek, 1, MSG_PEEK | MSG_DONTWAIT) == 0) goto disconnect;
            }
        } else {
            char peek;
            ssize_t r = recv(cfd, &peek, 1, MSG_PEEK | MSG_DONTWAIT);
            if (r == 0) goto disconnect;
        }

        pthread_mutex_lock(&g_cap_lock);
        frame_view_t v;
        int ok = (cap_acquire_view_locked(&g_cap, &v) == 0 && v.width > 0 && v.height > 0);
        if (!ok) {
            pthread_mutex_unlock(&g_cap_lock);
            usleep(8000);
            continue;
        }

        if (v.is_ipu) {
            was_ipu = 1;
            ipu_miss_streak = 0;
        } else if (was_ipu) {
            if (++ipu_miss_streak < 3) {
                pthread_mutex_unlock(&g_cap_lock);
                usleep(4000);
                continue;
            }
            was_ipu = 0;
            ipu_miss_streak = 0;
        }

        int x_step = 1, y_step = 1;
        if (fast_downscale && v.height >= 440) {
            y_step = 2;
            if (v.width >= 600) x_step = 2;
        }
        uint16_t out_w = (uint16_t)(v.width / x_step);
        uint16_t out_h = (uint16_t)(v.height / y_step);
        size_t row_bytes = (size_t)out_w * v.bpp_bytes;
        size_t frame_bytes = row_bytes * out_h;
        size_t max_out = PAL8_HEADROOM + (size_t)out_h * (4 + row_bytes) + 64;

        if (frame_bytes > prev_cap) {
            uint8_t *np = (uint8_t *)realloc(prev, frame_bytes);
            if (!np) { pthread_mutex_unlock(&g_cap_lock); break; }
            prev = np; prev_cap = frame_bytes; force_keyframe = 1;
        }
        if (out_w != prev_w || out_h != prev_h || v.fmt != prev_fmt) {
            force_keyframe = 1;
            pal_cooldown = 0;
            ipu_flip_count = 0;
            last_ipu_phys = 0;
            prev_w = out_w; prev_h = out_h; prev_fmt = v.fmt;
        }

        /* Fast zero-CPU wait when a triple-buffered IPU emulator hasn't flipped buffers yet */
        if (v.is_ipu && !force_keyframe) {
            if (v.phys_addr != last_ipu_phys) {
                if (last_ipu_phys != 0 && ipu_flip_count < 8) ipu_flip_count++;
                last_ipu_phys = v.phys_addr;
                last_flip_us = t_now;
            } else if (ipu_flip_count >= 2 && (t_now - last_flip_us) < 45000ULL) {
                pthread_mutex_unlock(&g_cap_lock);
                usleep(1000); /* HZ=250 -> ~3.8ms sleep, 0% CPU until next IPU page flip */
                continue;
            }
        } else if (!v.is_ipu) {
            ipu_flip_count = 0;
            last_ipu_phys = 0;
        }

        /* 30 FPS cap check before scanning RAM */
        if (target_fps <= 30 && !force_keyframe && (t_now - last_send_us) < 30000ULL) {
            pthread_mutex_unlock(&g_cap_lock);
            usleep(4000);
            continue;
        }

        /* Periodically try to reclaim yieldable AUX when no foreground emulator is using it */
        if (!aux.active && t_now >= aux.next_retry_us) {
            if (stream_aux_try_open(&aux) == 0) {
                force_keyframe = 1;
            } else {
                aux.next_retry_us = t_now + 2000000ULL;
            }
        }

        int can_use_aux = (aux.active && use_rle && v.fmt == FMT_RGB565 &&
                           v.phys_addr != 0U && ((v.phys_addr | v.stride) & 3U) == 0U &&
                           out_w <= 640U && (out_w & 1U) == 0U && out_h <= 480U &&
                           frame_bytes <= AUX_PREV_MAX);

        if (can_use_aux) {
            uint32_t fb_pa = v.phys_addr;
            uint32_t fb_st = v.stride;
            uint16_t flags_aux = (v.is_ipu ? FLAG_IPU_SRC : 0) |
                                 (g_bl_off ? FLAG_BL_OFF : 0) |
                                 ((x_step > 1 || y_step > 1) ? FLAG_DOWNSCALED : 0) |
                                 FLAG_AUX_ENC;
            pthread_mutex_unlock(&g_cap_lock);

            int try_pal8 = (pal_cooldown == 0) ? 1 : 0;
            if (pal_cooldown > 0) pal_cooldown--;

            uint8_t *aux_ptr = NULL;
            uint32_t aux_len = 0;
            uint8_t  aux_enc = ENC_DIRTY_RLE16;
            int pal_ovf = 0;

            int arc = stream_aux_encode(&aux, fb_pa, fb_st, out_w, out_h,
                                        x_step, y_step, force_keyframe, try_pal8,
                                        &aux_ptr, &aux_len, &aux_enc, &pal_ovf);
            if (arc >= 0 && pal_ovf) {
                /* >255 colors on this frame -> skip PAL8 for 45 frames and encode full RLE16 */
                pal_cooldown = 45;
                arc = stream_aux_encode(&aux, fb_pa, fb_st, out_w, out_h,
                                        x_step, y_step, 1, 0,
                                        &aux_ptr, &aux_len, &aux_enc, &pal_ovf);
            }

            if (arc < 0) {
                /* Foreground emulator preempted /dev/jz_aux — release cleanly & fall back to Core 0! */
                stream_aux_close(&aux);
                aux.next_retry_us = now_us() + 2000000ULL;
                force_keyframe = 1;
                continue;
            }

            force_keyframe = 0;
            uint64_t now_after = now_us();
            if (arc == 0 && (now_after - last_send_us < 300000ULL)) {
                if (++idle_streak >= 3) usleep(10000);
                else usleep(1000);
                next_tick = now_us();
                continue;
            }
            if (arc > 0) idle_streak = 0;

            int slot_idx = async_tx_acquire_slot(&tx, sizeof(rs97_frame_hdr_t) + aux_len + 64U);
            if (slot_idx < 0) break;
            uint8_t *slot_buf = tx.slots[slot_idx].buf;
            rs97_frame_hdr_t *hdr = (rs97_frame_hdr_t *)slot_buf;
            hdr->magic       = FRAME_MAGIC;
            hdr->width       = out_w;
            hdr->height      = out_h;
            hdr->fmt         = FMT_RGB565;
            hdr->encoding    = aux_enc;
            hdr->flags       = flags_aux;
            hdr->payload_len = aux_len;
            if (aux_len > 0U && aux_ptr != NULL) {
                memcpy(slot_buf + sizeof(rs97_frame_hdr_t), aux_ptr, aux_len);
            }
            if (async_tx_submit(&tx, slot_idx, slot_buf, sizeof(rs97_frame_hdr_t) + aux_len) < 0) break;
            last_send_us = now_us();

            /* For triple-buffered 60 FPS IPU games, jump straight back to the IPU_Y_ADDR
             * check (which sleeps 3.85ms if the next flip hasn't happened yet, or captures
             * with 0ms delay if it already flipped!). */
            if (target_fps <= 30) {
                usleep(20000);
            } else if (ipu_flip_count < 2) {
                uint64_t t_end = now_us();
                next_tick += 16667ULL;
                if (t_end >= next_tick) next_tick = t_end;
                else if (next_tick - t_end > 4500ULL) usleep((useconds_t)(next_tick - t_end - 4000ULL));
            }
            continue;
        }

        int slot_idx = async_tx_acquire_slot(&tx, max_out);
        if (slot_idx < 0) {
            pthread_mutex_unlock(&g_cap_lock);
            break;
        }
        uint8_t *slot_buf = tx.slots[slot_idx].buf;

        uint16_t flags = (v.is_ipu ? FLAG_IPU_SRC : 0) |
                         (g_bl_off ? FLAG_BL_OFF : 0) |
                         ((x_step > 1 || y_step > 1) ? FLAG_DOWNSCALED : 0);

        /* Step 1: Single-pass capture & 32-bit dirty-row detection (reads uncached FB0/IPU ONCE!) */
        uint16_t n_dirty = 0;
        if (force_keyframe) {
            for (uint16_t y = 0; y < out_h; y++) {
                const uint8_t *src = v.base + (size_t)(y * y_step) * v.stride;
                extract_row(prev + (size_t)y * row_bytes, src, out_w, v.bpp_bytes, x_step);
                if (y < 768) dirty_ys[n_dirty++] = y;
            }
            force_keyframe = 0;
        } else if (x_step == 1 && (((uintptr_t)v.base | v.stride) & 3U) == 0) {
            for (uint16_t y = 0; y < out_h; y++) {
                const uint8_t *src = v.base + (size_t)(y * y_step) * v.stride;
                uint8_t *pr = prev + (size_t)y * row_bytes;
                if (diff_and_copy_row_u32(pr, src, row_bytes)) {
                    if (n_dirty < 768) dirty_ys[n_dirty++] = y;
                }
            }
        } else {
            for (uint16_t y = 0; y < out_h; y++) {
                const uint8_t *src = v.base + (size_t)(y * y_step) * v.stride;
                uint8_t *pr = prev + (size_t)y * row_bytes;
                if (row_bytes <= sizeof(row_tmp)) {
                    extract_row(row_tmp, src, out_w, v.bpp_bytes, x_step);
                    if (row_diff_u32(pr, row_tmp, row_bytes)) {
                        memcpy(pr, row_tmp, row_bytes);
                        if (n_dirty < 768) dirty_ys[n_dirty++] = y;
                    }
                }
            }
        }
        pthread_mutex_unlock(&g_cap_lock);

        uint64_t now_after = now_us();
        if (n_dirty == 0 && (now_after - last_send_us < 300000ULL)) {
            if (++idle_streak >= 3) usleep(10000);
            else usleep(1000);
            next_tick = now_us();
            continue;
        }
        if (n_dirty > 0) idle_streak = 0;

        /* Step 2: Encode dirty rows directly into slot_buf (try PAL8_RLE first for <=255-color games!) */
        const uint8_t *send_ptr = slot_buf;
        size_t send_len = 0;
        int try_pal8 = (use_rle && v.fmt == FMT_RGB565 && n_dirty > 0 &&
                        out_w <= sizeof(pal_row) && pal_cooldown == 0);
        if (pal_cooldown > 0) pal_cooldown--;

        int used_pal8 = 0;
        if (try_pal8) {
            pal_map_reset(&pal_map);
            uint8_t *rows_base = slot_buf + PAL8_HEADROOM;
            uint8_t *p = rows_base;
            int overflow = 0;

            for (uint16_t di = 0; di < n_dirty; di++) {
                uint16_t y = dirty_ys[di];
                const uint16_t *pr16 = (const uint16_t *)(prev + (size_t)y * row_bytes);
                if (pal_map_row(&pal_map, pr16, out_w, pal_row) < 0) {
                    overflow = 1;
                    break;
                }
                size_t rlen = rle8_encode_row(pal_row, out_w, p + 4, (size_t)((out_w * 9U) / 10U));
                p[0] = (uint8_t)(y & 0xFFU);
                p[1] = (uint8_t)(y >> 8);
                if (rlen > 0) {
                    p[2] = (uint8_t)(rlen & 0xFFU);
                    p[3] = (uint8_t)((rlen >> 8) & 0x7FU);
                    p += 4 + rlen;
                } else {
                    uint16_t lf = (uint16_t)(0x8000U | out_w);
                    p[2] = (uint8_t)(lf & 0xFFU);
                    p[3] = (uint8_t)(lf >> 8);
                    memcpy(p + 4, pal_row, out_w);
                    p += 4 + out_w;
                }
            }

            if (!overflow) {
                size_t pal_hdr_len = 2 + (size_t)pal_map.count * 2;
                uint8_t *pal_dst = rows_base - pal_hdr_len;
                pal_dst[0] = (uint8_t)(pal_map.count & 0xFF);
                pal_dst[1] = (uint8_t)((pal_map.count >> 8) & 0xFF);
                memcpy(pal_dst + 2, pal_map.pal, (size_t)pal_map.count * 2);

                uint8_t *hdr_dst = pal_dst - sizeof(rs97_frame_hdr_t);
                rs97_frame_hdr_t *hdr = (rs97_frame_hdr_t *)hdr_dst;
                uint32_t plen = (uint32_t)(p - pal_dst);
                hdr->magic = FRAME_MAGIC;
                hdr->width = out_w;
                hdr->height = out_h;
                hdr->fmt = v.fmt;
                hdr->encoding = ENC_DIRTY_PAL8_RLE;
                hdr->flags = flags;
                hdr->payload_len = plen;
                send_ptr = hdr_dst;
                send_len = sizeof(rs97_frame_hdr_t) + plen;
                used_pal8 = 1;
            } else {
                /* High-color (>255 colors) frame — skip PAL8 for 45 frames to avoid wasted work */
                pal_cooldown = 45;
            }
        }

        if (!used_pal8) {
            uint8_t *dst = slot_buf + sizeof(rs97_frame_hdr_t);
            uint8_t *p = dst;
            int do_rle16 = (use_rle && v.fmt == FMT_RGB565);

            for (uint16_t di = 0; di < n_dirty; di++) {
                uint16_t y = dirty_ys[di];
                const uint8_t *pr = prev + (size_t)y * row_bytes;
                if (do_rle16) {
                    size_t rlen = rle16_encode_row((const uint16_t *)pr, out_w, p + 4, (row_bytes * 9U) / 10U);
                    p[0] = (uint8_t)(y & 0xFFU);
                    p[1] = (uint8_t)(y >> 8);
                    if (rlen > 0) {
                        p[2] = (uint8_t)(rlen & 0xFFU);
                        p[3] = (uint8_t)((rlen >> 8) & 0x7FU);
                        p += 4 + rlen;
                    } else {
                        uint16_t lf = (uint16_t)(0x8000U | row_bytes);
                        p[2] = (uint8_t)(lf & 0xFFU);
                        p[3] = (uint8_t)(lf >> 8);
                        memcpy(p + 4, pr, row_bytes);
                        p += 4 + row_bytes;
                    }
                } else {
                    p[0] = (uint8_t)(y & 0xFFU);
                    p[1] = (uint8_t)(y >> 8);
                    memcpy(p + 2, pr, row_bytes);
                    p += 2 + row_bytes;
                }
            }
            rs97_frame_hdr_t *hdr = (rs97_frame_hdr_t *)slot_buf;
            uint32_t plen = (uint32_t)(p - dst);
            hdr->magic = FRAME_MAGIC;
            hdr->width = out_w;
            hdr->height = out_h;
            hdr->fmt = v.fmt;
            hdr->encoding = do_rle16 ? ENC_DIRTY_RLE16 : ENC_DIRTY_RAW;
            hdr->flags = flags;
            hdr->payload_len = plen;
            send_ptr = slot_buf;
            send_len = sizeof(rs97_frame_hdr_t) + plen;
        }

        if (async_tx_submit(&tx, slot_idx, send_ptr, send_len) < 0) break;
        last_send_us = now_us();

        /* Pure HZ=250 (3.85ms tick) sleep pacer — ZERO sched_yield() spin CPU! */
        uint64_t period = (target_fps <= 30) ? 33333ULL : 16667ULL;
        uint64_t t_end = now_us();
        next_tick += period;
        if (t_end >= next_tick) {
            next_tick = t_end;
        } else {
            uint64_t rem = next_tick - t_end;
            if (ipu_flip_count >= 2 && target_fps > 30) {
                /* Triple-buffered IPU: just sleep ~8ms and wake ready for the next flip */
                if (rem > 5000ULL) usleep((useconds_t)(rem - 4500ULL));
                else usleep(1000);
            } else if (rem > 4200ULL) {
                usleep((useconds_t)(rem - 3500ULL));
            }
        }
    }

disconnect:
    stream_aux_close(&aux);
    stream_aux_guard_fini(&aux);
    pthread_mutex_lock(&tx.lock);
    tx.quit = 1;
    pthread_cond_broadcast(&tx.cond);
    pthread_mutex_unlock(&tx.lock);
    pthread_join(tx_tid, NULL);
    free(tx.slots[0].buf);
    free(tx.slots[1].buf);
    pthread_mutex_destroy(&tx.lock);
    pthread_cond_destroy(&tx.cond);

    if (bl_turned_off_here && g_bl_off) toggle_backlight_global();
    free(prev);
}

static void *native_client_thread(void *arg) {
    int cfd = (int)(intptr_t)arg;
    struct pollfd pfd = { .fd = cfd, .events = POLLIN, .revents = 0 };
    if (poll(&pfd, 1, 15) > 0 && (pfd.revents & POLLIN)) {
        char first = 0;
        if (recv(cfd, &first, 1, MSG_PEEK) == 1 && (first == 'b' || first == 'm')) {
            (void)recv(cfd, &first, 1, 0);
            uint8_t state = (first == 'b')
                ? (uint8_t)toggle_backlight_global()
                : (uint8_t)set_speaker_mute_global(-1);
            (void)send(cfd, &state, 1, MSG_NOSIGNAL);
            close(cfd);
            return NULL;
        }
    }
    run_video_stream(cfd, 0, 60, 1);
    close(cfd);
    return NULL;
}

/* ==================== Hardware DMAC Ch6 + AIC Live Audio Tap (:9701 & /api/audio) ==================== */

typedef struct {
    uint32_t next, prev;
    uint32_t pBuf;
    uint32_t start;
    uint32_t end;
    uint32_t phyaddr;
} k_audio_node_t;

typedef struct {
    uint32_t fact;
    uint32_t datasize;
    uint32_t listsize;
    uint32_t free_next, free_prev;
    uint32_t use_next, use_prev;
} k_audio_head_t;

static const uint32_t g_dlv_rates[10] = {
    96000, 48000, 44100, 32000, 24000,
    22050, 16000, 12000, 11025, 8000
};

/* Safely read DLV_REG_CCR2 replay rate without setting RGWR (never writes codec registers) */
static uint32_t read_dlv_replay_rate(volatile uint8_t *aic) {
    volatile uint32_t *rgadw  = (volatile uint32_t *)(aic + ICDC_RGADW_OFF);
    volatile uint32_t *rgdata = (volatile uint32_t *)(aic + ICDC_RGDATA_OFF);
    int spins = 0;
    while ((*rgadw & (1U << 16)) && spins++ < 500) {}
    if (spins >= 500) return 44100;
    uint32_t old = *rgadw;
    *rgadw = (old & ~((0x7FU << 8) | (1U << 16))) | (7U << 8);
    uint32_t v = 0;
    for (int i = 0; i < 6; i++) v = *rgdata & 0xFFU;
    uint32_t idx = (v >> 4) & 0xFU;
    return (idx < 10) ? g_dlv_rates[idx] : 44100;
}

static inline void copy_uncached_u32(uint8_t *dst, const uint8_t *src, size_t nbytes) {
    uint32_t *d = (uint32_t *)dst;
    const volatile uint32_t *s = (const volatile uint32_t *)src;
    size_t words = nbytes >> 2;
    for (size_t i = 0; i < words; i++) d[i] = s[i];
    size_t off = words << 2;
    for (size_t i = off; i < nbytes; i++) dst[i] = ((const volatile uint8_t *)src)[i];
}

static void run_audio_stream(int cfd, int is_http) {
    int one = 1;
    int sndbuf = 65536;
    setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    setsockopt(cfd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));

    int mem_fd = open("/dev/mem", O_RDWR | O_SYNC);
    if (mem_fd < 0) return;

    volatile uint8_t *dmac = (volatile uint8_t *)mmap(NULL, MMIO_MAP_SIZE, PROT_READ, MAP_SHARED, mem_fd, DMAC_PHYS_BASE);
    volatile uint8_t *aic  = (volatile uint8_t *)mmap(NULL, MMIO_MAP_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, mem_fd, AIC_PHYS_BASE);
    if (dmac == MAP_FAILED || aic == MAP_FAILED) {
        if (dmac != MAP_FAILED) munmap((void *)dmac, MMIO_MAP_SIZE);
        if (aic  != MAP_FAILED) munmap((void *)aic,  MMIO_MAP_SIZE);
        close(mem_fd);
        return;
    }

    uint8_t *ring_map = NULL;
    uint32_t ring_base = 0, ring_stride = 0, ring_span = 0;
    size_t   ring_map_len = 0;

    size_t tx_cap = sizeof(rs97_audio_hdr_t) + 65536U * 2U;
    uint8_t *tx_buf = (uint8_t *)malloc(tx_cap);
    if (!tx_buf) {
        munmap((void *)dmac, MMIO_MAP_SIZE);
        munmap((void *)aic,  MMIO_MAP_SIZE);
        close(mem_fd);
        return;
    }

    int client_muted_here = 0;
    int was_idle = 1;
    int last_node = -1;
    uint32_t last_frag_end = 0;
    uint32_t last_dsar = 0;
    uint32_t last_aic_cr = 0;
    uint32_t cur_rate = 44100;
    uint8_t  cur_ch = 2;
    uint8_t  cur_bits = 16;
    uint64_t last_send_us = 0;

    /* Send initial status packet immediately so host knows mute state */
    {
        rs97_audio_hdr_t hdr;
        memset(&hdr, 0, sizeof(hdr));
        hdr.magic = AUDIO_MAGIC;
        hdr.channels = 2;
        hdr.flags = g_spk_muted ? AUDIO_FLAG_MUTED : 0;
        if (send_all(cfd, &hdr, sizeof(hdr)) < 0) goto done;
        last_send_us = now_us();
    }

    while (!g_stop) {
        /* Handle non-blocking control commands on native :9701 */
        if (!is_http) {
            char cmds[16];
            ssize_t cn = recv(cfd, cmds, sizeof(cmds), MSG_DONTWAIT);
            if (cn == 0) break;
            if (cn < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) break;
            if (cn > 0) {
                int state_changed = 0;
                for (ssize_t i = 0; i < cn; i++) {
                    if (cmds[i] == 'm') {
                        int st = set_speaker_mute_global(-1);
                        client_muted_here = st;
                        state_changed = 1;
                    } else if (cmds[i] == 'M') {
                        int st = set_speaker_mute_global(1);
                        client_muted_here = st;
                        state_changed = 1;
                    } else if (cmds[i] == 'U') {
                        (void)set_speaker_mute_global(0);
                        client_muted_here = 0;
                        state_changed = 1;
                    }
                }
                if (state_changed) {
                    rs97_audio_hdr_t hdr;
                    memset(&hdr, 0, sizeof(hdr));
                    hdr.magic = AUDIO_MAGIC;
                    hdr.channels = cur_ch;
                    hdr.flags = g_spk_muted ? AUDIO_FLAG_MUTED : 0;
                    if (send_all(cfd, &hdr, sizeof(hdr)) < 0) break;
                    last_send_us = now_us();
                }
            }
        }

        volatile uint32_t *ch6 = (volatile uint32_t *)(dmac + DMAC_CH6_OFF);
        uint32_t dccsr = ch6[4]; /* +0x10 */

        if ((dccsr & 1U) == 0) {
            was_idle = 1;
            last_node = -1;
            last_frag_end = 0;
            last_dsar = 0;
            uint64_t now = now_us();
            if (now - last_send_us >= 400000ULL) {
                rs97_audio_hdr_t hdr;
                memset(&hdr, 0, sizeof(hdr));
                hdr.magic = AUDIO_MAGIC;
                hdr.channels = cur_ch;
                hdr.flags = g_spk_muted ? AUDIO_FLAG_MUTED : 0;
                if (send_all(cfd, &hdr, sizeof(hdr)) < 0) break;
                last_send_us = now;
            }
            usleep(8000);
            continue;
        }

        /* Atomic snapshot of live DMAC Ch6 source address + remaining transfer count */
        uint32_t dsar1 = ch6[0];
        uint32_t dtcr  = ch6[2];
        uint32_t dsar2 = ch6[0];
        if (dsar1 != dsar2) {
            dsar1 = dsar2;
            dtcr  = ch6[2];
        }
        if (dsar1 == 0 || dsar1 >= 0x08000000U) {
            usleep(2000);
            continue;
        }

        uint32_t dcmd = ch6[5];
        uint32_t ds   = (dcmd >> 8) & 7U;
        uint32_t unit = (ds == 3) ? 16U : (ds == 4) ? 32U : (ds == 2) ? 2U : (ds == 1) ? 1U : 4U;
        uint32_t end_phys = dsar1 + dtcr * unit;

        /* Refresh audio format on idle->active or AIC_CR change */
        uint32_t aic_cr = *(volatile uint32_t *)(aic + AIC_CR_OFF);
        if (was_idle || aic_cr != last_aic_cr) {
            cur_ch   = ((aic_cr & (1U << 11)) || (((aic_cr >> 24) & 7U) == 0)) ? 1 : 2;
            cur_bits = (((aic_cr >> 19) & 7U) == 0) ? 8 : 16;
            cur_rate = read_dlv_replay_rate(aic);
            last_aic_cr = aic_cr;
            was_idle = 0;
        }

        /* Discover & map contiguous jz4760_i2s audio ring whenever dsar moves to a new ring */
        if (!ring_map || dsar1 < ring_base || dsar1 >= ring_base + ring_span) {
            if (ring_map) {
                munmap(ring_map, ring_map_len);
                ring_map = NULL;
                ring_base = ring_stride = ring_span = 0;
                ring_map_len = 0;
            }
            uint32_t pg = dsar1 & ~0xFFFU;
            for (uint32_t back = 1; back <= 64 && pg >= back * 0x1000U; back++) {
                uint32_t cand = pg - back * 0x1000U;
                uint8_t *hm = (uint8_t *)mmap(NULL, 0x1000, PROT_READ, MAP_SHARED, mem_fd, cand);
                if (hm == MAP_FAILED) continue;
                const k_audio_head_t *h = (const k_audio_head_t *)hm;
                const k_audio_node_t *nodes = (const k_audio_node_t *)(hm + sizeof(k_audio_head_t));
                if (h->fact <= 10 && h->listsize == 0x1000U &&
                    h->datasize >= 0x1000U && (h->datasize & 0xFFFU) == 0 &&
                    nodes[0].phyaddr == cand + 0x1000U &&
                    nodes[1].phyaddr > nodes[0].phyaddr) {
                    uint32_t stride = nodes[1].phyaddr - nodes[0].phyaddr;
                    if (stride >= 0x1000U && stride <= 0x10000U && (stride & (stride - 1U)) == 0) {
                        uint32_t cnt = 1;
                        while (cnt < 32 && nodes[cnt].phyaddr == nodes[0].phyaddr + cnt * stride) cnt++;
                        uint32_t span = cnt * stride;
                        if (dsar1 >= nodes[0].phyaddr && dsar1 < nodes[0].phyaddr + span &&
                            nodes[0].phyaddr + span <= 0x08000000U) {
                            void *rm = mmap(NULL, span, PROT_READ, MAP_SHARED, mem_fd, nodes[0].phyaddr);
                            if (rm != MAP_FAILED) {
                                ring_map = (uint8_t *)rm;
                                ring_base = nodes[0].phyaddr;
                                ring_stride = stride;
                                ring_span = span;
                                ring_map_len = span;
                            }
                        }
                        munmap(hm, 0x1000);
                        break;
                    }
                }
                munmap(hm, 0x1000);
            }
            /* Fallback: map a single 64 KB window around dsar page if audio_head wasn't found */
            if (!ring_map) {
                uint32_t fb_base = dsar1 & ~0xFFFU;
                uint32_t fb_len = 0x10000U;
                if (fb_base + fb_len > 0x08000000U) fb_len = 0x08000000U - fb_base;
                void *rm = mmap(NULL, fb_len, PROT_READ, MAP_SHARED, mem_fd, fb_base);
                if (rm != MAP_FAILED) {
                    ring_map = (uint8_t *)rm;
                    ring_base = fb_base;
                    ring_stride = 0x1000U;
                    ring_span = fb_len;
                    ring_map_len = fb_len;
                }
            }
            last_node = -1;
            last_frag_end = 0;
        }

        if (!ring_map) {
            usleep(4000);
            continue;
        }

        int node_idx = (int)((dsar1 - ring_base) / ring_stride);
        uint32_t frag_start = ring_base + (uint32_t)node_idx * ring_stride;

        int is_new = (node_idx != last_node) || (end_phys != last_frag_end) || (dsar1 < last_dsar);
        if (is_new && end_phys > frag_start) {
            uint32_t frag_len = end_phys - frag_start;
            if (frag_len > ring_stride) frag_len = ring_stride;
            if (frag_len > 65536U) frag_len = 65536U;
            uint32_t frame_bytes = (uint32_t)cur_ch * (uint32_t)(cur_bits / 8U);
            if (frame_bytes == 0) frame_bytes = 4U;
            frag_len = (frag_len / frame_bytes) * frame_bytes;

            if (frag_len > 0 && (frag_start - ring_base) + frag_len <= ring_map_len) {
                const uint8_t *src = ring_map + (frag_start - ring_base);
                uint32_t out_len = frag_len;
                uint8_t *dst = tx_buf + sizeof(rs97_audio_hdr_t);

                if (cur_bits == 16) {
                    copy_uncached_u32(dst, src, frag_len);
                } else {
                    /* Expand 8-bit signed PCM to S16_LE for universal host playback */
                    int16_t *d16 = (int16_t *)dst;
                    const volatile int8_t *s8 = (const volatile int8_t *)src;
                    for (uint32_t i = 0; i < frag_len; i++) {
                        d16[i] = (int16_t)((int16_t)s8[i] << 8);
                    }
                    out_len = frag_len * 2U;
                }

                rs97_audio_hdr_t *hdr = (rs97_audio_hdr_t *)tx_buf;
                hdr->magic = AUDIO_MAGIC;
                hdr->rate = cur_rate;
                hdr->channels = cur_ch;
                hdr->flags = g_spk_muted ? AUDIO_FLAG_MUTED : 0;
                hdr->reserved = 0;
                hdr->payload_len = out_len;

                if (send_all(cfd, tx_buf, sizeof(rs97_audio_hdr_t) + out_len) < 0) break;
                last_send_us = now_us();
                last_node = node_idx;
                last_frag_end = end_phys;
            }
        }
        last_dsar = dsar1;
        usleep(2000); /* HZ=250 -> ~3.85ms wakeups, well under 11-46ms audio fragments */
    }

done:
    if (client_muted_here && g_spk_muted) (void)set_speaker_mute_global(0);
    free(tx_buf);
    if (ring_map) munmap(ring_map, ring_map_len);
    munmap((void *)dmac, MMIO_MAP_SIZE);
    munmap((void *)aic,  MMIO_MAP_SIZE);
    close(mem_fd);
}

static void *audio_client_thread(void *arg) {
    int cfd = (int)(intptr_t)arg;
    run_audio_stream(cfd, 0);
    close(cfd);
    return NULL;
}

/* ==================== Minimal Built-in HTTP/1.1 Server (:80) ==================== */

static void url_decode(const char *src, char *dst, size_t max_len) {
    size_t i = 0;
    while (*src && i + 1 < max_len) {
        if (*src == '%' && isxdigit((unsigned char)src[1]) && isxdigit((unsigned char)src[2])) {
            char hx[3] = { src[1], src[2], 0 };
            dst[i++] = (char)strtol(hx, NULL, 16);
            src += 3;
        } else if (*src == '+') {
            dst[i++] = ' ';
            src++;
        } else {
            dst[i++] = *src++;
        }
    }
    dst[i] = '\0';
}

static int query_param(const char *query, const char *key, char *out, size_t out_sz) {
    if (!query || !*query) return -1;
    size_t klen = strlen(key);
    const char *p = query;
    while (*p) {
        if (strncmp(p, key, klen) == 0 && p[klen] == '=') {
            const char *val = p + klen + 1;
            const char *amp = strchr(val, '&');
            size_t raw_len = amp ? (size_t)(amp - val) : strlen(val);
            char tmp[1024];
            if (raw_len >= sizeof(tmp)) raw_len = sizeof(tmp) - 1;
            memcpy(tmp, val, raw_len);
            tmp[raw_len] = '\0';
            url_decode(tmp, out, out_sz);
            return 0;
        }
        p = strchr(p, '&');
        if (!p) break;
        p++;
    }
    return -1;
}

static int is_safe_rw_path(const char *path) {
    if (!path || path[0] != '/') return 0;
    if (strstr(path, "..") != NULL) return 0;
    return (strncmp(path, "/media/", 7) == 0 ||
            strcmp(path, "/media") == 0 ||
            strncmp(path, "/home/retrofw/", 14) == 0 ||
            strcmp(path, "/home/retrofw") == 0);
}

static void http_send_json(int fd, int code, const char *status, const char *body) {
    char hdr[512];
    size_t blen = strlen(body);
    int hlen = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: application/json; charset=utf-8\r\n"
        "Content-Length: %lu\r\n"
        "Cache-Control: no-store\r\n"
        "Connection: close\r\n\r\n",
        code, status, (unsigned long)blen);
    (void)send_all(fd, hdr, (size_t)hlen);
    (void)send_all(fd, body, blen);
}

static void json_escape(const char *src, char *dst, size_t max_len) {
    size_t o = 0;
    while (*src && o + 2 < max_len) {
        unsigned char c = (unsigned char)*src++;
        if (c == '"' || c == '\\') {
            dst[o++] = '\\'; dst[o++] = (char)c;
        } else if (c >= 0x20) {
            dst[o++] = (char)c;
        }
    }
    dst[o] = '\0';
}

static void http_serve_file(int fd, const char *filepath, const char *ctype, const char *dl_name) {
    struct stat st;
    if (stat(filepath, &st) < 0 || !S_ISREG(st.st_mode)) {
        http_send_json(fd, 404, "Not Found", "{\"error\":\"Not found\"}");
        return;
    }
    int f = open(filepath, O_RDONLY);
    if (f < 0) {
        http_send_json(fd, 403, "Forbidden", "{\"error\":\"Cannot open\"}");
        return;
    }
    char hdr[640];
    int hlen;
    if (dl_name && *dl_name) {
        hlen = snprintf(hdr, sizeof(hdr),
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: %s\r\n"
            "Content-Disposition: attachment; filename=\"%s\"\r\n"
            "Content-Length: %lu\r\n"
            "Cache-Control: no-store\r\n"
            "Connection: close\r\n\r\n",
            ctype, dl_name, (unsigned long)st.st_size);
    } else {
        hlen = snprintf(hdr, sizeof(hdr),
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: %s\r\n"
            "Content-Length: %lu\r\n"
            "Cache-Control: no-store\r\n"
            "Connection: close\r\n\r\n",
            ctype, (unsigned long)st.st_size);
    }
    if (send_all(fd, hdr, (size_t)hlen) == 0) {
        uint8_t buf[32768];
        ssize_t n;
        while ((n = read(f, buf, sizeof(buf))) > 0) {
            if (send_all(fd, buf, (size_t)n) < 0) break;
        }
    }
    close(f);
}

static void http_handle_status(int fd) {
    char tmp[512];
    int clk_mhz = 0;
    if (read_small_file("/proc/jz/clock", tmp, sizeof(tmp)) > 0) clk_mhz = atoi(tmp);

    int charging = 0, bat_mv = 0, bat_pct = 0;
    if (read_small_file("/proc/jz/battery", tmp, sizeof(tmp)) > 0) {
        unsigned long raw = strtoul(tmp, NULL, 10);
        charging = (raw & 0x80000000UL) ? 1 : 0;
        bat_mv = (int)(raw & 0xFFFFUL);
        bat_pct = (bat_mv <= 3450) ? 0 : (bat_mv >= 4180) ? 100 : (bat_mv - 3450) * 100 / (4180 - 3450);
    }

    int mem_total = 0, mem_free = 0;
    FILE *mf = fopen("/proc/meminfo", "r");
    if (mf) {
        char line[128];
        while (fgets(line, sizeof(line), mf)) {
            if (strncmp(line, "MemTotal:", 9) == 0) mem_total = atoi(line + 9) / 1024;
            else if (strncmp(line, "MemFree:", 8) == 0) mem_free += atoi(line + 8) / 1024;
            else if (strncmp(line, "Cached:", 7) == 0) mem_free += atoi(line + 7) / 1024;
        }
        fclose(mf);
    }

    char aux_str[160] = "idle", gc_str[160] = "idle";
    if (read_small_file("/proc/jz_aux_stat", tmp, sizeof(tmp)) > 0) {
        char *nl = strchr(tmp, '\n'); if (nl) *nl = 0;
        json_escape(tmp, aux_str, sizeof(aux_str));
    }
    if (read_small_file("/proc/gc200_stat", tmp, sizeof(tmp)) > 0) {
        char *nl = strchr(tmp, '\n'); if (nl) *nl = 0;
        json_escape(tmp, gc_str, sizeof(gc_str));
    }

    int vw = 0, vh = 0, vipu = 0;
    pthread_mutex_lock(&g_cap_lock);
    frame_view_t v;
    if (cap_acquire_view_locked(&g_cap, &v) == 0) {
        vw = v.width; vh = v.height; vipu = v.is_ipu;
    }
    pthread_mutex_unlock(&g_cap_lock);

    char dp[256];
    int has_win = (resolve_dock_file("rs97-dock.exe", dp, sizeof(dp)) == 0);
    int has_lin = (resolve_dock_file("RS97-Dock-Linux.sh", dp, sizeof(dp)) == 0) ||
                  (resolve_dock_file("rs97-dock-linux.tar.gz", dp, sizeof(dp)) == 0);
    int has_studio_win = (access(STUDIO_SHARE_DIR "/E-Reader-Plus-Studio-Windows.zip", R_OK) == 0);
    int has_studio_lin = (access(STUDIO_SHARE_DIR "/E-Reader-Plus-Studio-Linux-x86_64.tar.gz", R_OK) == 0);

    int has_er_studio = 0;
    char er_studio_ver[64] = "";
    if (read_small_file(EREADER_STUDIO_DIR "/version.txt", tmp, sizeof(tmp)) > 0) {
        char *nl = strpbrk(tmp, "\r\n"); if (nl) *nl = 0;
        if (tmp[0] && access(EREADER_STUDIO_DIR "/tts/nano_edge.ne8", R_OK) == 0) {
            has_er_studio = 1;
            json_escape(tmp, er_studio_ver, sizeof(er_studio_ver));
        }
    }

    char body[1400];
    snprintf(body, sizeof(body),
        "{\"clock_mhz\":%d,\"battery_mv\":%d,\"battery_pct\":%d,\"charging\":%s,"
        "\"backlight_off\":%s,\"speaker_muted\":%s,\"mem_free_mb\":%d,\"mem_total_mb\":%d,"
        "\"width\":%d,\"height\":%d,\"ipu\":%s,\"aux\":\"%s\",\"gc200\":\"%s\","
        "\"has_win_dock\":%s,\"has_lin_dock\":%s,"
        "\"has_studio_win\":%s,\"has_studio_lin\":%s,"
        "\"has_ereader_studio\":%s,\"ereader_studio_ver\":\"%s\"}",
        clk_mhz, bat_mv, bat_pct, charging ? "true" : "false",
        g_bl_off ? "true" : "false", g_spk_muted ? "true" : "false", mem_free, mem_total,
        vw, vh, vipu ? "true" : "false", aux_str, gc_str,
        has_win ? "true" : "false", has_lin ? "true" : "false",
        has_studio_win ? "true" : "false", has_studio_lin ? "true" : "false",
        has_er_studio ? "true" : "false", er_studio_ver);
    http_send_json(fd, 200, "OK", body);
}

static void http_handle_ls(int fd, const char *query) {
    char dirpath[512] = "/media/RETROFW";
    (void)query_param(query, "path", dirpath, sizeof(dirpath));
    if (!is_safe_rw_path(dirpath)) strcpy(dirpath, "/media/RETROFW");

    DIR *d = opendir(dirpath);
    if (!d) {
        http_send_json(fd, 404, "Not Found", "{\"error\":\"Cannot open directory\"}");
        return;
    }
    size_t cap = 65536;
    char *json = (char *)malloc(cap);
    if (!json) { closedir(d); return; }

    char esc_dir[640];
    json_escape(dirpath, esc_dir, sizeof(esc_dir));
    size_t pos = (size_t)snprintf(json, cap, "{\"path\":\"%s\",\"entries\":[", esc_dir);

    struct dirent *ent;
    int first = 1;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char full[1024];
        snprintf(full, sizeof(full), "%s/%s", dirpath, ent->d_name);
        struct stat st;
        if (stat(full, &st) < 0) continue;

        char esc_name[512];
        json_escape(ent->d_name, esc_name, sizeof(esc_name));
        if (pos + 640 >= cap) {
            cap *= 2;
            char *nj = (char *)realloc(json, cap);
            if (!nj) break;
            json = nj;
        }
        pos += (size_t)snprintf(json + pos, cap - pos,
            "%s{\"name\":\"%s\",\"dir\":%s,\"size\":%lu,\"mtime\":%lu}",
            first ? "" : ",", esc_name,
            S_ISDIR(st.st_mode) ? "true" : "false",
            S_ISDIR(st.st_mode) ? 0UL : (unsigned long)st.st_size,
            (unsigned long)st.st_mtime);
        first = 0;
    }
    closedir(d);
    pos += (size_t)snprintf(json + pos, cap - pos, "]}");
    http_send_json(fd, 200, "OK", json);
    free(json);
}

static int http_read_body(int fd, uint8_t *initial, size_t init_len, size_t content_len,
                          char *out, size_t out_max) {
    size_t want = content_len < (out_max - 1) ? content_len : (out_max - 1);
    size_t got = init_len < want ? init_len : want;
    if (got > 0) memcpy(out, initial, got);
    while (got < want) {
        ssize_t n = recv(fd, out + got, want - got, 0);
        if (n <= 0) break;
        got += (size_t)n;
    }
    out[got] = '\0';
    return (int)got;
}

static void http_handle_backup(int fd) {
    static const char *save_dirs[] = {
        "media/RETROFW/.eldrith",
        "media/RETROFW/.zangband",
        "media/RETROFW/.frogcomposband",
        "media/RETROFW/.openclaw",
        "media/RETROFW/.cataclysm-dda",
        "media/RETROFW/.ereader-plus",
        "home/retrofw/.pcsx4all",
        "home/retrofw/.pocketsnes",
    };
    char cmd[1024];
    size_t pos = (size_t)snprintf(cmd, sizeof(cmd),
        "tar -czf - --exclude=audiobooks --exclude=tts_cache -C /");
    int found = 0;
    for (size_t i = 0; i < sizeof(save_dirs) / sizeof(save_dirs[0]); i++) {
        char check[256];
        snprintf(check, sizeof(check), "/%s", save_dirs[i]);
        struct stat st;
        if (stat(check, &st) == 0 && S_ISDIR(st.st_mode)) {
            pos += (size_t)snprintf(cmd + pos, sizeof(cmd) - pos, " %s", save_dirs[i]);
            found++;
        }
    }
    if (found == 0) {
        http_send_json(fd, 404, "Not Found", "{\"error\":\"No save directories found\"}");
        return;
    }
    snprintf(cmd + pos, sizeof(cmd) - pos, " 2>/dev/null");

    FILE *fp = popen(cmd, "r");
    if (!fp) {
        http_send_json(fd, 500, "Error", "{\"error\":\"tar failed\"}");
        return;
    }
    const char *hdr =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: application/gzip\r\n"
        "Content-Disposition: attachment; filename=\"rs97-saves.tar.gz\"\r\n"
        "Cache-Control: no-store\r\n"
        "Connection: close\r\n\r\n";
    if (send_all(fd, hdr, strlen(hdr)) == 0) {
        uint8_t buf[32768];
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), fp)) > 0) {
            if (send_all(fd, buf, n) < 0) break;
        }
    }
    pclose(fp);
}

static void http_handle_exec(int fd, const char *query, uint8_t *init_body,
                             size_t init_len, size_t content_len) {
    char cwd[512] = "/home/retrofw";
    (void)query_param(query, "cwd", cwd, sizeof(cwd));
    if (cwd[0] != '/') strcpy(cwd, "/home/retrofw");

    char user_cmd[2048];
    http_read_body(fd, init_body, init_len, content_len, user_cmd, sizeof(user_cmd));

    /* Write command to a tiny temp script so quoting never breaks */
    char script_path[64];
    snprintf(script_path, sizeof(script_path), "/tmp/rs97_sh_%d.sh", (int)(now_us() & 0xFFFFF));
    FILE *sf = fopen(script_path, "w");
    if (!sf) {
        http_send_json(fd, 500, "Error", "{\"error\":\"tmp script failed\"}");
        return;
    }
    fprintf(sf, "cd '%s' 2>/dev/null || cd /home/retrofw\n", cwd);
    fprintf(sf, "%s\n", user_cmd);
    fprintf(sf, "printf '\\n__RS97_CWD__%%s\\n' \"$(pwd)\"\n");
    fclose(sf);

    char run_cmd[160];
    snprintf(run_cmd, sizeof(run_cmd), "/bin/sh %s 2>&1", script_path);
    FILE *fp = popen(run_cmd, "r");
    if (!fp) {
        unlink(script_path);
        http_send_json(fd, 500, "Error", "{\"error\":\"popen failed\"}");
        return;
    }

    const char *hdr =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/plain; charset=utf-8\r\n"
        "Cache-Control: no-store\r\n"
        "Connection: close\r\n\r\n";
    if (send_all(fd, hdr, strlen(hdr)) == 0) {
        char buf[4096];
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), fp)) > 0) {
            if (send_all(fd, buf, n) < 0) break;
        }
    }
    pclose(fp);
    unlink(script_path);
}

/* ==================== Persistent Pocket LLM Manager (api/llm) ==================== */

typedef struct {
    pid_t pid;
    int in_fd;
    int out_fd;
    int err_fd;
    char model_path[512];
    int aux_split;
    int spec;
    float temp;
} llm_proc_t;

static pthread_mutex_t g_llm_lock = PTHREAD_MUTEX_INITIALIZER;
static llm_proc_t g_llm = { .pid = -1, .in_fd = -1, .out_fd = -1, .err_fd = -1 };

static int find_llm_binary(char *out, size_t sz) {
    static const char *cands[] = {
        "/home/retrofw/bin/rsllm-mips",
        "/media/RETROFW/bin/rsllm-mips",
        "/media/RETROFW/llm/rsllm-mips",
        "/media/RETROFW/apps/rsllm-mips",
        "/tmp/rsllm-mips",
    };
    for (size_t i = 0; i < sizeof(cands) / sizeof(cands[0]); i++) {
        if (access(cands[i], X_OK) == 0) {
            snprintf(out, sz, "%s", cands[i]);
            return 0;
        }
    }
    out[0] = '\0';
    return -1;
}

static int llm_is_alive_locked(void) {
    if (g_llm.pid <= 0) return 0;
    int st = 0;
    pid_t r = waitpid(g_llm.pid, &st, WNOHANG);
    if (r == g_llm.pid || (r < 0 && errno == ECHILD)) {
        if (g_llm.in_fd >= 0) close(g_llm.in_fd);
        if (g_llm.out_fd >= 0) close(g_llm.out_fd);
        if (g_llm.err_fd >= 0) close(g_llm.err_fd);
        g_llm.pid = -1; g_llm.in_fd = g_llm.out_fd = g_llm.err_fd = -1;
        return 0;
    }
    return 1;
}

static void llm_stop_locked(void) {
    if (!llm_is_alive_locked()) return;
    if (g_llm.in_fd >= 0) {
        (void)write(g_llm.in_fd, "/quit\n", 6);
        close(g_llm.in_fd);
        g_llm.in_fd = -1;
    }
    for (int i = 0; i < 20; i++) {
        if (!llm_is_alive_locked()) break;
        usleep(50000);
    }
    if (g_llm.pid > 0) {
        kill(g_llm.pid, SIGTERM);
        usleep(100000);
        if (llm_is_alive_locked()) {
            kill(g_llm.pid, SIGKILL);
            waitpid(g_llm.pid, NULL, 0);
        }
    }
    if (g_llm.out_fd >= 0) close(g_llm.out_fd);
    if (g_llm.err_fd >= 0) close(g_llm.err_fd);
    g_llm.pid = -1; g_llm.in_fd = g_llm.out_fd = g_llm.err_fd = -1;
    g_llm.model_path[0] = '\0';
}

/* Drain stderr until "You> " prompt appears; optionally stream stdout to client fd */
static int llm_wait_prompt_locked(int stream_fd, char *err_log, size_t err_cap,
                                  char *stats_out, size_t stats_cap, int timeout_ms) {
    size_t elog_len = 0;
    if (err_log && err_cap > 0) err_log[0] = '\0';
    if (stats_out && stats_cap > 0) stats_out[0] = '\0';

    char err_tail[512] = {0};
    size_t etail_len = 0;
    uint64_t deadline = now_us() + (uint64_t)timeout_ms * 1000ULL;
    int got_prompt = 0;

    while (!g_stop && now_us() < deadline) {
        struct pollfd pfds[2];
        pfds[0].fd = g_llm.out_fd; pfds[0].events = POLLIN;
        pfds[1].fd = g_llm.err_fd; pfds[1].events = POLLIN;
        int r = poll(pfds, 2, got_prompt ? 30 : 250);
        if (r < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (r == 0) {
            if (got_prompt) break;
            if (!llm_is_alive_locked()) break;
            continue;
        }
        if (pfds[0].revents & POLLIN) {
            char buf[512];
            ssize_t n = read(g_llm.out_fd, buf, sizeof(buf));
            if (n > 0 && stream_fd >= 0) {
                if (send_all(stream_fd, buf, (size_t)n) < 0) return -1;
            }
        }
        if (pfds[1].revents & POLLIN) {
            char buf[512];
            ssize_t n = read(g_llm.err_fd, buf, sizeof(buf) - 1);
            if (n > 0) {
                buf[n] = '\0';
                if (err_log && elog_len + (size_t)n + 1 < err_cap) {
                    memcpy(err_log + elog_len, buf, (size_t)n);
                    elog_len += (size_t)n;
                    err_log[elog_len] = '\0';
                }
                if (etail_len + (size_t)n >= sizeof(err_tail)) {
                    size_t keep = sizeof(err_tail) / 2;
                    memmove(err_tail, err_tail + etail_len - keep, keep);
                    etail_len = keep;
                }
                memcpy(err_tail + etail_len, buf, (size_t)n);
                etail_len += (size_t)n;
                err_tail[etail_len] = '\0';

                if (stats_out && stats_cap > 0) {
                    char *sp = strstr(err_tail, "[stats]");
                    if (sp) {
                        char *nl = strchr(sp, '\n');
                        size_t slen = nl ? (size_t)(nl - sp) : strlen(sp);
                        if (slen >= stats_cap) slen = stats_cap - 1;
                        memcpy(stats_out, sp, slen);
                        stats_out[slen] = '\0';
                    }
                }
                if (strstr(err_tail, "You> ") != NULL) {
                    got_prompt = 1;
                }
            } else if (n == 0) {
                break;
            }
        }
        if ((pfds[0].revents & POLLHUP) && (pfds[1].revents & POLLHUP)) break;
    }
    return got_prompt ? 0 : -1;
}

static void http_handle_llm_info(int fd) {
    char bin_path[256];
    int has_bin = (find_llm_binary(bin_path, sizeof(bin_path)) == 0);

    static const char *scan_dirs[] = {
        "/media/RETROFW/llm",
        "/media/RETROFW/models",
        "/media/RETROFW",
        "/home/retrofw/llm",
        "/home/retrofw",
        "/tmp",
    };

    char models_json[4096];
    size_t mpos = 0;
    models_json[mpos++] = '[';
    int first = 1;

    for (size_t i = 0; i < sizeof(scan_dirs) / sizeof(scan_dirs[0]); i++) {
        DIR *d = opendir(scan_dirs[i]);
        if (!d) continue;
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL) {
            size_t nlen = strlen(ent->d_name);
            if (nlen > 6 && nlen < 220 && strcmp(ent->d_name + nlen - 6, ".rsllm") == 0) {
                char full[300], esc[640];
                snprintf(full, sizeof(full), "%s/%.220s", scan_dirs[i], ent->d_name);
                struct stat st;
                unsigned long mb = (stat(full, &st) == 0) ? (unsigned long)(st.st_size / (1024 * 1024)) : 0;
                json_escape(full, esc, sizeof(esc));
                if (mpos + strlen(esc) + 64 < sizeof(models_json)) {
                    mpos += (size_t)snprintf(models_json + mpos, sizeof(models_json) - mpos,
                        "%s{\"path\":\"%s\",\"mb\":%lu}", first ? "" : ",", esc, mb);
                    first = 0;
                }
            }
        }
        closedir(d);
    }
    models_json[mpos++] = ']';
    models_json[mpos] = '\0';

    pthread_mutex_lock(&g_llm_lock);
    int running = llm_is_alive_locked();
    char esc_bin[300], esc_mod[600];
    json_escape(bin_path, esc_bin, sizeof(esc_bin));
    json_escape(g_llm.model_path, esc_mod, sizeof(esc_mod));
    int aux = g_llm.aux_split, spec = g_llm.spec;
    float temp = g_llm.temp;
    pthread_mutex_unlock(&g_llm_lock);

    char body[5600];
    snprintf(body, sizeof(body),
        "{\"has_bin\":%s,\"bin_path\":\"%s\",\"running\":%s,\"active_model\":\"%s\","
        "\"aux_split\":%d,\"spec\":%s,\"temp\":%.2f,\"models\":%s}",
        has_bin ? "true" : "false", esc_bin,
        running ? "true" : "false", esc_mod,
        aux, spec ? "true" : "false", temp, models_json);
    http_send_json(fd, 200, "OK", body);
}

static void http_handle_llm_start(int fd, const char *query) {
    char bin_path[256];
    if (find_llm_binary(bin_path, sizeof(bin_path)) < 0) {
        http_send_json(fd, 404, "Not Found", "{\"error\":\"rsllm-mips binary not found on handheld\"}");
        return;
    }
    char model_path[512] = {0};
    if (query_param(query, "model", model_path, sizeof(model_path)) < 0 ||
        strstr(model_path, "..") != NULL || access(model_path, R_OK) != 0) {
        http_send_json(fd, 400, "Bad Request", "{\"error\":\"Valid .rsllm model path required\"}");
        return;
    }
    char pval[32];
    int aux_split = 40, spec = 1, max_new = 256;
    float temp = 0.35f;
    if (query_param(query, "aux_split", pval, sizeof(pval)) == 0) aux_split = atoi(pval);
    if (query_param(query, "spec", pval, sizeof(pval)) == 0) spec = atoi(pval);
    if (query_param(query, "temp", pval, sizeof(pval)) == 0) temp = strtof(pval, NULL);
    if (query_param(query, "max_new", pval, sizeof(pval)) == 0) max_new = atoi(pval);
    if (max_new < 16) max_new = 16;
    if (max_new > 1024) max_new = 1024;

    pthread_mutex_lock(&g_llm_lock);
    llm_stop_locked();

    int pin[2], pout[2], perr[2];
    if (pipe(pin) < 0 || pipe(pout) < 0 || pipe(perr) < 0) {
        pthread_mutex_unlock(&g_llm_lock);
        http_send_json(fd, 500, "Error", "{\"error\":\"pipe failed\"}");
        return;
    }

    pid_t pid = fork();
    if (pid == 0) {
        dup2(pin[0], STDIN_FILENO);
        dup2(pout[1], STDOUT_FILENO);
        dup2(perr[1], STDERR_FILENO);
        close(pin[0]); close(pin[1]);
        close(pout[0]); close(pout[1]);
        close(perr[0]); close(perr[1]);

        char s_aux[16], s_temp[16], s_max[16];
        snprintf(s_aux, sizeof(s_aux), "%d", aux_split);
        snprintf(s_temp, sizeof(s_temp), "%.2f", temp);
        snprintf(s_max, sizeof(s_max), "%d", max_new);

        const char *argv[16];
        int argc = 0;
        argv[argc++] = bin_path;
        argv[argc++] = "-m";
        argv[argc++] = model_path;
        argv[argc++] = "--chat";
        argv[argc++] = "--aux-split";
        argv[argc++] = s_aux;
        argv[argc++] = "--temp";
        argv[argc++] = s_temp;
        argv[argc++] = "-n";
        argv[argc++] = s_max;
        if (spec) argv[argc++] = "--spec";
        argv[argc] = NULL;
        execv(bin_path, (char *const *)argv);
        _exit(127);
    }

    close(pin[0]); close(pout[1]); close(perr[1]);
    if (pid < 0) {
        close(pin[1]); close(pout[0]); close(perr[0]);
        pthread_mutex_unlock(&g_llm_lock);
        http_send_json(fd, 500, "Error", "{\"error\":\"fork failed\"}");
        return;
    }

    g_llm.pid = pid;
    g_llm.in_fd = pin[1];
    g_llm.out_fd = pout[0];
    g_llm.err_fd = perr[0];
    snprintf(g_llm.model_path, sizeof(g_llm.model_path), "%s", model_path);
    g_llm.aux_split = aux_split;
    g_llm.spec = spec;
    g_llm.temp = temp;

    char log_buf[2048];
    int rc = llm_wait_prompt_locked(-1, log_buf, sizeof(log_buf), NULL, 0, 30000);
    if (rc < 0) {
        llm_stop_locked();
        pthread_mutex_unlock(&g_llm_lock);
        char esc[2400], body[2600];
        json_escape(log_buf, esc, sizeof(esc));
        snprintf(body, sizeof(body), "{\"error\":\"Model failed to start\",\"log\":\"%s\"}", esc);
        http_send_json(fd, 500, "Error", body);
        return;
    }
    pthread_mutex_unlock(&g_llm_lock);

    char esc[2400], body[2600];
    json_escape(log_buf, esc, sizeof(esc));
    snprintf(body, sizeof(body), "{\"ok\":true,\"log\":\"%s\"}", esc);
    http_send_json(fd, 200, "OK", body);
}

static void http_handle_llm_chat(int fd, uint8_t *init_body, size_t init_len, size_t content_len) {
    char prompt[1800];
    http_read_body(fd, init_body, init_len, content_len, prompt, sizeof(prompt));
    /* Flatten embedded newlines to spaces since --chat reads 1 line per turn */
    for (char *p = prompt; *p; p++) {
        if (*p == '\n' || *p == '\r') *p = ' ';
    }

    pthread_mutex_lock(&g_llm_lock);
    if (!llm_is_alive_locked()) {
        pthread_mutex_unlock(&g_llm_lock);
        http_send_json(fd, 409, "Conflict", "{\"error\":\"LLM not running — click Start Model first\"}");
        return;
    }

    const char *hdr =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/plain; charset=utf-8\r\n"
        "Cache-Control: no-store\r\n"
        "Connection: close\r\n\r\n";
    if (send_all(fd, hdr, strlen(hdr)) < 0) {
        pthread_mutex_unlock(&g_llm_lock);
        return;
    }

    size_t plen = strlen(prompt);
    (void)write(g_llm.in_fd, prompt, plen);
    (void)write(g_llm.in_fd, "\n", 1);

    char stats[256];
    (void)llm_wait_prompt_locked(fd, NULL, 0, stats, sizeof(stats), 180000);
    if (stats[0]) {
        char trailer[300];
        int tlen = snprintf(trailer, sizeof(trailer), "\n__RS97_STATS__%s", stats);
        if (tlen > 0) (void)send_all(fd, trailer, (size_t)tlen);
    }
    pthread_mutex_unlock(&g_llm_lock);
}

static void http_handle_llm_reset(int fd) {
    pthread_mutex_lock(&g_llm_lock);
    if (!llm_is_alive_locked()) {
        pthread_mutex_unlock(&g_llm_lock);
        http_send_json(fd, 409, "Conflict", "{\"error\":\"LLM not running\"}");
        return;
    }
    (void)write(g_llm.in_fd, "/reset\n", 7);
    (void)llm_wait_prompt_locked(-1, NULL, 0, NULL, 0, 5000);
    pthread_mutex_unlock(&g_llm_lock);
    http_send_json(fd, 200, "OK", "{\"ok\":true}");
}

static void http_handle_llm_stop(int fd) {
    pthread_mutex_lock(&g_llm_lock);
    llm_stop_locked();
    pthread_mutex_unlock(&g_llm_lock);
    http_send_json(fd, 200, "OK", "{\"ok\":true}");
}

static void *http_client_thread(void *arg) {
    int cfd = (int)(intptr_t)arg;
    struct timeval tv = { .tv_sec = 5, .tv_usec = 0 };
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    char req[4096];
    size_t got = 0;
    char *hdr_end = NULL;
    while (got + 1 < sizeof(req)) {
        ssize_t n = recv(cfd, req + got, sizeof(req) - 1 - got, 0);
        if (n <= 0) break;
        got += (size_t)n;
        req[got] = '\0';
        hdr_end = strstr(req, "\r\n\r\n");
        if (hdr_end) break;
    }
    if (!hdr_end) { close(cfd); return NULL; }

    char method[16] = {0}, target[1024] = {0};
    if (sscanf(req, "%15s %1023s", method, target) != 2) { close(cfd); return NULL; }

    char *query = strchr(target, '?');
    if (query) { *query = '\0'; query++; }
    else query = "";

    /* Parse Content-Length if present */
    size_t content_len = 0;
    char *cl = strcasestr(req, "\r\nContent-Length:");
    if (cl && cl < hdr_end) content_len = (size_t)strtoull(cl + 17, NULL, 10);
    size_t body_in_req = got - (size_t)((hdr_end + 4) - req);
    uint8_t *initial_body = (uint8_t *)(hdr_end + 4);

    if (strcmp(method, "GET") == 0 && (strcmp(target, "/") == 0 || strcmp(target, "/index.html") == 0)) {
        char idxp[256];
        if (resolve_dock_file("index.html", idxp, sizeof(idxp)) == 0)
            http_serve_file(cfd, idxp, "text/html; charset=utf-8", NULL);
        else
            http_send_json(cfd, 404, "Not Found", "{\"error\":\"Web portal not installed\"}");
    } else if (strcmp(method, "GET") == 0 && strcmp(target, "/api/status") == 0) {
        http_handle_status(cfd);
    } else if (strcmp(method, "POST") == 0 && strcmp(target, "/api/backlight") == 0) {
        int off = toggle_backlight_global();
        http_send_json(cfd, 200, "OK", off ? "{\"backlight_off\":true}" : "{\"backlight_off\":false}");
    } else if (strcmp(method, "POST") == 0 && strcmp(target, "/api/mute") == 0) {
        int muted = set_speaker_mute_global(-1);
        http_send_json(cfd, 200, "OK", muted ? "{\"speaker_muted\":true}" : "{\"speaker_muted\":false}");
    } else if (strcmp(method, "GET") == 0 && strcmp(target, "/api/audio") == 0) {
        const char *hdr =
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: application/octet-stream\r\n"
            "Cache-Control: no-store\r\n"
            "Connection: close\r\n\r\n";
        if (send_all(cfd, hdr, strlen(hdr)) == 0) {
            run_audio_stream(cfd, 1);
        }
    } else if (strcmp(method, "GET") == 0 && strcmp(target, "/api/stream") == 0) {
        int fps = 60, down = 1;
        char pval[32];
        if (query_param(query, "fps", pval, sizeof(pval)) == 0) fps = atoi(pval);
        if (query_param(query, "down", pval, sizeof(pval)) == 0) down = atoi(pval);
        const char *hdr =
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: application/octet-stream\r\n"
            "Cache-Control: no-store\r\n"
            "Connection: close\r\n\r\n";
        if (send_all(cfd, hdr, strlen(hdr)) == 0) {
            run_video_stream(cfd, 1, fps, down);
        }
    } else if (strcmp(method, "GET") == 0 && strcmp(target, "/api/ls") == 0) {
        http_handle_ls(cfd, query);
    } else if (strcmp(method, "GET") == 0 && strcmp(target, "/api/file") == 0) {
        char fpath[512] = {0};
        if (query_param(query, "path", fpath, sizeof(fpath)) == 0 && is_safe_rw_path(fpath)) {
            const char *base = strrchr(fpath, '/');
            http_serve_file(cfd, fpath, "application/octet-stream", base ? base + 1 : "file.bin");
        } else {
            http_send_json(cfd, 403, "Forbidden", "{\"error\":\"Invalid path\"}");
        }
    } else if (strcmp(method, "POST") == 0 && strcmp(target, "/api/upload") == 0) {
        char fpath[512] = {0};
        if (query_param(query, "path", fpath, sizeof(fpath)) != 0 || !is_safe_rw_path(fpath)) {
            http_send_json(cfd, 403, "Forbidden", "{\"error\":\"Invalid upload path\"}");
        } else {
            int out = open(fpath, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (out < 0) {
                http_send_json(cfd, 500, "Error", "{\"error\":\"Cannot create file\"}");
            } else {
                size_t rem = content_len;
                size_t first = body_in_req < rem ? body_in_req : rem;
                if (first > 0) { (void)write(out, initial_body, first); rem -= first; }
                uint8_t buf[32768];
                while (rem > 0) {
                    size_t want = rem < sizeof(buf) ? rem : sizeof(buf);
                    ssize_t n = recv(cfd, buf, want, 0);
                    if (n <= 0) break;
                    (void)write(out, buf, (size_t)n);
                    rem -= (size_t)n;
                }
                close(out);
                if (rem == 0) http_send_json(cfd, 200, "OK", "{\"ok\":true}");
                else http_send_json(cfd, 500, "Error", "{\"error\":\"Upload truncated\"}");
            }
        }
    } else if (strcmp(method, "POST") == 0 && strcmp(target, "/api/mkdir") == 0) {
        char fpath[512] = {0};
        if (query_param(query, "path", fpath, sizeof(fpath)) == 0 && is_safe_rw_path(fpath) &&
            mkdir(fpath, 0755) == 0) {
            http_send_json(cfd, 200, "OK", "{\"ok\":true}");
        } else {
            http_send_json(cfd, 400, "Bad Request", "{\"error\":\"mkdir failed\"}");
        }
    } else if (strcmp(method, "POST") == 0 && strcmp(target, "/api/rm") == 0) {
        char fpath[512] = {0};
        if (query_param(query, "path", fpath, sizeof(fpath)) == 0 && is_safe_rw_path(fpath) &&
            strcmp(fpath, "/media/RETROFW") != 0 && strcmp(fpath, "/home/retrofw") != 0) {
            int rc = unlink(fpath);
            if (rc < 0) rc = rmdir(fpath);
            if (rc == 0) http_send_json(cfd, 200, "OK", "{\"ok\":true}");
            else http_send_json(cfd, 400, "Bad Request", "{\"error\":\"delete failed\"}");
        } else {
            http_send_json(cfd, 403, "Forbidden", "{\"error\":\"Invalid path\"}");
        }
    } else if (strcmp(method, "GET") == 0 && strcmp(target, "/api/backup") == 0) {
        http_handle_backup(cfd);
    } else if (strcmp(method, "POST") == 0 && strcmp(target, "/api/exec") == 0) {
        http_handle_exec(cfd, query, initial_body, body_in_req, content_len);
    } else if (strcmp(method, "GET") == 0 && strcmp(target, "/api/llm/info") == 0) {
        http_handle_llm_info(cfd);
    } else if (strcmp(method, "POST") == 0 && strcmp(target, "/api/llm/start") == 0) {
        http_handle_llm_start(cfd, query);
    } else if (strcmp(method, "POST") == 0 && strcmp(target, "/api/llm/chat") == 0) {
        http_handle_llm_chat(cfd, initial_body, body_in_req, content_len);
    } else if (strcmp(method, "POST") == 0 && strcmp(target, "/api/llm/reset") == 0) {
        http_handle_llm_reset(cfd);
    } else if (strcmp(method, "POST") == 0 && strcmp(target, "/api/llm/stop") == 0) {
        http_handle_llm_stop(cfd);
    } else if (strcmp(method, "GET") == 0 && strcmp(target, "/api/studio/file") == 0) {
        char rel[160] = {0};
        if (query_param(query, "name", rel, sizeof(rel)) == 0 && rel[0] &&
            rel[0] != '/' && strstr(rel, "..") == NULL && strchr(rel, '\\') == NULL) {
            char full[384];
            snprintf(full, sizeof(full), "%s/%s", EREADER_STUDIO_DIR, rel);
            const char *base = strrchr(rel, '/');
            http_serve_file(cfd, full, "application/octet-stream", base ? base + 1 : rel);
        } else {
            http_send_json(cfd, 403, "Forbidden", "{\"error\":\"Invalid studio file\"}");
        }
    } else if (strcmp(method, "GET") == 0 && strncmp(target, "/download/", 10) == 0) {
        const char *name = target + 10;
        if (*name && strlen(name) < 120 && strchr(name, '/') == NULL && strstr(name, "..") == NULL) {
            char full[256];
            if (resolve_dock_file(name, full, sizeof(full)) != 0) {
                snprintf(full, sizeof(full), "%s/%s", STUDIO_SHARE_DIR, name);
            }
            http_serve_file(cfd, full, "application/octet-stream", name);
        } else {
            http_send_json(cfd, 404, "Not Found", "{\"error\":\"Not found\"}");
        }
    } else {
        http_send_json(cfd, 404, "Not Found", "{\"error\":\"Not found\"}");
    }

    close(cfd);
    return NULL;
}

static int make_listener(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)port);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 || listen(fd, 8) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void spawn_detached(void *(*fn)(void *), int cfd) {
    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 131072); /* lean 128 KB stack */
    if (pthread_create(&th, &attr, fn, (void *)(intptr_t)cfd) != 0) {
        close(cfd);
    }
    pthread_attr_destroy(&attr);
}

int main(int argc, char **argv) {
    int stream_port = (argc > 1) ? atoi(argv[1]) : STREAM_PORT;
    int http_port   = (argc > 2) ? atoi(argv[2]) : HTTP_PORT;
    int audio_port  = (argc > 3) ? atoi(argv[3]) : AUDIO_PORT;

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);

    int cur = read_backlight();
    if (cur > 0) g_saved_bl = cur;

    if (cap_init(&g_cap) < 0) return 1;

    int lfd_stream = make_listener(stream_port);
    int lfd_http   = make_listener(http_port);
    int lfd_audio  = make_listener(audio_port);
    if (lfd_stream < 0 && lfd_http < 0 && lfd_audio < 0) {
        cap_fini(&g_cap);
        return 1;
    }

    struct pollfd pfds[3];
    int nfds = 0;
    if (lfd_stream >= 0) { pfds[nfds].fd = lfd_stream; pfds[nfds].events = POLLIN; nfds++; }
    if (lfd_http >= 0)   { pfds[nfds].fd = lfd_http;   pfds[nfds].events = POLLIN; nfds++; }
    if (lfd_audio >= 0)  { pfds[nfds].fd = lfd_audio;  pfds[nfds].events = POLLIN; nfds++; }

    while (!g_stop) {
        int r = poll(pfds, (nfds_t)nfds, 1000);
        if (r <= 0) continue;
        for (int i = 0; i < nfds; i++) {
            if (!(pfds[i].revents & POLLIN)) continue;
            struct sockaddr_in cli;
            socklen_t clen = sizeof(cli);
            int cfd = accept(pfds[i].fd, (struct sockaddr *)&cli, &clen);
            if (cfd < 0) continue;
            if (pfds[i].fd == lfd_stream) spawn_detached(native_client_thread, cfd);
            else if (pfds[i].fd == lfd_audio) spawn_detached(audio_client_thread, cfd);
            else spawn_detached(http_client_thread, cfd);
        }
    }

    if (g_spk_muted) (void)set_speaker_mute_global(0);
    if (g_bl_off) toggle_backlight_global();
    if (lfd_stream >= 0) close(lfd_stream);
    if (lfd_http >= 0) close(lfd_http);
    if (lfd_audio >= 0) close(lfd_audio);
    pthread_mutex_lock(&g_llm_lock);
    llm_stop_locked();
    pthread_mutex_unlock(&g_llm_lock);
    cap_fini(&g_cap);
    return 0;
}
