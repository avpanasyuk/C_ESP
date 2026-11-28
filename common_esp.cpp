#include <Arduino.h>
#ifdef ESP8266
#include "ESP8266WiFi.h"
#define WIFI_AUTH_OPEN AUTH_OPEN
#endif
#ifdef ESP32
#include "WiFi.h"
#include <esp_arduino_version.h>
#include <esp_wifi.h>
#endif
#include "C_General/General.hpp"
#include "C_General/Error.hpp"
#include "C_ESP/service.h"
#include "C_ARDUINO/General.h"

#if defined(ESP32) && defined(DO_OTA) && DO_OTA
// Override the Arduino-ESP32 core's weak hook so it does NOT auto-confirm a freshly-OTA'd image at
// boot. StaticWiFi_Conn confirms the image once it joins (without credentials: once the portal is
// up), and rolls it back otherwise (see StaticWiFi_Conn::ConfirmOTAImage / call_in_loop).
extern "C" bool verifyRollbackLater() { return true; }
#endif

namespace avp {
  const String &GenerateHTML(const char *html_body, uint16_t AutoRefresh_s, const char *title) {
    static String out;
    if(!out) out.reserve(200);
    out.clear();
    out += F("<!DOCTYPE html><html><head>");
    if(title != nullptr) {
      out += "<title>";
      out += title;
      out += "</title>";
    }
    if(AutoRefresh_s != 0) {
      out += F("<meta http-equiv=\"refresh\" content=\"");
      out += AutoRefresh_s;
      out += "\">";
    }
    out += "</head><body>";
    // out += avp::urlencode(html_body);
    out += html_body;
    out += "</body></html>";
#ifdef DEBUG
    // Serial.println(out);
#endif
    return out;
  } // GenerateHTML
  
#ifdef ESP32
  int16_t WiFiScanNetworks(bool async, bool show_hidden, bool passive, uint32_t max_ms_per_chan, uint8_t channel,
    const char *ssid, const uint8_t *bssid) {
#if ESP_ARDUINO_VERSION_MAJOR >= 3
    // 3.0.5+ zeroes the config itself; 3.0.1-3.0.4 still do not, but their scan bookkeeping differs
    // from the 2.x copy below, so they get the core's call as it is.
    return WiFi.scanNetworks(async, show_hidden, passive, max_ms_per_chan, channel, ssid, bssid);
#else
    // 2.x's WiFiScanClass::scanNetworks() with its wifi_scan_config_t zeroed, as arduino-esp32 #10282
    // does from 3.0.5. Uninitialised, scan_time.passive and home_chan_dwell_time hold stack bytes, and
    // both lengthen a scan: a connected all-channel scan on an ESP32-CAM took 6.3-7.6 s, 2.9 s zeroed.
    // Deriving reaches the core's protected scan state, so scanComplete(), SSID(i), ... and the core's
    // SCAN_DONE handler behave exactly as after its own call.
    struct Core : WiFiGenericClass, WiFiScanClass {
      static int16_t Scan(bool async, bool show_hidden, bool passive, uint32_t max_ms_per_chan, uint8_t channel,
        const char *ssid, const uint8_t *bssid) {
        if(getStatusBits() & WIFI_SCANNING_BIT) return WIFI_SCAN_RUNNING;
        _scanTimeout = max_ms_per_chan * 20;
        _scanAsync = async;
        WiFi.enableSTA(true);
        WiFi.scanDelete();

        wifi_scan_config_t config = {};
        config.ssid = (uint8_t *)ssid;
        config.bssid = (uint8_t *)bssid;
        config.channel = channel;
        config.show_hidden = show_hidden;
        if(passive) {
          config.scan_type = WIFI_SCAN_TYPE_PASSIVE;
          config.scan_time.passive = max_ms_per_chan;
        } else {
          config.scan_type = WIFI_SCAN_TYPE_ACTIVE;
          config.scan_time.active.min = 100;
          config.scan_time.active.max = max_ms_per_chan;
        }
        if(esp_wifi_scan_start(&config, false) == ESP_OK) {
          _scanStarted = millis();
          if(!_scanStarted) ++_scanStarted; // 0 means "no scan" to scanComplete()
          clearStatusBits(WIFI_SCAN_DONE_BIT);
          setStatusBits(WIFI_SCANNING_BIT);
          if(async) return WIFI_SCAN_RUNNING;
          if(waitStatusBits(WIFI_SCAN_DONE_BIT, 10000)) return (int16_t)_scanCount;
        }
        return WIFI_SCAN_FAILED;
      }
    };
    return Core::Scan(async, show_hidden, passive, max_ms_per_chan, channel, ssid, bssid);
#endif
  } // WiFiScanNetworks
#endif

