#include "display.h"
#include "render.h"
#include <M5Unified.h>
#include <string.h>
#include <stdlib.h>
#include "mem.h"
#include "art_splash.h"
#include "splash_rle.h"
#ifndef HOST
#include <esp_heap_caps.h>
#include <esp_timer.h>
#endif

namespace mantis {

static constexpr int DW = FB_W * 2, DH = FB_H * 2;

static M5Canvas s_fbA(&M5.Display), s_fbB(&M5.Display);
static M5Canvas* s_fb[2] = {&s_fbA, &s_fbB};
static int s_cur = 0;
static bool s_double = false;
static TaskHandle_t s_dispTask = nullptr;
static SemaphoreHandle_t s_dispIdle = nullptr;
static volatile int s_pushIdx = 0;
static uint16_t* s_ov = nullptr;
static bool s_ovOn = false;
static uint8_t s_ovRow[DH];
static uint32_t s_ovGen = 1;                         // bumped whenever someone clears or switches the overlay
static bool s_forceFull = true;                      // the next present sends the whole screen (the overlay changed)
static inline uint16_t swap16(uint16_t v) { return (uint16_t)((v >> 8) | (v << 8)); }

static void displayWaitIdle();
uint16_t* overlayBuffer() {
    displayWaitIdle();                                  // the screen core may still be reading it
    if (!s_ov) {
#ifdef HOST
        s_ov = (uint16_t*)calloc(DW * DH, sizeof(uint16_t));
#else
        s_ov = (uint16_t*)heap_caps_calloc(DW * DH, sizeof(uint16_t), MALLOC_CAP_SPIRAM);
        if (!s_ov) s_ov = (uint16_t*)calloc(DW * DH, sizeof(uint16_t));
#endif
    }
    return s_ov;
}
void overlayClear() { s_ovGen++; s_forceFull = true; if (overlayBuffer()) memset(s_ov, 0, DW * DH * sizeof(uint16_t)); }   // (overlayBuffer waits)
uint32_t overlayGeneration() { return s_ovGen; }
void overlayAllRows() { if (s_ovOn) memset(s_ovRow, 1, sizeof s_ovRow); }
void overlayEnable(bool on) {
    s_ovGen++; s_forceFull = true;
    s_ovOn = on && overlayBuffer();
    if (!s_ovOn) return;
    for (int y = 0; y < DH; y++) { s_ovRow[y] = 0; for (int x = 0; x < DW; x++) if (s_ov[y * DW + x]) { s_ovRow[y] = 1; break; } }
}
bool overlayEnabled() { return s_ovOn; }

void compositeRow(int y, uint16_t* out) {
    const uint8_t* fb = frameBuffer();
    const uint16_t* pal = framePalette565() + (((y + frameBob()) & 1) << 9);   // this row's two dither positions
    int src = (y + frameBob()) >> 1;
    if (src > FB_H - 1) src = FB_H - 1;
    const uint8_t* srow = fb + src * FB_W;
    for (int x = 0; x < DW; x++) out[x] = swap16(pal[((x & 1) << 8) + srow[x >> 1]]);
    if (s_ovOn && s_ovRow[y]) { const uint16_t* o = s_ov + y * DW; for (int x = 0; x < DW; x++) if (o[x]) out[x] = o[x]; }
}

// ---------------------------------------------------------------------------------------------------------
// The pipeline. The drawing core renders the 160 x 120 indexed frame; the screen core shows it at 320 x 240.
//
// Default ("strip streaming"): at present time the drawing core copies just the frame (19 KB), its palette,
// the bob offset and the overlay row flags into a packet in fast internal RAM (~0.1 ms) and goes straight back
// to drawing. The screen core doubles the packet 16 rows at a time (pixel pairs as single 32-bit writes) into two
// strip buffers in DMA-capable internal RAM, and DMAs each strip to the LCD in its own byte order while it fills
// the other, with the bus held for the whole frame. The LCD clock is 40 MHz. Nothing passes through PSRAM; the
// doubling costs the drawing core nothing and hides behind the transfer on the screen core.
// The screen task outranks the sound on that core, so a strip is queued the moment the last one is done (the sound
// renders a 21 ms block in one go: below it, the transfer stalled behind every block). While a strip is on the wire
// the task sleeps on a microsecond timer set for the strip's end, so the sound has the core.
//
// -DMP_LEGACY_DISPLAY restores the previous pipeline exactly (whole-frame PSRAM canvases).
// Both produce byte-identical pixels (tools/host/displaytest.cpp checks this on every golden scene).
// ---------------------------------------------------------------------------------------------------------
static constexpr int STRIP = 16;
static constexpr int MAX_RECTS = 32;
struct Packet {
    uint8_t fb[FB_W * FB_H]; uint16_t pal[4 * 256]; int bob; bool ovOn; uint8_t ovRow[DH];   // pal: 2x2 dither
    // what to send: the whole screen, or (the cockpit) the rows [0, top) and some rectangles below them; the LCD keeps
    // the rest from the frame before
    bool full; int16_t top; uint8_t nRects; DisplayRect rects[MAX_RECTS];
};
static Packet* s_pk = nullptr;
static uint16_t* s_strip[2] = {nullptr, nullptr};    // two 320 x 16 strips in DMA-capable internal RAM
static bool s_stream = false;
// what the next present sends (set by the cockpit each frame; anything else sends the whole screen)
static bool s_regFull = true;
static int16_t s_regTop = DH;
static uint8_t s_regN = 0;
static DisplayRect s_regRects[MAX_RECTS];
void displaySetRegions(int top, const DisplayRect* r, int n) {
    if (n > MAX_RECTS) { s_regFull = true; return; }                  // (too scattered: the whole screen)
    s_regFull = false; s_regTop = (int16_t)(top < 0 ? 0 : top > DH ? DH : top);
    s_regN = (uint8_t)n;
    for (int i = 0; i < n; i++) {                                     // (even x and width: every transfer a whole number of
        DisplayRect R = r[i];                                         // 32-bit words, which the DMA reads)
        const int x0 = R.x & ~1, x1 = (R.x + R.w + 1) & ~1;
        R.x = (int16_t)x0; R.w = (int16_t)((x1 > DW ? DW : x1) - x0);
        s_regRects[i] = R;
    }
}
// The LCD write clock: 40 MHz, M5GFX's own for the Core2 (set again at start, below). One pixel is 16 bits on the wire.
static constexpr int LCD_MHZ = 40;
static inline int64_t wireUs(int pixels) { return (int64_t)pixels * 16 / LCD_MHZ; }
static constexpr int64_t STRIP_EARLY_US = 30;        // wake this much before the strip's end (the timer's dispatch)
static constexpr int64_t STRIP_MIN_SLEEP_US = 80;    // less than this left: just wait it out
#ifndef HOST
static esp_timer_handle_t s_stripTimer = nullptr;
static SemaphoreHandle_t s_stripDone = nullptr;
static int64_t s_dmaEnd = 0;                         // when the strip on the wire is done (esp_timer clock)
static void stripTimerCb(void*) { xSemaphoreGive(s_stripDone); }
static void sleepUs(int64_t us) {                    // asleep (the core is the sound's), or a short spin
    if (us <= 0) return;
    if (s_stripTimer && us > STRIP_MIN_SLEEP_US && esp_timer_start_once(s_stripTimer, (uint64_t)us) == ESP_OK)
        xSemaphoreTake(s_stripDone, portMAX_DELAY);
    else { const int64_t end = esp_timer_get_time() + us; while (esp_timer_get_time() < end) {} }
}
// Until the strip on the wire is done: asleep for nearly all of it, then the last few us.
static void stripWait() {
    const int64_t left = s_dmaEnd - esp_timer_get_time() - STRIP_EARLY_US;
    if (left > STRIP_MIN_SLEEP_US) sleepUs(left);
    M5.Display.waitDMA();
}
#endif

static uint16_t* stripAlloc() {
#ifdef HOST
    return (uint16_t*)calloc(DW * STRIP, sizeof(uint16_t));
#else
    return (uint16_t*)heap_caps_malloc(DW * STRIP * sizeof(uint16_t), MALLOC_CAP_DMA | MALLOC_CAP_8BIT);
#endif
}

// One screen row from a frame: the shared doubling (stream, legacy and compositeRow all agree on these pixels). Each
// picture pixel is a 2x2 block on the panel; each position in it takes its own dithered copy of the palette.
static inline void doubleRow(const uint8_t* fb, const uint16_t* pal, int bob, bool ovOn, const uint8_t* ovRow, int y, uint16_t* d) {
    int src = (y + bob) >> 1;
    if (src > FB_H - 1) src = FB_H - 1;
    const uint8_t* s = fb + src * FB_W;
    const uint16_t* pa = pal + (((y + bob) & 1) << 9), *pb = pa + 256;
    uint32_t* d32 = (uint32_t*)d;
    for (int x = 0; x < FB_W; x++) { const int c = s[x]; d32[x] = (uint32_t)pa[c] | ((uint32_t)pb[c] << 16); }   // both pixels at once
    if (ovOn && ovRow[y]) {                              // the overlay: two pixels a read (most pairs are clear)
        const uint32_t* o = (const uint32_t*)(s_ov + y * DW);
        for (int x = 0; x < FB_W; x++) {
            const uint32_t v = o[x];
            if (!v) continue;
            if (v & 0xFFFFu) d[2 * x] = swap16((uint16_t)v);
            if (v >> 16) d[2 * x + 1] = swap16((uint16_t)(v >> 16));
        }
    }
}

// The strips of one packet, written by `emit(x, y, w, h, pixels)`: the rows [0, top) (the whole screen when full) as
// 16-row strips in the order the panel refreshes them, then the rectangles (at most a strip's pixels at a time).
// keep(s, y0, rows): false skips strip s (the LCD already shows it).
template <class Emit, class Keep> static void streamPacket(const Packet& P, uint16_t* const* strips, bool upward, Emit emit, Keep keep) {
    int k = 0;
    const int top = P.full ? DH : P.top;
    const int nStrips = (top + STRIP - 1) / STRIP;
    for (int n = 0; n < nStrips; n++) {
        const int s = upward ? nStrips - 1 - n : n;
        const int y0 = s * STRIP, rows = y0 + STRIP <= top ? STRIP : top - y0;
        if (!keep(s, y0, rows)) continue;
        uint16_t* d = strips[k++ & 1];
        if (!d) return;
        for (int r = 0; r < rows; r++) doubleRow(P.fb, P.pal, P.bob, P.ovOn, P.ovRow, y0 + r, d + r * DW);   // (rows of a pair differ: their own dither)
        emit(0, y0, DW, rows, d);
    }
    if (P.full) return;
    static uint16_t row[DW];
    for (int i = 0; i < P.nRects; i++) {
        const DisplayRect& R = P.rects[i];
        if (R.w <= 0 || R.h <= 0) continue;
        const int per = (DW * STRIP) / R.w;                       // rows of this rectangle a strip holds
        for (int y0 = R.y; y0 < R.y + R.h; y0 += per, k++) {
            const int rows = y0 + per <= R.y + R.h ? per : R.y + R.h - y0;
            uint16_t* d = strips[k & 1];
            if (!d) return;
            for (int r = 0; r < rows; r++) {
                doubleRow(P.fb, P.pal, P.bob, P.ovOn, P.ovRow, y0 + r, row);
                memcpy(d + r * R.w, row + R.x, R.w * sizeof(uint16_t));
            }
            emit(R.x, y0, R.w, rows, d);
        }
    }
}
template <class Emit> static void streamPacket(const Packet& P, uint16_t* const* strips, bool upward, Emit emit) {
    streamPacket(P, strips, upward, emit, [](int, int, int) { return true; });
}

// ---- only what changed -----------------------------------------------------------------------------------
// At 40 MHz a whole frame is about 31 ms on the wire, the most of any part of a frame, so a strip the LCD already
// shows isn't sent again. Each strip has a key: a hash of everything its pixels come from (its picture rows, the
// overlay rows over it, the palette and the bob); the same key as the strip the LCD got last time means the same
// pixels. The keys are forgotten whenever something else has drawn on the LCD (the splash, the photo viewer, anyone
// holding the bus), when the whole screen is asked for, and for strips a cockpit frame didn't cover. A sky that
// hasn't changed, the cockpit's top when still, the menus and the hangar: their strips cost nothing.
static constexpr int NSTRIPS = DH / STRIP;
static uint32_t s_stripKey[NSTRIPS];
static bool s_stripKnown[NSTRIPS];                       // the LCD shows exactly the strip with this key
static void forgetStrips() { for (int i = 0; i < NSTRIPS; i++) s_stripKnown[i] = false; }
static inline uint32_t mixWords(uint32_t h, const uint32_t* w, int n) {
    for (int i = 0; i < n; i++) h = (h ^ w[i]) * 0x01000193u;   // (FNV-1a, a word at a time)
    return h;
}
static uint32_t stripKey(const Packet& P, uint32_t palKey, int y0, int rows) {
    uint32_t h = palKey ^ (uint32_t)rows * 0x9E3779B9u;
    int last = -1;
    for (int r = 0; r < rows; r++) {
        const int y = y0 + r;
        int src = (y + P.bob) >> 1;
        if (src > FB_H - 1) src = FB_H - 1;
        if (src != last) { h = mixWords(h, (const uint32_t*)(P.fb + src * FB_W), FB_W / 4); last = src; }
        h = (h ^ (uint32_t)((y + P.bob) & 1)) * 0x01000193u;   // (which dither row)
        if (P.ovOn && P.ovRow[y]) h = mixWords(h ^ 0xA5A5A5A5u, (const uint32_t*)(s_ov + y * DW), DW / 2);
    }
    return h;
}
static int packetPixels(const Packet& P) {
    if (P.full) return DW * DH;
    int n = DW * P.top;
    for (int i = 0; i < P.nRects; i++) n += P.rects[i].w * P.rects[i].h;
    return n;
}

static void fillPacket() {
    memcpy(s_pk->fb, frameBuffer(), sizeof s_pk->fb);
    memcpy(s_pk->pal, framePalette565(), sizeof s_pk->pal);
    s_pk->bob = frameBob();
    s_pk->ovOn = s_ovOn;
    memcpy(s_pk->ovRow, s_ovRow, sizeof s_pk->ovRow);
    s_pk->full = s_regFull || s_forceFull;
    s_pk->top = s_regTop; s_pk->nRects = s_regN;
    memcpy(s_pk->rects, s_regRects, s_regN * sizeof(DisplayRect));
    if (s_forceFull) forgetStrips();                                  // (asked for the whole screen: all of it, really)
    s_regFull = true; s_forceFull = false;                            // (next frame: the whole screen unless told again)
}

// Wait until the screen core has finished with the current packet (and the overlay it reads).
static void displayWaitIdle() {
#ifndef HOST
    if (s_dispIdle) { xSemaphoreTake(s_dispIdle, portMAX_DELAY); xSemaphoreGive(s_dispIdle); }   // woken the moment it's done
#endif
}

#ifndef HOST
// One block of a frame: once the block before is off the wire, its window and its pixels by DMA (already in the LCD's
// byte order). The caller goes on to fill the next strip, in the other buffer, while this one goes.
static void sendStrip(int x, int y, int w, int h, const uint16_t* d) {
    stripWait();
    M5.Display.pushImageDMA(x, y, w, h, (const lgfx::swap565_t*)d);
    s_dmaEnd = esp_timer_get_time() + wireUs(w * h);                  // (it started inside the call: this is never early)
}
#endif
void displayHoldBus() {
#ifndef HOST
    if (s_dispIdle) xSemaphoreTake(s_dispIdle, portMAX_DELAY);
    forgetStrips();                                                   // (whoever holds it may draw on the LCD)
#endif
}
void displayReleaseBus() {
#ifndef HOST
    if (s_dispIdle) xSemaphoreGive(s_dispIdle);
#endif
}

#ifdef MP_LEGACY_DISPLAY
static void displayTask(void*) {
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        s_fb[s_pushIdx]->pushSprite(&M5.Display, 0, 0);
        xSemaphoreGive(s_dispIdle);
    }
}
#else
// Double-buffered DMA: while one strip is on its way to the LCD, the CPU fills the other. The bus is held for
// the whole frame (no per-strip transaction setup). Strips are byte-swapped RGB565 = the panel's own order.
static void displayTask(void*) {
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
#ifndef HOST
        static uint32_t palKey; palKey = mixWords(0x811C9DC5u ^ (uint32_t)s_pk->bob, (const uint32_t*)s_pk->pal, sizeof s_pk->pal / 4);
        static int top; top = s_pk->full ? DH : s_pk->top;
        for (int i = (top + STRIP - 1) / STRIP; i < NSTRIPS; i++) s_stripKnown[i] = false;   // (not this frame's: the LCD has something else there)
        M5.Display.startWrite();
        streamPacket(*s_pk, s_strip, false, [](int x, int y0, int w, int h, uint16_t* d) { sendStrip(x, y0, w, h, d); },
            [](int s, int y0, int rows) {
                const uint32_t key = stripKey(*s_pk, palKey, y0, rows);
                if (s_stripKnown[s] && s_stripKey[s] == key) return false;    // the LCD shows it already
                s_stripKey[s] = key; s_stripKnown[s] = true;
                return true;
            });
        stripWait();
        M5.Display.endWrite();
#endif
        xSemaphoreGive(s_dispIdle);
    }
}
#endif

