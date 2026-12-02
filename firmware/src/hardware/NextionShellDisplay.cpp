#include "NextionShellDisplay.h"
#include "TouchManager.h"
#include "../core/Logger.h"
#include <LittleFS.h>
#include <HardwareSerial.h>

namespace {
constexpr const char* TAG = "NxShell";

constexpr uint32_t kProbeIntervalMs  = 250;
constexpr uint32_t kUploadBaud       = 115200;   // v1.1 upload: slow + reliable on old panel OS
constexpr uint32_t kUploadChunk      = 4096;     // fixed by the Nextion upload protocol
constexpr uint32_t kConnectTimeoutMs = 1500;
constexpr uint32_t kFirstAckMs       = 10000;    // panel erases its flash before the first 0x05
constexpr uint32_t kChunkAckMs       = 5000;
constexpr uint32_t kTouchRepeatMs    = 25;       // re-inject a held touch (auto-repeat widgets)
constexpr uint32_t kTouchStuckMs     = 30000;    // no release seen → assume one
// Images are drawn as runs of `fill` commands (the panel can't take pixel data over
// UART). Flat-colour icons need few runs; for photographic content the colour
// tolerance is raised until the image fits this many runs (~22 bytes each).
constexpr size_t   kImageMaxRuns     = 1200;

inline bool closeColor(uint16_t a, uint16_t b, uint8_t tol) {
    if (a == b) return true;
    if (!tol) return false;
    const int dr = abs(((a >> 11) & 0x1F) - ((b >> 11) & 0x1F));
    const int dg = abs(((a >> 5) & 0x3F) - ((b >> 5) & 0x3F));
    const int db = abs((a & 0x1F) - (b & 0x1F));
    return dr <= tol && db <= tol && dg <= 2 * tol;
}

// Fonts of the OpenFrame shell .tft (docs/nextion-shell.md), by font id.
const uint8_t kDefaultFonts[] = {16, 24, 32, 40, 48, 64};

TouchPoint touchAt(int16_t x, int16_t y, bool pressed) {
    TouchPoint tp;
    tp.x = x; tp.y = y; tp.pressed = pressed;
    return tp;
}

uint32_t fnv(uint32_t h, const void* data, size_t n) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    while (n--) { h ^= *p++; h *= 16777619u; }
    return h;
}

bool intersects(int16_t ax, int16_t ay, int16_t aw, int16_t ah,
                int16_t bx, int16_t by, int16_t bw, int16_t bh) {
    return aw > 0 && ah > 0 && bw > 0 && bh > 0
        && ax < bx + bw && bx < ax + aw && ay < by + bh && by < ay + ah;
}

// UTF-8 → ISO-8859-1 (the shell's character encoding), escaped for a "..." literal.
String toNextionText(const char* s, size_t len, size_t maxOut = 120) {
    String out;
    out.reserve(len + 4);
    const uint8_t* p   = reinterpret_cast<const uint8_t*>(s);
    const uint8_t* end = p + len;
    while (p < end && out.length() < maxOut) {
        uint8_t ch;
        if (*p < 0x80) {
            ch = *p++;
        } else if ((*p & 0xE0) == 0xC0 && p + 1 < end && (p[1] & 0xC0) == 0x80) {
            const uint16_t cp = static_cast<uint16_t>(((p[0] & 0x1F) << 6) | (p[1] & 0x3F));
            ch = cp < 0x100 ? static_cast<uint8_t>(cp) : '?';
            p += 2;
        } else {
            ch = '?';
            ++p;
            while (p < end && (*p & 0xC0) == 0x80) ++p;
        }
        if (ch < 0x20) ch = ' ';
        if (ch == '"' || ch == '\\') out += '\\';
        out += static_cast<char>(ch);
    }
    return out;
}

HardwareSerial& selectSerial(uint8_t num) {
    if (num == 1) return Serial1;
#if !defined(CONFIG_IDF_TARGET_ESP32C3) && !defined(CONFIG_IDF_TARGET_ESP32S2) && !defined(ESP8266)
    if (num >= 2) return Serial2;
#endif
#if defined(ARDUINO_USB_CDC_ON_BOOT) && ARDUINO_USB_CDC_ON_BOOT
    return Serial0;
#else
    return Serial;
#endif
}
}  // namespace

NextionShellDisplayProvider::~NextionShellDisplayProvider() {
    if (_updFile) _updFile.close();
    if (_port) _port->end();
}

// ── Setup ────────────────────────────────────────────────────────────────────

