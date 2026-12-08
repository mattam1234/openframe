#pragma once
//
// Nextion "shell" display — the ESP draws the whole UI.
//
// The panel runs a near-empty .tft (the "shell": one page, a few fonts, see
// docs/nextion-shell.md). OpenFrame's normal pixel pipeline (DisplayManager::
// renderWidget) breaks every Screen Designer widget into primitives; this provider
// turns those into Nextion drawing commands (fill / draw / line / cirs / xstr) and
// reads touch as raw coordinates (sendxy=1 → 0x67 packets → TouchManager), so pages
// designed in the web UI run on the Nextion without the Nextion editor.
//
// A UART is not a framebuffer, so the provider is "retained": the manager brackets
// each widget (beginItem/endItem) and present() diffs the frame against the last one,
// erasing + redrawing only the widgets that changed (and whatever overlaps them).
//
// Link layer (ported from the Wohlenberg controller):
//  • connect: probe "get dp" over a baud list and both RX/TX orientations (auto-swap),
//    preceded by a bare FF FF FF so garbage from a wrong-baud attempt can't swallow it;
//    then switch the panel to fast_baud.
//  • flow control: bkcmd=3 acks every command; never more than kWindow bytes in flight,
//    so the panel's 1 KB input buffer can't overflow and loop() never blocks on the UART.
//  • 0x88 (panel rebooted) → reconnect; 0x87 (woke) → re-arm sendxy + full redraw.
//  • panel update: streams a staged .tft (LittleFS) with the v1.1 upload protocol
//    (whmi-wri), non-blocking, from poll().
//
// Everything runs on the loop task (poll/present are called with the DisplayManager
// lock held). startPanelUpdate() only records the request.

#include "DisplayProvider.h"
#include <FS.h>
#include <deque>
#include <memory>
#include <string>
#include <vector>

class HardwareSerial;

class NextionShellDisplayProvider final : public DisplayProvider {
public:
    NextionShellDisplayProvider() = default;
    ~NextionShellDisplayProvider() override;

    bool   begin(const DisplayConfig& config, String& error) override;
    bool   isColor() const override  { return true; }
    bool   retained() const override { return true; }
    void   setPage(const String& pageId) override;
    void   setBrightness(uint8_t level) override;
    void   setBackground(uint16_t color) override { _bg = color; }

    void   clear() override;
    void   beginItem() override;
    void   endItem() override;
    void   drawTextStyled(int16_t x, int16_t y, const String& text, const DisplayStyle& style) override;
    void   drawText(int16_t x, int16_t y, const String& text, uint8_t textSize) override;
    void   drawLineShape(int16_t x0, int16_t y0, int16_t x1, int16_t y1, uint16_t color) override;
    void   drawRectShape(int16_t x, int16_t y, int16_t w, int16_t h, uint16_t color, bool filled) override;
    void   drawCircleShape(int16_t x, int16_t y, int16_t r, uint16_t color, bool filled) override;
    void   releaseImages() override;
    void   drawImageRGB565(int16_t x, int16_t y, const uint16_t* px, int16_t w, int16_t h) override;
    void   drawImage1bit(int16_t x, int16_t y, const uint8_t* bits, int16_t w, int16_t h,
                         uint16_t color) override;
    void   present() override;
    void   poll() override;

    bool   startPanelUpdate(const String& path, String& error) override;
    void   panelUpdateStatus(JsonObject out) const override;

    String describe() const override;

private:
    // ── Frame model ──────────────────────────────────────────────────────────
    struct Rect {
        int16_t x = 0, y = 0, w = 0, h = 0;
        Rect() = default;
        Rect(int16_t x_, int16_t y_, int16_t w_, int16_t h_) : x(x_), y(y_), w(w_), h(h_) {}
    };
    // P_IMAGE / P_BITMAP reference pixel data owned by the manager's image cache; it
    // stays valid for the whole render (the manager holds its lock through present()).
    enum PrimKind : uint8_t { P_FILL, P_RECT, P_LINE, P_CIRCLE, P_DISC, P_TEXT, P_IMAGE, P_BITMAP };
    struct Prim {
        uint8_t  kind;
        uint8_t  font = 0, xcen = 0, solid = 0;
        int16_t  a, b, c, d;          // fill/rect/text: x,y,w,h · line: x0,y0,x1,y1 · circle: x,y,r
        uint16_t color = 0, bg = 0;
        uint16_t textOff = 0, textLen = 0;
        const void* data = nullptr;   // P_IMAGE: RGB565 pixels · P_BITMAP: 1-bit rows
        uint32_t ph = 0;              // content hash (as recorded, before text resolution)
    };
    struct Item { uint32_t hash = 0; Rect box; uint16_t first = 0, count = 0; };

    std::vector<Prim>   _prims;
    std::vector<Item>   _items;
    std::string         _text;          // pooled text of this frame's P_TEXT prims
    // What the panel shows (queued): the previous frame's items and primitives. Only
    // boxes, coordinates and hashes of old primitives are used (never their data).
    std::vector<Item>   _oldItems;
    std::vector<Prim>   _oldPrims;
    bool                _inItem   = false;
    bool                _needFull = true;
    uint16_t            _bg = 0, _shownBg = 0;

