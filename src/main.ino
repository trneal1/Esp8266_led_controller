/*
 * WS2812 TCP/JSON LED Sequence Controller for ESP8266
 *
 * Each LED is programmed independently via newline-delimited JSON over TCP.
 * Every message receives a JSON response on the same connection:
 *   success: {"status":"ok",    "led":<n>, "message":"..."}
 *   failure: {"status":"error",            "message":"..."}
 *
 * Dependencies (install via Arduino Library Manager):
 *   - FastLED       >= 3.6
 *   - ArduinoJson   >= 7.x  (for 6.x: replace JsonDocument with
 *                             DynamicJsonDocument doc(MAX_RECV_BUF))
 *
 * Board: ESP8266 (e.g. NodeMCU, Wemos D1 mini)
 *
 * ── JSON Protocol ────────────────────────────────────────────────────
 *
 * Two message modes, selected by the "mode" field (default: "replace"):
 *
 * MODE "replace" (default when "mode" is absent)
 *   Replaces the LED's entire sequence library and restarts playback.
 *   Required: "led", "root", "sequences"
 *
 *   { "led": 0, "root": "blink", "sequences": {
 *       "blink": { "steps": [
 *           { "rgb": [255,0,0], "hold": 500 },
 *           { "rgb": [0,  0,0], "hold": 500 }
 *       ]}
 *   }}
 *
 * MODE "update"
 *   Merges changes into the running LED without restarting it.
 *   Required: "led"
 *   Optional: "sequences"  — add/replace named sequences, keep others
 *             "root"       — change root (must exist in library)
 *             "restart"    — true = jump to frame 0 (default false)
 *
 *   { "mode":"update", "led": 0, "sequences": {
 *       "blink": { "steps": [
 *           { "rgb": [0,255,0], "hold": 200 },
 *           { "rgb": [0,  0,0], "hold": 200 }
 *       ]}
 *   }}
 *
 * Step types:
 *   Color  : { "rgb": [R,G,B], "hold": <ms> }   hold 0 = freeze forever
 *   Sub-seq: { "seq": "<n>",   "repeat": <n> }   repeat 0 = loop forever; repeat -1 treated as 1
 *
 * ── Response format ──────────────────────────────────────────────────
 *
 * Every received message produces exactly one response line:
 *   {"status":"ok",    "led":<n>, "message":"<detail>"}
 *   {"status":"error",            "message":"<detail>"}
 *
 * ─────────────────────────────────────────────────────────────────────
 */

#include <ESP8266WiFi.h>
#include <WiFiUdp.h>
#include <FastLED.h>
#include <ArduinoJson.h>
#include <vector>

// ── User configuration ────────────────────────────────────────────────
#define WIFI_SSID      "TRNNET-2G"
#define WIFI_PASSWORD  "ripcord1"
#define WIFI_HOSTNAME  "esp8266-led-controller"

#define TCP_PORT       7777
#define UDP_PORT       7777   // same port number, separate UDP socket
#define TCP_CLIENT_IDLE_TIMEOUT_MS 120000UL
#define NUM_LEDS       8
#define DATA_PIN       D4
#define LED_TYPE       WS2812B
#define COLOR_ORDER    GRB

#define MAX_RECV_BUF   8192
#define MAX_FRAMES     1024
// ─────────────────────────────────────────────────────────────────────

// ── Data structures ───────────────────────────────────────────────────

struct Step {
    bool     isSubSeq;
    uint8_t  r, g, b;
    uint32_t holdMs;
    String   subSeqName;
    int      repeatCount;
};

struct Sequence {
    String            name;
    std::vector<Step> steps;
};

// std::map replacement — parallel vectors, linear search.
// Avoids <map> which is unreliable on some ESP8266 toolchains.
struct SeqLib {
    std::vector<String>   names;
    std::vector<Sequence> seqs;

    void clear() { names.clear(); seqs.clear(); }

    Sequence* find(const String& n) {
        for (size_t i = 0; i < names.size(); i++)
            if (names[i] == n) return &seqs[i];
        return nullptr;
    }