bool NextionShellDisplayProvider::begin(const DisplayConfig& config, String& error) {
    _cfg = config;
#if defined(ESP8266)
    error = "nextion_shell needs an ESP32 (the ESP8266 has no free full-duplex UART)";
    return false;
#else
    if (config.rxPin < 0 || config.txPin < 0) {
        error = "nextion_shell requires rx_pin and tx_pin";
        return false;
    }
    if (_cfg.fontHeights.empty()) {
        _cfg.fontHeights.assign(kDefaultFonts, kDefaultFonts + sizeof(kDefaultFonts));
    }

    // Probe order: fast first (after an ESP reset the panel may still be there),
    // then the configured start baud, then the usual suspects.
    const uint32_t candidates[] = {_cfg.fastBaud, _cfg.baudRate, 115200, 9600};
    for (uint32_t b : candidates) {
        if (!b) continue;
        bool dup = false;
        for (uint32_t have : _bauds) dup |= (have == b);
        if (!dup) _bauds.push_back(b);
    }

    _port = &selectSerial(config.uartNum);
    _port->setRxBufferSize(512);
    _port->setTxBufferSize(1024);   // non-blocking writes: pump() checks availableForWrite
    _baud = _bauds.front();
    _port->begin(_baud, SERIAL_8N1, config.rxPin, config.txPin);
    _swapped  = false;
    _link     = L_PROBE;
    _probeTry = 0;
    _probeAt  = millis() - kProbeIntervalMs;
    Logger::instance().info(TAG, "UART" + String(config.uartNum) + " rx=" + String(config.rxPin)
                                 + " tx=" + String(config.txPin) + ", searching for the panel");
    return true;
#endif
}

String NextionShellDisplayProvider::describe() const {
    String s = "Nextion shell UART" + String(_cfg.uartNum) + " (";
    if (_link == L_READY) {
        s += String(_baud) + " baud";
        if (_swapped) s += ", RX/TX swapped";
    } else if (_link == L_UPDATE) {
        s += "updating";
    } else {
        s += "searching";
    }
    return s + ")";
}

void NextionShellDisplayProvider::setPage(const String& pageId) {
    (void)pageId;
    _needFull = true;   // one clean repaint per page switch (the shell has a single page)
}

void NextionShellDisplayProvider::setBrightness(uint8_t level) {
    _brightness      = level;
    _brightnessDirty = true;   // applied from poll() once connected
}

// ── Frame recording ──────────────────────────────────────────────────────────

void NextionShellDisplayProvider::clear() {
    _prims.clear();
    _items.clear();
    _text.clear();
    _inItem = false;
}

void NextionShellDisplayProvider::beginItem() {
    if (_inItem) endItem();
    Item it;
    it.first = static_cast<uint16_t>(_prims.size());
    _items.push_back(it);
    _inItem = true;
}

void NextionShellDisplayProvider::endItem() {
    if (!_inItem || _items.empty()) return;
    _inItem = false;
    Item& it = _items.back();
    it.count = static_cast<uint16_t>(_prims.size() - it.first);
    uint32_t h = 2166136261u;
    int16_t x0 = INT16_MAX, y0 = INT16_MAX, x1 = INT16_MIN, y1 = INT16_MIN;
    for (uint16_t i = it.first; i < it.first + it.count; ++i) {
        const Prim& p = _prims[i];
        const int16_t f[] = {p.kind, p.font, p.xcen, p.solid, p.a, p.b, p.c, p.d,
                             static_cast<int16_t>(p.color), static_cast<int16_t>(p.bg)};
        h = fnv(h, f, sizeof(f));
        if (p.textLen) h = fnv(h, _text.data() + p.textOff, p.textLen);
        if (p.kind == P_IMAGE)  h = fnv(h, p.data, static_cast<size_t>(p.c) * p.d * 2);
        if (p.kind == P_BITMAP) h = fnv(h, p.data, static_cast<size_t>((p.c + 7) / 8) * p.d);
        const Rect r = primBox(p);
        if (r.w <= 0 || r.h <= 0) continue;
        x0 = min(x0, r.x); y0 = min(y0, r.y);
        x1 = max<int16_t>(x1, r.x + r.w); y1 = max<int16_t>(y1, r.y + r.h);
    }
    it.hash = h;
    if (x1 > x0 && y1 > y0) it.box = Rect{x0, y0, static_cast<int16_t>(x1 - x0), static_cast<int16_t>(y1 - y0)};
}

void NextionShellDisplayProvider::addPrim(const Prim& p) {
    const bool implicit = !_inItem;   // primitive outside a bracket: its own item
    if (implicit) beginItem();
    _prims.push_back(p);
    if (implicit) endItem();
}

void NextionShellDisplayProvider::drawRectShape(int16_t x, int16_t y, int16_t w, int16_t h,
                                                uint16_t color, bool filled) {
    if (w <= 0 || h <= 0) return;
    Prim p{};
    p.kind = filled ? P_FILL : P_RECT;
    p.a = x; p.b = y; p.c = w; p.d = h; p.color = color;
    addPrim(p);
}

void NextionShellDisplayProvider::drawLineShape(int16_t x0, int16_t y0, int16_t x1, int16_t y1,
                                                uint16_t color) {
    Prim p{};
    p.kind = P_LINE;
    p.a = x0; p.b = y0; p.c = x1; p.d = y1; p.color = color;
    addPrim(p);
}