    void   addPrim(const Prim& p);
    Rect   primBox(const Prim& p) const;
    void   emitPrim(const Prim& p);
    void   emitFillClipped(const Prim& p, const Rect& clip);
    void   fullRedraw();
    void   resolveTextBackgrounds();
    void   eraseOld(const Prim& old, size_t k, const Prim* replacement, std::vector<Rect>& dmg);
    void   repaintBelow(size_t from, size_t to, std::vector<Rect>& rects);
    size_t underlay(const Rect& r, size_t k, uint16_t& color) const;
    bool   opaque(const Prim& p) const;
    void   emitImage(const Prim& p);

    // Images are converted to fill commands lazily, a row at a time, while the link
    // drains (a page of logos would otherwise need >100 KB of queued commands). The
    // queue holds a marker (length 0) where the image's commands belong, so z-order
    // is kept. The job reads the manager's cached pixels; releaseImages() drops all
    // jobs (and schedules a full redraw) before that cache is freed.
    struct Run { int16_t x, len, y0, h; uint16_t c; };
    struct ImageJob {
        int16_t x = 0, y = 0, w = 0, h = 0;
        uint16_t color = 0;
        bool     mono = false;
        uint8_t  tol = 0;
        int16_t  row = 0;                  // next source row to convert
        const uint8_t* data = nullptr;
        std::vector<Run> open;             // runs still growing downwards
        std::string out;                   // converted commands not yet sent
        size_t   outHead = 0;
        std::deque<uint16_t> outLens;
    };
    std::deque<ImageJob> _imgJobs;
    bool   advanceImageJob(ImageJob& j);                // convert one row; false when done
    bool   sendQueued(const char* data, uint16_t len);  // flow-controlled write
    void   clearQueue();

    // ── Link ─────────────────────────────────────────────────────────────────
    enum Link : uint8_t { L_PROBE, L_READY, L_UPDATE };
    DisplayConfig   _cfg;
    HardwareSerial* _port   = nullptr;
    Link            _link   = L_PROBE;
    uint32_t        _baud   = 0;
    bool            _swapped = false;
    uint16_t        _probeTry = 0;
    uint32_t        _probeAt  = 0;
    std::vector<uint32_t> _bauds;       // probe order
    uint8_t         _brightness = 255;
    bool            _brightnessDirty = false;

    void   setBaud(uint32_t baud);
    void   setSwap(bool swap);
    void   raw(const char* cmd);        // unconditional, outside flow control
    void   probeStep();
    void   onConnected();

    // Outgoing queue + bkcmd=3 flow control.
    // Bytes in flight. The panel buffer is 1024 bytes, but it also holds commands
    // still executing (a large xstr/fill takes a while) — keep well clear of it.
    static constexpr uint16_t kWindow     = 320;
    static constexpr uint8_t  kAckRing    = 96;
    static constexpr uint32_t kAckTimeout = 300;   // ms; lost ack → release the window
    // Backlog above which present() defers recording a new frame (the manager re-renders
    // later and the diff still holds, since _oldItems tracks what's queued, not what's lit).
    static constexpr size_t   kQueueMax   = 16 * 1024;
    std::string     _txq;               // commands incl. FF FF FF terminators
    size_t          _txqHead = 0;
    std::deque<uint16_t> _txLens;       // length of each queued command
    uint8_t         _ackTimeouts = 0;
    uint16_t        _ackLen[kAckRing] = {};
    uint8_t         _ackHead = 0, _ackTail = 0, _ackN = 0;
    uint16_t        _inflight = 0;
    uint32_t        _ackAt = 0;
    uint32_t        _nxErrors = 0;
    uint32_t        _pauseUntil = 0;     // after an overflow: let the panel drain, then resync
    uint32_t        _repairAt   = 0;     // last full redraw triggered by a panel error
    void   cmd(const char* c);
    void   pump();
    void   resetFlow();
    void   onAck(uint8_t code);

    // Incoming.
    uint8_t         _rx[48] = {};
    uint8_t         _rxLen = 0;
    void   readIncoming();
    void   handleMessage(const uint8_t* m, uint8_t n);

    // Touch: re-inject the held point so auto-repeat (stepper/nav) keeps ticking.
    bool            _touchDown = false;
    int16_t         _touchX = 0, _touchY = 0;
    uint32_t        _touchAt = 0, _touchSince = 0;

    // ── Panel (.tft) update ──────────────────────────────────────────────────
    enum UpdState : uint8_t { U_IDLE, U_CONNECT, U_START, U_SEND, U_WAIT_ACK, U_REBOOT, U_DONE, U_ERROR };
    UpdState        _upd = U_IDLE;
    String          _updPath, _updMsg, _updModel, _updRx;
    fs::File        _updFile;
    uint32_t        _updSize = 0, _updSent = 0, _updChunkLeft = 0, _updAt = 0;
    bool            _updRequested = false;
    void   updateStep();
    void   updateFail(const String& msg);
};
