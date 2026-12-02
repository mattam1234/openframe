# Nextion shell — ESP-drawn Nextion displays

Display type **`nextion_shell`** lets OpenFrame draw Screen Designer pages on a
Nextion panel, the same way it draws on an OLED or TFT. The panel runs a near-empty
*shell* `.tft`; the ESP sends drawing commands (`fill`, `draw`, `line`, `cir(s)`,
`xstr`) and reads touch as raw coordinates. Pages are edited in the web UI — no Nextion
Editor work per screen.

The older **`nextion`** type is unchanged: it drives a GUI you build yourself in the
Nextion Editor by component name.

| | `nextion` | `nextion_shell` |
|---|---|---|
| GUI designed in | Nextion Editor | OpenFrame Screen Designer |
| Widgets | text/value only | all (incl. touch widgets, gauges, images) |
| Touch | component events (not routed) | coordinates → buttons, toggles, sliders, actions |
| Panel update | SD card / editor | web UI or USB (`tools/nextion_usb_update.py`) |

Tested on NX4827T043_011 (Basic, 480×272) with a classic ESP32 (`esp32lite`).

## Wiring and config

Any free UART pins; RX/TX orientation is detected automatically (crossed or straight
both work). Layout Designer → Displays → *Nextion — drawn by OpenFrame*:

```json
{ "id": "nx", "type": "nextion_shell", "width": 480, "height": 272,
  "rx_pin": 26, "tx_pin": 27, "uart_num": 2,
  "baud_rate": 115200, "fast_baud": 921600,
  "font_heights": [16, 24, 32, 40, 48, 64] }
```

- `baud_rate` — the shell's start baud (`baud=` in Program.s).
- `fast_baud` — the panel is switched to this rate after connecting (0 = stay). Lower
  it (e.g. 230400) if long cables give errors.
- `font_heights` — pixel height of each font in the shell, by font id. Omit for the
  OpenFrame shell below. Text of designer size *N* uses the font closest to 8×N px.

## The shell `.tft`

Build once in the Nextion Editor (File → New, your panel model, 0°,
*Character encoding* iso-8859-1):

1. **Fonts** (Tools → Font Generator, iso-8859-1), in this order so the ids match the
   default `font_heights`: 16, 24, 32, 40, 48, 64 px. Any typeface; a condensed sans
   (e.g. Bahnschrift SemiBold) fits OpenFrame's text widths best.
2. **Page 0**: *sta* solid colour, *bco* 0 (black). Add nothing else.
3. **Program.s**:
   ```
   baud=115200
   bkcmd=0
   page 0
   ```
4. *File → TFT file output*, then upload it (below).

Any other `.tft` works too as long as `font_heights` describes its fonts — OpenFrame
only needs fonts; it connects with `get dp` and enables `sendxy` itself.

## Updating the panel

- **Web UI**: Layout Designer → the display card → *Panel firmware (.tft)* →
  *Update panel*. The file is staged on LittleFS (`/panel.tft`, needs that much free
  space) and the device flashes the panel from its main loop (~1 min per 600 KB).
- **USB** (no WiFi needed):
  ```
  python firmware/tools/nextion_usb_update.py shell.tft --display nx --port COM3
  ```

Both use the Nextion v1.1 upload protocol at 115200 baud, which also works on panels
with old firmware. If an upload is interrupted the panel stays in upload mode:
power-cycle it and retry.

## How drawing works

The manager renders every page at `refresh_interval_ms` (default 250 ms). A UART is
not a framebuffer, so the provider records each widget's primitives, diffs them
against the previous frame, and sends only what changed: the old and new area of a
changed widget is filled with the page background and every widget touching it is
redrawn (filled rectangles clipped to the damage). Commands are flow-controlled with
`bkcmd=3` acknowledgements so the panel's 1 KB input buffer never overflows and the
main loop never waits on the UART.

**Images** are drawn as runs of `fill` commands (the panel can't receive pixels over
UART). Flat-colour icons need a few hundred commands; photographic images are
simplified automatically (colour tolerance raised until ≤ 1200 runs). They cost
time only when they change or the page switches.

## Limits

- ESP32 family only (the ESP8266 has no free full-duplex UART).
- Text uses the shell's fonts, so glyph widths differ slightly from the designer
  preview; alignment (left/centre/right) is preserved.
- Gauges and sparklines are many short lines — fine, but slower to update than text.
- Touch reports press/release positions; sliders jump to the touched point rather
  than following a drag.