void NextionShellDisplayProvider::drawCircleShape(int16_t x, int16_t y, int16_t r,
                                                  uint16_t color, bool filled) {
    if (r <= 0) return;
    Prim p{};
    p.kind = filled ? P_DISC : P_CIRCLE;
    p.a = x; p.b = y; p.c = r; p.color = color;
    addPrim(p);
}

void NextionShellDisplayProvider::drawImageRGB565(int16_t x, int16_t y, const uint16_t* px,
                                                  int16_t w, int16_t h) {
    if (!px || w <= 0 || h <= 0) return;
    Prim p{};
    p.kind = P_IMAGE;
    p.a = x; p.b = y; p.c = w; p.d = h;
    p.data = px;
    addPrim(p);
}

void NextionShellDisplayProvider::drawImage1bit(int16_t x, int16_t y, const uint8_t* bits,
                                                int16_t w, int16_t h, uint16_t color) {
    if (!bits || w <= 0 || h <= 0) return;
    Prim p{};
    p.kind = P_BITMAP;
    p.a = x; p.b = y; p.c = w; p.d = h; p.color = color;
    p.data = bits;
    addPrim(p);
}

void NextionShellDisplayProvider::drawText(int16_t x, int16_t y, const String& text, uint8_t textSize) {
    // Untyped text (notification overlay): white on black so it stays legible.
    DisplayStyle s;
    s.size  = textSize ? textSize : 1;
    s.hasBg = true;
    drawTextStyled(x, y, text, s);
}

void NextionShellDisplayProvider::drawTextStyled(int16_t x, int16_t y, const String& text,
                                                 const DisplayStyle& style) {
    if (!text.length()) return;
    const uint8_t size   = style.size ? style.size : 1;
    const int16_t target = static_cast<int16_t>(8 * size);

    // Closest shell font to the GFX line height (ties → the smaller font).
    uint8_t font = 0;
    for (uint8_t i = 1; i < _cfg.fontHeights.size(); ++i) {
        if (abs(_cfg.fontHeights[i] - target) < abs(_cfg.fontHeights[font] - target)) font = i;
    }
    const int16_t fh = _cfg.fontHeights[font];

    // The manager laid the text out with the GFX metric (6×size px per char). Keep
    // its anchor point and give xstr a box wide enough for the shell font's glyphs;
    // xstr's own alignment (xcen) then places the text.
    const int16_t chars = static_cast<int16_t>(text.length());
    const int16_t gfxW  = static_cast<int16_t>(chars * 6 * size);
    const int16_t perCh = max<int16_t>(static_cast<int16_t>(6 * size), static_cast<int16_t>(fh * 3 / 5));
    int16_t w = static_cast<int16_t>(chars * perCh + 4);
    int16_t bx = x;
    uint8_t xcen = 0;
    if (style.align == TextAlign::Center) {
        bx = static_cast<int16_t>(x + gfxW / 2 - w / 2); xcen = 1;
    } else if (style.align == TextAlign::Right) {
        bx = static_cast<int16_t>(x + gfxW - w);         xcen = 2;
    }
    int16_t h  = max(target, fh);
    int16_t by = static_cast<int16_t>(y - (h - target) / 2);

    // Clip to the panel (xstr rejects boxes that leave the screen).
    if (bx < 0) { w += bx; bx = 0; }
    if (by < 0) { h += by; by = 0; }
    if (bx + w > _cfg.width)  w = static_cast<int16_t>(_cfg.width - bx);
    if (by + h > _cfg.height) h = static_cast<int16_t>(_cfg.height - by);
    if (w <= 0 || h <= 0) return;

    Prim p{};
    p.kind  = P_TEXT;
    p.a = bx; p.b = by; p.c = w; p.d = h;
    p.font  = font;
    p.xcen  = xcen;
    p.solid = style.hasBg ? 1 : 0;
    p.color = style.color;
    p.bg    = style.bgColor;
    p.textOff = static_cast<uint16_t>(_text.size());
    p.textLen = static_cast<uint16_t>(text.length());
    _text.append(text.c_str(), text.length());
    addPrim(p);
}

NextionShellDisplayProvider::Rect NextionShellDisplayProvider::primBox(const Prim& p) const {
    switch (p.kind) {
        case P_LINE: {
            const int16_t x0 = min(p.a, p.c), y0 = min(p.b, p.d);
            return Rect{x0, y0, static_cast<int16_t>(abs(p.c - p.a) + 1), static_cast<int16_t>(abs(p.d - p.b) + 1)};
        }
        case P_CIRCLE:
        case P_DISC:
            return Rect{static_cast<int16_t>(p.a - p.c), static_cast<int16_t>(p.b - p.c),
                        static_cast<int16_t>(2 * p.c + 1), static_cast<int16_t>(2 * p.c + 1)};
        default:
            return Rect{p.a, p.b, p.c, p.d};
    }
}

// ── Frame output ─────────────────────────────────────────────────────────────

