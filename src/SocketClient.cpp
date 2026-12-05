#include "SocketClient.h"

#include "WebserverManager/WebserverManager.h"
#include "WifiManager/WifiManager.h"

#include "Log/Log.h"
#include "SocketClientDefs.h"

#include "FileTransfer/FileWire.h"
#include "TimeClient/TimeClient.h"
#include <stdarg.h>

#ifndef UPDATE_SIZE_UNKNOWN
#define UPDATE_SIZE_UNKNOWN 0xFFFFFFFF
#endif

#ifdef ESP32
#include <esp_idf_version.h>
#include <esp_task_wdt.h>
#include <ESPmDNS.h>
#elif defined(ESP8266)
#include <ESP8266mDNS.h>
#endif

unsigned long SocketClient::last_dog = 0;
unsigned long SocketClient::last_png = 0;
unsigned long SocketClient::last_reconnect = 0;
unsigned long SocketClient::reconnect_time = 30000;  //- 30 sec

// A "requestFile" only records the request here; loop() sends the file on its next pass,
// after _webSocket->loop() has returned -- not inside the websocket callback, whose read, event
// dispatch and parsed message would otherwise sit under the sketch's file callback on loop()'s stack.
// One at a time: a request while one is waiting gets "busy". loop() thread only.
// The user is copied, not referenced: _doc is cleared before loop() builds the header.
static struct {
    bool   pending = false;
    String filename, requestId;
    bool   hasUser = false;
    int    userIdx = 0;
    String userRole;
} s_uploadReq;

// An "update" is recorded the same way, and for a stronger version of the same reason: the
// OTA blocks for the whole download, and running it from gotMessageSocket would park a
// minute of flashing on the websocket's own event-dispatch stack, inside the _webSocket->loop()
// call that delivered the message. loop() starts it on its next pass instead. loop() thread only.
static struct {
    bool   pending = false;
    String url;
} s_otaReq;

void SocketClient::watchdog() {
    SocketClient *sc = this;
    if (!sc || !sc->_webSocket || !sc->_socket_on)   // socketOff()/wifiOff(): no reconnects
        return ;
    WebSocketsClient &wsc = *sc->_webSocket;

    // Gated on WiFi being up: with no WiFi, reconnect() below is a guaranteed no-op anyway
    // (see its own early-return), so there's no point advancing last_reconnect/doubling
    // reconnect_time for an attempt that can't happen - this backoff only ever grows while
    // there was actually a chance to reconnect and it failed. WifiManager's
    // _onInternetRestored callback still resets reconnect_time to baseline the moment WiFi
    // does come back (see reconnect()'s resetBackoff param), independent of this gate.
    if (!wsc.isConnected() && WiFi.isConnected() &&
        (last_reconnect == 0 || (millis() - last_reconnect) > reconnect_time)) {
        unsigned int xmin = millis() / (60000);
        SC_LOGD(WS_TAG, "%u", xmin);
        SC_LOGD(WS_TAG, "* reconnect *\n");
        last_reconnect = millis();
        // false: this is a retry, not a fresh condition - keep growing the backoff below
        // rather than letting reconnect() reset it back to the 30s baseline.
        sc->reconnect(false);
        reconnect_time = (reconnect_time > max_reconnect_time / 2) ? max_reconnect_time : reconnect_time * 2;
        return ;
    }

    if (last_dog > 0 && millis() - last_dog > watchdog_time) {
        SC_LOGD(WS_TAG, "* watchdog time *\n");
        wsc.disconnect();
        return ;
    }
    return ;
}

// Initialize default functions for the user
void SocketClient_sendStatus(JsonDoc status) {
    status["message"] = "hello";
}

void SocketClient_receivedCommand(JsonDoc doc) {
    String stringData = "";
    serializeJson(doc, stringData);
    SC_LOGD(WS_TAG, "%s", stringData.c_str());
}

void SocketClient_entityChanged(JsonDoc doc) {
    String stringData = "";
    serializeJson(doc, stringData);
    SC_LOGD(WS_TAG, "%s", stringData.c_str());
}

void SocketClient_connected(JsonDoc doc) {
    String stringData = "";
    serializeJson(doc, stringData);
    SC_LOGD(WS_TAG, "%s", stringData.c_str());
}

SocketClient *globalSC = nullptr;

SocketClient::SocketClient() :
    _webSocket(nullptr),
    _nvsManager(nullptr),
    _diagnostics(nullptr),
    _wifiManager(nullptr),
    _webserverManager(nullptr),
    _otaManager(nullptr),
    _doc() //-(JSON_SIZE)
{
    static int count = 0;
    count++;
    if (count > 1) {
        SC_LOGE(WS_TAG, "Too many SocketClients created");
        exit(-1);
    }
    _isSSL = true;
    globalSC = this;

    sendStatus = SocketClient_sendStatus;
    receivedCommand = SocketClient_receivedCommand;
    entityChanged = SocketClient_entityChanged;
    connected = SocketClient_connected;
}

SocketClient::~SocketClient() {
	globalSC = nullptr;
    if (_webSocket) {
        _webSocket->disconnect();
    }
    delete _webSocket;
    _webSocket = nullptr;
    delete _diagnostics;
    _diagnostics = nullptr;
    delete _wifiManager;
    _wifiManager = nullptr;
    delete _nvsManager;
    _nvsManager = nullptr;
    delete _webserverManager;
    _webserverManager = nullptr;
	delete _otaManager;
	_otaManager = nullptr;
}

