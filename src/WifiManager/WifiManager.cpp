#include "WifiManager.h"
#include "../Log/Log.h"
#include "../System/System.h"

#if defined(ESP32) || defined(LIBRETUYA)
#include <lwip/dns.h>
#endif
#if defined(ESP32)
#include <lwip/tcpip.h>
#endif


#if defined(ESP32)
// Forget the DNS servers (and cached/pending lookups) the moment the station link goes down,
// so the next connection - whether WifiManager's own WiFi.begin() or arduino-esp32's built-in
// auto-reconnect, which never goes through _connectingToWifi() - starts with an empty server
// list that only that connection's DHCP lease fills in. lwIP's server list is global and DHCP
// only overwrites the slots its lease provides, so stale servers could otherwise linger.
// Done on disconnect rather than right before WiFi.begin(): by then auto-reconnect may already
// have got a lease, and WiFi.begin() with unchanged credentials returns early without a new
// DHCP, which would leave no DNS server at all. Runs on the tcpip thread, which owns the table.
static void _resetDnsOnLinkDown(arduino_event_id_t, arduino_event_info_t)
{
    tcpip_callback([](void *) {
        for (u8_t i = 0; i < DNS_MAX_SERVERS; i++) {
            dns_setserver(i, nullptr);
        }
        dns_clear_cache();
    }, nullptr);
}

// Sets lwIP's DNS server list to `list` (n entries, slots past n emptied). The write itself
// runs on the tcpip thread, which owns the list; reading it (_currentDnsServers) from the
// app task is a plain read of a few words and harmless.
static ip_addr_t s_dnsOrder[DNS_MAX_SERVERS];
static void _setDnsOrder(const IPAddress *list, int n)
{
    for (int i = 0; i < DNS_MAX_SERVERS; i++) {
        memset(&s_dnsOrder[i], 0, sizeof(s_dnsOrder[i]));
        IP_SET_TYPE_VAL(s_dnsOrder[i], IPADDR_TYPE_V4);
        ip_2_ip4(&s_dnsOrder[i])->addr = (i < n) ? (uint32_t)list[i] : 0;
    }
    tcpip_callback([](void *) {
        for (u8_t i = 0; i < DNS_MAX_SERVERS; i++) {
            dns_setserver(i, &s_dnsOrder[i]);
        }
    }, nullptr);
}

// The non-empty servers currently in use, in order. Returns how many.
static int _currentDnsServers(IPAddress *out)
{
    int n = 0;
    for (u8_t i = 0; i < DNS_MAX_SERVERS; i++) {
        const ip_addr_t *a = dns_getserver(i);
        uint32_t v4 = (a && IP_IS_V4(a)) ? ip_2_ip4(a)->addr : 0;
        if (v4) out[n++] = IPAddress(v4);
    }
    return n;
}

static void _logDnsOrder(const char *what, const IPAddress *list, int n)
{
    String s;
    for (int i = 0; i < n; i++) {
        if (i) s += ", ";
        s += list[i].toString();
    }
    SC_LOGI(WIFI_TAG, "DNS %s: %s", what, s.length() ? s.c_str() : "(none)");
}

// Gateway first, then the DHCP servers (duplicates and empty slots dropped). Seen on real
// hardware: right after a (re)connect, queries to the DHCP-provided public resolvers
// (8.8.8.8) went unanswered for ~20 s while the router's own DNS answered at once - lwIP
// spends several seconds on each silent server, so hostByName() hit its 15 s limit and the
// socket connect failed. Not done with WiFi.config(), which stops DHCP lease renewal (see
// git history); a lease renewal later just puts its own servers back in the first slots.
static void _preferGatewayDns()
{
    IPAddress cur[DNS_MAX_SERVERS];
    int n = _currentDnsServers(cur);
    IPAddress order[DNS_MAX_SERVERS];
    int m = 0;
    IPAddress gw = WiFi.gatewayIP();
    if ((uint32_t)gw != 0) order[m++] = gw;
    for (int i = 0; i < n && m < DNS_MAX_SERVERS; i++) {
        if (cur[i] != gw) order[m++] = cur[i];
    }
    _setDnsOrder(order, m);
    _logDnsOrder("order", order, m);
}
#endif


void WifiManager::rotateDnsServers()
{
#if defined(ESP32)
    IPAddress cur[DNS_MAX_SERVERS];
    int n = _currentDnsServers(cur);
    if (n < 2) {
        _logDnsOrder("lookup failed, nothing to rotate", cur, n);
        return;
    }
    IPAddress order[DNS_MAX_SERVERS];
    for (int i = 0; i < n; i++) {
        order[i] = cur[(i + 1) % n];
    }
    _setDnsOrder(order, n);
    _logDnsOrder("lookup failed, rotated to", order, n);
#endif
}