bool displayStreaming() { return s_stream; }

// The boot splash (art_splash.h: 8 colours in runs, splash_rle.h), read straight into the strips and sent the way the
// frames go: up within a moment of power-on, and up until the first frame replaces it.
void displaySplash() {
#ifndef HOST
    SplashReader rd(SPLASH_RLE, SPLASH_PAL);
    displayHoldBus();                                                 // (and the strips' keys forgotten: the splash is over them)
    if (s_stream) {
        M5.Display.startWrite();
        s_dmaEnd = 0;
        for (int k = 0; k < DH / STRIP; k++) {
            uint16_t* d = s_strip[k & 1];                                 // (filled while the strip before goes)
            for (int i = 0; i < DW * STRIP; i++) d[i] = rd.next();
            sendStrip(0, k * STRIP, DW, STRIP, d);
        }
        stripWait();
        M5.Display.endWrite();
    } else {
        static uint16_t row[DW];
        for (int y = 0; y < DH; y++) {
            for (int x = 0; x < DW; x++) row[x] = rd.next();
            M5.Display.pushImage(0, y, DW, 1, (const lgfx::swap565_t*)row);
        }
    }
    displayReleaseBus();
#endif
}
void displayInit() {

#ifndef MP_LEGACY_DISPLAY
#ifndef HOST
    if (auto* panel = M5.Display.getPanel()) {                        // the LCD write clock (M5GFX's own: stated, not assumed)
        if (auto* bus = (lgfx::Bus_SPI*)panel->getBus()) {
            auto cfg = bus->config();
            cfg.freq_write = LCD_MHZ * 1000000;                       // (freq_read stays M5GFX's: the panel reads slower)
            bus->config(cfg);
            bus->init();
        }
    }
#endif
    s_strip[0] = stripAlloc(); s_strip[1] = stripAlloc();
    bool strips = s_strip[0] && s_strip[1];
    s_pk = (Packet*)memFast(sizeof(Packet));
    s_stream = strips && s_pk;
    if (s_stream) {
        s_dispIdle = xSemaphoreCreateBinary();
        xSemaphoreGive(s_dispIdle);
#ifndef HOST
        s_stripDone = xSemaphoreCreateBinary();
        if (s_stripDone) {                                            // no timer: the strips are waited out as before
            esp_timer_create_args_t ta = {};
            ta.callback = stripTimerCb;
            ta.name = "lcdstrip";
            if (esp_timer_create(&ta, &s_stripTimer) != ESP_OK) s_stripTimer = nullptr;
        }
#endif
        // above the sound task (4) and the speaker driver (5) on core 0: it only fills strips (~0.1 ms each) and sleeps
        xTaskCreatePinnedToCore(displayTask, "lcd", 4096, nullptr, 6, &s_dispTask, 0);
        return;
    }
    // could not get the strip buffers: fall back to the canvas pipeline below
#endif
    for (int i = 0; i < 2; i++) { s_fb[i]->setColorDepth(16); s_fb[i]->setPsram(true); }
    s_fb[0]->createSprite(DW, DH);
    s_double = s_fb[1]->createSprite(DW, DH) != nullptr;
    if (s_double) {
        s_dispIdle = xSemaphoreCreateBinary();
        xSemaphoreGive(s_dispIdle);
#ifdef MP_LEGACY_DISPLAY
        xTaskCreatePinnedToCore(displayTask, "lcd", 4096, nullptr, 2, &s_dispTask, 0);
#else
        s_double = false;                          // (the stream task isn't running: present synchronously)
#endif
    }
}