    void set(const String& n, const Sequence& s) {
        for (size_t i = 0; i < names.size(); i++) {
            if (names[i] == n) { seqs[i] = s; return; }
        }
        names.push_back(n);
        seqs.push_back(s);
    }

    size_t size() const { return names.size(); }
};

struct Frame {
    String seqName;
    size_t stepIdx;
};

struct LedState {
    SeqLib             lib;
    String             rootSeqName;
    std::vector<Frame> playlist;
    size_t             frameIdx  = 0;
    uint32_t           stepStart = 0;
    bool               frozen    = false;
    uint32_t           textIncMs = 0;  // increment_ms used by last text-format replace;
                                       // retained so "+" append mode can reuse it
};

// ── Globals ───────────────────────────────────────────────────────────
CRGB     leds[NUM_LEDS];
LedState ledState[NUM_LEDS];

WiFiServer server(TCP_PORT);
WiFiClient client;
char       recvBuf[MAX_RECV_BUF + 1];
size_t     recvLen     = 0;
int        braceDepth  = 0;   // counts { / } to detect complete JSON objects
bool       inString    = false; // true while inside a JSON string literal
bool       escapeNext  = false; // true after a backslash inside a string
uint32_t   lastClientActivityMs = 0;

WiFiUDP    udp;
bool       udpActive     = false; // true while processing a UDP datagram
IPAddress  udpRemoteIp;           // sender IP for current UDP datagram
uint16_t   udpRemotePort = 0;     // sender port for current UDP datagram

// ── Forward declarations ──────────────────────────────────────────────
void  processJson(const String& json);
void  processText(const String& line);
void  processUdp();
void  processTcp();
void  applySequences(LedState& ls, JsonObject seqs);
void  rebuildPlaylist(int ledIdx, bool restart);
void  appendSeq(LedState& ls, const String& seqName, int repeats);
void  updateLed(int idx);
void  sendError(const String& msg);
void  sendOk(int ledIdx, const String& msg);
void  resetTcpParser();
void  closeClient(const __FlashStringHelper* reason);

// ── Response helpers ──────────────────────────────────────────────────

// ── Response helpers ─────────────────────────────────────────────────
//
// sendError / sendOk route to UDP or TCP depending on which transport
// is currently active (udpActive flag set in processUdp()).

void sendResponse(const String& json) {
    if (udpActive) {
        udp.beginPacket(udpRemoteIp, udpRemotePort);
        udp.write((const uint8_t*)json.c_str(), json.length());
        udp.endPacket();
    } else {
        if (client && client.connected()) client.print(json);
    }
}

void sendError(const String& msg) {
    Serial.print("ERR: "); Serial.println(msg);
    JsonDocument resp;
    resp["status"]  = "error";
    resp["message"] = msg;
    String out;
    serializeJson(resp, out);
    out += '\n';
    sendResponse(out);
}

void sendOk(int ledIdx, const String& msg) {
    Serial.print("OK led="); Serial.print(ledIdx);
    Serial.print(": "); Serial.println(msg);
    JsonDocument resp;
    resp["status"]  = "ok";
    resp["led"]     = ledIdx;
    resp["message"] = msg;
    String out;
    serializeJson(resp, out);
    out += '\n';
    sendResponse(out);
}

// ── Setup ─────────────────────────────────────────────────────────────
void setup() {
    Serial.begin(115200);
    delay(200);

    FastLED.addLeds<LED_TYPE, DATA_PIN, COLOR_ORDER>(leds, NUM_LEDS);
    FastLED.setBrightness(128);
    FastLED.clear(true);

    WiFi.mode(WIFI_STA);
    WiFi.hostname(WIFI_HOSTNAME);
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    Serial.print("Connecting to WiFi");
    while (WiFi.status() != WL_CONNECTED) {
        delay(300);
        Serial.print('.');
        leds[0] = (millis() / 300) % 2 ? CRGB::Blue : CRGB::Black;
        FastLED.show();
    }
    leds[0] = CRGB::Black;
    FastLED.show();

    Serial.printf("\nConnected! Hostname: %s  IP: %s  Port: %d\n",
                  WIFI_HOSTNAME, WiFi.localIP().toString().c_str(), TCP_PORT);
    server.begin();
    server.setNoDelay(true);
    udp.begin(UDP_PORT);
    Serial.printf("UDP listening on port %d\n", UDP_PORT);
}

