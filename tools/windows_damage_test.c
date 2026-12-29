// Portable correctness test for the native Windows DIB presentation path.
#include "../pkg/mac/native/win_damage.h"
#include <assert.h>

int main(void) {
    uint32_t src[67 * 9] = {0}, dst[67 * 9 + 1] = {0};
    for (int w = 1; w <= 67; ++w) {
        dst[w * 9] = 0xabcdu;
        NkDamage d = nk_update_dib(dst, src, w, 9, 1);
        assert(!d.left && !d.top && d.right == w && d.bottom == 9);
        assert(!nk_update_dib(dst, src, w, 9, 0).bottom);
        for (int i = 0; i < w * 9; ++i) {
            int x = i % w, y = i / w;
            src[i] ^= 0xa1b2c3d4u;
            d = nk_update_dib(dst, src, w, 9, 0);
            assert(d.top == y && d.bottom == y + 1);
            assert(d.left <= x && d.right > x && d.right <= w && d.right - d.left <= 16);
            assert(dst[i] == (src[i] ? 0xa1d4c3b2u : 0));
        }
        src[0] ^= 1;
        src[w * 9 - 1] ^= 1;
        d = nk_update_dib(dst, src, w, 9, 0);
        assert(!d.left && !d.top && d.right == w && d.bottom == 9);
        assert(dst[w * 9] == 0xabcdu);
        memset(src, 0, sizeof src);
    }
    return 0;
}