// The canvas pipeline: 2x nearest upscale into a whole-frame canvas (byte-swapped RGB565, same as the palette).
static void expand(M5Canvas* c) {
    uint16_t* dst = (uint16_t*)c->getBuffer();
    if (!dst) return;
    const uint8_t* fb = frameBuffer();
    const uint16_t* pal = framePalette565();
    const int bob = frameBob();
    for (int y = 0; y < DH; y++) {
        int src = (y + bob) >> 1;
        if (src > FB_H - 1) src = FB_H - 1;
        uint16_t* d = dst + y * DW;
        const uint8_t* s = fb + src * FB_W;
        const uint16_t* pa = pal + (((y + bob) & 1) << 9), *pb = pa + 256;
        for (int x = 0; x < FB_W; x++) { d[2 * x] = pa[s[x]]; d[2 * x + 1] = pb[s[x]]; }
    }
    if (s_ovOn) {                                       // the overlay at full resolution
        for (int y = 0; y < DH; y++) {
            if (!s_ovRow[y]) continue;
            const uint16_t* o = s_ov + y * DW;
            uint16_t* d = dst + y * DW;
            for (int x = 0; x < DW; x++) if (o[x]) d[x] = swap16(o[x]);
        }
    }
}

void displayPresent() {
    if (s_stream) {
        xSemaphoreTake(s_dispIdle, portMAX_DELAY);                       // the screen core has finished the last frame
        fillPacket();
        xTaskNotifyGive(s_dispTask);
        return;
    }
    if (!s_double) {
        expand(s_fb[0]);
        s_fb[0]->pushSprite(&M5.Display, 0, 0);
        return;
    }
    // wait for the LCD to finish the previous frame
    xSemaphoreTake(s_dispIdle, portMAX_DELAY);
    expand(s_fb[s_cur]);
    s_pushIdx = s_cur;
    xTaskNotifyGive(s_dispTask);
    s_cur ^= 1;
}

// ---- tests: both pipelines into a whole 320 x 240 screen (the pixels as sent to the LCD: byte-swapped) ----
void displayDebugLegacy(uint16_t* out) {
    static M5Canvas c(&M5.Display);
    static bool made = false;
    if (!made) { c.setColorDepth(16); c.createSprite(DW, DH); made = true; }
    expand(&c);
    memcpy(out, c.getBuffer(), DW * DH * sizeof(uint16_t));
}
void displayDebugStream(uint16_t* out) {
    static Packet* pk = nullptr;
    static uint16_t* st[2] = {nullptr, nullptr};
    if (!pk) { pk = (Packet*)memFast(sizeof(Packet)); st[0] = stripAlloc(); st[1] = stripAlloc(); }
    Packet* save = s_pk; s_pk = pk; fillPacket(); s_pk = save;
    pk->full = true;
    streamPacket(*pk, st, false, [out](int x, int y0, int w, int h, uint16_t* d) { for (int r = 0; r < h; r++) memcpy(out + (y0 + r) * DW + x, d + r * w, w * sizeof(uint16_t)); });
}

}
