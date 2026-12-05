#include "WebserverManager.h"

#include "WebserverManager/WebserverManager.h"
#include "WifiManager/WifiManager.h"

#include "../Log/Log.h"
#include "../System/System.h"

#ifndef UPDATE_SIZE_UNKNOWN
#define UPDATE_SIZE_UNKNOWN 0xFFFFFFFF
#endif


WebserverManager::WebserverManager(int port, WifiManager *wifiManager, DeviceInfo_t *deviceInfo, std::function<String()> getCurrentStatus)
    : _server(port)
{
  _wifiManager = wifiManager;
  _getCurrentStatus = getCurrentStatus;
  _deviceInfo = deviceInfo;
  _setupWebServer();     // just registers routes - no lwIP calls, safe before the network stack exists
  _tryBeginServer();     // begin() inline if the network stack is already up; loop() catches it otherwise
}


bool WebserverManager::_networkStackReady()
{
#if defined(ESP32) || defined(LIBRETUYA)
    return WiFi.getMode() != WIFI_MODE_NULL;
#elif defined(ESP8266)
    return WiFi.getMode() != WIFI_OFF;
#endif
}


void WebserverManager::_tryBeginServer()
{
  if (_started || !_networkStackReady()) return;
  _server.begin();
  _started = true;
  SC_LOGD(SERVER_TAG, "Webserver started");
}


#include "pages/common_css.h"
#include "pages/main_html.h"
#include "pages/reboot_html.h"
#include "pages/upload_html.h"
#include "pages/wifi_html.h"

