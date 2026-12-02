#pragma once
//
// Minimal command console on the USB serial port (UART0 / USB-CDC).
//
// Exists for first-time setup without WiFi: tools/nextion_usb_update.py streams a
// Nextion shell .tft to the device over the same USB cable used for flashing, and
// the device then updates the panel exactly like the web UI's "Update panel".
//
//   panel-update <displayId> <bytes>   → "@panel ready <chunk>"; the host then sends
//                                        the file in chunks of <chunk> bytes, each
//                                        answered with "@panel ack <total so far>";
//                                        when complete: "@panel started" (or error)
//   panel-status <displayId>           → "@panel status {json}"
//
// Replies are prefixed "@panel " so tools can pick them out of the log stream.
// Non-blocking: loop() handles what has arrived and returns.

#include <Arduino.h>
#include <FS.h>

class SerialConsole {
public:
    static SerialConsole& instance();
    void loop();

private:
    SerialConsole() = default;
    void handleLine(const String& line);
    void receive();
    void abortReceive(const String& why);

    static constexpr size_t   kChunk     = 1024;
    static constexpr uint32_t kIdleAbort = 5000;   // ms without data mid-transfer

    String   _line;
    bool     _receiving = false;
    String   _displayId;
    fs::File _file;
    uint32_t _expected = 0, _received = 0, _chunkLeft = 0, _lastDataMs = 0;
};