void NextionShellDisplayProvider::emitFillClipped(const Prim& p, const Rect& clip) {
    int16_t x0 = max(p.a, clip.x), y0 = max(p.b, clip.y);
    int16_t x1 = min<int16_t>(p.a + p.c, clip.x + clip.w);
    int16_t y1 = min<int16_t>(p.b + p.d, clip.y + clip.h);
    x0 = max<int16_t>(x0, 0); y0 = max<int16_t>(y0, 0);
    x1 = min<int16_t>(x1, _cfg.width); y1 = min<int16_t>(y1, _cfg.height);
    if (x1 <= x0 || y1 <= y0) return;
    char b[48];
    snprintf(b, sizeof(b), "fill %d,%d,%d,%d,%u", x0, y0, x1 - x0, y1 - y0, p.color);
    cmd(b);
}

void NextionShellDisplayProvider::emitPrim(const Prim& p) {
    char b[64];
    switch (p.kind) {
        case P_FILL:
            emitFillClipped(p, Rect{0, 0, static_cast<int16_t>(_cfg.width), static_cast<int16_t>(_cfg.height)});
            return;
        case P_RECT:
            snprintf(b, sizeof(b), "draw %d,%d,%d,%d,%u", p.a, p.b, p.a + p.c - 1, p.b + p.d - 1, p.color);
            break;
        case P_LINE:
            snprintf(b, sizeof(b), "line %d,%d,%d,%d,%u", p.a, p.b, p.c, p.d, p.color);
            break;
        case P_CIRCLE:
            snprintf(b, sizeof(b), "cir %d,%d,%d,%u", p.a, p.b, p.c, p.color);
            break;
        case P_DISC:
            snprintf(b, sizeof(b), "cirs %d,%d,%d,%u", p.a, p.b, p.c, p.color);
            break;
        case P_IMAGE:
        case P_BITMAP:
            emitImage(p);
            return;
        case P_TEXT: {
            // sta 1 = solid background (bco), 3 = none (transparent over what's below).
            String c = "xstr " + String(p.a) + "," + String(p.b) + "," + String(p.c) + ","
                     + String(p.d) + "," + String(p.font) + "," + String(p.color) + ","
                     + String(p.bg) + "," + String(p.xcen) + ",1," + String(p.solid ? 1 : 3)
                     + ",\"" + toNextionText(_text.data() + p.textOff, p.textLen) + "\"";
            cmd(c.c_str());
            return;
        }
    }
    cmd(b);
}

// Image → fill commands. Each row is split into runs of (near-)equal colour; a run
// identical to one directly above it extends that one downwards instead, so flat
// areas become a few tall rectangles. 1-bit images emit only their set bits.
void NextionShellDisplayProvider::emitImage(const Prim& p) {
    const int16_t W = p.c, H = p.d;
    const uint16_t* px   = static_cast<const uint16_t*>(p.data);
    const uint8_t*  bits = static_cast<const uint8_t*>(p.data);
    const bool mono = p.kind == P_BITMAP;
    const size_t stride = static_cast<size_t>((W + 7) / 8);
    auto pixel = [&](int16_t x, int16_t y, bool& on) -> uint16_t {
        if (mono) {
            on = (bits[y * stride + x / 8] >> (7 - (x & 7))) & 1;
            return p.color;
        }
        on = true;
        return px[static_cast<size_t>(y) * W + x];
    };

    // Pick the smallest colour tolerance that keeps the run count within budget.
    uint8_t tol = 0;
    if (!mono) {
        for (;;) {
            size_t runs = 0;
            for (int16_t y = 0; y < H && runs <= kImageMaxRuns; ++y) {
                uint16_t start = px[static_cast<size_t>(y) * W];
                ++runs;
                for (int16_t x = 1; x < W; ++x) {
                    const uint16_t c = px[static_cast<size_t>(y) * W + x];
                    if (!closeColor(c, start, tol)) { start = c; ++runs; }
                }
            }
            if (runs <= kImageMaxRuns || tol >= 16) break;
            tol = tol ? static_cast<uint8_t>(tol * 2) : 1;
        }
    }

    struct Run { int16_t x, len, y0, h; uint16_t c; };
    std::vector<Run> open, row;
    auto flush = [&](const Run& r) {
        Prim f{};
        f.kind = P_FILL;
        f.a = static_cast<int16_t>(p.a + r.x); f.b = static_cast<int16_t>(p.b + r.y0);
        f.c = r.len; f.d = r.h; f.color = r.c;
        emitFillClipped(f, Rect{0, 0, static_cast<int16_t>(_cfg.width), static_cast<int16_t>(_cfg.height)});
    };
    for (int16_t y = 0; y < H; ++y) {
        row.clear();
        int16_t x = 0;
        while (x < W) {
            bool on;
            const uint16_t c = pixel(x, y, on);
            int16_t e = static_cast<int16_t>(x + 1);
            bool on2;
            while (e < W) {
                const uint16_t c2 = pixel(e, y, on2);
                if (on2 != on || (on && !closeColor(c2, c, tol))) break;
                ++e;
            }
            if (on) row.push_back(Run{x, static_cast<int16_t>(e - x), y, 1, c});
            x = e;
        }
        // Extend runs continuing from the row above; flush the ones that ended.
        std::vector<Run> next;
        next.reserve(row.size());
        for (const Run& r : row) {
            bool merged = false;
            for (Run& o : open) {
                if (o.h > 0 && o.x == r.x && o.len == r.len && closeColor(o.c, r.c, tol)) {
                    next.push_back(Run{o.x, o.len, o.y0, static_cast<int16_t>(o.h + 1), o.c});
                    o.h = 0;   // consumed
                    merged = true;
                    break;
                }
            }
            if (!merged) next.push_back(r);
        }
        for (const Run& o : open) if (o.h > 0) flush(o);
        open.swap(next);
    }
    for (const Run& o : open) flush(o);
}