static const char *DEBUG_LEVEL_STRINGS[] = { "error", "warning", "info", "debug", "verbose" };
static const uint16_t DEBUG_LOG_MAX_TEXT_LENGTH = 256;

// Strong override of the weak no-op in Log.cpp — routes SC_LOG* macros to the server.
void _scRemoteLog(uint8_t level, const char *tag, const char *fmt, ...) {
    if (!globalSC) return;
    char buf[DEBUG_LOG_MAX_TEXT_LENGTH];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    globalSC->sendDebugLog(level, String(buf));
}

uint8_t SocketClient::_levelStringToIndex(const char *level) {
    for (uint8_t i = 0; i <= DEBUG_LEVEL_VERBOSE; i++) {
        if (strcmp(level, DEBUG_LEVEL_STRINGS[i]) == 0) return i;
    }
    return DEBUG_LEVEL_NONE;
}

void SocketClient::_applyDebugConfig(JsonObject debug) {
    if (debug["logs"].is<JsonObject>()) {
        JsonObject logs = debug["logs"].as<JsonObject>();
        _debugLoggingEnabled = logs["enabled"] | false;
        const char *lvl = logs["level"];
        if (lvl) _debugLogLevelIndex = _levelStringToIndex(lvl);
    }
    SC_LOGD(WS_TAG, "Debug config: logs=%s level=%d",
            _debugLoggingEnabled ? "on" : "off",
            _debugLogLevelIndex);
}

void SocketClient::sendDebugLog(uint8_t level, const String &message) {
    if (!_debugLoggingEnabled) return;
    if (level > _debugLogLevelIndex) return;
    if (!_webSocket || !_webSocket->isConnected()) return;

    // Use a local doc to avoid clobbering _doc when called from within gotMessageSocket.
    JsonDocument logDoc;
    logDoc["message"] = "@debugLog";
    logDoc["level"] = DEBUG_LEVEL_STRINGS[level];
    logDoc["text"] = message.length() <= DEBUG_LOG_MAX_TEXT_LENGTH
                         ? message
                         : message.substring(0, DEBUG_LOG_MAX_TEXT_LENGTH);

    if (_tc.hasTime()) {
        int hh, mm, ss;
        _tc.getTime(hh, mm, ss);
        char tsBuf[10];
        snprintf(tsBuf, sizeof(tsBuf), "%02d:%02d:%02d", hh, mm, ss);
        logDoc["timestamp"] = tsBuf;
    }

    String textToSend = "";
    serializeJson(logDoc, textToSend);
    _webSocket->sendTXT(textToSend);
}

void SocketClient::sendLog(const String &message) {
    if (!_webSocket || !_webSocket->isConnected())
        return;

    _doc.clear();
    _doc["message"] = "@log";
    _doc["text"] = message;

    String textToSend = "";
    serializeJson(_doc, textToSend);
    SC_LOGD(WS_TAG, "Sending Log: %s", textToSend.c_str());
    _webSocket->sendTXT(textToSend);
}

void SocketClient::sendNotification(const String &message) {
    if (!_webSocket || !_webSocket->isConnected()) {
        return;
    }

	_doc.clear();
    _doc["message"] = "notification";
    _doc["body"] = message;

    String textToSend = "";
    serializeJson(_doc, textToSend);
    SC_LOGD(WS_TAG, "Sending notification: %s", textToSend.c_str());
    _webSocket->sendTXT(textToSend);
}

void SocketClient::sendNotification(const String &message, const JsonDoc &doc) {
    if (!_webSocket || !_webSocket->isConnected()) {
        return;
    }

	_doc.clear();
    _doc["message"] = "notification";
    _doc["body"] = message;
    _doc["options"] = doc;

    String textToSend = "";
    serializeJson(_doc, textToSend);
    SC_LOGD(WS_TAG, "Sending notification: %s", textToSend.c_str());
    _webSocket->sendTXT(textToSend);
}

bool SocketClient::hasTime(){
    return _tc.hasTime();
}

// Guards the timezone buffers and flags: setTZ()/getTZ(buf) may run on another task. Only
// ESP32 has one to worry about; a spinlock is enough for a 48-byte copy and needs no setup,
// so setTZ() also works before init().
#ifdef ESP32
static portMUX_TYPE s_tzMux = portMUX_INITIALIZER_UNLOCKED;
#define SC_TZ_LOCK()   portENTER_CRITICAL(&s_tzMux)
#define SC_TZ_UNLOCK() portEXIT_CRITICAL(&s_tzMux)
#else
#define SC_TZ_LOCK()
#define SC_TZ_UNLOCK()
#endif

// Shaped like a POSIX zone ("EET-2EEST,M3.5.0/3,M10.5.0/4", "GMT0", "<+03>-3"): a name first,
// an offset somewhere. Anything else is silently treated as UTC by the C library.
bool SocketClient::validTZ(const char *tz) {
    if (!tz) return false;
    size_t len = strlen(tz);
    if (len == 0 || len >= SC_TZ_LEN) return false;
    if (!isalpha((unsigned char)tz[0]) && tz[0] != '<') return false;
    bool digit = false;
    for (const char *p = tz; *p; p++) {
        if (!isgraph((unsigned char)*p) || *p == '"') return false;
        if (isdigit((unsigned char)*p)) digit = true;
    }
    return digit;
}

