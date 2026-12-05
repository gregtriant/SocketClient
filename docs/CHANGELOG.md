# Changelog for Socket Client library

## [1.17.0] - 2026-12-05

### Added

- mDNS: set `mdnsName` in `SocketClientConfig_t` (or call `setMdnsName()` before `init()`) to
  make the device reachable as `<name>.local`, e.g. `"pumper"` -> `http://pumper.local`. The
  name has no ".local". It starts once WiFi is connected and restarts when the IP changes
  (reconnect, new network, DHCP). It stops when WiFi drops. It advertises `_http._tcp` on the
  `initWebserver()` port. Everything runs from `loop()`, which also polls the ESP8266
  responder. Station only: not in AP mode. ESP32 and ESP8266. Off by default.
- `/sc/info` has an `ip` field (the station IP, `0.0.0.0` when not connected), between
  `channel` and `socket`. The `/sc` page shows it under channel.

## [1.16.0] - 2026-12-04

### Added

- "Forget WiFi" on the `/sc/wifi` page (red button, asks for confirmation), through the new
  `POST /sc/wifi/forget`. It erases the saved WiFi credentials, both SocketClient's and the
  copy the WiFi stack keeps for its own auto-connect, and reboots: with no credentials the
  device starts its access point, so WiFi can be set up again. The work is done from `loop()`
  half a second after the reply. Sketches that added this themselves (Pumper did, by rewriting
  `/sc/wifi` to a page of its own) can drop that code.

## [1.15.0] - 2026-12-04

### Added

- `GET /sc/on` and `GET /sc/off` switch the socket connection on or off at once, through
  `socketOn()` / `socketOff()`, then redirect to `/sc/`, which shows the new state. Nothing is
  saved: after a reboot the device starts as the sketch says. Like the rest of the local pages
  they have no password.
- `/sc/info` has a `socket` field: `off` (switched off), `wifi off`, `no wifi` (not connected
  to a network yet), `connecting` or `connected`. The `/sc` page shows it at the top as
  "SocketClient: On, connected" etc., refreshed every 2 s.

### Fixed

- `/sc/upload` on the ESP8266. It never worked there:
  - `Update.begin(UPDATE_SIZE_UNKNOWN)`: the ESP8266 `Updater` has no unknown size, and
    0xFFFFFFFF overflows its space check, so the image would have been written over the
    filesystem (where Preferences, and so the WiFi credentials, live). It now gets the free
    sketch space, and `end(true)` trims it to the real size.
  - The `Updater` `yield()`s before each flash erase unless `runAsync(true)` is set, and a
    `yield()` inside an async web callback panics: the device reset on the first 4 KB. In
    practice that is what happened, before anything was written.
- The reboot after a successful `/sc/upload` no longer runs inside the web callback (on the
  ESP8266 its `delay(1000)` panicked as well). The reply is sent, and `loop()` reboots 500 ms
  later through `reboot(Ota)`, which closes the socket first. On both chips.
- A failed upload now says why: the `Update` error string is in the 500 reply.
- The upload page no longer sits on "Rebooting..." for ever. It polled `HEAD /sc/`, which this
  server never answers (no HEAD handlers; the not-found redirect loops). It now polls
  `GET /sc/info` with a timeout, shows the version the device came back with, and opens `/`.

## [1.14.0] - 2026-11-11

### Added

- Diagnostics now report `largestFreeBlock`: the largest single allocation the heap can
  still serve (`ESP.getMaxAllocHeap()` on ESP32, `ESP.getMaxFreeBlockSize()` on ESP8266).
  `freeHeap` alone cannot say whether an allocation will succeed -- a device with 40 kB free
  spread over a hundred holes fails to open a TLS context exactly like one with 4 kB free.
  Unlike `minFreeHeap`, which ESP8266 has no API for, this is sent by both chips.

## [1.13.0] - 2026-11-06

### Added

