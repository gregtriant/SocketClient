# SocketClient

A PlatformIO library for ESP32/ESP8266 that connects your device to the [sensordata.space](https://sensordata.space) server over an SSL WebSocket. Handles WiFi, OTA updates, a built-in web server, NTP time sync, remote debug logging, and optional Home Assistant MQTT autodiscovery — so your firmware can focus on application logic.

## Features

- Bidirectional WebSocket protocol with JSON messaging
- Managed WiFi with captive portal and NVS credential persistence (`handleWifi: true`)
- Built-in async web server (WiFi config, OTA upload, device info, reboot)
- NTP time sync with server-provided timezone
- Remote debug logging with server-side level filtering
- OTA firmware updates triggered by the server
- Bidirectional file transfer over the WebSocket (server→device and device→server, up to 4096 bytes)
- Home Assistant MQTT autodiscovery (optional)
- ESP32 and ESP8266 support

## Installation

Add to `lib_deps` in your `platformio.ini`:

```ini
lib_deps =
    https://github.com/gregtriant/SocketClient.git
```

See [`library.json`](library.json) for all transitive dependencies.

### C++ standard requirement

`SocketClientConfig_t` uses default member initializers (so `handleWifi`, `fileReceived`, and `fileRequested` are optional). Under C++11 such a struct is no longer an aggregate, which breaks the brace/designated initialization shown in the Quick Start. **Compile your project with C++14 or newer.** Many cores (e.g. arduino-esp32 2.x) still default to `-std=gnu++11`, so add this to your `platformio.ini`:

```ini
build_unflags = -std=gnu++11
build_flags   = -std=gnu++17
```

> The library already builds its own sources with `-std=gnu++17` via `library.json`, but PlatformIO applies library build flags only to the library's own files — your project's `src/` still needs the flags above. (Alternatively, skip the config struct and use the [setter API](#setters-alternative-to-config-struct).)

## Quick Start

```cpp
#include <SocketClient.h>

SocketClient sc;

SocketClientConfig_t config = {
    .name        = "MyDevice",
    .version     = 1.0,
    .type        = "ESP32",
    .ledPin      = -1,
    .host        = "api.sensordata.space",
    .port        = 443,
    .isSSL       = true,
    .token       = "your-token-here",
    .handleWifi  = true,
    .sendStatus      = [](JsonDoc doc) { doc["state"] = "ok"; },
    .receivedCommand = [](JsonDoc doc) { /* handle commands */ },
    .entityChanged   = [](JsonDoc doc) { },
    .connected       = [](JsonDoc doc) { },
    // optional file transfer callbacks:
    .fileReceived  = [](const String &filename, const std::vector<uint8_t> &buf) {
        // called when server pushes a file to the device
    },
    .fileRequested = [](String &filename, std::vector<uint8_t> &buf) {
        // called when server requests a file from the device; fill buf
        // (filename is mutable — the callback may rename the file being uploaded)
        buf.assign(filename.c_str(), filename.c_str() + filename.length());
    },
};

void setup() {
    sc.init(&config);
    sc.initWebserver(80);   // optional — serves WiFi config, OTA, reboot pages
}

void loop() {
    sc.loop();
}
```

## Configuration

All options are set via `SocketClientConfig_t`:

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `name` | `const char *` | `"SocketClient"` | Application name shown on the dashboard |
| `version` | `float` | `0.2` | Firmware version |
| `type` | `const char *` | `"ESP32"` | Device type identifier |
| `ledPin` | `int` | `-1` | Status LED pin (active-low); `-1` to disable |
| `host` | `const char *` | `"sensordata.space"` | WebSocket server hostname |
| `port` | `int` | `80` | Server port (`443` for SSL) |
| `isSSL` | `bool` | `true` | Use SSL/TLS |
| `token` | `const char *` | `""` | Authentication token |
| `handleWifi` | `bool` | `false` | Let the library manage WiFi, NVS, and AP mode |
| `mdnsName` | `const char*` | `nullptr` | mDNS host name without ".local" (e.g. `"pumper"` → `pumper.local`); `nullptr` = no mDNS |
| `sendStatus` | callback | — | Called when server requests device status |
| `receivedCommand` | callback | — | Called when server sends a command |
| `entityChanged` | callback | — | Called when a tracked entity changes on the server |
| `connected` | callback | — | Called after successful server handshake |
| `fileReceived` | callback | `nullptr` | Called with downloaded file bytes after a server push; `nullptr` = no-op |
| `fileRequested` | callback | `nullptr` | Fill `buf` with bytes to upload on server request; `nullptr` = sends built-in test payload |

## Public API

### Core

```cpp
void init(const SocketClientConfig_t *config);
void loop();                            // call from Arduino loop()
bool isConnected();
void disconnect();
void reconnect();
void stopReconnect();
```

### Sending Data

```cpp
void sendStatusWithSocket(bool save = false, bool checkSubs = true);  // push status to server
int  getSubscriberCount() const;                        // browsers with this device open
void sendLog(const String &message);                    // send a raw log string
void sendDebugLog(uint8_t level, const String &message);// send a levelled debug log
void sendNotification(const String &message);
void sendNotification(const String &message, const JsonDoc &data);
```

### Time

```cpp
bool hasTime();
bool getTime(int &hh, int &mm, int &ss);
bool getDate(int &yy, int &mm, int &dd);

bool setTZ(const char *tz, bool keep = true);            // override the timezone (POSIX TZ string)
bool getTZ(char *buf, size_t n, bool *pinned = nullptr); // timezone in effect; false if none
bool isTZPinned();                                       // true: set with setTZ(tz, true)
static bool validTZ(const char *tz);
const char *getTZ();                          // timezone in effect, "" if none (loop() thread)
const char *getServerTZ();                    // last timezone the server sent, "" if none (loop() thread)
```

The timezone comes from the server's `connected` message and is saved in NVS (namespace
`WIFIPrefs`, keys `tz_srv` / `tz_set`), so `init()` puts it in effect at boot, before or without
the server; only NTP still needs the `connected` reply. `setTZ()` overrides it: with `keep`
(default) the zone is saved and wins over whatever the server sends; with `keep = false` it only
stands in for the server's value until the server sends one. `setTZ(nullptr)` drops the kept zone
and follows the server again. It returns `false` for a string that isn't shaped like a POSIX
zone. `setTZ()`, `getTZ(buf, n)` and `isTZPinned()` may be called from any task; the zone is
applied and saved by the next `loop()`.

### Web Server

```cpp
void initWebserver(int port = 80);     // start the built-in async web server
AsyncWebServer* getServer();           // add custom routes to the same server
```

### Setters (alternative to config struct)

```cpp
void setAppAndVersion(const char *app, float version);
void setDeviceType(const char *type);
void setSocketHost(const char *host, int port, bool isSSL);
void setToken(const char *token);
void setSendStatusFunction(SendStatusFunction func);
void setReceivedCommandFunction(ReceivedCommandFunction func);
void setEntityChangedFunction(EntityChangedFunction func);
void setConnectedFunction(ConnectedFunction func);
```

## Logging

Include `Log/Log.h` and use the `SC_LOG*` macros anywhere in your firmware. Each call prints to Serial and — when the server has enabled debug logging — also forwards the message to the server's debug log viewer.

```cpp
#include <Log/Log.h>

SC_LOGE(APP_TAG, "fatal: %s", reason);        // level 0 — error
SC_LOGW(APP_TAG, "retrying (%d)", attempt);   // level 1 — warning
SC_LOGI(APP_TAG, "started, ip: %s", ip);      // level 2 — info
SC_LOGD(APP_TAG, "value: %d", val);           // level 3 — debug
SC_LOGV(APP_TAG, "raw bytes: %02x", b);       // level 4 — verbose
SC_LOGV2(".");                                 // raw Serial.printf, no remote
```

**Predefined tags:** `APP_TAG`, `WIFI_TAG`, `WS_TAG`, `MQTT_TAG`, `OTA_TAG`, `NVS_TAG`, `SERVER_TAG`, `EVENT_TAG`

**Debug level constants:** `DEBUG_LEVEL_ERROR(0)` → `DEBUG_LEVEL_VERBOSE(4)`, `DEBUG_LEVEL_NONE(255)`

The server controls which levels are forwarded at runtime via the `debugLoggingConfig` message. By default all remote forwarding is off until the server enables it.

## WiFi Management

Set `handleWifi: true` in the config to let the library manage WiFi:

1. On first boot (no saved credentials) the device starts an **AP + STA** hotspot.
   - SSID: `{deviceType}-{appName}` (e.g. `ESP32-MyDevice`)
   - Password: last 10 characters of the token
2. Connect to the AP and open `http://192.168.4.1` to enter your WiFi credentials.
3. Credentials are saved to NVS (flash) and survive reboots.
4. If the connection drops the library automatically reconnects with exponential backoff (30 s → 10 min max).

## Built-in Web Server

Call `sc.initWebserver(80)` to enable. The server starts immediately and is accessible as soon as any network interface (AP or STA) is up.

| Route | Method | Description |
|-------|--------|-------------|
| `/sc/wifi` | GET | WiFi credential form with network scan |
| `/sc/wifi/connect` | POST | Save credentials and connect (`ssid`, `password`) |
| `/sc/wifi/disconnect` | GET | Disconnect from current network |
| `/sc/wifi/forget` | POST | Erase the saved WiFi credentials and reboot into access point mode ("Forget WiFi" button on `/sc/wifi`) |
| `/sc/wifi/scan` | GET | JSON list of visible networks with RSSI |
| `/sc/info` | GET | JSON: `{app, version, type, heap, ssid, rssi}` |
| `/sc/status` | GET | JSON: current device status (your `sendStatus` data) |
| `/sc/reboot` | GET/POST | Reboot confirmation page / trigger |
| `/sc/upload` | GET/POST | OTA firmware upload page / accept binary |
| `/sc/style.css` | GET | Embedded stylesheet |

Unknown URLs redirect to `/sc/wifi`.

Use `sc.getServer()` to add your own routes to the same `AsyncWebServer` instance.

## File Transfer

The library supports bidirectional file transfer between the server and device over the same WebSocket, as one binary message per file: a 2-byte big-endian header length, a JSON header (`message: "file"`, `filename`, `size`, and for uploads `requestId` and an optional `contentType`), then the raw bytes. No second connection is opened.

### Server → Device (download)

When the server sends a file, the library calls `fileReceived` with the filename and bytes:

```cpp
.fileReceived = [](const String &filename, const std::vector<uint8_t> &buf) {
    // buf contains the file bytes; read buf.data() / buf.size()
    String text((const char *)buf.data(), buf.size());
    Serial.printf("Got '%s': %s\n", filename.c_str(), text.c_str());
},
```

A malformed frame, or one over 4096 bytes of file data, is dropped and logged.

### Device → Server (upload)

When the server sends a `requestFile` message, the library calls `fileRequested` with an empty vector. Fill it with whatever bytes you want to upload. `filename` is passed by reference, so the callback may also rename it:

```cpp
.fileRequested = [](String &filename, std::vector<uint8_t> &buf) {
    // fill buf — the library sends it to the server as one binary message
    // optionally rename the file being uploaded:
    filename = "renamed.bin";
    String payload = "Hello from device!";
    buf.assign(payload.c_str(), payload.c_str() + payload.length());
},
```

If `fileRequested` is `nullptr`, the library sends the string `"Hello from device!"` as a default test payload.

If the callback leaves `buf` empty, the library treats that as "no such file":
it skips the upload and sends a `fileError` with code `notFound`, which the
browser surfaces immediately instead of waiting out its timeout. The other
codes are `tooLarge` (over 4096 bytes), `uploadFailed` (could not send it over the socket) and `busy` (another upload is still waiting).

The final filename (after the callback runs) is sent in the frame's JSON header.

**Limits:** Files larger than 4096 bytes are rejected with an error log, in both directions. The server only accepts a file from a registered, owned device. It needs a server version that supports binary file frames.

## OTA Updates

OTA can be triggered two ways:

1. **Server-pushed:** The server sends `{message: "update", url: "https://..."}` over the WebSocket and the library streams the binary directly from the URL.
2. **Browser upload:** Navigate to `/sc/upload` on the web server and upload a `.bin` file.

## WebSocket Protocol

### Device → Server

| Message | Trigger | Payload |
|---------|---------|---------|
| `connect` | On WebSocket connect | `{deviceId, deviceApp, deviceType, version, localIP, token}` |
| `returningStatus` | `sendStatusWithSocket()` or server `askStatus` | `{data: {...}, save: bool}` — not sent while `getSubscriberCount()` is 0, unless `save` is true or `checkSubs` is false |
| `@log` | `sendLog()` | `{text: "..."}` |
| `@debugLog` | `sendDebugLog()` | `{level, text, timestamp}` |
| `notification` | `sendNotification()` | `{body: "..."}` or `{body, options: {...}}` |
| `file` (binary frame) | Answer to a `requestFile`: header + bytes, see [File Transfer](#file-transfer) | `[2-byte header length][{message:"file", filename, size, requestId, contentType?}][bytes]` |
| `fileError` | Automatic — a `requestFile` the library can't fulfil | `{requestId, filename, error}`; `error` is `notFound` (the `fileRequested` callback left `buf` empty), `tooLarge` (over 4096 bytes), `uploadFailed` (couldn't send it over the socket), or `busy` |

### Server → Device

| Message | Callback | Notes |
|---------|----------|-------|
| `connected` | `connected(doc)` | Includes timezone, default data, debug config |
| `command` | `receivedCommand(doc)` | Application command with `data` field, and `user`: who sent it (see below) |
| `@reboot` | *(internal)* | The dashboard's Reboot button: the library reboots the device (like `/sc/reboot`, or `sc.reboot()` from your own code; `System::rebootReason()` tells you why this boot started); diagnostics then report the reset reason as `cmd` |
| `askStatus` | *(internal)* | Triggers `sendStatusWithSocket(false, false)` automatically — always answered, since only a subscribed browser can cause it |
| `@subs` | *(internal)* | How many browsers have this device open; read it with `getSubscriberCount()` |
| `entityChanged` | `entityChanged(doc)` | Entity name + new value, and `user` (see below) |
| `update` | *(internal)* | Triggers OTA from `url` field |
| `file` (binary frame) | `fileReceived(filename, buf)` | The file arrives in the frame; library parses it and calls the callback with the bytes |
| `requestFile` | `fileRequested(filename, buf)` | Library calls callback, then sends the filled buffer back as a binary `file` frame |
| `debugLoggingConfig` | *(internal)* | Updates `{enabled, level}` at runtime |

> **Note:** All callbacks share a single internal `JsonDocument`. Copy any values you need before returning from the callback.

**Who sent it.** A device can be shared by several accounts. `command` and `entityChanged` carry `user: { idx, role }` for the account that sent them. `idx` is that account's number on this device: 1 for whoever added it, 2 for the first person it was shared with, and so on, never reused (the dashboard's Access tab shows it). `role` is `"admin"` or `"user"` of this device. The server sets `user` from the sender's signed-in connection, so a browser can't fake it. It's missing when the server doesn't know the sender, or the server predates it:

```cpp
.receivedCommand = [](JsonDoc doc) {
    String cmd  = doc["data"];
    int    idx  = doc["user"]["idx"] | 0;    // 0 = unknown
    String role = doc["user"]["role"] | "";  // "admin", "user" or ""
    Serial.printf("%s from user #%d (%s)\n", cmd.c_str(), idx, role.c_str());
},
```

## Home Assistant MQTT (Optional)

`HAMqtt` is a standalone class in `src/Mqtt/` that publishes Home Assistant autodiscovery configs and state events over MQTT.

```cpp
#include <Mqtt/HAMqtt.h>

static const HAMqttConfig_t mqttCfg = {
    .server      = "192.168.1.100",
    .port        = 1883,
    .username    = "",
    .password    = "",
    .deviceName  = "my-device",
    .displayName = "My Device",
};

HAMqtt mqtt(&mqttCfg);

// In setup:
mqtt.addEntity({ .id = "button1", .name = "Button 1" });

// In loop:
mqtt.loop();

// On event:
mqtt.publishEvent("button1", "pressed");
```

State is published to `homeassistant/device/{deviceName}/{entityId}/state` as `{action, timestamp}`. Discovery configs are sent to `homeassistant/sensor/{deviceId}_{entityId}/config` on first connect.

## Event Bus (Pub/Sub)

`EventHandler<CategoryT>` (`src/EventHandler/EventHandler.h`) is a standalone, header-only publish/subscribe event bus for inter-task communication. It is independent of `SocketClient` — include it in any ESP32/LibreTuya project that wants a pub/sub mechanism between tasks (e.g. one task publishing sensor events, another reacting to them).

Each consuming app injects its own event categories by instantiating the template with its own type — nothing is hardcoded in the library:

```cpp
#include <EventHandler/EventHandler.h>

enum class EventCategory : uint8_t { Nfc, Button };
enum class NfcEventId : uint16_t { CardDetected };

EventHandler<EventCategory> eventHandler;

void setup() {
    eventHandler.init();  // starts the dispatch task; call once

    // Subscribe to one specific event id within a category.
    eventHandler.subscribe(EventCategory::Nfc, (uint16_t)NfcEventId::CardDetected,
        [](EventCategory category, uint16_t eventId, const void *data, size_t dataLen) {
            uint32_t cardId = *static_cast<const uint32_t *>(data);
            Serial.println(cardId);
        });

    // Or subscribe to every event published under a category.
    eventHandler.subscribe(EventCategory::Nfc,
        [](EventCategory category, uint16_t eventId, const void *data, size_t dataLen) {
            // fires for any Nfc event, regardless of eventId
        });
}

void nfcTask(void *) {
    uint32_t *cardId = new uint32_t(0x1A2B3C4D);
    // publish() transfers ownership of cardId to EventHandler; do not free it yourself.
    eventHandler.publish(EventCategory::Nfc, (uint16_t)NfcEventId::CardDetected, cardId, sizeof(uint32_t));
}
```

Key points:
- **Category injection**: `CategoryT` is a template parameter, typically your own `enum class`. Event ids within a category are a plain `uint16_t` — define your own scoped id enum per category and cast at call sites.
- **One dispatch task**: `init()` starts a dedicated FreeRTOS task that owns all callback execution, so callbacks always run serialized on that task regardless of which task called `publish()`.
- **Update-in-place subscriptions**: calling `subscribe()` again with the same category (+ eventId) replaces the existing callback rather than adding a duplicate. There is no `unsubscribe()`.
- **Ownership**: `publish()`'s `data` must be heap-allocated with `new uint8_t[dataLen]` (or `nullptr`). `EventHandler` takes ownership immediately and frees it with `delete[]` right after every matching callback returns (or immediately, if the internal queue is full and the event is dropped).
- **Platform**: ESP32 / LibreTuya only — it relies on FreeRTOS task/queue/semaphore APIs not available on ESP8266 (same constraint as `HAMqtt`).
- **Not yet integrated with `SocketClient`** — `connected`, `receivedCommand`, `entityChanged`, etc. remain separate `std::function` callbacks, unrelated to this bus, for now.

## Platform Support

| Platform | Status |
|----------|--------|
| ESP32 | Supported |
| LibreTuya | Supported |
| ESP8266 | Supported |