// ── UDP datagram processor ───────────────────────────────────────────
//
// Each UDP datagram is a self-contained message — no brace-depth
// accumulation is needed.  Both JSON and text-format commands are
// supported.  For JSON, the entire datagram must be one complete object.
// For text, the entire datagram must be one command line (trailing \n
// and \r are stripped automatically).
//
// The response is sent as a single UDP packet back to the sender.
// UDP is fire-and-forget at the network level; if a response packet
// is lost the client will not receive it.

void processUdp() {
    int len = udp.parsePacket();
    if (len <= 0) return;

    // Capture sender address before reading (parsePacket fills these)
    udpRemoteIp   = udp.remoteIP();
    udpRemotePort = udp.remotePort();
    udpActive     = true;

    // Read datagram into a String
    String msg;
    msg.reserve(len);
    while (udp.available()) {
        char c = (char)udp.read();
        if (c != '\r' && c != '\n') msg += c;  // strip line endings
    }
    msg.trim();

    Serial.printf("UDP from %s:%d  %d bytes\n",
                  udpRemoteIp.toString().c_str(), udpRemotePort, len);

    if (msg.length() == 0) {
        sendError("empty UDP datagram");
    } else if (msg[0] == '{') {
        // JSON format
        processJson(msg);
    } else {
        // Text format
        processText(msg);
    }

    udpActive = false;
}

// ── TCP stream processor ─────────────────────────────────────────────
//
// The TCP protocol accepts either complete JSON objects or one-line text
// commands. JSON is framed by balanced braces so clients may send pretty
// printed JSON or several objects back-to-back. Text commands are framed
// by '\n'. The fixed buffer avoids long-lived heap churn from String growth
// while still preserving the existing processJson/processText handlers.

void resetTcpParser() {
    recvLen    = 0;
    recvBuf[0] = '\0';
    braceDepth = 0;
    inString   = false;
    escapeNext = false;
}

void closeClient(const __FlashStringHelper* reason) {
    if (client || lastClientActivityMs != 0 || recvLen > 0) {
        Serial.print(F("Client closed: "));
        Serial.println(reason);
    }
    client.stop();
    resetTcpParser();
    lastClientActivityMs = 0;
}

bool appendTcpChar(char c) {
    if (recvLen >= MAX_RECV_BUF) {
        resetTcpParser();
        sendError("message too large (>" + String(MAX_RECV_BUF) + " bytes)");
        return false;
    }
    recvBuf[recvLen++] = c;
    recvBuf[recvLen]   = '\0';
    return true;
}

void processTcpJsonBuffer() {
    recvBuf[recvLen] = '\0';
    String json(recvBuf);
    resetTcpParser();
    processJson(json);
}

void processTcpTextLine() {
    recvBuf[recvLen] = '\0';
    String line(recvBuf);
    resetTcpParser();

    line.trim();
    if (line.length() > 0) {
        processText(line);
    }
}