- The device now reports why an update stopped: `{"message":"otaError","data":{"code","detail"}}`,
  where `code` is one of `downloadFailed`, `downloadAborted`, `flashFailed` or `tooLarge`.
- It deliberately does **not** report progress. How far a download has got is counted by the
  server as it streams the image: that is the only source for a device already in the field,
  and it is within a socket buffer of what this chip has received. Why an update *failed* is
  the part only this side can see — `tooLarge` about a second after the GET, `flashFailed` at
  the end of the flash — and without it the server waits out its whole three-minute reboot
  budget before reporting something vague.
- ESP32 downloads firmware over `https://` when the server gives it an https URL, using
  `WiFiClientSecure` with `setInsecure()`. There is deliberately no fallback to plain HTTP: the
  server only hands out that scheme to a chip and a library version that can fetch it, so TLS
  failing here means something is actually wrong and should be visible. The certificate is not
  pinned — a CA rotation would brick OTA on every device in the field, and the only way to fix
  that would be the OTA that no longer works. The short-lived download token in the URL is what
  authorizes the request; TLS is here for confidentiality.
- ESP8266 keeps its plain-HTTP download unchanged. A BearSSL handshake needs ~16–22 kB of heap
  and there is no room for a second TLS context beside the socket's during an OTA, so an
  `https://` URL is refused with `downloadFailed` rather than attempted.

### Changed

- `Update.begin()` on ESP32 is given the real image size instead of `UPDATE_SIZE_UNKNOWN`, so an
  image too large for the update partition fails before the first flash write, with the running
  firmware still intact. A response with no `Content-Length` is refused for the same reason.
- An `update` message is now recorded and run from `loop()`, not from inside the websocket's
  event dispatch. The download blocks for its whole duration, and it used to do that on the
  socket's own stack, inside the `_webSocket->loop()` call that delivered the message. A second
  `update` arriving while one is running cannot be dispatched until the first returns, since
  nothing reads the socket while the download blocks; `_otaInFlight` guards the case anyway.
- A download that delivers nothing for 30s is abandoned with `downloadAborted`. A half-open
  connection never trips `client.connected()`, so the read loop used to spin forever: the device
  stopped reporting, stopped reading its sensors and never rebooted until someone power-cycled it.
- ESP8266 with WiFi down reports `downloadFailed` instead of returning silently.
- A short `Update.write()` or a failed `Update.end()` now aborts and reports `flashFailed`
  instead of finalizing a corrupt image and rebooting into it. A connection that closes before
  the whole image has arrived reports `downloadAborted`.

### Notes

- A server older than the release that added it has no handler for `otaError` and ignores it,
  so this version is safe to flash against one. A failed update then looks the way it always
  did: no explanation, and the server's three-minute reboot timeout is what ends it.
- Because the download no longer answers pings for its duration on ESP8266, the server must be
  the one to exempt a device it has marked updating from its watchdog. That is in the server,
  not here.
- The server that goes out with this release hands every device a plain-HTTP URL. The short-lived
  download token in the path is the authorization, and requiring TLS there would rule out the
  ESP8266 entirely. The https support above is what lets a server turn it on later without a
  firmware release; nothing in this library has to change for that.

## [1.11.0] - 2026-10-23

### Changed

- **Breaking:** both file callbacks now take the file's header instead of just its name:
  `fileReceived(JsonDoc header, const std::vector<uint8_t> &buf)` and
  `fileRequested(JsonDoc header, std::vector<uint8_t> &buf)`. A sketch reads the name as
  `header["filename"]` and, new, who asked for or sent the file as `header["user"]["idx"]`
  and `header["user"]["role"]` -- the same `user: { idx, role }` object `command` and
  `entityChanged` already carry. A header with no `user` means the server could not say who
  it was. Like every other callback, the header must not be stored past the return.