bool SocketClient::setTZ(const char *tz, bool keep) {
    if (!tz) tz = "";
    if (tz[0] && !validTZ(tz)) return false;
    SC_TZ_LOCK();
    // A kept zone goes to _tz_set; anything else clears it, and a non-kept zone stands in
    // for the server's.
    const char *set = keep ? tz : "";
    if (strcmp(_tz_set, set) != 0) {
        strcpy(_tz_set, set);
        _tz_save_set = true;
    }
    if (!keep && tz[0] && strcmp(_tz_srv, tz) != 0) {
        strcpy(_tz_srv, tz);
        _tz_save_srv = true;
    }
    _tz_apply = true;
    SC_TZ_UNLOCK();
    return true;
}

bool SocketClient::getTZ(char *buf, size_t n, bool *pinned) {
    if (!buf || !n) return false;
    SC_TZ_LOCK();
    bool pin = _tz_set[0] != '\0';
    strncpy(buf, pin ? _tz_set : _tz_srv, n - 1);
    SC_TZ_UNLOCK();
    buf[n - 1] = '\0';
    if (pinned) *pinned = pin;
    return buf[0] != '\0';
}

// init(): the saved timezone, unless setTZ() was already called with one.
void SocketClient::_tzLoad() {
    char set[SC_TZ_LEN], srv[SC_TZ_LEN];
    _nvsManager->getTZ(NVS_TZ_SET_TOKEN, set, sizeof(set));
    _nvsManager->getTZ(NVS_TZ_SRV_TOKEN, srv, sizeof(srv));
    SC_TZ_LOCK();
    if (!_tz_save_set && validTZ(set)) strcpy(_tz_set, set);
    if (!_tz_save_srv && srv[0])       strcpy(_tz_srv, srv);
    _tz_apply = true;
    SC_TZ_UNLOCK();
    _tzFlush();
}

// loop() thread: puts a changed timezone in effect and saves it. NVSManager isn't thread
// safe, which is why setTZ() only flags the change.
void SocketClient::_tzFlush() {
    if (!_tz_apply && !_tz_save_set && !_tz_save_srv) return;
    char set[SC_TZ_LEN], srv[SC_TZ_LEN];
    SC_TZ_LOCK();
    bool apply = _tz_apply, saveSet = _tz_save_set, saveSrv = _tz_save_srv;
    _tz_apply = _tz_save_set = _tz_save_srv = false;
    strcpy(set, _tz_set);
    strcpy(srv, _tz_srv);
    SC_TZ_UNLOCK();

    if (apply) {
        const char *tz = set[0] ? set : srv;
        if (tz[0]) {
            _tc.setTZ(tz);
        } else {          // nothing kept and the server never sent one
            unsetenv("TZ");
            tzset();
        }
    }
    if (_nvsManager) {
        if (saveSet) _nvsManager->saveTZ(NVS_TZ_SET_TOKEN, set);
        if (saveSrv) _nvsManager->saveTZ(NVS_TZ_SRV_TOKEN, srv);
    } else {              // before init(): _tzLoad() must not overwrite these, and saves them
        SC_TZ_LOCK();
        _tz_save_set |= saveSet;
        _tz_save_srv |= saveSrv;
        SC_TZ_UNLOCK();
    }
}