void processTcp() {
    uint32_t now = millis();

    WiFiClient incoming = server.accept();
    if (incoming) {
        if (client && client.connected()) {
            closeClient(F("replaced by new connection"));
        }
        client = incoming;
        client.setNoDelay(true);
        resetTcpParser();
        lastClientActivityMs = now;
        Serial.print(F("Client connected: "));
        Serial.println(client.remoteIP());
    }

    if (client && !client.connected()) {
        closeClient(F("disconnected"));
        return;
    }

    if (!(client && client.connected())) {
        return;
    }

    while (client.available()) {
        lastClientActivityMs = now = millis();
        char c = (char)client.read();

        if (c == '\r') continue;

        if (escapeNext) {
            escapeNext = false;
            if (!appendTcpChar(c)) continue;
            yield();
            continue;
        }

        if (c == '\\' && inString) {
            escapeNext = true;
            if (!appendTcpChar(c)) continue;
            yield();
            continue;
        }

        if (c == '"') {
            inString = !inString;
            if (!appendTcpChar(c)) continue;
            yield();
            continue;
        }

        if (!inString) {
            if (c == '{') {
                braceDepth++;
                if (!appendTcpChar(c)) continue;
            } else if (c == '}') {
                if (braceDepth <= 0) {
                    resetTcpParser();
                    sendError("stray closing brace in TCP stream");
                    continue;
                }
                if (!appendTcpChar(c)) continue;
                braceDepth--;
                if (braceDepth == 0) {
                    processTcpJsonBuffer();
                }
            } else if (c == '\n' && braceDepth == 0) {
                processTcpTextLine();
            } else if (braceDepth > 0 || recvLen > 0 || !isspace((unsigned char)c)) {
                if (!appendTcpChar(c)) continue;
            }
        } else {
            if (!appendTcpChar(c)) continue;
        }

        yield();
    }

    if (!client.connected()) {
        closeClient(F("disconnected"));
    } else if (lastClientActivityMs != 0 &&
               (uint32_t)(now - lastClientActivityMs) > TCP_CLIENT_IDLE_TIMEOUT_MS) {
        closeClient(F("idle timeout"));
    }
}

// ── Main loop ─────────────────────────────────────────────────────────
void loop() {
    // ── UDP ───────────────────────────────────────────────────────────
    processUdp();

    // ── TCP ───────────────────────────────────────────────────────────
    processTcp();

    bool dirty = false;
    for (int i = 0; i < NUM_LEDS; i++) {
        CRGB prev = leds[i];
        updateLed(i);
        if (leds[i] != prev) dirty = true;
    }
    if (dirty) FastLED.show();
}

// ── Text-format command parser ───────────────────────────────────────
//
// Alternative to the JSON protocol.  One command line per LED.
//
// Format:
//   <led> <increment_ms|"+"> <count>x<rrggbb> [<count>x<rrggbb> ...]
//
// Fields:
//   led           — LED / cell index (0-based integer)
//   increment_ms  — duration of one time unit in milliseconds (>= 1).
//                   Use "+" to append to the current sequence using the
//                   same increment_ms as the last replace on this LED.
//   count         — number of time increments to hold this colour.
//                   count > 0 : hold for count * increment_ms milliseconds
//                   count = 0 : hold this colour forever (sequence stops here)
//                   If count and the 'x' separator are omitted, count = 1
//                   is assumed (e.g. "ff0000" is the same as "1xff0000").
//   rrggbb        — 6-digit hex RGB colour code (case-insensitive)
//
// Modes:
//   Replace (increment_ms is a number):
//     Clears the LED's sequence and starts fresh. Saves increment_ms so
//     that a later "+" line can append to it.
//   Append  (increment_ms is "+"):
//     Appends colour steps to the END of the existing "main" sequence
//     using the same increment_ms as the last replace. Playback continues
//     from the current position. If the LED has no existing sequence,
//     behaves like a replace (increment_ms defaults to 100 ms).
//
// Notes:
//   - increment_ms must not be 0; use count=0 on a step to freeze forever.
//   - A count-0 step freezes on that colour; any tokens after it are ignored.
//   - The sequence loops indefinitely unless a count-0 step is reached.
//   - Appending after a count-0 step is accepted but those steps will
//     never be reached unless the LED is replaced with a new sequence.
//
// Examples:
//   0 50 4xff0000 2x000000       — LED 0: replace; red 200 ms, off 100 ms, loops
//   0 + 3x00ff00 2x000000        — LED 0: append; green 150 ms, off 100 ms after
//   1 100 3xffa500 0x000000      — LED 1: amber 300 ms then freeze off forever
//   2 100 0xff8800               — LED 2: freeze on amber immediately
//
// Response: same JSON format as the JSON protocol.