- `fileRequested` is handed the header the file will be *sent* with, so a sketch renames the
  file with `header["filename"] = "cfg.txt"` and sets `header["contentType"]` directly. The
  `"cfg.txt|text/plain"` convention for smuggling a content type through the filename is
  gone. `message` and `size` are still filled in by the library, and `requestId` is restored
  after the callback whatever the sketch does to the header, so correlation cannot be broken
  from a sketch.
- Needs a server that sends `user` on `requestFile` and in the uploaded-file header; an older
  server simply means no `user` in the header, which reads as "unknown" rather than failing.

## [1.10.0] - 2026-10-21

### Changed

- File transfer now runs over the WebSocket in both directions, as one binary message per file:
  a 2-byte big-endian header length, a JSON header (`message: "file"`, `filename`, `size`, and for
  uploads `requestId` and an optional `contentType`), then the raw bytes. The second TLS
  connection to the server (HTTPS GET/POST) is gone, which saves its RAM and handshake time.
  Files are still limited to 4096 bytes. The sketch API is unchanged: `fileReceived` and
  `fileRequested` work as before.
- Needs a server that sends and accepts binary file frames; deploy it before shipping this
  firmware. The old `fileReady` message and a `requestFile` carrying a `url` are no longer
  handled. `uploadFailed` now means the file could not be sent over the socket.

### Fixed

- A `requestFile` without a `filename` was treated as a file named "null"; it now gets the
  default `upload.bin`.
- Running out of memory while building or receiving a file frame drops the file (and sends
  `uploadFailed` for an upload) instead of aborting the device.

## [1.8.13] - 2026-09-17

### Fixed

- `WebserverManager`'s constructor called `AsyncWebServer::begin()` synchronously, which touches
  lwIP and needs the tcpip task's mailbox to already exist. Since `SocketClient::initWebserver()`
  is commonly called before `SocketClient::init()` brings up WiFi, this raced against the network
  stack's own startup and could crash with `assert failed: tcpip_api_call ... (Invalid mbox)` -
  deterministically, on boards/timings where the stack hadn't finished initializing yet.
  `begin()` is now deferred until `WiFi.getMode() != WIFI_MODE_NULL` (i.e. the stack is up),
  checked inline at construction and then polled from `loop()`; it still runs at most once. This
  is deliberately based on the radio mode having been set at all rather than an actual STA
  connection, so AP+STA fallback's `/sc/wifi/connect` provisioning page stays reachable with no
  real WiFi connection yet.

## [1.8.12] - 2026-09-17

### Fixed

- Reconnect storm: the WebSocket connected handler reset `last_reconnect` to `0` instead of
  `millis()`, and `watchdog()` treats `0` as "never attempted, skip all backoff" — so a
  disconnect shortly after a successful connect bypassed the 30s+ backoff entirely, producing a
  zero-delay reconnect loop.
- `WebserverManager` permanently held a null `WifiManager` if `SocketClient::initWebserver()`
  was called before `SocketClient::init()` (a supported call order), making `/sc/wifi/connect`
  always fail with `"WiFi management not enabled"`. `WebserverManager` now exposes
  `setWifiManager()`, called from `init()` right after the real `WifiManager` is constructed.

### Changed

- Saving new WiFi credentials via `/sc/wifi/connect` (both the managed and unmanaged paths) now
  reboots the device via `ESP.restart()` after saving, instead of attempting a live AP+STA → STA
  transition mid-runtime — found more reliable on real hardware, and gives other app state a
  clean restart too.

Backported from the ESP-IDF port (`SocketClient32`), where these were diagnosed and fixed on
real hardware first.

## [1.8.0] - 2026-08-22

### Added

- `reconnectCount` field in the `@diagnostics` payload — how many times the device has
  connected to the server since it last booted.
  - Held in RAM only, deliberately unlike `resetCount`, which persists in NVS. It starts
    over at every boot, so a drop back to `1` on the chart marks a reboot while a step up
    marks a plain reconnect — which is the pair the Diagnostics page plots together.
  - Incremented on the `WStype_CONNECTED` event, i.e. when the WebSocket handshake
    completes, *before* the server has validated the token. Handshakes the server goes on
    to reject are counted too, so a device stuck failing auth increments while sending
    nothing; the count then jumps by more than one when it finally succeeds.
  - Counts the first connection after boot as well, so the lowest value ever reported is
    `1`, never `0` — the device is not connected yet at `0`, so no sample can carry it.