void SocketClient::gotMessageSocket(uint8_t *payload) {
    SC_LOGD(WS_TAG, "Got data: %s", payload);
    deserializeJson(_doc, payload);
    if (strcmp(_doc["message"], "connected") == 0) {
        // Get the Time first before the JSON gets cleared.
        // A timezone kept with setTZ() stays in effect; the server's is still remembered, and
        // saved (by _tzFlush()) when it changed.
        const char *tz = _doc["time"]["timezone"] | "";
        if (tz[0] && strlen(tz) < SC_TZ_LEN) {
            SC_TZ_LOCK();
            if (strcmp(_tz_srv, tz) != 0) {
                strcpy(_tz_srv, tz);
                _tz_save_srv = true;
            }
            SC_TZ_UNLOCK();
        }
        char zone[SC_TZ_LEN];
        if (getTZ(zone, sizeof(zone))) {
            _tc.begin(zone);
        } else if (!_doc["time"].isNull()) {
            SC_LOGE(WS_TAG, "Timezone missing or invalid!");
        }

        // Read debug config sent by the server on connect.
        bool diagEnabled = false;
        if (_doc["debug"].is<JsonObject>()) {
            JsonObject debug = _doc["debug"].as<JsonObject>();
            _applyDebugConfig(debug);
            diagEnabled = debug["diagnostics"]["enabled"] | false;
        }
        _diagnostics->onConnected(diagEnabled);

        if (!_doc["data"].isNull()) {
            // check if _doc["data"] is a string
            if (_doc["data"].is<const char *>()) {
                SC_LOGV(WS_TAG, "data is string");
                // TODO: remove this when the server is fixed and all the devices are updated
                JsonDocument tempDoc;//-(2024);
                deserializeJson(tempDoc, _doc["data"]);
                connected(tempDoc);
            } else {
                SC_LOGV(WS_TAG, "data is json");
                connected(_doc["data"]);
            }
        }
    } else if (strcmp(_doc["message"], "debugConfig") == 0) {
        bool diagEnabled = false;
        if (_doc["debug"].is<JsonObject>()) {
            JsonObject debug = _doc["debug"].as<JsonObject>();
            _applyDebugConfig(debug);
            diagEnabled = debug["diagnostics"]["enabled"] | false;
        }
        _diagnostics->onDebugConfig(diagEnabled);
    } else if (strcmp(_doc["message"], "@subs") == 0) {
        // How many browsers have this device open. Sent on every change and once right after
        // "connected". A server that never sends it leaves this at 0 - the server is always
        // deployed ahead of the firmware, so that case is a misconfiguration, not a mode.
        _subscriberCount = _doc["count"] | 0;
        SC_LOGD(WS_TAG, "subs: %d", (int)_subscriberCount);
    } else if (strcmp(_doc["message"], "command") == 0) {
		receivedCommand(_doc);
    } else if (strcmp(_doc["message"], "@reboot") == 0) {
        reboot(System::RebootReason::Cmd);
    } else if (strcmp(_doc["message"], "askStatus") == 0) {
        // Always answered, whatever the count says. The server only forwards askStatus from a
        // browser that is in this device's subscriber list, so receiving one *is* proof that
        // somebody is watching - and the count may not have caught up yet.
        sendStatusWithSocket(false, false);
    } else if (strcmp(_doc["message"], "entityChanged") == 0) {
        entityChanged(_doc);
    } else if (strcmp(_doc["message"], "update") == 0) {
        String updateURL = _doc["url"];
        SC_LOGD(WS_TAG, "Update URL: %s", updateURL.c_str());
        // Recorded, not run -- see s_otaReq. The URL is copied because _doc is cleared
        // before loop() gets a chance to look at it.
        s_otaReq.url = updateURL;
        s_otaReq.pending = true;
    } else if (strcmp(_doc["message"], "requestFile") == 0) {
        // ArduinoJson serializes a null/missing variant to the literal string
        // "null" via .as<String>() — that would be a truthy sentinel on the
        // wire and break the browser's legacy-request check. isNull() covers
        // both an absent key and an explicit JSON null; map both to "".
        // TODO(sensordata2#29): the guard can go once no *server* sends a null
        // requestId either — note that is a later milestone than retiring
        // pre-1.6.0 devices, since an old server paired with a new device hits
        // exactly this case.
        String requestId = _doc["requestId"].isNull() ? String("") : _doc["requestId"].as<String>();
        // Same for filename: a missing one becomes "", so _sendFile's default applies.
        String filename = _doc["filename"].isNull() ? String("") : _doc["filename"].as<String>();
        if (s_uploadReq.pending) {
            SC_LOGE(WS_TAG, "requestFile: another upload still waiting");
            _sendFileError(requestId, filename, "busy");
            return;
        }
        // Run from loop() on its next pass, see s_uploadReq.
        s_uploadReq.filename  = filename;
        s_uploadReq.requestId = requestId;
        // Who asked; absent if the server could not say.
        s_uploadReq.hasUser = !_doc["user"].isNull();
        if (s_uploadReq.hasUser) {
            s_uploadReq.userIdx  = _doc["user"]["idx"] | 0;
            s_uploadReq.userRole = _doc["user"]["role"].isNull() ? String("") : _doc["user"]["role"].as<String>();
        } else {
            s_uploadReq.userIdx  = 0;
            s_uploadReq.userRole = String();
        }
        s_uploadReq.pending   = true;
    }
}

// Why an update stopped. A server older than this release has no handler for it and drops
// it, which is the intended outcome: the device is no worse off than before it told anyone.
//
// Built into a local JsonDocument, never _doc: _doc is shared between inbound parsing and
// outbound building, and this is sent from deep inside the OTA -- on ESP8266 from an
// ESPhttpUpdate callback -- where clobbering the document the caller is still reading would
// be very hard to see.
void SocketClient::_sendOtaError(const char *code, const char *detail) {
    if (!_webSocket || !_webSocket->isConnected()) return;
    JsonDocument doc;
    doc["message"] = "otaError";
    doc["data"]["code"] = code ? code : "";
    doc["data"]["detail"] = detail ? detail : "";
    String out;
    serializeJson(doc, out);
    _webSocket->sendTXT(out);
}

void SocketClient::sendStatusWithSocket(bool save /*=false*/, bool checkSubs /*=true*/) {
    if (!_webSocket || !_webSocket->isConnected()) {
        return;
    }
	_doc.clear();
    _doc["message"] = "returningStatus";
    _doc["data"].to<JsonObject>(); // Create a new JsonObject for "data" field.
    sendStatus(_doc["data"]);
    _doc["save"] = save;

    String JsonToSend = "";
    serializeJson(_doc, JsonToSend);

    // Deliberately after sendStatus() and serializeJson(): the status is built exactly as
    // before and the sketch's callback has already run, so a sketch that keeps its own
    // bookkeeping in there behaves the same whether or not this goes out. Only the send is
    // skipped. save is never skipped - that status is for the database, and the server saves
    // it regardless of who is subscribed.
    if (checkSubs && !save && _subscriberCount == 0) {
        SC_LOGD(WS_TAG, "status not sent (no subs)");
        return;
    }
    SC_LOGD(WS_TAG, "Returning status: %s", JsonToSend.c_str());
    _webSocket->sendTXT(JsonToSend);
}