// Helper: parse colour tokens from tokens[startIdx] onward into seq,
// using incMs for timing.  Returns false and sends an error on bad input.
bool parseColourTokens(size_t startIdx, const std::vector<String>& tokens,
                       uint32_t incMs, Sequence& seq) {
    for (size_t i = startIdx; i < tokens.size(); i++) {
        String tok = tokens[i];

        int xpos = tok.indexOf('x');
        if (xpos < 0) xpos = tok.indexOf('X');

        String countStr, hexStr;
        if (xpos < 0) {
            // No 'x' separator — treat the whole token as a bare hex colour
            // with an implicit count of 1.
            countStr = "1";
            hexStr   = tok;
        } else {
            countStr = tok.substring(0, xpos);
            hexStr   = tok.substring(xpos + 1);
        }

        if (hexStr.length() != 6) {
            sendError("text format: invalid token '" + tok +
                      "' (expected <count>x<6-digit-hex> or bare <6-digit-hex>)");
            return false;
        }

        int count = (countStr.length() == 0) ? 1 : countStr.toInt();
        if (count < 0) {
            sendError("text format: count in '" + tok + "' must be >= 0");
            return false;
        }

        uint32_t rgb = (uint32_t)strtoul(hexStr.c_str(), nullptr, 16);

        Step step;
        step.isSubSeq    = false;
        step.r           = (rgb >> 16) & 0xFF;
        step.g           = (rgb >>  8) & 0xFF;
        step.b           =  rgb        & 0xFF;
        step.holdMs      = (count == 0) ? 0 : (uint32_t)count * incMs;
        step.repeatCount = 1;
        seq.steps.push_back(step);

        if (count == 0) break;   // freeze — remaining tokens ignored
    }
    return true;
}

void processText(const String& line) {
    // Tokenise on whitespace
    std::vector<String> tokens;
    int start = 0;
    bool inTok = false;
    for (int i = 0; i <= (int)line.length(); i++) {
        char c = (i < (int)line.length()) ? line[i] : ' ';
        if (c == ' ' || c == '\t') {
            if (inTok) {
                tokens.push_back(line.substring(start, i));
                inTok = false;
            }
        } else {
            if (!inTok) { start = i; inTok = true; }
        }
    }

    if (tokens.size() < 3) {
        sendError("text format: expected '<led> <increment_ms|+> <count>x<rrggbb> [...]'");
        return;
    }

    // ── LED index ─────────────────────────────────────────────────────
    int ledIdx = tokens[0].toInt();
    if (ledIdx < 0 || ledIdx >= NUM_LEDS) {
        sendError("text format: index " + String(ledIdx) +
                  " out of range (0-" + String(NUM_LEDS - 1) + ")");
        return;
    }

    LedState& ls = ledState[ledIdx];
    bool appendMode = (tokens[1] == "+");

    // ── Determine increment_ms ────────────────────────────────────────
    uint32_t incMs;
    if (appendMode) {
        if (ls.textIncMs == 0) {
            // No previous replace — treat as replace with a default increment.
            // Fall through to replace logic with a 100 ms default.
            appendMode = false;
            incMs = 100;
        } else {
            incMs = ls.textIncMs;
        }
    } else {
        int incRaw = tokens[1].toInt();
        if (incRaw < 1) {
            sendError("text format: increment_ms must be >= 1 "
                      "(use count=0 on a step to freeze forever)");
            return;
        }
        incMs = (uint32_t)incRaw;
    }

    // ── Parse new colour steps ────────────────────────────────────────
    Sequence newSteps;
    newSteps.name = "main";
    if (!parseColourTokens(2, tokens, incMs, newSteps)) return;

    if (newSteps.steps.empty()) {
        sendError("text format: no valid steps parsed");
        return;
    }

    if (appendMode) {
        // ── APPEND mode ───────────────────────────────────────────────
        // Find the existing "main" sequence in the library and append to it.
        Sequence* existing = ls.lib.find("main");
        if (existing == nullptr) {
            // Library was cleared somehow — fall back to replace
            appendMode = false;
        } else {
            // Append new steps to the existing sequence's step list
            for (const Step& s : newSteps.steps)
                existing->steps.push_back(s);

            // Rebuild playlist preserving current playback position
            size_t   oldFrame  = ls.frameIdx;
            uint32_t oldStart  = ls.stepStart;
            bool     wasFrozen = ls.frozen;

            ls.playlist.clear();
            ls.frozen = false;
            appendSeq(ls, "main", 1);

            if (ls.playlist.empty()) {
                ls.frameIdx  = 0;
                ls.stepStart = millis();
                ls.frozen    = false;
            } else {
                ls.frameIdx  = oldFrame % ls.playlist.size();
                ls.stepStart = oldStart;
                ls.frozen    = wasFrozen;
            }

            sendOk(ledIdx, "text append: +" + String(newSteps.steps.size()) +
                   " step(s), total " + String(existing->steps.size()) +
                   " step(s), " + String(ls.playlist.size()) + " frame(s)");
            return;
        }
    }

    // ── REPLACE mode ──────────────────────────────────────────────────
    ls.lib.clear();
    ls.lib.set("main", newSteps);
    ls.rootSeqName = "main";
    ls.textIncMs   = incMs;   // save for future "+" lines
    rebuildPlaylist(ledIdx, true);

    sendOk(ledIdx, "text replace: " + String(newSteps.steps.size()) +
           " step(s), inc=" + String(incMs) + "ms, " +
           String(ls.playlist.size()) + " frame(s)");
}