## [1.7.1] - 2026-08-22

### Added

- `lib` field, reporting the SocketClient library's own identity as
  `"<version> - <commit>"` — distinct from `version`, which is the firmware app's
  version. Sent in both the `connect` WebSocket message and the `/sc/info` HTTP
  endpoint, from a single `SOCKETCLIENT_LIB_INFO` macro so the two can't drift.
  - Version comes from `library.json`; commit is the git short hash at build time,
    suffixed `-dirty` when tracked files differ from that commit
  - Both are injected by `extra_script.py` (`SOCKETCLIENT_LIB_VERSION` /
    `SOCKETCLIENT_LIB_COMMIT`); no firmware code changes needed to pick this up
  - Falls back to `"unknown"` when the library has no `.git` (e.g. installed from the
    PlatformIO registry) or git is unavailable
  - Emitted last in `/sc/info` so the `/sc` root page, which renders its keys in
    order, shows it after the wifi info without any page changes
- Build-time log line: `SocketClient: libVersion = <version> (<commit>)`.

## [1.6.0] - 2026-08-15

### Added

- `fileError` WebSocket message, sent when a `requestFile` cannot be fulfilled
  - Codes: `notFound` (the `fileRequested` callback left the buffer empty), `tooLarge` (over 4096 bytes), `uploadFailed` (connection failed or non-200 response)
  - Echoes the `requestId` from the inbound `requestFile` so the browser can match the reply to its request
- `requestFile` now reads an optional `requestId` field

### Changed

- No public API change. `FileRequestedFunction` keeps its signature; leaving the buffer empty now reports `notFound` to the server instead of only logging locally

## [1.5.0] - 2026-07-31

### Added

- `EventHandler<CategoryT>` (`src/EventHandler/EventHandler.h`) — a standalone, header-only publish/subscribe event bus for inter-task communication
  - Templated on an app-supplied category type (e.g. `enum class EventCategory : uint8_t { Nfc, Button };`), so each consuming app injects its own categories/event ids without touching the library
  - Subscribe to every event in a category, or to one specific event id within a category; re-subscribing the same key updates the callback in place instead of duplicating
  - Dedicated FreeRTOS task dispatches all callbacks serially, regardless of which task published the event
  - `publish()` transfers ownership of a heap-allocated (`new uint8_t[]`) payload to `EventHandler`, which frees it right after every matching callback returns
  - ESP32 / LibreTuya only (relies on FreeRTOS task/queue/semaphore APIs not available on ESP8266, same constraint as `HAMqtt`)
  - Not yet wired into `SocketClient`'s own callbacks (`connected`, `receivedCommand`, etc.) — those are unchanged; this is a standalone module for now

## [1.3.0] - 2026-06-03

### Added

- Bidirectional file transfer over HTTPS
  - `fileReady` WebSocket message triggers an HTTPS GET; downloaded bytes are passed to the `fileReceived` callback as `const std::vector<uint8_t> &buf`
  - `requestFile` WebSocket message triggers an HTTPS POST; the `fileRequested` callback fills a `std::vector<uint8_t> &buf` with bytes to upload as multipart/form-data
  - Both callbacks are optional fields in `SocketClientConfig_t` (default `nullptr`)
  - Auth via `x-mac-address` header; file size capped at 4096 bytes
- `FileReceivedFunction` and `FileRequestedFunction` typedefs in `SocketClientDefs.h`

### Changed

- `SocketClientConfig_t` callback fields for file transfer use `std::vector<uint8_t>` instead of raw pointers, eliminating manual malloc/free at the application layer

## [1.2.1] - 2025-06-01

### Added to platformio