void SocketClient_webSocketEvent(WStype_t type, uint8_t *payload, size_t length) {
    switch (type) {
        case WStype_ERROR:
            SC_LOGD(WS_TAG, "Error! : %s", payload);
            break;
        case WStype_DISCONNECTED:
            SC_LOGD(WS_TAG, "Disconnected!");
            globalSC->last_dog = 0;
            globalSC->last_png = 0;
            globalSC->_subscriberCount = 0;
            break;
        case WStype_CONNECTED: {
            globalSC->_doc.clear();
            globalSC->last_dog = millis();
            globalSC->last_png = millis();
            if (globalSC->_diagnostics) globalSC->_diagnostics->onSocketConnected();
            // SC_LOGD(WS_TAG, "Connected to url: %s", payload);
            // Prepare and send a "connect" message
            globalSC->_doc["message"] = "connect";
            globalSC->_doc["deviceId"] = WiFi.macAddress();//- globalSC->_wifiManager->getMacAddress();
            globalSC->_doc["deviceApp"] = globalSC->_deviceApp;
            globalSC->_doc["deviceType"] = globalSC->_deviceType;
            globalSC->_doc["version"] = globalSC->_version;
            globalSC->_doc["lib"] = SOCKETCLIENT_LIB_INFO;
            globalSC->_doc["localIP"] = WiFi.localIP().toString(); //-globalSC->_wifiManager->getIP();
            globalSC->_doc["token"] = globalSC->_token;
            String JsonToSend = "";
            serializeJson(globalSC->_doc, JsonToSend);
            // NOT 0: last_reconnect == 0 is watchdog()'s "never attempted, skip all backoff"
            // sentinel. Setting it to 0 here (as this used to do) meant any disconnect shortly
            // after a successful connect - a flaky network, a server hiccup, or (as diagnosed on
            // real hardware) a consumer app disrupting the STA link right after connect - caused
            // an immediate, zero-delay reconnect instead of the intended 30s+ baseline, turning a
            // one-off disruption into a self-sustaining reconnect storm. millis() here still
            // resets reconnect_time to the 30s baseline below (the desired "fresh success drops
            // the backoff multiplier" behavior) without also bypassing the backoff delay itself.
            globalSC->last_reconnect = millis();
            globalSC->reconnect_time = 30000;
            bool result = globalSC->_webSocket->sendTXT(JsonToSend);
            if (result) {
                SC_LOGD(WS_TAG, "Connected to the server!");
            } else {
                SC_LOGE(WS_TAG, "Failed to send connection message");
            }
        } break;
        case WStype_TEXT: {
            globalSC->last_dog = millis();
            globalSC->gotMessageSocket(payload);
        } break;
        case WStype_BIN:
            globalSC->last_dog = millis();
            SC_LOGD(WS_TAG, "Get binary length: %u", (unsigned)length);
            {
                // Local doc, not the shared _doc. Parsed even with no callback, so a
                // malformed frame is always logged.
                JsonDocument hdr;
                const uint8_t *data = nullptr;
                size_t dataLen = 0;
                if (!FileWire::parse(payload, length, hdr, data, dataLen)) {
                    SC_LOGE(WS_TAG, "Bad file frame (%u bytes), dropped", (unsigned)length);
                    break;
                }
                if (!globalSC->_fileReceived) break;
                std::vector<uint8_t> buf;
                if (!FileWire::assign(buf, data, dataLen)) {
                    SC_LOGE(WS_TAG, "File frame dropped: out of memory (%u bytes)", (unsigned)dataLen);
                    break;
                }
                globalSC->_fileReceived(hdr, buf);
            }
            break;
        case WStype_FRAGMENT_TEXT_START:
        case WStype_FRAGMENT_BIN_START:
        case WStype_FRAGMENT:
        case WStype_FRAGMENT_FIN:
            // Not handled
            break;
        case WStype_PING:
            SC_LOGV2(".");
            globalSC->last_png = millis();
            break;
        case WStype_PONG:
            SC_LOGV2("-");
            globalSC->last_dog = millis();
            break;
    }
}

void SocketClient::reconnect(bool resetBackoff) {
    if (!_socket_on) return;   // socketOff()/wifiOff(): stays closed until switched back on
    if (!WiFi.isConnected()) {
        SC_LOGD(WS_TAG, "<No WiFi>");
        return;
    }

    // Mark that a reconnect attempt is in flight *unconditionally*, regardless of which
    // caller triggered this (WifiManager's _onInternetRestored callback on a fresh WiFi
    // connection, or watchdog()'s own retry branch) - previously only watchdog() set this,
    // so a WifiManager-triggered call left last_reconnect stale, and watchdog()'s very next
    // tick would see last_reconnect==0 (or long-expired) and fire a second, redundant
    // reconnect() that tore down the WebSocketsClient this call had just created, causing a
    // needless disconnect-then-reconnect right after every fresh WiFi connection.
    last_reconnect = millis();
    // A genuine new condition (initial boot, or a fresh WiFi connection via
    // _onInternetRestored) is a good reason to drop back to the fast baseline retry cadence.
    // watchdog()'s own retries pass false so this doesn't undo the exponential backoff it's
    // managing itself (see watchdog()) - otherwise every retry would clobber reconnect_time
    // straight back to 30s and the backoff would never actually grow.
    if (resetBackoff) reconnect_time = 30000;

    WiFi.hostname(String(_deviceType) + "-" + String(_deviceApp));

    SC_LOGD(WS_TAG, "<reconnect>");

#if defined(ESP32)
    // Resolve the host here first. On success the answer is in lwIP's cache, so the
    // WebSockets library's own lookup in beginSSL()/begin() returns at once. On failure the
    // socket isn't opened at all: the DNS order is rotated and the next attempt comes in
    // DNS_RETRY_MS. The old socket (if any) stops its own 5 s auto-retries meanwhile, each of
    // which would block loop() on another failing lookup.
    IPAddress hostIP;
    if (!hostIP.fromString(_socketHostURL) && !WiFi.hostByName(_socketHostURL, hostIP)) {
        SC_LOGW(WS_TAG, "DNS lookup of %s failed, retrying in %lu ms", _socketHostURL, DNS_RETRY_MS);
        WifiManager::rotateDnsServers();
        stopReconnect();
        _pendingWifiReconnect = true;
        _pendingWifiReconnectAt = millis() + DNS_RETRY_MS;
        return;
    }
#endif
    if (_webSocket) {
        if (_webSocket->isConnected()) {
            _webSocket->disconnect();
        }
        delete _webSocket;
        _webSocket = nullptr;
    }
    _webSocket = new WebSocketsClient();
    // Reinitialize the WebSocket connection
    _webSocket->onEvent(SocketClient_webSocketEvent);  // Reattach the event handler
    _webSocket->setReconnectInterval(5000);            // Set reconnect interval
    _webSocket->enableHeartbeat(15000, 30000, 3);       // Enable heartbeat


    // Attempt to reconnect
    if (_isSSL) {
        _webSocket->beginSSL(_socketHostURL, _port, "/");  // Use SSL connection
    } else {
        _webSocket->begin(_socketHostURL, _port, "/");  // Use non-SSL connection
    }
}