// ── JSON processing ───────────────────────────────────────────────────

void applySequences(LedState& ls, JsonObject seqs) {
    for (JsonPair kv : seqs) {
        Sequence seq;
        seq.name = kv.key().c_str();

        JsonArray steps = kv.value()["steps"];
        for (JsonObject s : steps) {
            Step step;
            step.isSubSeq    = false;
            step.r = step.g  = step.b = 0;
            step.holdMs      = 0;
            step.repeatCount = 1;

            if (s["seq"].is<const char*>()) {
                step.isSubSeq    = true;
                step.subSeqName  = s["seq"].as<String>();
                // Use the JSON value if present; default to 1 when absent.
                // 0 is a valid value (infinite) so we must not use | 1 which
                // would only substitute for null/missing, but we check explicitly.
                step.repeatCount = s["repeat"].is<int>() ? s["repeat"].as<int>() : 1;
            } else if (s["rgb"].is<JsonArray>()) {
                JsonArray rgb = s["rgb"];
                step.r      = rgb[0] | 0;
                step.g      = rgb[1] | 0;
                step.b      = rgb[2] | 0;
                step.holdMs = s["hold"] | 0;
            }
            seq.steps.push_back(step);
        }
        ls.lib.set(seq.name, seq);
    }
}

void processJson(const String& json) {
    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, json);
    if (err) {
        sendError(String("JSON parse error: ") + err.c_str());
        return;
    }

    // "led" is always required
    if (!doc["led"].is<int>()) {
        sendError("missing required field: 'led' (integer)");
        return;
    }
    int ledIdx = doc["led"].as<int>();
    if (ledIdx < 0 || ledIdx >= NUM_LEDS) {
        sendError("'led' value " + String(ledIdx) +
                  " out of range (0-" + String(NUM_LEDS - 1) + ")");
        return;
    }

    LedState& ls = ledState[ledIdx];

    // Determine mode (default = "replace")
    String mode = "replace";
    if (doc["mode"].is<const char*>()) {
        mode = doc["mode"].as<String>();
        if (mode != "replace" && mode != "update" && mode != "copy") {
            sendError("unknown mode '" + mode + "': expected 'replace', 'update', or 'copy'");
            return;
        }
    }

    if (mode == "copy") {
        // ── COPY mode ────────────────────────────────────────────────
        // Copies the complete sequence library and root from a source LED
        // to this LED and restarts playback from frame 0.
        //
        // Required fields: "led" (destination), "from" (source index)
        // Optional field:  "restart" — default true; set false to continue
        //                  from the same frame offset as the source.
        //
        // { "mode": "copy", "led": 3, "from": 0 }

        if (!doc["from"].is<int>()) {
            sendError("mode 'copy' requires field 'from' (integer source LED index)");
            return;
        }
        int srcIdx = doc["from"].as<int>();
        if (srcIdx < 0 || srcIdx >= NUM_LEDS) {
            sendError("'from' value " + String(srcIdx) +
                      " out of range (0-" + String(NUM_LEDS - 1) + ")");
            return;
        }
        if (srcIdx == ledIdx) {
            sendError("'from' and 'led' are the same index (" +
                      String(ledIdx) + "); nothing to copy");
            return;
        }

        LedState& src = ledState[srcIdx];
        if (src.lib.size() == 0) {
            sendError("source LED " + String(srcIdx) +
                      " has no sequences; program it first");
            return;
        }

        // Deep-copy the source library and root into the destination
        ls.lib         = src.lib;
        ls.rootSeqName = src.rootSeqName;

        bool restart = doc["restart"].is<bool>() ? doc["restart"].as<bool>() : true;

        if (restart) {
            // Rebuild from scratch, start at frame 0
            rebuildPlaylist(ledIdx, true);
        } else {
            // Rebuild but attempt to land on the same frame the source is at
            ls.playlist.clear();
            ls.frozen = false;
            appendSeq(ls, ls.rootSeqName, 1);
            if (!ls.playlist.empty()) {
                ls.frameIdx  = src.frameIdx % ls.playlist.size();
                ls.stepStart = src.stepStart;
                ls.frozen    = src.frozen;
            } else {
                ls.frameIdx  = 0;
                ls.stepStart = millis();
                ls.frozen    = false;
            }
        }

        sendOk(ledIdx, "copied from LED " + String(srcIdx) +
               ": " + String(ls.lib.size()) +
               " seq(s), root='" + ls.rootSeqName +
               "', " + String(ls.playlist.size()) + " frame(s)" +
               (restart ? ", restarted" : ", synced to source"));
        return;
    }

    if (mode == "update") {
        // ── UPDATE mode ──────────────────────────────────────────────

        // Must have at least one of "sequences" or "root" to do anything useful
        bool hasSeqs = doc["sequences"].is<JsonObject>();
        bool hasRoot = doc["root"].is<const char*>();
        if (!hasSeqs && !hasRoot && !doc["restart"].is<bool>()) {
            sendError("update message has no effect: include 'sequences', 'root', and/or 'restart'");
            return;
        }

        // LED must already have a library to update into
        if (ls.lib.size() == 0 && !hasSeqs) {
            sendError("LED " + String(ledIdx) +
                      " has no sequences yet; use mode 'replace' first");
            return;
        }

        if (hasSeqs) {
            applySequences(ls, doc["sequences"]);
        }

        if (hasRoot) {
            String newRoot = doc["root"].as<String>();
            if (ls.lib.find(newRoot) == nullptr) {
                sendError("LED " + String(ledIdx) + " update: root sequence '" +
                          newRoot + "' not found in library");
                return;
            }
            ls.rootSeqName = newRoot;
        }

        // After merging sequences the root might now be missing (edge case:
        // user deleted the only sequence that was the root via a replace of
        // that name with zero steps — unlikely but guard anyway).
        if (ls.rootSeqName.length() == 0 || ls.lib.find(ls.rootSeqName) == nullptr) {
            sendError("LED " + String(ledIdx) +
                      " update: no valid root sequence set; use 'root' field or send 'replace' first");
            return;
        }

        bool restart = doc["restart"] | false;
        rebuildPlaylist(ledIdx, restart);

        sendOk(ledIdx, "updated: " + String(ls.lib.size()) +
               " seq(s), root='" + ls.rootSeqName +
               "', " + String(ls.playlist.size()) + " frame(s)" +
               (restart ? ", restarted" : ", continued"));

    } else {
        // ── REPLACE mode (default) ───────────────────────────────────

        if (!doc["root"].is<const char*>()) {
            sendError("mode 'replace' requires field 'root' (string)");
            return;
        }
        if (!doc["sequences"].is<JsonObject>()) {
            sendError("mode 'replace' requires field 'sequences' (object)");
            return;
        }

        // Check sequences object is not empty
        JsonObject seqObj = doc["sequences"];
        if (seqObj.size() == 0) {
            sendError("'sequences' object is empty; at least one sequence is required");
            return;
        }

        ls.lib.clear();
        applySequences(ls, seqObj);

        ls.rootSeqName = doc["root"].as<String>();
        if (ls.lib.find(ls.rootSeqName) == nullptr) {
            // Roll back so the LED isn't left in a broken state
            ls.lib.clear();
            sendError("LED " + String(ledIdx) + ": root sequence '" +
                      ls.rootSeqName + "' not found in 'sequences'");
            ls.rootSeqName = "";
            return;
        }

        rebuildPlaylist(ledIdx, true);

        if (ls.playlist.empty()) {
            sendError("LED " + String(ledIdx) +
                      ": playlist is empty after flattening root '" +
                      ls.rootSeqName + "' (check for missing sub-sequence references)");
            return;
        }

        sendOk(ledIdx, "replaced: " + String(ls.lib.size()) +
               " seq(s), root='" + ls.rootSeqName +
               "', " + String(ls.playlist.size()) + " frame(s)");
    }
}