void WebserverManager::_setupWebServer()
{
    // Connect to Wifi form submission.
    _server.on("/sc/wifi/connect", AsyncWebRequestMethod::HTTP_POST, [this](AsyncWebServerRequest *request)
        {
            this->_handleWifiConnect(request);
        });

    _server.on("/sc/wifi/disconnect", AsyncWebRequestMethod::HTTP_GET, [this](AsyncWebServerRequest *request)
        {
            request->send(200, "text/plain", "Disconnecting from Wi-Fi...");
            SC_LOGD(SERVER_TAG, "Disconnecting from Wi-Fi...");
            WiFi.disconnect(true);
            //  _initAPMode();
        });

    // Forget WiFi: erase the saved credentials and reboot, so the device comes up in access
    // point mode for setting WiFi up again. Done from loop() 500 ms later: the reply has to get
    // out first, NVS isn't thread-safe, and a reboot inside an async callback panics on the ESP8266.
    _server.on("/sc/wifi/forget", AsyncWebRequestMethod::HTTP_POST, [this](AsyncWebServerRequest *request)
        {
            if (_wifiManager == nullptr) {
                request->send(503, "text/plain", "WiFi management not available");
                return;
            }
            request->send(200, "text/plain", "WiFi forgotten. Rebooting...");
            _forgetWifiAt = millis();
            _forgetWifiPending = true;
        });

    _server.on("/sc/reboot", AsyncWebRequestMethod::HTTP_GET, [this](AsyncWebServerRequest *request)
        {
            this->_sendRebootPage(request);
        });

    _server.on("/sc/reboot", AsyncWebRequestMethod::HTTP_POST, [this](AsyncWebServerRequest *request)
        {
            request->send(200, "text/plain", "Rebooting...");
            SC_LOGD(SERVER_TAG, "Rebooting...");
            System::reboot(System::RebootReason::Cmd);
        });

    _server.on("/sc/status", AsyncWebRequestMethod::HTTP_GET, [this](AsyncWebServerRequest *request)
        {
            if (this->_getCurrentStatus == nullptr) {
                request->send(200, "text/plain", "No status available");
                return;
            }
            request->send(200, "application/json", this->_getCurrentStatus());
        });

    /**
     * @brief Endpoint that gives general useful info about the device.
     *
     * @param[out] deviceName
     * @param[out] deviceType
     * @param[out] version
     * @param[out] freeHeap
     * @param[out] SSID
     * @param[out] RSSI
     * @param[out] channel
     * @param[out] ip       station IP (0.0.0.0 when not connected)
     * @param[out] status
     * @param[out] socket   "off", "wifi off", "no wifi", "connecting" or "connected" (since 1.15.0)
     * @param[out] lib      SocketClient library "<version> - <commit>"
     * @return json
     */
    _server.on("/sc/info", AsyncWebRequestMethod::HTTP_GET, [this](AsyncWebServerRequest *request)
        {
            String status = "";
            if (this->_getCurrentStatus != nullptr) {
                status = this->_getCurrentStatus();
            }
            String res = "{";
            res += "\"app\":\"" + String(_deviceInfo && _deviceInfo->app ? _deviceInfo->app : "") + "\",";
            res += "\"version\":\"" + String(_deviceInfo->version) + "\",";
            res += "\"type\":\"" + String(_deviceInfo && _deviceInfo->type ? _deviceInfo->type : "") + "\",";
            res += "\"heap\":" + String(ESP.getFreeHeap()) + ",";
            res += "\"ssid\":\"" + String(WiFi.SSID()) + "\",";
            res += "\"rssi\":" + String(WiFi.RSSI()) + ",";
            res += "\"channel\":" + String(WiFi.channel()) + ",";
            res += "\"ip\":\"" + WiFi.localIP().toString() + "\",";
            if (_socketState) res += "\"socket\":\"" + String(_socketState()) + "\",";
            res += "\"lib\":\"" SOCKETCLIENT_LIB_INFO "\"";
            res += "}";
            //- res += "\"status\":" + status + "}";
            request->send(200, "application/json", res);
        });

    _server.on("/sc/wifi/scan", AsyncWebRequestMethod::HTTP_GET, [this](AsyncWebServerRequest *request)
        {
            int16_t n = WiFi.scanComplete();
            if (n == WIFI_SCAN_FAILED) {
                if (_wifiManager && _wifiManager->isConnecting()) {
                    // WifiManager owns the radio right now (WiFi.begin() in flight); starting a
                    // scan here would just abort it and immediately fail again. Ask the client
                    // to keep polling instead of fighting it for the radio.
                    request->send(202, "application/json", "[]");
                    return;
                }
                int16_t startResult = WiFi.scanNetworks(true);
                SC_LOGD(SERVER_TAG, "Starting async WiFi scan... result=%d mode=%d", startResult, (int)WiFi.getMode());
                request->send(202, "application/json", "[]");
                return;
            }
            if (n == WIFI_SCAN_RUNNING) {
                request->send(202, "application/json", "[]");
                return;
            }
            String json = "[";
            for (int i = 0; i < n; ++i) {
                if (i > 0) json += ",";
                json += "{\"ssid\":\"" + WiFi.SSID(i) + "\",\"rssi\":" + String(WiFi.RSSI(i)) + ",\"channel\":" + String(WiFi.channel(i)) + "}";
            }
            json += "]";
            WiFi.scanDelete();
            request->send(200, "application/json", json);
        });

    _server.on("/sc/wifi", AsyncWebRequestMethod::HTTP_GET, [this](AsyncWebServerRequest *request)
        {
            this->_sendWifiPage(request);
        });

    _server.on("/sc/upload", AsyncWebRequestMethod::HTTP_GET, [this](AsyncWebServerRequest *request)
        {
            this->_sendUploadPage(request);
        });

    _server.on("/sc/upload", AsyncWebRequestMethod::HTTP_POST,
        [this](AsyncWebServerRequest *request) {
            // Runs after the whole body, so after the upload callback below is done.
            if (_otaOk) {
                request->send(200, "text/plain", "Update Successful! Rebooting...");
                _otaRebootAt = millis();
                _otaRebootPending = true;   // loop() reboots, once the reply is out
            } else {
#if defined(ESP8266)
                request->send(500, "text/plain", String("OTA Update Failed! ") + Update.getErrorString());
#else
                request->send(500, "text/plain", String("OTA Update Failed! ") + Update.errorString());
#endif
            }
        },
        [this](AsyncWebServerRequest *request, String filename, size_t index, uint8_t *data, size_t len, bool final) {
            if (!index) {
                _otaOk = false;
                SC_LOGD(SERVER_TAG, "Update Start: %s", filename.c_str());
#if defined(ESP8266)
                // The ESP8266 Updater has no "unknown size": UPDATE_SIZE_UNKNOWN (0xFFFFFFFF)
                // overflows its space check and the image would be written over the filesystem
                // (Preferences live there). Give it all the free sketch space instead, sector
                // aligned and one sector short, as its own examples do; end(true) trims it.
                if (Update.isRunning()) Update.end();   // leftover from an aborted upload
                // Without runAsync(true) it yield()s while erasing flash, and a yield() inside an
                // async web callback panics: the device would reset on the first 4 KB.
                Update.runAsync(true);
                uint32_t maxSize = (ESP.getFreeSketchSpace() - 0x1000) & 0xFFFFF000;
#else
                if (Update.isRunning()) Update.abort();   // leftover from an aborted upload
                uint32_t maxSize = UPDATE_SIZE_UNKNOWN;
#endif
                if (!Update.begin(maxSize, U_FLASH)) {
                    Update.printError(Serial);
                }
            }
            if (Update.isRunning() && !Update.hasError()) {
                if (Update.write(data, len) != len) {
                    Update.printError(Serial);
                }
            }
            if (final) {
                if (Update.isRunning() && Update.end(true)) { // true = sets the size to the current index
                    _otaOk = true;
                    SC_LOGD(SERVER_TAG, "Update Success: %u bytes", (uint32_t)(index + len));
                } else {
                    Update.printError(Serial);
                }
            }
        });

    // Switch the socket now, without saving anything: after a reboot it starts as the sketch
    // says. Then redirect to /sc/, whose "SocketClient:" line shows the new state at once
    // (isSocketOn() changes immediately; the work itself is done on the next SocketClient::loop()).
    // Registered before /sc, which would otherwise catch them (prefix match).
    _server.on("/sc/on", AsyncWebRequestMethod::HTTP_GET, [this](AsyncWebServerRequest *request)
        {
            if (!_socketSwitch) { request->send(503, "text/plain", "Not available"); return; }
            _socketSwitch(true);
            request->redirect("/sc/");
        });

    _server.on("/sc/off", AsyncWebRequestMethod::HTTP_GET, [this](AsyncWebServerRequest *request)
        {
            if (!_socketSwitch) { request->send(503, "text/plain", "Not available"); return; }
            _socketSwitch(false);
            request->redirect("/sc/");
        });

    _server.on("/sc/style.css", AsyncWebRequestMethod::HTTP_GET, [this](AsyncWebServerRequest *request)
        {
            AsyncWebServerResponse *response = request->beginResponse(200, "text/css", FPSTR(COMMON_CSS));
            response->addHeader("Cache-Control", "max-age=3600");
            request->send(response);
        });

    // Register index last so specific /sc/... routes match first
    _server.on("/sc/", AsyncWebRequestMethod::HTTP_GET, [this](AsyncWebServerRequest *request) { this->_handleRoot(request); });
    _server.on("/sc", AsyncWebRequestMethod::HTTP_GET, [this](AsyncWebServerRequest *request) { this->_handleRoot(request); });

    // Redirect any unknown URL to the main page
    _server.onNotFound([this](AsyncWebServerRequest *request)
        {
            request->redirect("/sc/wifi");
        });
}