void SocketClient::stopReconnect() {
    if (!_webSocket) return;
    _webSocket->setReconnectInterval(MAX_ULONG);
    _webSocket->enableHeartbeat(MAX_ULONG, MAX_ULONG, 255);
}

void SocketClient::_init() {
    _webSocket = nullptr;
    _wifiManager = nullptr;

    // Initialize hardware watchdog (ESP32 only); safe to call multiple times — reinit just updates timeout
    // 900s (15 min) timeout; if sc.loop() stops running, hardware WDT reboots after 15 min as ultimate safety net
#ifdef ESP32
    // esp_task_wdt_init() dropped its (timeout_ms, panic) overload for a config-struct
    // argument in ESP-IDF 5.0 (arduino-esp32 3.x); ESP_IDF_VERSION lets this compile against
    // both that and the older 4.x-based cores (arduino-esp32 2.x) this library still supports.
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 0, 0)
    esp_task_wdt_config_t twdt_config = {
        .timeout_ms = 600000,  // 600s (10 min); reinit is safe, just updates config
        .idle_core_mask = 0,
        .trigger_panic = true,
    };
    // arduino-esp32 3.x auto-initializes the TWDT at startup with a short default timeout, so
    // esp_task_wdt_init() here fails with ESP_ERR_INVALID_STATE ("already initialized") instead
    // of applying ours. Left unhandled, that short default timeout stays active and panics the
    // device the first time loop() does anything that takes more than a few seconds (e.g. a
    // slow WiFiClientSecure connect in reconnect()) - esp_task_wdt_reconfigure() is the IDF5
    // call to change an already-running TWDT's config instead.
    if (esp_task_wdt_init(&twdt_config) == ESP_ERR_INVALID_STATE) {
        esp_task_wdt_reconfigure(&twdt_config);
    }
#else
    esp_task_wdt_init(600, true);  // 600s (10 min); reinit is safe, just updates config
#endif
    esp_task_wdt_add(NULL);        // subscribe current task; returns ESP_ERR_INVALID_ARG if already subscribed (harmless)
#endif

    _nvsManager = new NVSManager();
    _tzLoad();   // saved timezone in effect from boot, before (or without) the server
    _diagnostics =new Diagnostics(_nvsManager, [this](const String& msg) {
        if (_webSocket && _webSocket->isConnected()) {
            String txt = msg;
            _webSocket->sendTXT(txt);
        }
    });
    _diagnostics->begin();

    // Always available so WiFi credentials can be tested/stored in NVS via /sc/wifi/connect
    // even when handleWifi is off (e.g. to pre-stage credentials ahead of a later OTA update
    // that turns handleWifi on). Only actually takes over the connection (auto-reconnect,
    // AP-mode fallback) when handleWifi is true.
    String ap_ssid = String(_deviceType) + "-" + String(_deviceApp);
    _wifiManager = new WifiManager(_nvsManager, ap_ssid,
        [this]() {
            // Don't resolve the socket host synchronously here - see WIFI_RECONNECT_GRACE_MS.
            this->_pendingWifiReconnect = true;
            this->_pendingWifiReconnectAt = millis() + WIFI_RECONNECT_GRACE_MS;
        },
        [this]() { this->stopReconnect(); });
    if (_apPassword != nullptr) {
        _wifiManager->setApPassword(_apPassword);
    }
    // initWebserver() may have been called before init() (its constructor would then have
    // captured a still-null _wifiManager) - push the real one in now regardless of call order.
    if (_webserverManager) _webserverManager->setWifiManager(_wifiManager);
    if (_handleWifi) {
        _wifiManager->init();
    }

    _otaManager = new OTAManager();
    _otaManager->setCallbacks(
        [this](const char *code, const char *detail) { _sendOtaError(code, detail); });
    reconnect();
}

void SocketClient::initWebserver(int port) {
    if (_webserverManager) {
        SC_LOGW(WS_TAG, "Webserver already initialized");
        return;
    }
    _webPort = port;   // advertised over mDNS, see _mdnsLoop()
    _webserverManager = new WebserverManager(port, _wifiManager, &_deviceInfo,
                                             [this]() { return this->getCurrentStatus(); });
    _webserverManager->setSocketSwitch([this](bool on) { if (on) socketOn(); else socketOff(); });
    _webserverManager->setReboot([this](System::RebootReason reason) { reboot(reason); });
    _webserverManager->setSocketState([this]() -> const char* {
        if (!isSocketOn())                 return "off";        // socketOff() / /sc/off
        if (!isWifiOn())                   return "wifi off";   // wifiOff(): the socket waits for it
        if (WiFi.status() != WL_CONNECTED) return "no wifi";    // not connected to a network (yet)
        return isConnected() ? "connected" : "connecting";
    });
}