  /**
  * resets Channel if Scan fails
  */
  bool FindTheBestAPinScan(uint8_t &BestRSSI_i, int32_t &Channel) {
    auto NumAPs = WiFi.scanComplete();
#ifndef NDEBUG
    debug_printf("Scan done: %d APs (channel was %d, mode %d)\n", int(NumAPs), int(Channel), int(WiFi.getMode()));
#endif
    if(NumAPs < 1) {
      Channel = 0; // we can not find old channel, lets check all of them
      return false;
    }
    int32_t BestRSSI = INT32_MIN; // initial lowwest possible value
    Channel = WiFi.channel(0);    // if found channels are different then in future I scan all channels
                               // 0 indicates that channels are different

    for(int i = 0; i < NumAPs; ++i) {
#ifndef NDEBUG
      uint8_t *BSSID = WiFi.BSSID(i);
      debug_printf("Found %s, RSSI:%d, BSSID: %02x:%02x:%02x:%02x:%02x:%02x\n",
        WiFi.SSID(i).c_str(), WiFi.RSSI(i), BSSID[0], BSSID[1], BSSID[2], BSSID[3], BSSID[4], BSSID[5]);
#endif
      if(Channel) Channel = Channel != WiFi.channel(i) ? 0 : WiFi.channel(i);
      if(WiFi.RSSI(i) > BestRSSI) BestRSSI = WiFi.RSSI(BestRSSI_i = i);
    }
    return true;
  } // FindTheBestAPinScan

  /// Sync scan filtered to a specific SSID; fills BSSID_out with the strongest match.
  /// Convenience wrapper around scanNetworks + FindTheBestAPinScan for projects
  /// that don't use StaticWiFi_Conn. Blocks ~2 s while scanning.
  bool FindBestAP(const char *SSID, uint8_t *BSSID_out) {
#if defined(ESP8266)
    int n = WiFi.scanNetworks(false /*async*/, false /*show_hidden*/, 0 /*channel=any*/, (uint8_t *)SSID);
#else
    int n = WiFiScanNetworks(false, false, false, 300U, 0, SSID);
#endif
    if(n < 1) { WiFi.scanDelete(); return false; }
    uint8_t bestIdx = 0;
    int32_t channel = 0;
    bool ok = FindTheBestAPinScan(bestIdx, channel);
    if(ok) {
      const uint8_t *b = WiFi.BSSID(bestIdx);
      if(b) memcpy(BSSID_out, b, 6);
      else ok = false;
    }
    WiFi.scanDelete();
    return ok;
  } // FindBestAP

  String BSSIDtoString(const uint8_t *BSSID) {
    if(!BSSID) return "00:00:00:00:00:00";
    return String_printf("%02x:%02x:%02x:%02x:%02x:%02x",
      BSSID[0], BSSID[1], BSSID[2], BSSID[3], BSSID[4], BSSID[5]);
  } // BSSIDtoString

  const char *DeviceName(const char *prefix) {
    static char name[32]; // prefix (<=24) + "-XXYYZZ" + NUL
    if(name[0] == '\0') {
      uint8_t mac[6];
      WiFi.macAddress(mac);
      snprintf(name, sizeof name, "%s-%02X%02X%02X", prefix, mac[3], mac[4], mac[5]);
    }
    return name;
  } // DeviceName

  const String &scan() {
    static String WiFi_Around;
    WiFi_Around.reserve(512); // reserve buffer for response to avoid dynamic memory allocation
    // Scan for WiFi networks
#ifdef ESP32
    int n = WiFiScanNetworks(false, false);
#else
    int n = WiFi.scanNetworks(false, false);
#endif
    WiFi_Around.clear();
    WiFi_Around += "<table><tr><th>SSID</th><th>RSSI</th><th>Protected</th><th>BSSID</th></tr>";
    for(int i = 0; i < n; ++i) {
      // Print SSID and RSSI for each network found
      WiFi_Around += "<tr>";
      WiFi_Around += "<td>";
      WiFi_Around += WiFi.SSID(i);
      WiFi_Around += "</td><td>";
      WiFi_Around += WiFi.RSSI(i);
      WiFi_Around += "</td><td>";
      WiFi_Around += (WiFi.encryptionType(i) == WIFI_AUTH_OPEN) ? " " : "*";
      WiFi_Around += "</td><td>";
      WiFi_Around += BSSIDtoString(WiFi.BSSID(i));
      WiFi_Around += "</td></tr>";
    }
    WiFi_Around += "</table>";
    WiFi.scanDelete();
    return WiFi_Around;
  } // scan
} // namespace avp