void WebserverManager::_handleRoot(AsyncWebServerRequest *request) {
    this->_sendPage(request);
}

void WebserverManager::_sendPage(AsyncWebServerRequest *request) {
    String html = FPSTR(PAGE_HTML_PART1);
    String title = _deviceInfo && _deviceInfo->app ? _deviceInfo->app : "";
    if (_deviceInfo && _deviceInfo->version) {
        title += " ";
        title += _deviceInfo->version;
    }
    html.replace("%APP_TITLE%", title);
    request->send(200, "text/html", html);
}


void WebserverManager::_sendRebootPage(AsyncWebServerRequest *request) {
    String html = FPSTR(REBOOT_HTML);
    String title = _deviceInfo && _deviceInfo->app ? _deviceInfo->app : "";
    if (_deviceInfo && _deviceInfo->version) {
        title += " ";
        title += _deviceInfo->version;
    }
    html.replace("%APP_TITLE%", title);
    request->send(200, "text/html", html);
}


void WebserverManager::_sendUploadPage(AsyncWebServerRequest *request) {
    String html = FPSTR(UPLOAD_HTML);
    String title = _deviceInfo && _deviceInfo->app ? _deviceInfo->app : "";
    if (_deviceInfo && _deviceInfo->version) {
        title += " ";
        title += _deviceInfo->version;
    }
    html.replace("%APP_TITLE%", title);
    request->send(200, "text/html", html);
}