AsyncWebServer* SocketClient::getServer() {
    if (_webserverManager) {
        return _webserverManager->getServer();
    }
    return nullptr;
}

void SocketClient::init(const SocketClientConfig_t *config) {
    RETURN_IF_NULLPTR(config);
    ASSIGN_IF_NOT_NULLPTR(_deviceApp, config->name);
    ASSIGN_IF_NOT_NULLPTR(_deviceType, config->type);
    ASSIGN_IF_NOT_NULLPTR(_socketHostURL, config->host);
    ASSIGN_IF_NOT_NULLPTR(_token, config->token);
    ASSIGN_IF_NOT_NULLPTR(_mdnsName, config->mdnsName);

    ASSIGN_IF_NOT_NULLPTR(sendStatus, config->sendStatus);
    ASSIGN_IF_NOT_NULLPTR(receivedCommand, config->receivedCommand);
    ASSIGN_IF_NOT_NULLPTR(entityChanged, config->entityChanged);
    ASSIGN_IF_NOT_NULLPTR(connected, config->connected);
    ASSIGN_IF_NOT_NULLPTR(_fileReceived,  config->fileReceived);
    ASSIGN_IF_NOT_NULLPTR(_fileRequested, config->fileRequested);

    _version = config->version;
    _port = config->port;
    _isSSL = config->isSSL;
    _handleWifi = config->handleWifi;

    // Copy socket config to _deviceInfo.
    _deviceInfo.app = config->name;
    _deviceInfo.type = config->type;
    _deviceInfo.version = config->version;

    _init();
}

void SocketClient::init(const char *socketHostURL, int port, bool _isSSL) {
    setSocketHost(socketHostURL, port, _isSSL);
    _init();
}

// Carries out socketOn()/socketOff()/wifiOn()/wifiOff(). The socket goes first on the way
// down, while WiFi can still carry its close, and WiFi first on the way up.
void SocketClient::_applyOnOff() {
    bool wifiWant = _wifi_want;
    bool socketWant = _socket_want && wifiWant;

    if (!socketWant && _socket_on) {
        SC_LOGI(WS_TAG, "Socket off");
        _socket_on = false;
        _pendingWifiReconnect = false;
        if (_webSocket) _webSocket->disconnect();
    }
    if (wifiWant != _wifi_on) {
        SC_LOGI(WS_TAG, "WiFi %s", wifiWant ? "on" : "off");
        _wifi_on = wifiWant;
        if (_wifiManager) _wifiManager->setEnabled(wifiWant);
    }
    if (socketWant && !_socket_on) {
        SC_LOGI(WS_TAG, "Socket on");
        _socket_on = true;
        reconnect();   // a no-op without WiFi: its return then schedules the reconnect
    }
}

// mDNS responder for <_mdnsName>.local, on the station interface only (not in AP mode).
// Started once WiFi is connected and restarted when the IP changes, so a reconnect, a new
// network from /sc/wifi or a DHCP change all keep the name pointing at the device.
void SocketClient::_mdnsLoop() {
#if defined(ESP32) || defined(ESP8266)
    if (!_mdnsName || !*_mdnsName) return;

    const bool up = WiFi.status() == WL_CONNECTED;
    if (_mdnsStarted && (!up || !(WiFi.localIP() == _mdnsIP))) {
        SC_LOGI(WS_TAG, "mDNS stopped");
        MDNS.end();
        _mdnsStarted = false;
        _mdnsHttp = false;
    }
    if (up && !_mdnsStarted && (long)(millis() - _mdnsRetryAt) >= 0) {
        if (MDNS.begin(_mdnsName)) {
            _mdnsStarted = true;
            _mdnsIP = WiFi.localIP();
            SC_LOGI(WS_TAG, "mDNS: %s.local -> %s", _mdnsName, _mdnsIP.toString().c_str());
        } else {
            SC_LOGW(WS_TAG, "mDNS start failed for %s.local, retrying in 10 s", _mdnsName);
            _mdnsRetryAt = millis() + 10000;
        }
    }
    if (_mdnsStarted && !_mdnsHttp && _webPort > 0) {   // initWebserver() may come later
        MDNS.addService("http", "tcp", _webPort);
        _mdnsHttp = true;
    }
#ifdef ESP8266
    if (_mdnsStarted) MDNS.update();   // the ESP8266 responder is polled, not a task
#endif
#endif
}

void SocketClient::reboot(System::RebootReason reason) {
    SC_LOGI(WS_TAG, "Reboot requested: %s", System::rebootReasonCode(reason));
    _rebootReason = reason;
    _pendingReboot = true;
}

