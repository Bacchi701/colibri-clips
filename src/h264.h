// Recorre las unidades NAL de un flujo H.264 en formato Annex B.
#pragma once
#include <stdint.h>

template <class F>
void for_each_nal(const uint8_t* p, uint32_t n, F f) {
    uint32_t begin = 0;
    bool open = false;
    for (uint32_t i = 0; i + 3 <= n;) {
        if (p[i + 2] > 1) {
            i += 3;
        } else if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1) {
            if (open) {
                uint32_t e = i;
                while (e > begin && p[e - 1] == 0) e--;
                if (e > begin) f(p + begin, e - begin);
            }
            begin = i + 3;
            open = true;
            i += 3;
        } else {
            i++;
        }
    }
    if (open && begin < n) {
        uint32_t e = n;
        while (e > begin && p[e - 1] == 0) e--;
        if (e > begin) f(p + begin, e - begin);
    }
}
