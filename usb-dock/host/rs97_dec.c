/*
 * rs97_dec.c — Native C zero-overhead RLE16 & dirty-row decoder for rs97_dock.py
 * Build: gcc -O3 -shared -fPIC rs97_dec.c -o librs97dec.so
 */
#include <stdint.h>
#include <string.h>

void rs97_decode_dirty_raw(const uint8_t *payload, uint32_t plen,
                           uint8_t *fb, int w, int h, int bpp) {
    uint32_t row_bytes = (uint32_t)(w * bpp);
    uint32_t step = 2 + row_bytes;
    uint32_t pos = 0;
    while (pos + step <= plen) {
        uint16_t y = (uint16_t)(payload[pos] | ((uint16_t)payload[pos + 1] << 8));
        pos += 2;
        if (y < (uint16_t)h) {
            memcpy(fb + (size_t)y * row_bytes, payload + pos, row_bytes);
        }
        pos += row_bytes;
    }
}

void rs97_decode_dirty_rle16(const uint8_t *payload, uint32_t plen,
                             uint8_t *fb, int w, int h) {
    uint32_t row_bytes = (uint32_t)(w * 2);
    uint32_t pos = 0;
    while (pos + 4 <= plen) {
        uint16_t y  = (uint16_t)(payload[pos]     | ((uint16_t)payload[pos + 1] << 8));
        uint16_t lf = (uint16_t)(payload[pos + 2] | ((uint16_t)payload[pos + 3] << 8));
        pos += 4;
        uint32_t dlen = lf & 0x7FFFU;
        if (pos + dlen > plen) break;

        if (y < (uint16_t)h) {
            uint8_t *dst = fb + (size_t)y * row_bytes;
            if ((lf & 0x8000U) && dlen == row_bytes) {
                memcpy(dst, payload + pos, row_bytes);
            } else {
                const uint8_t *s = payload + pos;
                const uint8_t *s_end = s + dlen;
                uint16_t *d = (uint16_t *)dst;
                uint16_t *d_end = d + w;
                while (s < s_end && d < d_end) {
                    uint8_t tok = *s++;
                    if (tok & 0x80U) {
                        int run = (int)(tok & 0x7FU) + 2;
                        if (s + 2 > s_end) break;
                        uint16_t px = (uint16_t)(s[0] | ((uint16_t)s[1] << 8));
                        s += 2;
                        if (d + run > d_end) run = (int)(d_end - d);
                        while (run-- > 0) *d++ = px;
                    } else {
                        int lit = (int)(tok & 0x7FU) + 1;
                        int avail = (int)((s_end - s) / 2);
                        if (lit > avail) lit = avail;
                        if (d + lit > d_end) lit = (int)(d_end - d);
                        memcpy(d, s, (size_t)lit * 2);
                        s += (size_t)lit * 2;
                        d += lit;
                    }
                }
            }
        }
        pos += dlen;
    }
}

void rs97_decode_dirty_pal8_rle(const uint8_t *payload, uint32_t plen,
                                uint8_t *fb, int w, int h) {
    if (plen < 2) return;
    uint16_t ncolors = (uint16_t)(payload[0] | ((uint16_t)payload[1] << 8));
    if (ncolors == 0 || ncolors > 256) return;
    uint32_t pos = 2U + (uint32_t)ncolors * 2U;
    if (pos > plen) return;

    uint16_t pal[256];
    for (uint16_t i = 0; i < ncolors; i++) {
        uint32_t off = 2U + (uint32_t)i * 2U;
        pal[i] = (uint16_t)(payload[off] | ((uint16_t)payload[off + 1] << 8));
    }

    uint32_t row_bytes = (uint32_t)(w * 2);
    while (pos + 4 <= plen) {
        uint16_t y  = (uint16_t)(payload[pos]     | ((uint16_t)payload[pos + 1] << 8));
        uint16_t lf = (uint16_t)(payload[pos + 2] | ((uint16_t)payload[pos + 3] << 8));
        pos += 4;
        uint32_t dlen = lf & 0x7FFFU;
        if (pos + dlen > plen) break;

        if (y < (uint16_t)h) {
            uint16_t *d = (uint16_t *)(fb + (size_t)y * row_bytes);
            uint16_t *d_end = d + w;
            const uint8_t *s = payload + pos;
            const uint8_t *s_end = s + dlen;
            if ((lf & 0x8000U) && (int)dlen == w) {
                for (int x = 0; x < w; x++) {
                    uint8_t idx = s[x];
                    d[x] = (idx < ncolors) ? pal[idx] : 0;
                }
            } else {
                while (s < s_end && d < d_end) {
                    uint8_t tok = *s++;
                    if (tok & 0x80U) {
                        int run = (int)(tok & 0x7FU) + 2;
                        if (s >= s_end) break;
                        uint8_t idx = *s++;
                        uint16_t px = (idx < ncolors) ? pal[idx] : 0;
                        if (d + run > d_end) run = (int)(d_end - d);
                        while (run-- > 0) *d++ = px;
                    } else {
                        int lit = (int)(tok & 0x7FU) + 1;
                        int avail = (int)(s_end - s);
                        if (lit > avail) lit = avail;
                        if (d + lit > d_end) lit = (int)(d_end - d);
                        for (int k = 0; k < lit; k++) {
                            uint8_t idx = *s++;
                            *d++ = (idx < ncolors) ? pal[idx] : 0;
                        }
                    }
                }
            }
        }
        pos += dlen;
    }
}