// ── Playlist builder ──────────────────────────────────────────────────

void rebuildPlaylist(int ledIdx, bool restart) {
    LedState& ls = ledState[ledIdx];

    size_t   oldFrame  = ls.frameIdx;
    uint32_t oldStart  = ls.stepStart;
    bool     wasFrozen = ls.frozen;

    ls.playlist.clear();
    ls.frozen = false;
    appendSeq(ls, ls.rootSeqName, 1);

    if (restart || ls.playlist.empty()) {
        ls.frameIdx  = 0;
        ls.stepStart = millis();
        ls.frozen    = false;
    } else {
        ls.frameIdx  = (ls.playlist.size() > 0)
                       ? oldFrame % ls.playlist.size()
                       : 0;
        ls.stepStart = oldStart;
        ls.frozen    = wasFrozen;
    }
}

void appendSeq(LedState& ls, const String& seqName, int repeats) {
    Sequence* seq = ls.lib.find(seqName);
    if (!seq) return;

    // repeats == 0 means "fill the rest of the frame budget" — the sub-sequence
    // repeats indefinitely at runtime because the playlist loops.
    bool infinite = (repeats == 0);
    int  passes   = infinite ? INT_MAX : repeats;

    for (int p = 0; p < passes; p++) {
        if ((int)ls.playlist.size() >= MAX_FRAMES) return;
        for (size_t si = 0; si < seq->steps.size(); si++) {
            if ((int)ls.playlist.size() >= MAX_FRAMES) return;
            const Step& step = seq->steps[si];
            if (step.isSubSeq) {
                // Propagate infinite flag: sub == 0 means infinite too
                appendSeq(ls, step.subSeqName, step.repeatCount);
            } else {
                Frame f;
                f.seqName = seqName;
                f.stepIdx = si;
                ls.playlist.push_back(f);
            }
        }
    }
}

// ── Per-LED update ────────────────────────────────────────────────────
void updateLed(int idx) {
    LedState& ls = ledState[idx];
    if (ls.frozen || ls.playlist.empty()) return;

    uint32_t now = millis();

    Frame& frame = ls.playlist[ls.frameIdx];
    Sequence* seq = ls.lib.find(frame.seqName);
    if (!seq || frame.stepIdx >= seq->steps.size()) return;

    const Step& step = seq->steps[frame.stepIdx];
    leds[idx] = CRGB(step.r, step.g, step.b);

    if (step.holdMs == 0) {
        ls.frozen = true;
        return;
    }

    if (now - ls.stepStart >= step.holdMs) {
        ls.frameIdx++;
        if (ls.frameIdx >= ls.playlist.size()) ls.frameIdx = 0;
        ls.stepStart = now;
    }
}
