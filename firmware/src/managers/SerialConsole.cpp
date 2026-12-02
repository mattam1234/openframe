#include "SerialConsole.h"
#include "../OpenFrameConfig.h"
#include "../core/Logger.h"
#include "../hardware/DisplayManager.h"
#include <ArduinoJson.h>
#include <LittleFS.h>

namespace {
constexpr const char* TAG = "Console";

void reply(const String& msg) {
    Serial.print("@panel ");
    Serial.println(msg);
}
}  // namespace

SerialConsole& SerialConsole::instance() {
    static SerialConsole inst;
    return inst;
}

void SerialConsole::loop() {
    if (_receiving) {
        receive();
        return;
    }
    // Line mode: bounded, ignores anything that isn't printable.
    while (Serial.available()) {
        const char c = static_cast<char>(Serial.read());
        if (c == '\n' || c == '\r') {
            if (_line.length()) {
                const String line = _line;
                _line = "";
                handleLine(line);
                if (_receiving) return;   // the rest of the buffer is file data
            }
        } else if (c >= 0x20 && c < 0x7F && _line.length() < 96) {
            _line += c;
        }
    }
}

void SerialConsole::handleLine(const String& line) {
    const int sp1 = line.indexOf(' ');
    const String cmd  = sp1 < 0 ? line : line.substring(0, sp1);
    const String rest = sp1 < 0 ? String("") : line.substring(sp1 + 1);

    if (cmd == "panel-status") {
        JsonDocument doc;
        if (!DisplayManager::instance().panelUpdateStatus(rest, doc.to<JsonObject>())) {
            reply("error unknown or inactive display '" + rest + "'");
            return;
        }
        String json;
        serializeJson(doc, json);
        reply("status " + json);
        return;
    }

    if (cmd == "panel-update") {
        const int sp2 = rest.indexOf(' ');
        const String id   = sp2 < 0 ? String("") : rest.substring(0, sp2);
        const long   size = sp2 < 0 ? 0 : rest.substring(sp2 + 1).toInt();
        if (!id.length() || size <= 0) {
            reply("error usage: panel-update <displayId> <bytes>");
            return;
        }
        LittleFS.remove(OF_PANEL_UPDATE_PATH);
        const size_t freeBytes = LittleFS.totalBytes() - LittleFS.usedBytes();
        if (static_cast<size_t>(size) + 16 * 1024 > freeBytes) {
            reply("error not enough filesystem space (" + String(size) + " bytes, "
                  + String(freeBytes) + " free)");
            return;
        }
        _file = LittleFS.open(OF_PANEL_UPDATE_PATH, "w");
        if (!_file) {
            reply("error could not open staging file");
            return;
        }
        _displayId  = id;
        _expected   = static_cast<uint32_t>(size);
        _received   = 0;
        _chunkLeft  = min<uint32_t>(kChunk, _expected);
        _lastDataMs = millis();
        _receiving  = true;
        Logger::instance().info(TAG, "receiving panel file for '" + id + "' (" + String(size) + " bytes)");
        reply("ready " + String(kChunk));
    }
}

void SerialConsole::receive() {
    uint8_t buf[256];
    while (Serial.available() && _chunkLeft > 0) {
        const size_t n = Serial.readBytes(buf, min<size_t>(min<size_t>(sizeof(buf), _chunkLeft),
                                                           static_cast<size_t>(Serial.available())));
        if (n == 0) break;
        if (_file.write(buf, n) != n) {
            abortReceive("write failed (filesystem full?)");
            return;
        }
        _received   += n;
        _chunkLeft  -= n;
        _lastDataMs  = millis();
    }

    if (_chunkLeft == 0) {
        if (_received < _expected) {
            _chunkLeft = min<uint32_t>(kChunk, _expected - _received);
            reply("ack " + String(_received));
            return;
        }
        _file.close();
        _receiving = false;
        reply("ack " + String(_received));
        String error;
        if (DisplayManager::instance().startPanelUpdate(_displayId, OF_PANEL_UPDATE_PATH, error)) {
            reply("started");
        } else {
            LittleFS.remove(OF_PANEL_UPDATE_PATH);
            reply("error " + error);
        }
        return;
    }

    if (millis() - _lastDataMs > kIdleAbort) abortReceive("timeout waiting for data");
}

void SerialConsole::abortReceive(const String& why) {
    if (_file) _file.close();
    LittleFS.remove(OF_PANEL_UPDATE_PATH);
    _receiving = false;
    while (Serial.available()) Serial.read();
    Logger::instance().warning(TAG, "panel file transfer aborted: " + why);
    reply("error " + why);
}
