#ifndef NAPKIN_WIN_DAMAGE_H
#define NAPKIN_WIN_DAMAGE_H
#include <stdint.h>
#include <stddef.h>
#include <string.h>

typedef struct { int left, top, right, bottom; } NkDamage;

// Convert straight into the retained DIB. Fold comparisons in cache-line-sized
// blocks so a large pan does not pay for a branch on each pixel.
static NkDamage nk_update_dib(uint32_t *dst, const uint32_t *src, int w, int h, int full) {
    NkDamage dirty = {w, h, 0, 0};
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; x += 16) {
            const int count = w - x < 16 ? w - x : 16;
            uint32_t block[16];
            for (int i = 0; i < count; ++i) {
                const uint32_t v = src[x + i];
                block[i] = (v & 0xff00ff00u) | ((v & 255u) << 16) | ((v >> 16) & 255u);
            }
            const size_t bytes = (size_t)count * sizeof(uint32_t);
            if (!full && !memcmp(dst + x, block, bytes)) continue;
            memcpy(dst + x, block, bytes);
            if (x < dirty.left) dirty.left = x;
            if (x + count > dirty.right) dirty.right = x + count;
            if (y < dirty.top) dirty.top = y;
            dirty.bottom = y + 1;
        }
        src += w;
        dst += w;
    }
    return dirty;
}
#endif