void NextionShellDisplayProvider::fullRedraw() {
    char b[48];
    snprintf(b, sizeof(b), "fill 0,0,%u,%u,%u", _cfg.width, _cfg.height, _bg);
    cmd(b);
    for (const Prim& p : _prims) emitPrim(p);
    _needFull = false;
}

void NextionShellDisplayProvider::present() {
    if (_inItem) endItem();
    if (_link != L_READY) {   // nothing to draw on (yet): repaint everything once we're connected
        _needFull = true;
        return;
    }
    // The link is still busy with earlier frames: skip this one. _shown describes what
    // is queued, so the next render's diff is still exact — nothing is lost, and the
    // queue can't grow past roughly one frame's worth of commands.
    if (_txq.size() - _txqHead > kQueueMax) {
        pump();
        return;
    }

    const size_t n = _items.size();
    if (_needFull || _bg != _shownBg || n != _shown.size()) {
        fullRedraw();
    } else {
        std::vector<Rect> dmg;
        std::vector<uint8_t> changed(n, 0);
        for (size_t i = 0; i < n; ++i) {
            const Rect& o = _shown[i].box;
            const Rect& c = _items[i].box;
            if (_shown[i].hash == _items[i].hash && o.x == c.x && o.y == c.y && o.w == c.w && o.h == c.h) continue;
            changed[i] = 1;
            if (o.w > 0 && o.h > 0) dmg.push_back(o);
            if (c.w > 0 && c.h > 0) dmg.push_back(c);
        }
        if (!dmg.empty()) {
            if (dmg.size() > 24) {
                fullRedraw();
            } else {
                // 1. Erase the damaged areas to the page background.
                for (const Rect& r : dmg) {
                    Prim bgFill{};
                    bgFill.kind = P_FILL;
                    bgFill.a = r.x; bgFill.b = r.y; bgFill.c = r.w; bgFill.d = r.h; bgFill.color = _bg;
                    emitPrim(bgFill);
                }
                // 2. Repaint in z-order: changed items fully; unchanged items only where
                //    they touch the damage. Filled rects are clipped to it (so a full-screen
                //    card doesn't cascade); other primitives redraw whole and their area
                //    joins the damage, so anything above them is repainted too.
                for (size_t i = 0; i < n && dmg.size() <= 64; ++i) {
                    const Item& it = _items[i];
                    if (changed[i]) {
                        for (uint16_t k = it.first; k < it.first + it.count; ++k) emitPrim(_prims[k]);
                        continue;
                    }
                    bool touches = false;
                    for (const Rect& r : dmg) touches |= intersects(it.box.x, it.box.y, it.box.w, it.box.h, r.x, r.y, r.w, r.h);
                    if (!touches) continue;
                    for (uint16_t k = it.first; k < it.first + it.count; ++k) {
                        const Prim& p  = _prims[k];
                        const Rect  pb = primBox(p);
                        if (p.kind == P_FILL) {
                            const size_t nd = dmg.size();
                            for (size_t d = 0; d < nd; ++d) {
                                if (intersects(pb.x, pb.y, pb.w, pb.h, dmg[d].x, dmg[d].y, dmg[d].w, dmg[d].h))
                                    emitFillClipped(p, dmg[d]);
                            }
                        } else {
                            bool hit = false;
                            for (const Rect& r : dmg) hit |= intersects(pb.x, pb.y, pb.w, pb.h, r.x, r.y, r.w, r.h);
                            if (hit) { emitPrim(p); dmg.push_back(pb); }
                        }
                    }
                }
                if (dmg.size() > 64) fullRedraw();   // pathological overlap: just repaint
            }
        }
    }

    _shown.resize(n);
    for (size_t i = 0; i < n; ++i) _shown[i] = Shadow{_items[i].hash, _items[i].box};
    _shownBg = _bg;
    pump();
}

// ── Link: connect / baud / pins ──────────────────────────────────────────────

void NextionShellDisplayProvider::setBaud(uint32_t baud) {
    if (!_port || baud == _baud) return;
    _port->flush();
    _port->updateBaudRate(baud);
    _baud = baud;
}