WifiManager::WifiManager(NVSManager *nvsManager, const String& ap_ssid, std::function<void()> onInternetRestored, std::function<void()> onInternetLost)
{
    _nvsManager = nvsManager;
    _ap_ssid = ap_ssid;
    _onInternetRestored = onInternetRestored;
    _onInternetLost = onInternetLost;

    _mac_address = WiFi.macAddress();
    _local_ip = WiFi.localIP().toString(); // in case already connected to wifi
    _nvsManager->getWifiCredentials(_wifi_ssid, _wifi_password);
    _boot_time = millis();
#if defined(ESP32)
    WiFi.onEvent(_resetDnsOnLinkDown, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
    WiFi.onEvent(_resetDnsOnLinkDown, ARDUINO_EVENT_WIFI_STA_LOST_IP);
#endif
}


void WifiManager::init()
{
    _managed = true;

    // check if we have credentials in NVS
    if (!_wifi_ssid.isEmpty() && !_wifi_password.isEmpty()) {
        SC_LOGI(WIFI_TAG, "WiFi credentials found in NVS.");
        // SC_LOGI(WIFI_TAG, "SSID: %s", _wifi_ssid.c_str());
        // SC_LOGI(WIFI_TAG, "Password: %s", _wifi_password.c_str());
        _connectingToWifi(_wifi_ssid, _wifi_password);
    } else {
        SC_LOGW(WIFI_TAG, "No WiFi credentials found in NVS. Please set them.");
        _initAPMode();
    }
}


void WifiManager::forgetCredentials()
{
    SC_LOGI(WIFI_TAG, "Forgetting the saved WiFi credentials.");
    _nvsManager->remove(NVS_SC_NAMESPACE, NVS_WIFI_SSID_TOKEN);
    _nvsManager->remove(NVS_SC_NAMESPACE, NVS_WIFI_PASSWORD_TOKEN);
    _wifi_ssid = "";
    _wifi_password = "";
    _pending_save = false;
    _connecting_time = 0;

    // The WiFi stack keeps its own copy in flash and would auto-connect with it on boot
    // (always on the ESP8266; on the ESP32 when persistent): erase that too.
#if defined(ESP32)
    WiFi.disconnect(true, true);   // wifioff, eraseap
#elif defined(ESP8266)
    WiFi.persistent(true);         // so disconnect() also clears the stored config
    WiFi.disconnect(true);
#else
    WiFi.disconnect(true);
#endif
}


void WifiManager::setEnabled(bool on)
{
    if (on == _enabled) return;
    _enabled = on;

    if (!on) {
        SC_LOGI(WIFI_TAG, "WiFi off.");
        bool wasConnected = (_wifi_status == WL_CONNECTED);
        _connecting_time = 0;
        _connecting_attempts = 0;
        _pending_save = false;
        if (WiFi.getMode() == CONST_MODE_AP_STA) {
            WiFi.softAPdisconnect(true);
        }
        WiFi.disconnect(true);
        // loop() is idle from here on, so the "lost" transition is recorded by hand - and so
        // that the connect after setEnabled(true) is seen as a new one.
        _wifi_status = WL_DISCONNECTED;
        if (wasConnected && _onInternetLost) {
            _onInternetLost();
        }
        return;
    }

    SC_LOGI(WIFI_TAG, "WiFi on.");
    _apStaFinal = false;
    _reconnect_backoff_stage = 0;
    _boot_time = millis();
    _ap_time = millis();
    if (_managed) {
        init();
    } else {
        // Nobody pumps loop(): just reconnect with the credentials the WiFi stack has kept.
        WiFi.mode(WIFI_STA);
#if defined(LIBRETUYA)
        WiFi.reconnect();
#else
        WiFi.begin();
#endif
    }
}


void WifiManager::loop()
{
    if (!_enabled) return;
    uint64_t now = millis();
    wl_status_t wifiStatus = WiFi.status();
    /*int wifiMode =*/ (int)WiFi.getMode();

    if ((_wifi_status != WL_CONNECTION_LOST) && // Prev status
        (_wifi_status != WL_DISCONNECTED) &&    // Prev status
        (wifiStatus == WL_CONNECTION_LOST || wifiStatus == WL_DISCONNECTED)) {

        SC_LOGI(WIFI_TAG, "WiFi connection lost or disconnected. Trying to reconnect...");
        _wifi_status = wifiStatus;
        _ap_time = now; // Reset AP time.
        if (_onInternetLost) {
            _onInternetLost();
        }
    } else if ((_wifi_status != WL_CONNECTED) &&
               (wifiStatus == WL_CONNECTED)) {
        _wifiConnected();
    }

    // Don't fight a user-initiated scan for the (single) WiFi radio: WiFi.begin()/WiFi.mode()
    // calls below would abort an in-progress WiFi.scanNetworks(), and vice versa. Defer our
    // own background reconnect activity until the scan finishes.
    if (WiFi.scanComplete() == WIFI_SCAN_RUNNING) {
        return;
    }

    // Once a connect attempt has given up at least once since the last successful connect,
    // back off between retries (30s, 60s, 120s, ... doubling up to a 30 min cap - see
    // _wifiReconnectBackoffMs()) instead of a flat 30s cadence forever - a reconnect attempt
    // disrupts anything else sharing the radio (e.g. EspxNet's ESP-NOW mode), so it shouldn't
    // repeat every 30s for the entire duration of an outage (e.g. a bad router). _reconnect_
    // backoff_stage only ever advances once _everConnected (a later drop, not first boot) -
    // it stays 0 during the not-yet-connected/AP-fallback-grace-window cadence below, which
    // is why this same call also naturally covers that case at the 30s base interval.
    // Once AP+STA fallback has been entered, it's final for this boot - don't automatically
    // retry the saved credentials underneath it. A client must submit new credentials
    // (tryNewCredentials(), via /sc/wifi/connect) or the device must be rebooted to try again.
    uint64_t retryIntervalMs = _wifiReconnectBackoffMs(_reconnect_backoff_stage);
    if (!_apStaFinal && now - _ap_time > retryIntervalMs && wifiStatus != WL_CONNECTED) { // periodic retry with saved credentials
        _ap_time = now;
        SC_LOGI(WIFI_TAG, "Retrying connection with saved credentials...");
        init(); // connect with old credentials
    }

    if (_connecting_time != 0) { // trying to connect to wifi
        if (now - _connecting_time > 1000) {
            _connecting_time = now;
            _connecting_attempts++;
            // TODO: Here toggle connection led
            SC_LOGI(WIFI_TAG, "%d...", _connecting_attempts);
            if (_connecting_attempts >= 15) {
                _connecting_time = 0;
                _connecting_attempts = 0;
                _wifi_status = WL_CONNECTION_LOST;
                if (_pending_save) {
                    // New candidate credentials didn't work; NVS was never touched, so just
                    // reload what's actually saved and retry with that instead.
                    _pending_save = false;
                    SC_LOGI(WIFI_TAG, "Could not connect with new credentials, reverting to saved ones.");
                    _nvsManager->getWifiCredentials(_wifi_ssid, _wifi_password);
                }
                if (_everConnected) {
                    // We've had a working connection before (this is a later drop, not initial
                    // setup) — keep retrying station-only, indefinitely, until the next reboot.
                    // AP+STA fallback shares the single radio with the STA scan/connect and can
                    // itself hinder reconnecting, so it's reserved for cases below where we
                    // haven't got a connection to fall back to in the first place. Back off
                    // between attempts (see the retryIntervalMs comment above) rather than
                    // retrying every 30s, so a down router doesn't keep contesting the radio with
                    // whatever else is using it (e.g. EspxNet's ESP-NOW mode) for the whole outage.
                    _reconnect_backoff_stage++;
                    uint64_t nextMs = _wifiReconnectBackoffMs(_reconnect_backoff_stage);
                    SC_LOGI(WIFI_TAG, "Lost connection after previously connecting; next retry in %llu ms, no AP fallback.", nextMs);
                    _ap_time = now; // periodic retry gate above now drives the next attempt at the tiered interval
                } else if (now - _boot_time < AP_FALLBACK_GRACE_MS) {
                    // Never connected yet this boot, but still within the post-boot grace window
                    // (e.g. the router is rebooting too after a shared power event) — keep
                    // retrying the saved credentials station-only rather than jumping to AP mode.
                    SC_LOGI(WIFI_TAG, "Still trying saved credentials (post-boot grace window)...");
                    _ap_time = now;
                } else {
                    _initAPMode();
                }
                return;
            }
        }
    }

}


void WifiManager::_connectingToWifi(String ssid, String password)
{
    _wifi_ssid = ssid;
    _wifi_password = password;
    _connecting_time = millis();
    _connecting_attempts = 0;
    // Deliberately NOT touching _wifi_status here - it must only ever be written by loop()'s
    // paired transition-detection branches (lost/connected), otherwise a status read that
    // happens to land on WL_CONNECTED before that branch runs can mask the real "just
    // reconnected" transition, so _wifiConnected()/_onInternetRestored (and, downstream,
    // SocketClient::reconnect()) never fires - leaving stopReconnect()'s MAX_ULONG reconnect
    // interval stuck until reboot.
    SC_LOGI(WIFI_TAG, "Connecting to WiFi: %s", _wifi_ssid.c_str());
    if (WiFi.getMode() != CONST_MODE_AP_STA && WiFi.getMode() != CONST_MODE_STA) {
        WiFi.mode(WIFI_STA);
    }

    // Purge lwIP's resolver cache before every connection attempt (first boot, a periodic
    // retry, or a user submitting different credentials via /sc/wifi/connect). Diagnosed after
    // switching this device to a different WiFi network mid-session reliably produced DNS
    // failures afterward: lwIP's DNS cache is keyed by hostname only, with no notion of which
    // network it was resolved on, so an entry (positive or negative) cached while on the old
    // network can keep being served - wrongly - once the interface is on a new one, until it
    // naturally expires. Clearing it here means every fresh connection starts with a clean
    // resolver, network change or not. (This is also what arduino-esp32 3.x's newer
    // NetworkManager::hostByName() does automatically on an interface IP change - this library
    // still supports the older 2.x cores that don't do it on their own, so it's done here
    // instead, once per connection attempt rather than tied to detecting the IP change itself.)
#if defined(ESP32) || defined(LIBRETUYA)
    dns_clear_cache();
#endif

    WiFi.begin(ssid.c_str(), password.c_str());
}


void WifiManager::_wifiConnected()
{
    if (WiFi.getMode() == CONST_MODE_AP_STA) {
        SC_LOGI(WIFI_TAG, "Stopping AP+STA mode...");
        WiFi.softAPdisconnect(true);
        WiFi.mode(WIFI_STA);
        _apStaFinal = false; // new credentials connected; AP+STA fallback is no longer in effect
    }
    _connecting_time = 0;     // Means connected.
    _connecting_attempts = 0; // Reset connecting attempts.
    _reconnect_backoff_stage = 0; // Reset retry backoff - a fresh drop starts its own budget.
    _everConnected = true;
    if (_pending_save) {
        _pending_save = false;
        _nvsManager->saveWifiCredentials(_wifi_ssid, _wifi_password);
        SC_LOGI(WIFI_TAG, "New WiFi credentials saved. Rebooting to apply cleanly...");
        // A live AP+STA -> STA transition mid-runtime is more fragile than just starting the
        // whole app fresh with the newly-saved credentials already in NVS (normal boot then goes
        // straight through _connectingToWifi(), no mode switch needed) - and every other piece of
        // app state (BLE, ESP-NOW, etc.) that assumed AP+STA was up gets a clean reboot too.
        delay(300); // let the log line above actually reach the serial console before rebooting
        System::reboot(System::RebootReason::Software);
        return; // unreachable, kept for clarity
    }
    SC_LOGI(WIFI_TAG, "Connected to %s! IP address: %s", _wifi_ssid.c_str(), WiFi.localIP().toString().c_str());
#if defined(ESP32)
    _preferGatewayDns();
#endif

    // Modem sleep (the default WiFi power-save mode) puts the radio into a low-power listen
    // cycle between transmissions, which can drop a UDP reply that lands while the radio is
    // asleep. Disabling it costs some power but trades away one plausible source of dropped
    // DNS replies - kept regardless of the debug block below, since it's a reasonable trade-off
    // for a device that's expected to stay reliably reachable either way.
#if defined(ESP32) || defined(LIBRETUYA)
    WiFi.setSleep(false);
#elif defined(ESP8266)
    WiFi.setSleepMode(WIFI_NONE_SLEEP);
#endif

    // Still not overriding which DNS *servers* get used - DHCP's own servers are used as-is.
    // (WiFi.config() with explicit DNS args was tried at one point and reverted: it silently
    // stopped DHCP lease renewal for the rest of the boot - see git history.) What *is* reset on
    // every fresh connection attempt is the resolver's cache state - see _connectingToWifi().

    _local_ip = WiFi.localIP().toString();
    _wifi_status = WiFi.status();
    if (_onInternetRestored) {
        _onInternetRestored();
    }
}


void WifiManager::_initAPMode()
{
    if (WiFi.getMode() == CONST_MODE_AP_STA) {
        SC_LOGI(WIFI_TAG, "Already in AP+STA mode. Skipping...");
        return;
    }
    // stop STA mode
    WiFi.disconnect(true);
    // Set WiFi to AP+STA mode
    WiFi.mode(WIFI_AP_STA);

    // if in AP_STA mode make sure in same channel
    IPAddress apIP(192, 168, 4, 1);
    IPAddress subnet(255, 255, 255, 0);
    WiFi.softAPConfig(apIP, apIP, subnet);

    // WPA2-PSK requires an 8-63 char password; anything outside that range is rejected by
    // softAP() anyway, so fall back to open rather than risk an unreachable/broken AP.
    bool usePassword = _ap_password.length() >= 8 && _ap_password.length() <= 63;
    if (usePassword) {
        SC_LOGI(WIFI_TAG, "AP ssid: %s (password-protected)", _ap_ssid.c_str());
        WiFi.softAP(_ap_ssid, _ap_password);
    } else {
        if (_ap_password.length() > 0) {
            SC_LOGW(WIFI_TAG, "AP password must be 8-63 chars; ignoring and starting an open AP.");
        }
        SC_LOGI(WIFI_TAG, "AP ssid: %s (open network)", _ap_ssid.c_str());
        WiFi.softAP(_ap_ssid); // open network - no password, so provisioning is always reachable
    }

    SC_LOGI(WIFI_TAG, "Starting AP+STA mode... IP: %s", WiFi.softAPIP().toString().c_str());

    _ap_time = millis();
    // Final for this boot: loop() will not auto-retry saved credentials while this is set (see
    // the retryIntervalMs gate above) - only new credentials or a reboot can leave AP+STA mode.
    _apStaFinal = true;
}


void WifiManager::_scanNetworks()
{
    // scan wifi
    int n = WiFi.scanNetworks();
    if (n == 0) {
        Serial.println("No networks found.");
    } else {
        Serial.printf("%d networks found:\n\n", n);

        // Store SSIDs for duplicate detection
        for (int i = 0; i < n; ++i) {
        Serial.printf("Network %d: %s | RSSI: %d | Channel: %d | BSSID: %s\n",
            i + 1,
            WiFi.SSID(i).c_str(),
            WiFi.RSSI(i),
            WiFi.channel(i),
            WiFi.BSSIDstr(i).c_str()
        );
        }

        Serial.println("\nChecking for duplicate SSIDs...");
        for (int i = 0; i < n; ++i) {
        for (int j = i + 1; j < n; ++j) {
            if (WiFi.SSID(i) == WiFi.SSID(j)) {
            Serial.printf("⚠️ Duplicate SSID found: %s (Channels %d & %d, BSSIDs %s and %s)\n",
                WiFi.SSID(i).c_str(),
                WiFi.channel(i), WiFi.channel(j),
                WiFi.BSSIDstr(i).c_str(),
                WiFi.BSSIDstr(j).c_str()
            );
            }
        }
        }
    }
}


bool WifiManager::tryAndSaveCredentials(String ssid, String password, unsigned long timeoutMs)
{
    String prevSsid = WiFi.SSID();
    String prevPassword = WiFi.psk();
    bool wasConnected = (WiFi.status() == WL_CONNECTED);

    SC_LOGI(WIFI_TAG, "Testing WiFi credentials: %s", ssid.c_str());
    if (WiFi.getMode() != CONST_MODE_AP_STA && WiFi.getMode() != CONST_MODE_STA) {
        WiFi.mode(WIFI_STA);
    }
    WiFi.begin(ssid.c_str(), password.c_str());

    unsigned long start = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - start < timeoutMs) {
        delay(250);
    }

    bool connected = (WiFi.status() == WL_CONNECTED);
    if (connected) {
        _wifi_ssid = ssid;
        _wifi_password = password;
        _nvsManager->saveWifiCredentials(ssid, password);
        SC_LOGI(WIFI_TAG, "Credentials verified and saved. IP: %s", WiFi.localIP().toString().c_str());
    } else {
        SC_LOGI(WIFI_TAG, "Could not connect with the given credentials; nothing saved.");
        if (wasConnected && prevSsid.length() > 0) {
            SC_LOGI(WIFI_TAG, "Reconnecting to previous network: %s", prevSsid.c_str());
            WiFi.begin(prevSsid.c_str(), prevPassword.c_str());
        }
    }
    return connected;
}

String WifiManager::getIP()
{
    return _local_ip;
}

String WifiManager::getMacAddress()
{
    return _mac_address;
}
