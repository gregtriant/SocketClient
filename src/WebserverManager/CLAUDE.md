# CLAUDE.md — WebserverManager

## Routes

| Path | Method | Handler | Notes |
|------|--------|---------|-------|
| `/sc/` | GET | `_sendPage` | Main nav hub |
| `/sc/reboot` | GET | `_sendRebootPage` | Reboot confirm page |
| `/sc/reboot` | POST | inline lambda | Calls `System::reboot(Cmd)` |
| `/sc/wifi` | GET | `_sendWifiPage` | WiFi config page |
| `/sc/wifi/connect` | POST | `_handleWifiConnect` | Saves credentials + calls `_wifiManager->init()` |
| `/sc/wifi/disconnect` | GET | inline lambda | Calls `WiFi.disconnect(true)` |
| `/sc/wifi/forget` | POST | inline lambda | Replies, then `loop()` 500 ms later calls `WifiManager::forgetCredentials()` (NVS + the WiFi stack's own copy) and the `setReboot()` hook (`Cmd`): the device comes up in AP mode. 503 without a WifiManager (`init()` not called yet). The WiFi page's red "Forget WiFi" button (with a confirm) |
| `/sc/upload` | GET | `_sendUploadPage` | OTA firmware upload page |
| `/sc/upload` | POST | inline lambdas | Streams firmware via `Update` API; reboots on success (from `loop()`, see below) |
| `/sc/on` | GET | inline lambda | `SocketClient::socketOn()` via `setSocketSwitch()`, not saved; redirects to `/sc/` |
| `/sc/off` | GET | inline lambda | `SocketClient::socketOff()` via `setSocketSwitch()`, not saved; redirects to `/sc/` |
| `/sc/info` | GET | inline lambda | Returns JSON: product, version, device, heap, ssid, rssi, channel, ip, `socket` (state via `setSocketState()`: `off` / `wifi off` / `no wifi` / `connecting` / `connected`; the `/sc` page shows it and polls every 2 s) |
| `/sc/status` | GET | inline lambda | Returns JSON from `_getCurrentStatus` callback |
| `/sc/wifi/scan` | GET | inline lambda | Async WiFi scan — see below |
| `/sc/style.css` | GET | inline lambda | Shared CSS for all pages; served with `Cache-Control: max-age=3600` |

## IMPORTANT: Route Registration Order

ESPAsyncWebServer does **prefix matching** — a handler for `/sc/wifi` will intercept requests to `/sc/wifi/scan`, `/sc/wifi/connect`, and `/sc/wifi/disconnect` before they reach their own handlers. The same applies to `/sc` vs all `/sc/...` routes.

**Rule:** always register more-specific (longer) routes before shorter prefix routes. In `_setupWebServer()`:
1. All `/sc/wifi/connect`, `/sc/wifi/disconnect`, `/sc/wifi/forget`, `/sc/wifi/scan` — registered first
2. `/sc/wifi` — registered after its sub-routes
3. All other `/sc/...` routes
4. `/sc/` and `/sc` — registered last, just before `onNotFound`

Breaking this order silently causes all sub-routes to serve the parent page instead.

## HTML Page Architecture

All CSS lives in the single `COMMON_CSS` PROGMEM string, served at `/sc/style.css`. Each page HTML is a minimal `const char XXX_HTML[] PROGMEM` raw string that references it with `<link rel="stylesheet" href="/sc/style.css">`. The only dynamic substitution in page HTML is `%APP_TITLE%` (replaced with `product + " " + version` from `_deviceInfo`).

Pages:
- `PAGE_HTML_PART1` — main nav hub, served by `_sendPage()`
- `REBOOT_HTML` — reboot confirm + spinner, served by `_sendRebootPage()`
- `UPLOAD_HTML` — OTA file upload + progress %, served by `_sendUploadPage()`
- `WIFI_HTML` — WiFi config form + inline scan results, served by `_sendWifiPage()`

To add a new page: add a PROGMEM string with the `<link>` tag, add `_sendXxxPage()` declaration to `WebserverManager.h`, implement it following the same `FPSTR` + `html.replace("%APP_TITLE%", title)` pattern, register the route in `_setupWebServer()`. Add any new CSS classes to `COMMON_CSS`.

## Async WiFi Scan (`/sc/wifi/scan`)

`WiFi.scanNetworks()` is blocking and crashes the device inside an AsyncWebServer handler (watchdog). The scan is always async:
- `WiFi.scanComplete()` returns `WIFI_SCAN_FAILED (-2)` → start scan with `WiFi.scanNetworks(true)`, respond `202 []`
- Returns `WIFI_SCAN_RUNNING (-1)` → respond `202 []`
- Returns `n >= 0` → respond `200` with JSON array, then call `WiFi.scanDelete()`

The WiFi page polls `/sc/wifi/scan` every 1500 ms until it receives a `200`.

## Spinner + Reset Pattern

Reboot and upload pages share the same start:
1. Button click → disable + hide button, show inline `.spinner` div, fire the action (POST)
2. `checkOnline()` waits for the device to come back

The reboot page's `checkOnline()` polls `HEAD /sc/` every 3 s. **The server has no HEAD
handlers** (`HTTP_GET` routes don't answer HEAD), so that request falls through to the
not-found redirect to `/sc/wifi`, which doesn't answer HEAD either: it loops until the fetch
gives up, and the page keeps polling. Not fixed there yet.

The upload page's `checkOnline()` (since 1.15.0): counts the seconds, waits ~7 s so the old
firmware can't answer for the new one, then polls `GET /sc/info` every second with a 2 s
`AbortController` timeout. On an answer it shows `Back online, version <version>`, waits 4 s
so that can be read, and opens `/` (the app's own page; without one, the not-found redirect
lands on `/sc/wifi`). After 90 s it gives up with a message.

## `/sc/upload` on the ESP8266

The ESP8266 `Updater` differs from the ESP32 `Update` in two ways that break a naive handler:
- **No unknown size.** `UPDATE_SIZE_UNKNOWN` (0xFFFFFFFF) overflows its rounded-size check to
  0, so `begin()` passes and the image is written from `FS_start` on - over the filesystem
  where Preferences live. `begin()` is given `(ESP.getFreeSketchSpace() - 0x1000) & 0xFFFFF000`
  instead, and `end(true)` trims it to what arrived.
- **It yields.** Without `Update.runAsync(true)` it calls `yield()` before each sector erase,
  and `yield()` (like `delay()`) inside an async web callback panics: the device resets on the
  first 4 KB.

On both chips the reboot after success is not done in the callback: the POST handler replies,
sets `_otaRebootPending`, and `loop()` calls the `setReboot()` hook (`SocketClient::reboot(Ota)`,
which closes the socket first) 500 ms later, so the reply gets out.

## WiFi Page Connect

`doConnect()` sends a `fetch` POST to `/sc/wifi/connect` with `Content-Type: application/x-www-form-urlencoded` and URL-encoded `ssid=...&password=...` body. `_handleWifiConnect` reads params with `request->getParam("ssid", true)` (the `true` flag means POST body param).