void NextionShellDisplayProvider::setSwap(bool swap) {
    if (!_port || swap == _swapped) return;
    _port->flush();
    if (swap) _port->setPins(_cfg.txPin, _cfg.rxPin);
    else      _port->setPins(_cfg.rxPin, _cfg.txPin);
    _swapped = swap;
}

void NextionShellDisplayProvider::raw(const char* c) {
    if (!_port) return;
    _port->print(c);
    _port->write(0xFF); _port->write(0xFF); _port->write(0xFF);
}

void NextionShellDisplayProvider::probeStep() {
    _probeAt = millis();
    const size_t nb    = _bauds.size();
    const size_t combo = _probeTry % (nb * 2);
    setBaud(_bauds[combo % nb]);
    setSwap(combo >= nb);
    ++_probeTry;
    while (_port->available()) _port->read();
    _rxLen = 0;
    // A bare terminator first: whatever a wrong-baud attempt left in the panel's input
    // buffer is closed off as one (ignored) command instead of swallowing "get dp".
    raw("");
    raw("get dp");
    if (_probeTry == nb * 2) {
        Logger::instance().warning(TAG, "no answer from the panel on any baud rate / pin orientation (still trying)");
    }
}

void NextionShellDisplayProvider::onConnected() {
    _link = L_READY;
    resetFlow();
    _txq.clear(); _txqHead = 0; _txLens.clear();
    raw("bkcmd=3");    // ack every command → flow control
    cmd("sendxy=1");   // touch as coordinates (0x67)
    cmd("thup=1");     // a touch wakes the panel from sleep
    _brightnessDirty = true;
    _needFull = true;
    Logger::instance().info(TAG, "panel connected at " + String(_baud) + " baud"
                                 + (_swapped ? " (RX/TX swapped)" : ""));
}

// ── Link: flow control ───────────────────────────────────────────────────────

void NextionShellDisplayProvider::cmd(const char* c) {
    const size_t n = strlen(c);
    _txq.append(c, n);
    _txq.append("\xFF\xFF\xFF", 3);
    _txLens.push_back(static_cast<uint16_t>(n + 3));
}

void NextionShellDisplayProvider::pump() {
    if (!_port || _link != L_READY) return;
    while (!_txLens.empty()) {
        const uint16_t len = _txLens.front();
        if (_ackN > 0 && _inflight + len > kWindow) break;
        if (_ackN >= kAckRing) break;
        if (static_cast<size_t>(_port->availableForWrite()) < len) break;
        _port->write(reinterpret_cast<const uint8_t*>(_txq.data() + _txqHead), len);
        _txqHead += len;
        _txLens.pop_front();
        if (_ackN == 0) _ackAt = millis();
        _ackLen[_ackHead] = len;
        _ackHead = static_cast<uint8_t>((_ackHead + 1) % kAckRing);
        ++_ackN;
        _inflight += len;
    }
    if (_txLens.empty()) {
        _txq.clear();
        _txqHead = 0;
    } else if (_txqHead > 8192) {
        _txq.erase(0, _txqHead);
        _txqHead = 0;
    }
}

void NextionShellDisplayProvider::resetFlow() {
    _ackHead = _ackTail = _ackN = 0;
    _inflight = 0;
    _ackAt = millis();
}

void NextionShellDisplayProvider::onAck(uint8_t code) {
    if (_ackN) {
        _inflight -= _ackLen[_ackTail];
        _ackTail = static_cast<uint8_t>((_ackTail + 1) % kAckRing);
        --_ackN;
    }
    _ackAt = millis();
    _ackTimeouts = 0;
    if (code != 0x01) {
        ++_nxErrors;
        if (_nxErrors <= 10 || (_nxErrors % 100) == 0) {
            char b[64];
            snprintf(b, sizeof(b), "panel reported error 0x%02X (%lu so far)", code, (unsigned long)_nxErrors);
            Logger::instance().warning(TAG, b);
        }
    }
}

// ── Link: incoming ───────────────────────────────────────────────────────────
//   0x67/0x68 xH xL yH yL state FF FF FF   touch coordinates (9 bytes)
//   0x71 b0 b1 b2 b3 FF FF FF              numeric get reply (8 bytes)
//   <code> FF FF FF                        bkcmd=3 ack / error, 0x86-0x88 events

void NextionShellDisplayProvider::readIncoming() {
    while (_port->available()) {
        const uint8_t b = static_cast<uint8_t>(_port->read());
        if (_rxLen >= sizeof(_rx)) _rxLen = 0;     // garbage: resync
        _rx[_rxLen++] = b;
        uint8_t need = 0;
        if (_rx[0] == 0x67 || _rx[0] == 0x68) need = 9;
        else if (_rx[0] == 0x71)              need = 8;
        const bool end3 = _rxLen >= 3 && _rx[_rxLen - 1] == 0xFF && _rx[_rxLen - 2] == 0xFF
                       && _rx[_rxLen - 3] == 0xFF;
        if (need) {
            if (_rxLen < need) continue;
            if (end3) handleMessage(_rx, _rxLen);
            _rxLen = 0;
        } else if (end3) {
            handleMessage(_rx, _rxLen);
            _rxLen = 0;
        }
    }
}