void SocketClient::loop() {
    if (_pendingReboot) {
        SC_LOGI(WS_TAG, "Rebooting...");
        if (_webSocket) _webSocket->disconnect();   // a clean close, so the server sees it at once
        delay(100);
        System::reboot(_rebootReason);
    }
    
    _applyOnOff();
    // WifiManager's loop() drives auto-reconnect/AP-mode fallback; only run it when it actually
    // owns the connection. Otherwise it stays passive, only used on-demand via /sc/wifi/connect.
    if (_wifiManager && _handleWifi) _wifiManager->loop();
    if (_pendingWifiReconnect && millis() >= _pendingWifiReconnectAt) {
        _pendingWifiReconnect = false;
        reconnect();
    }
    if (_webserverManager) _webserverManager->loop();
    _mdnsLoop();
    // Not pumped while off: WebSocketsClient::loop() is what reconnects a closed socket.
    if (_webSocket && _socket_on) _webSocket->loop();
    if (_diagnostics) _diagnostics->loop();
    if (s_uploadReq.pending) {   // a "requestFile" from the socket, see s_uploadReq
        // Local doc: handed to the sketch, then sent. Empty values left out.
        JsonDocument hdr;
        if (!s_uploadReq.filename.isEmpty())  hdr["filename"]  = s_uploadReq.filename;
        if (!s_uploadReq.requestId.isEmpty()) hdr["requestId"] = s_uploadReq.requestId;
        if (s_uploadReq.hasUser) {
            hdr["user"]["idx"]  = s_uploadReq.userIdx;
            hdr["user"]["role"] = s_uploadReq.userRole;
        }
        s_uploadReq.filename = s_uploadReq.requestId = s_uploadReq.userRole = String();
        s_uploadReq.hasUser = false;
        s_uploadReq.pending = false;
        _sendFile(hdr);
    }
    if (s_otaReq.pending) {   // an "update" from the socket, see s_otaReq
        const String url = s_otaReq.url;
        s_otaReq.url = String();
        s_otaReq.pending = false;
        if (_otaInFlight) {
            SC_LOGW(WS_TAG, "Ignoring an update: one is already running");
        } else {
            // Blocks here for the whole download, and on success never returns -- the
            // manager reboots into the new image. The server stops pinging a device it has
            // marked updating, so nothing here has to keep the socket alive meanwhile.
            _otaInFlight = true;
            _otaManager->startOTA(url);
            _otaInFlight = false;
        }
    }
    _tc.loop();
    _tzFlush();
    watchdog();

#ifdef ESP32
    // Feed the hardware watchdog to prevent it from rebooting the device
    esp_task_wdt_reset();
#endif

}

String SocketClient::getCurrentStatus() {
    _doc.clear();
    sendStatus(_doc);
    String JsonToSend = "";
    serializeJson(_doc, JsonToSend);
    return JsonToSend;
}

String SocketClient::getVersion() {
    _doc.clear();
    _doc["version"] = _version;
    String JsonToSend = "";
    serializeJson(_doc, JsonToSend);
    return JsonToSend;
}

void SocketClient::_sendFileError(const String &requestId, const String &filename, const char *error) {
    if (!_webSocket || !_webSocket->isConnected()) return;

    // Local doc, same reason as sendDebugLog: the shared _doc is not ours here. Callers are
    // _sendFile (from loop(), apart from _doc) and gotMessageSocket's "busy" path, where
    // _doc still holds the inbound message being read.
    JsonDocument errDoc;
    errDoc["message"]   = "fileError";
    errDoc["requestId"] = requestId;
    errDoc["filename"]  = filename;
    errDoc["error"]     = error;

    String textToSend = "";
    serializeJson(errDoc, textToSend);
    SC_LOGD(WS_TAG, "Sending fileError: %s", textToSend.c_str());
    _webSocket->sendTXT(textToSend);
}

// loop() thread (via s_uploadReq), outside the websocket callback. `hdr` is the header the
// file is sent with; the sketch fills the buffer and may change filename/contentType.
void SocketClient::_sendFile(JsonDocument &hdr) {
    // Restored after the callback: the sketch owns the filename, not the correlation.
    const String requestId = hdr["requestId"].isNull() ? String("") : hdr["requestId"].as<String>();

    std::vector<uint8_t> fileBuf;
    if (_fileRequested) {
        _fileRequested(hdr, fileBuf);
    } else {
        const char *p = "Hello from device!";
        fileBuf.assign(p, p + strlen(p));
    }

    String fname = hdr["filename"].isNull() ? String("") : hdr["filename"].as<String>();
    if (fname.isEmpty()) fname = "upload.bin";
    hdr["filename"] = fname;
    if (requestId.isEmpty()) hdr["requestId"] = nullptr;
    else                     hdr["requestId"] = requestId;

    if (fileBuf.empty()) {
        SC_LOGE(WS_TAG, "sendFile: empty buffer");
        // The sketch left the buffer alone: it has no such file.
        _sendFileError(requestId, fname, "notFound");
        return;
    }
    if (fileBuf.size() > FileWire::MAX_SIZE) {
        SC_LOGE(WS_TAG, "sendFile: file too large (%u bytes)", (unsigned)fileBuf.size());
        _sendFileError(requestId, fname, "tooLarge");
        return;
    }

    std::vector<uint8_t> frame;
    bool ok = FileWire::build(hdr, fileBuf, frame);
    size_t fileSize = fileBuf.size();
    if (ok) {
        // The frame holds its own copy: drop the sketch's buffer so only one file-sized
        // allocation is alive during the send.
        std::vector<uint8_t>().swap(fileBuf);
        ok = _webSocket && _webSocket->isConnected() && _webSocket->sendBIN(frame.data(), frame.size());
    }
    if (!ok) {
        SC_LOGE(WS_TAG, "sendFile: could not send '%s'", fname.c_str());
        _sendFileError(requestId, fname, "uploadFailed");
    } else {
        SC_LOGD(WS_TAG, "sendFile: '%s' %u bytes", fname.c_str(), (unsigned)fileSize);
    }
}
