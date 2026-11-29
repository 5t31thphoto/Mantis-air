// The boot splash's run format (tools/art/splash.py writes it), read a pixel at a time straight into the strips: no
// buffer. A byte under 64 is two pixels (colours b >> 3, then b & 7); 64 and up is a run of one colour ((b - 64) & 7),
// (b - 64) / 8 + 2 pixels long (2..25).
#pragma once
#include <stdint.h>
namespace mantis {
struct SplashReader {
    const uint8_t* p; const uint16_t* pal; int run = 0; uint16_t col = 0; bool pend = false; uint16_t pc = 0;
    SplashReader(const uint8_t* data, const uint16_t* palette) : p(data), pal(palette) {}
    inline uint16_t next() {
        if (run) { run--; return col; }
        if (pend) { pend = false; return pc; }
        const uint8_t b = *p++;
        if (b < 64) { pc = pal[b & 7]; pend = true; return pal[b >> 3]; }
        const uint8_t v = (uint8_t)(b - 64);
        col = pal[v & 7]; run = (v >> 3) + 1;                         // (this pixel, then the rest of the run)
        return col;
    }
};
}