void NextionShellDisplayProvider::handleMessage(const uint8_t* m, uint8_t n) {
    switch (m[0]) {
        case 0x71:
            if (n != 8 || _link != L_PROBE) return;
            if (_cfg.fastBaud && _baud != _cfg.fastBaud) {
                // Found it at a slow rate: switch the panel up, then re-probe right there.
                char b[24];
                snprintf(b, sizeof(b), "baud=%lu", (unsigned long)_cfg.fastBaud);
                raw(b);
                const size_t nb = _bauds.size();
                size_t fastIdx = 0;
                for (size_t i = 0; i < nb; ++i) if (_bauds[i] == _cfg.fastBaud) fastIdx = i;
                _probeTry = static_cast<uint16_t>(fastIdx + (_swapped ? nb : 0));
                _probeAt  = millis();     // give the panel a moment to switch
                return;
            }
            onConnected();
            return;
        case 0x67:
        case 0x68: {
            if (n != 9 || _link != L_READY) return;
            TouchPoint tp;
            tp.x       = static_cast<int16_t>((m[1] << 8) | m[2]);
            tp.y       = static_cast<int16_t>((m[3] << 8) | m[4]);
            tp.pressed = m[5] == 1;
            _touchDown = tp.pressed;
            _touchX = tp.x; _touchY = tp.y; _touchAt = millis();
            _touchSince = _touchAt;
            TouchManager::instance().injectTouchPoint(tp);
            return;
        }
        case 0x87:   // woke from sleep: re-arm coordinates and repaint
            if (_link == L_READY) { cmd("sendxy=1"); _needFull = true; }
            return;
        case 0x88:   // panel (re)booted at its Program.s baud → find it again
            if (_link == L_READY) {
                Logger::instance().info(TAG, "panel restarted, reconnecting");
                _link = L_PROBE; _probeTry = 0; _probeAt = millis() - kProbeIntervalMs;
            }
            return;
    }
    if (n == 4 && _link == L_READY && m[0] <= 0x24) onAck(m[0]);
}

// ── poll ─────────────────────────────────────────────────────────────────────

void NextionShellDisplayProvider::poll() {
    if (!_port) return;
    const uint32_t now = millis();

    if (_updRequested && _link == L_READY) {
        _updRequested = false;
        _link = L_UPDATE;
        _txq.clear(); _txqHead = 0; _txLens.clear();
        resetFlow();
        _updSent = 0;
        _upd = U_CONNECT;
        _updAt = now;
        _updRx = "";
        while (_port->available()) _port->read();
        raw("");
        raw("connect");
        _updMsg = "connecting";
    }
    if (_link == L_UPDATE) { updateStep(); return; }

    readIncoming();

    if (_link == L_PROBE) {
        if (now - _probeAt >= kProbeIntervalMs) probeStep();
        return;
    }

    // Acks that never come (dropped byte, or the panel went away at a baud we can no
    // longer read): release the window; three in a row → reconnect.
    if (_ackN && now - _ackAt > kAckTimeout) {
        resetFlow();
        if (++_ackTimeouts >= 3) {
            Logger::instance().warning(TAG, "panel stopped answering, reconnecting");
            _ackTimeouts = 0;
            _link = L_PROBE; _probeTry = 0; _probeAt = now - kProbeIntervalMs;
            _needFull = true;
            return;
        }
    }

    if (_brightnessDirty) {
        _brightnessDirty = false;
        char b[16];
        snprintf(b, sizeof(b), "dim=%u", (unsigned)((_brightness * 100 + 127) / 255));
        cmd(b);
    }

    if (_touchDown) {
        if (now - _touchSince > kTouchStuckMs) {
            _touchDown = false;
            TouchManager::instance().injectTouchPoint(touchAt(_touchX, _touchY, false));
        } else if (now - _touchAt >= kTouchRepeatMs) {
            _touchAt = now;
            TouchManager::instance().injectTouchPoint(touchAt(_touchX, _touchY, true));
        }
    }

    pump();
}

// ── Panel (.tft) update — Nextion upload protocol v1.1 ───────────────────────
//   connect → comok …   whmi-wri <size>,<baud>,0 → 0x05   then 4096-byte blocks,
//   each acknowledged with 0x05. The panel reboots into the new .tft afterwards.

bool NextionShellDisplayProvider::startPanelUpdate(const String& path, String& error) {
    if (_link == L_UPDATE || _updRequested) { error = "an update is already running"; return false; }
    if (_link != L_READY) { error = "panel not connected — check wiring / power"; return false; }
    if (_updFile) _updFile.close();
    _updFile = LittleFS.open(path, "r");
    if (!_updFile) { error = "file not found: " + path; return false; }
    _updSize = _updFile.size();
    if (_updSize < 0x40) { _updFile.close(); error = "not a .tft file (too small)"; return false; }
    _updPath = path;
    _updMsg  = "queued";
    _upd     = U_IDLE;
    _updRequested = true;
    Logger::instance().info(TAG, "panel update queued: " + path + " (" + String(_updSize) + " bytes)");
    return true;
}