void WebserverManager::_sendWifiPage(AsyncWebServerRequest *request) {
    String html = FPSTR(WIFI_HTML);
    String title = _deviceInfo && _deviceInfo->app ? _deviceInfo->app : "";
    if (_deviceInfo && _deviceInfo->version) {
        title += " ";
        title += _deviceInfo->version;
    }
    html.replace("%APP_TITLE%", title);
    request->send(200, "text/html", html);
}

void WebserverManager::_handleWifiConnect(AsyncWebServerRequest *request)
{
    if (_wifiManager == nullptr) {
        request->send(400, "application/json", "{\"error\": \"WiFi management not enabled\"}");
        return;
    }

    String ssid = "";
    String password = "";

    if (request->hasParam("ssid", true)) {
        ssid = request->getParam("ssid", true)->value();
    }
    if (request->hasParam("password", true)) {
        password = request->getParam("password", true)->value();
    }
    
    ssid.trim();
    password.trim();

    if (ssid.length() == 0 || password.length() == 0) {
        request->send(400, "text/plain", "Invalid SSID or Password");
        return;
    }

    SC_LOGD(SERVER_TAG, "Received Wi-Fi credentials");

    if (_wifiManager->isManaged()) {
        // WifiManager's loop() is actively pumped; let it connect asynchronously and
        // self-heal (revert to saved credentials) on failure, as usual.
        request->send(200, "text/plain", "Connecting to Wi-Fi...");
        _wifiManager->tryNewCredentials(ssid, password);
    } else {
        // Nobody is driving WifiManager's loop() (handleWifi is off), so there's no async
        // state machine to fall back on: verify synchronously before responding, and only
        // save to NVS if it actually connects.
        bool connected = _wifiManager->tryAndSaveCredentials(ssid, password);
        request->send(200, "text/plain", connected
            ? "Connected and credentials saved. Rebooting..."
            : "Could not connect with those credentials; nothing was saved.");
        if (connected) {
            // Same reasoning as the managed path in WifiManager::_wifiConnected(): reboot into a
            // clean state with the new credentials already in NVS, rather than continuing this
            // run. Response is sent above first so the client actually sees the confirmation.
            delay(300);
            System::reboot(System::RebootReason::Software);
        }
    }
}


void WebserverManager::loop()
{
  if (!_started) _tryBeginServer();

  // Reboot after a successful /sc/upload, half a second after the reply went out.
  if (_otaRebootPending && millis() - _otaRebootAt >= 500) {
    _otaRebootPending = false;
    if (_reboot) _reboot(System::RebootReason::Ota);
    else         System::reboot(System::RebootReason::Ota);
  }

  // Forget WiFi (/sc/wifi/forget), half a second after the reply went out.
  if (_forgetWifiPending && millis() - _forgetWifiAt >= 500) {
    _forgetWifiPending = false;
    if (_wifiManager) _wifiManager->forgetCredentials();
    if (_reboot) _reboot(System::RebootReason::Cmd);
    else         System::reboot(System::RebootReason::Cmd);
  }
}