void NextionShellDisplayProvider::updateFail(const String& msg) {
    if (_updFile) _updFile.close();
    _upd    = U_ERROR;
    _updMsg = msg;
    Logger::instance().error(TAG, "panel update failed: " + msg);
    setBaud(_bauds.front());
    _link = L_PROBE; _probeTry = 0; _probeAt = millis();
    _needFull = true;
}

void NextionShellDisplayProvider::updateStep() {
    const uint32_t now = millis();
    switch (_upd) {
        case U_CONNECT:
            while (_port->available() && _updRx.length() < 200) _updRx += static_cast<char>(_port->read());
            if (_updRx.indexOf("comok") >= 0 && _updRx.endsWith("\xFF\xFF\xFF")) {
                // comok <touch>,<reserved>,<model>,<fw>,<mcu>,<serial>,<flash>
                const int c1 = _updRx.indexOf(',');
                const int c2 = c1 >= 0 ? _updRx.indexOf(',', c1 + 1) : -1;
                const int c3 = c2 >= 0 ? _updRx.indexOf(',', c2 + 1) : -1;
                _updModel = (c2 >= 0 && c3 > c2) ? _updRx.substring(c2 + 1, c3) : String("?");
                _upd = U_START;
            } else if (now - _updAt > kConnectTimeoutMs) {
                updateFail("panel did not answer 'connect'");
            }
            return;

        case U_START: {
            while (_port->available()) _port->read();
            char b[48];
            snprintf(b, sizeof(b), "whmi-wri %lu,%lu,0", (unsigned long)_updSize, (unsigned long)kUploadBaud);
            raw(b);
            _port->flush();
            delay(5);                          // let the last stop bit leave before re-clocking
            setBaud(kUploadBaud);
            _updAt = now;
            _upd = U_WAIT_ACK;
            _updMsg = "erasing panel flash";
            Logger::instance().info(TAG, "uploading .tft to " + _updModel);
            return;
        }

        case U_WAIT_ACK: {
            const uint32_t limit = _updSent == 0 ? kFirstAckMs : kChunkAckMs;
            while (_port->available()) {
                if (static_cast<uint8_t>(_port->read()) != 0x05) continue;
                if (_updSent >= _updSize) {
                    if (_updFile) _updFile.close();
                    _upd    = U_REBOOT;
                    _updAt  = now;
                    _updMsg = "panel restarting";
                    return;
                }
                _updChunkLeft = min<uint32_t>(kUploadChunk, _updSize - _updSent);
                _upd = U_SEND;
                _updMsg = "uploading";
                return;
            }
            if (now - _updAt > limit) {
                updateFail("no acknowledgement at " + String(_updSent) + " / " + String(_updSize)
                           + " bytes — power-cycle the panel and retry");
            }
            return;
        }

        case U_SEND: {
            uint8_t buf[256];
            // Non-blocking: only what fits in the UART TX buffer this pass.
            while (_updChunkLeft > 0) {
                const size_t room = static_cast<size_t>(_port->availableForWrite());
                const size_t n = min<size_t>(min<size_t>(room, sizeof(buf)), _updChunkLeft);
                if (n == 0) return;
                const size_t got = _updFile.read(buf, n);
                if (got != n) { updateFail("read error in " + _updPath); return; }
                _port->write(buf, n);
                _updSent      += n;
                _updChunkLeft -= n;
            }
            _updAt = now;
            _upd   = U_WAIT_ACK;
            return;
        }

        case U_REBOOT:
            if (now - _updAt < 1500) return;
            LittleFS.remove(_updPath);         // staged file no longer needed
            _upd    = U_DONE;
            _updMsg = "done";
            Logger::instance().info(TAG, "panel update finished, reconnecting");
            setBaud(_bauds.front());
            _link = L_PROBE; _probeTry = 0; _probeAt = now - kProbeIntervalMs;
            _needFull = true;
            return;

        default:
            return;
    }
}

void NextionShellDisplayProvider::panelUpdateStatus(JsonObject out) const {
    static const char* const names[] = {"idle", "connecting", "starting", "uploading", "uploading",
                                        "restarting", "done", "error"};
    const bool queued = _updRequested;
    out["state"]    = queued ? "queued" : names[_upd];
    out["message"]  = _updMsg;
    out["bytes"]    = _updSent;
    out["total"]    = _updSize;
    out["progress"] = _updSize ? static_cast<int>(static_cast<uint64_t>(_updSent) * 100 / _updSize) : 0;
    if (_updModel.length()) out["model"] = _updModel;
    out["connected"] = _link == L_READY;
}
