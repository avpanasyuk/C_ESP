/**
 * @author Sasha
 *
 * @brief class for ESP8266 or ESP32, implements commonly used WiFi functions,
 * including OTA.
 * @details * WiFi configuration is stored in EEPROM, which is simulated in
 * flash really Module tries to connect to stored WiFi first, and go to AP mode
 * if not successful You can connect to AP WiFi network, go to 192.168.4.1 and
 * set WiFi connection (or control switch).
 */

#pragma once
#include <Arduino.h>

#if defined(ESP8266)
#include <ESP8266WiFi.h> // https://github.com/esp8266/Arduino
#include <ESP8266mDNS.h>
#define WIFI_AUTH_OPEN AUTH_OPEN
#else
#include <ESPmDNS.h>
#include <WiFi.h>
#endif

#include <LittleFS.h> // I do not want to use autoConnect, lets store SSID and password
                      // in LittleFS. you should put board_build.filesystem = littlefs in
                      // platformio.ini

inline constexpr const char *LittleFS_AUTH = "/net_auth.txt";

// Compile-time WiFi fallback credentials. Define WIFI_DEFAULT_SSID / WIFI_DEFAULT_PASS
// at build time (e.g. from a gitignored secrets.ini) to bake a default network into the
// firmware; empty here so NO credentials live in this (public) source. With an empty
// default SSID an unprovisioned device opens its /config softAP instead of connecting.
#ifndef WIFI_DEFAULT_SSID
#define WIFI_DEFAULT_SSID ""
#endif
#ifndef WIFI_DEFAULT_PASS
#define WIFI_DEFAULT_PASS ""
#endif

// Fail the build when no default SSID is baked in, unless the consumer explicitly
// opts into SoftAP-only provisioning. An empty default has repeatedly stranded
// reflashed devices in /config-SoftAP mode, unreachable over the LAN (fatal for a
// physically inaccessible module). Inject it from secrets.ini (see README), or
// build with -DWIFI_ALLOW_EMPTY_DEFAULT when every unit is hand-provisioned via /config.
#ifndef WIFI_ALLOW_EMPTY_DEFAULT
static_assert(sizeof(WIFI_DEFAULT_SSID) > 1,
              "WIFI_DEFAULT_SSID is empty: a device with no stored LittleFS creds will come up "
              "SoftAP-only and may be unreachable. Inject WIFI_DEFAULT_SSID/PASS from a gitignored "
              "secrets.ini (see C_ESP README), or build with -DWIFI_ALLOW_EMPTY_DEFAULT to intend it.");
#endif

#if defined(DO_OTA) && DO_OTA
#include <ArduinoOTA.h>
#if defined(ESP32)
#include <esp_ota_ops.h> // OTA image rollback (confirm-or-revert); ESP32 bootloader only
#endif
#endif

#if defined(ESP8266)
#define WIFI_MODE_STA WIFI_STA
#define WIFI_MODE_AP WIFI_AP
#endif

#ifndef NAME
#define NAME "DefineNAME"
#endif

#include <Arduino.h>
#include "C_ARDUINO/General.h"
#include "C_General/Error.hpp"
#include "C_General/millis_micros.hpp"
#include "C_General/MyTime.hpp"
#include "fast_gpio.hpp"
#include "hw_timer.hpp" // I have to run Blinken from hardware interrupt, as loop() runs after everything
// is set already
#include "service.h"

namespace avp {
  struct StaticWiFi_Conn {
    static inline volatile enum class Status_t {
      BEFORE_BEGIN,
      IDLE,
      TRYING_TO_CONNECT,
      AP_MODE,
      SCANNING,
      CONNECTED
    } ConnStatus = Status_t::BEFORE_BEGIN; // static so it can be reached from an interrupt

    typedef void (*status_indication_func_t)(); ///< should be declared IRAM_ATTR
                                                // static void IRAM_ATTR idle() {};

    // LED pin used by Blinken(). Set before passing &Blinken as status_indication_func_.
    // Runtime parameter (not template) so the IRAM_ATTR actually sticks — GCC doesn't
    // reliably place template instantiations in the .iram0.text section.
    static inline uint8_t LED_pin =
#ifdef LED_BUILTIN
      LED_BUILTIN;
#else
      0xFF;
#endif
    /// Level that lights LED_pin; Blinken drives the opposite one for "off". Set it before begin()
    /// starts Blinken's timer: the ISR reads it as a plain bool.
    static inline bool LED_OnLevel = LOW;

#ifdef ESP32
    /// WiFi TX power as a wifi_power_t value (0.25 dBm units), applied after every WiFi.mode()
    /// because a mode change resets it; negative leaves the driver default. Set before begin().
    /// Some boards need it: the ESP32-C3 SuperMini's chip antenna fails to associate at 19.5 dBm.
    static inline int8_t TxPower_qdBm = -1;
#endif
    /// With credentials, how often the station retries beside the softAP. Each retry is seconds of
    /// scanning, so a device that must keep the radio quiet for whole minutes (a time-code
    /// transmitter) sets it longer. Set before begin(). On OTA probation the retry runs at most
    /// every STA_RetryProbation_ms regardless, so the image can still join within the window.
    static inline uint32_t STA_Retry_ms = 30UL * 1000;
    static inline constexpr uint32_t STA_RetryProbation_ms = 30UL * 1000;

    /**
     * @brief I have tried to make it a template on LEB_BUILTIN, but templates do not implement IRAM_ATTR 
     * attribute which caused crashes when Blinken was called from ISR
     * 
     */
    static void IRAM_ATTR Blinken() { // should be run once in 200 ms or so
      static int Counter = 0;
#ifdef SOC_GPIO_PIN_COUNT
      // No GPIO behind it: 0xFF, or an RGB LED_BUILTIN (the core encodes it as SOC_GPIO_PIN_COUNT + pin).
      if(LED_pin >= SOC_GPIO_PIN_COUNT) return;
#endif

      switch(ConnStatus) {
      case Status_t::BEFORE_BEGIN:
      case Status_t::IDLE:
        avp::WritePin(LED_pin, !LED_OnLevel); // LED off
        break;
      case Status_t::TRYING_TO_CONNECT:
        if(++Counter > 1) {
          Counter = 0;
          avp::TogglePin(LED_pin);
        }
        break;
      case Status_t::AP_MODE:
        if(++Counter > 4) {
          Counter = 0;
          avp::TogglePin(LED_pin);
        }
        break;
      case Status_t::SCANNING:
        if(++Counter > 8) {
          Counter = 0;
          avp::TogglePin(LED_pin);
        }
        break;
      case Status_t::CONNECTED:
        avp::WritePin(LED_pin, LED_OnLevel); // LED on
        break;
      } // switch (Stat)
    } // Blinken

    struct Options_t {
      const char *Name;                                 ///< name of the device as seen by DNS
      const char *default_ssid;                         ///< default ssid to connect to if stored
                                                        // configuration failed
      const char *default_pass;                         ///< default password to connect to if stored
                                                        // configuration failed
      status_indication_func_t status_indication_func_; ///< function which will be
                                                        // called every 100 ms with
                                                        // connection status
    };

    static const Options_t &DefaultOpts() {
      static Options_t Opts{NAME, WIFI_DEFAULT_SSID, WIFI_DEFAULT_PASS, Blinken};
      return Opts;
    } // Default

    static inline bool OTA_IsInProgress;
    static inline uint32_t OTA_LastActivity_ms;            ///< millis() of last OTA start/progress, for the stall watchdog
    static constexpr uint32_t OTA_StallTimeout_ms = 30000; ///< no OTA progress for this long => assume the upload died
#if defined(DO_OTA) && DO_OTA
#ifdef ESP32
    static inline wifi_ps_type_t SleepBeforeOTA = WIFI_PS_MIN_MODEM;
    static void RestoreSleepAfterOTA() { WiFi.setSleep(SleepBeforeOTA); }
#else
    static inline WiFiSleepType_t SleepBeforeOTA = WIFI_MODEM_SLEEP;
    static void RestoreSleepAfterOTA() { WiFi.setSleepMode(SleepBeforeOTA); }
#endif
#endif

#if defined(DO_OTA) && DO_OTA && defined(ESP32)
    static inline bool RollbackPending = false; ///< running image is PENDING_VERIFY: confirm once recoverable, else revert
    static constexpr uint32_t OTA_ConfirmTimeout_ms = 5UL * 60 * 1000; ///< confirm within this of boot, else roll back

    /// Cancel a pending OTA rollback. Called once a freshly-flashed image joins (gets a lease), or,
    /// without credentials, once the portal opens. An image that does neither within
    /// OTA_ConfirmTimeout_ms, or crashes first, is rolled back.
    static void ConfirmOTAImage() {
      if(RollbackPending) {
        esp_ota_mark_app_valid_cancel_rollback();
        RollbackPending = false;
        debug_puts("OTA image confirmed valid (rollback cancelled)\n");
      }
    } // ConfirmOTAImage
    static bool OnOTAProbation() { return RollbackPending; }
#else
    static constexpr bool OnOTAProbation() { return false; }
#endif

    static constexpr uint8_t STR_SIZE = 32;          ///< ssid and password string sizes
    static constexpr int32_t MinRSSIdiffToJump = 20; // dB

  protected:
    static inline uint32_t ScanStart_ms;
    /// A real scan takes ~2.9 s (ESP32) / 2-4 s (ESP8266); one still running after this is wedged.
    static constexpr uint32_t ScanBudget_ms = 30UL * 1000;
    static inline IPAddress ip;
    static inline const char *Name;
    static inline String ssid, pass;
    static inline status_indication_func_t status_indication_func;
    static inline avp::TimePeriod1<10UL * 1000, millis> ConnectionTO;           // 10 seconds
    static inline avp::TimePeriod1<10UL * 60 * 1000, millis> AP_MODE_ACTIVE_TO; // cap on a softAP client deferring the retry
    static inline uint32_t STA_RetryAt_ms;                                      // with credentials: next STA retry
    static inline avp::TimePeriod1<10UL * 60 * 1000, millis> RescanTO;          // time to rescan AP, maybe we can get new connection
    static inline int32_t Channel = 0;

    static bool AVP_RAM_ATTR status_tick() { status_indication_func(); return true; }
    static inline avp::HW_Timer_ms<>::Timer_t *pTimer = nullptr;

  public:
    /**
     * @brief there is static class, no contructor. begin() initializes the WiFI connection
     *
     * @param Name_ c_str name as seen by DNS
     * @param status_indication_func_ function which will be called by the class
     * when commection status changes
     * @param default_ssid if stored configuration failed to connect try this one
     * @param default_pass if stored configuration failed to connect try this one
     */
    static void begin(const char *Name_, const char *default_ssid, const char *default_pass,
      status_indication_func_t status_indication_func_) {
      if(ConnStatus != Status_t::BEFORE_BEGIN) return; // make sure we run begin once only

      ConnStatus = Status_t::IDLE;
      OTA_IsInProgress = false;
      Name = Name_;
      ssid = default_ssid;
      pass = default_pass;
      status_indication_func = status_indication_func_;

#if defined(DO_OTA) && DO_OTA && defined(ESP32)
      // If we booted a freshly-OTA'd image, the bootloader left it PENDING_VERIFY: we must confirm
      // it valid (see ConfirmOTAImage) once it joins (or, without credentials, opens the portal), or
      // it is rolled back.
      {
        const esp_partition_t *running = esp_ota_get_running_partition();
        esp_ota_img_states_t st;
        if(running && esp_ota_get_state_partition(running, &st) == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY) {
          RollbackPending = true;
          debug_puts("OTA image on probation: confirmed by a join (portal without credentials), else rolled back\n");
        }
      }
#endif

      // I have to setup Blinken here to see all connection process
      pTimer = &avp::HW_Timer_ms<>::CreateTimer(status_tick, 200, true); // can not use lambda here as 
      // it does not have IRAM_ATTR

      WiFi.persistent(false); // should be the first WiFi call
      WiFi.setAutoReconnect(false);
      WiFi.setAutoConnect(false); // do not try to connect to the last known AP, because I want to
                                  // connect to the one with the best RSSI
                                  // but if I have some stored credentials use them instead of default ones
#ifdef ESP32
      LittleFS.begin(true);
#endif
#ifdef ESP8266
      LittleFS.begin();
#endif
      if(LittleFS.exists(LittleFS_AUTH)) {
        File f = LittleFS.open(LittleFS_AUTH, "r");
        if(f) {
          ssid = f.readStringUntil('\n');
          ssid.trim();
          pass = f.readStringUntil('\n');
          pass.trim();
          debug_printf("Stored credentials for SSID: %s\n", ssid.c_str()); // never log the password
        } else debug_puts("Failed to open stored credentials file!\n");
      } else debug_puts("No stored credentials found!\n");

      if(ssid == "") open_AP();
      else {
        WiFi.setHostname(Name); // configured per-device name, consistent with MDNS/OTA/softAP below

        // Let's see what we have here
        SetMode(WIFI_STA);
        scanNetworks(false);
        if(CheckScanAndTryToConnectToBestAP(ssid.c_str(), pass.c_str())) {
          WiFi.waitForConnectResult(15000); // the core's 60 s default delays the portal
          if(WiFi.status() == WL_CONNECTED) ConfirmConnected();
          else open_AP(); // if anything went wrong open AP
        }
        // The sync scan gives up after 10 s with the scan still running, which ScanComplete() reports
        // as RUNNING; call_in_loop() has no IDLE case, so park and let the retry rescan.
        if(ConnStatus == Status_t::IDLE) open_AP();
      }
      MDNS.begin(Name);

#if defined(DO_OTA) && DO_OTA
      ArduinoOTA.setHostname(Name);

      ArduinoOTA.onStart([]() {
        debug_puts(ArduinoOTA.getCommand() == U_FLASH ? "sketch" : "fs");
        // Restored, not forced back to modem sleep, so a sketch that disabled sleep for
        // latency keeps it disabled after a failed OTA.
#ifdef ESP32
        SleepBeforeOTA = WiFi.getSleep();
        WiFi.setSleep(false); // prevents WiFi from napping
#endif
#ifdef ESP8266
        SleepBeforeOTA = WiFi.getSleepMode();
        WiFi.setSleepMode(WIFI_NONE_SLEEP);
#endif
        delay(100);
        // NB: do NOT read flash string literals (DEBUG_PUT_PLACE, __PRETTY_FUNCTION__, F("..."))
        // inside OTA callbacks — ArduinoOTA has already precached IROM and other pages may fault.
        OTA_LastActivity_ms = millis();
        OTA_IsInProgress = true;
      });
      ArduinoOTA.onEnd([]() {
        RestoreSleepAfterOTA();
        debug_puts("\nEnd");
        OTA_IsInProgress = false;
      });
      ArduinoOTA.onProgress([](unsigned int progress, unsigned int total) {
        OTA_LastActivity_ms = millis();
        debug_printf("Progress: %u%%\r", (progress / (total / 100)));
      });

      ArduinoOTA.onError([](ota_error_t error) {
        RestoreSleepAfterOTA();
        debug_printf("Error[%u]: ", error);
        if(error == OTA_AUTH_ERROR) debug_puts("Auth Failed");
        else if(error == OTA_BEGIN_ERROR) debug_puts("Begin Failed");
        else if(error == OTA_CONNECT_ERROR) debug_puts("Connect Failed");
        else if(error == OTA_RECEIVE_ERROR) debug_puts("Receive Failed");
        else if(error == OTA_END_ERROR) debug_puts("End Failed");
        OTA_IsInProgress = false;
      });
#ifdef ESP32
      // The core aborts an upload ("Receive Failed") after 4 timeouts with no data, a 4 s budget at
      // its 1 s default, which a lost segment or two waiting out lwIP's 3 s initial RTO exceeds.
      // 4 x 2.5 s = 10 s of tolerance, kept under espota's fixed 10 s wait for each reply.
      ArduinoOTA.setTimeout(2500);
#endif
      ArduinoOTA.begin();
#endif

    } // constructor

    static void begin(const Options_t &Opts = DefaultOpts()) {
      begin(Opts.Name, Opts.default_ssid, Opts.default_pass, Opts.status_indication_func_);
    } // begin

    /// WiFi.mode() followed by the configured TX power, before returning, so the scan and connect
    /// that follow already run at it.
    static void SetMode(WiFiMode_t m) {
      WiFi.mode(m);
#ifdef ESP32
      if(TxPower_qdBm >= 0) {
        // setTxPower() refuses until the *_STARTED bit is set, and only the event task sets it,
        // after mode() has returned; on AP->STA the old AP bit would pass the check too early.
        // AP_STA waits for both bits: on STA->AP_STA the STA bit is already set. On a timeout
        // waitStatusBits returns the subset of the bits already set, so only all of them is success.
        const int bits = ((m & WIFI_MODE_STA) ? STA_STARTED_BIT : 0) | ((m & WIFI_MODE_AP) ? AP_STARTED_BIT : 0);
        if((WiFi.waitStatusBits(bits, 1000) & bits) != bits || !WiFi.setTxPower(wifi_power_t(TxPower_qdBm)))
          debug_printf("TX power %d not applied (mode %d)\n", int(TxPower_qdBm), int(m));
        // Read back, logged only on a new mismatch: SetMode runs on every retry in an outage.
        else {
          static int logged = -1;
          const int got = int(WiFi.getTxPower());
          if(got != TxPower_qdBm && got != logged)
            debug_printf("TX power reads %d qdBm, set %d (mode %d)\n", got, int(TxPower_qdBm), int(m));
          logged = got == TxPower_qdBm ? -1 : got;
        }
      }
#endif
    } // SetMode

    static void scanNetworks(bool IsAsync, const char *ssid_str = ssid.c_str()) {
      ScanStart_ms = millis(); // ScanComplete()'s grace, the boot scan included
#ifdef ESP8266
      WiFi.scanNetworks(IsAsync, false, Channel, (uint8_t *)ssid_str);
#endif

#ifdef ESP32
      WiFiScanNetworks(IsAsync, false, false, 300U, Channel, ssid_str);
#endif
    } // scanNetworks

    /// WiFi.scanComplete() that waits for the radio. ESP32 core 2.x tests its own timeout
    /// (20 x 300 ms = 6 s) before the done bit (arduino-esp32 PR #8981 fixed the order in 3.x), so a
    /// scan slower than 6 s reads FAILED while it runs. An all-channel scan takes 2.84 s in STA and in
    /// AP_STA (ESP32-CAM bench, WiFiScanNetworks); this waits up to 15 s, a 5x margin that does not
    /// lean on the core's 6 s. After that the core's call reports FAILED and
    /// clears its scanning flag, so the next scan can start: a scan started while the station dropped
    /// never got its done event on the bench. DONE wins over SCANNING, as in the core: _scanDone() sets
    /// DONE before it clears SCANNING.
    static int16_t ScanComplete() {
#ifdef ESP32
      const int bits = WiFi.getStatusBits();
      if((bits & WIFI_SCANNING_BIT) && !(bits & WIFI_SCAN_DONE_BIT) && millis() - ScanStart_ms < 15000)
        return WIFI_SCAN_RUNNING;
#endif
      return WiFi.scanComplete();
    } // ScanComplete

    static void ConfirmConnected() {
      IPAddress newIP = WiFi.localIP();
      if((uint32_t)newIP == 0) {
        // WL_CONNECTED reports only L2 association; DHCP may still be in flight.
        // Stay in current state so the caller re-enters next loop iteration.
        // Critical: LEAmDNS::_joinMulticastGroups skips interfaces with no IP,
        // so calling MDNS.notifyAPChange() before DHCP completes leaves mDNS
        // silently broken until *another* AP change -- which never comes.
        return;
      }
      // Log every IP change (release + debug); same-IP roams stay silent so
      // /log shows only meaningful network events.
      bool ip_changed = (ip != newIP);
      ip = newIP;
      if(ip_changed)
        debug_printf("Connected in STA mode, IP:%s!\n", getIP().c_str());
      ConnStatus = Status_t::CONNECTED;
      RescanTO.Reset();
      if(WiFi.getMode() == WIFI_AP_STA) { // the recovery softAP is no longer needed
        WiFi.softAPdisconnect(true);
        // Judged by the mode: ESP32 core 2.x returns false on success (it compares enableAP()'s bool
        // with ESP_OK).
        const bool closed = !(WiFi.getMode() & WIFI_AP);
        SetMode(WIFI_STA); // re-applies the TX power after the mode change
        debug_printf("SoftAP close %s, STA status %d, IP %s\n", closed ? "ok" : "FAILED", (int)WiFi.status(),
          WiFi.localIP().toString().c_str());
      }
#if defined(DO_OTA) && DO_OTA && defined(ESP32)
      ConfirmOTAImage(); // back online -> a freshly-flashed image has proven itself
#endif
#if defined(ESP8266)
      // Re-publish mDNS records on every (re)connect that brought a fresh IP.
      // Fires from ALL ConfirmConnected paths -- not just TRYING_TO_CONNECT --
      // so e.g. a router reset that the chip recovers from without losing
      // WL_CONNECTED still refreshes the mDNS UDP socket.
      MDNS.notifyAPChange();
#endif
    } // ConfirmConnected

    /**
     * @brief Should be called after scanNetworks has successfully completed sync or Async.
     * Deletes scan at the end
     *
     * @param SSID
     * @param Pass
     * @retval I have called WiFi.begin() and actually trying to connect
     */
    static bool CheckScanAndTryToConnectToBestAP(const char *SSID, const char *Pass) {
      if(ScanComplete() != WIFI_SCAN_RUNNING) {
        avp::CallWhenOutOfScope _([]() {
          WiFi.scanDelete();
        });

        uint8_t BestRSSI_i;
        if(FindTheBestAPinScan(BestRSSI_i, Channel)) {
          if(WiFi.status() == WL_CONNECTED && WiFi.RSSI(BestRSSI_i) < WiFi.RSSI() + MinRSSIdiffToJump) {
            // or current RSSI is fine
            ConfirmConnected();
          } else {
            // load-bearing: scanNetworks() changed the mode without TxPower_qdBm; AP_STA keeps
            // the recovery softAP up while the station joins
            SetMode(WiFi.getMode() == WIFI_AP_STA ? WIFI_AP_STA : WIFI_STA);
            WiFi.begin(SSID, Pass, WiFi.channel(BestRSSI_i), WiFi.BSSID(BestRSSI_i));
            ConnStatus = Status_t::TRYING_TO_CONNECT;
            ConnectionTO.Reset();
            return true;
          }
        } else {
          if(WiFi.status() != WL_CONNECTED) open_AP();
          else ConfirmConnected();
        }
      }
      return false;
    } // CheckScanAndTryToConnectToBestAP

    static void open_AP() {
      // Capture the STA status we're abandoning *before* switching the radio to AP
      // mode, so /log records WHY every fallback happened (not just that it did).
      // wl_status_t, ESP8266: 0=IDLE 1=NO_SSID_AVAIL 2=SCAN_DONE 3=CONNECTED
      //   4=CONNECT_FAILED 5=CONNECTION_LOST 6=WRONG_PASSWORD 7=DISCONNECTED.
      // ESP32 (core 2.x): the same 0-5, 6=DISCONNECTED; no wrong-password code.
      // With credentials the station keeps retrying beside the softAP: an AP-only park took a
      // provisioned device off the network for 10 minutes after one failed reconnect.
      // AP_STA has one radio: a station joining on another channel moves the softAP with it. ESP32
      // announces the move with a CSA and keeps clients that follow it; ESP8266 announces nothing, so
      // its client is dropped. Inherent, not a defect.
      // A failed retry re-enters here every STA_Retry_ms; only a new status is logged, so the retries do
      // not flush the outage evidence out of /log.
      static int logged_status = -1;
      int sta_status = WiFi.status();
      bool keepSTA = ssid != "";
      bool entering = WiFi.getMode() != (keepSTA ? WIFI_AP_STA : WIFI_AP);
      if(entering) SetMode(keepSTA ? WIFI_AP_STA : WIFI_AP);
      // Unconditional: the mode bit says nothing about whether the AP is actually up. With an
      // unchanged config the ESP8266 core skips the config write but restarts the softAP DHCP server.
      bool apUp = WiFi.softAP(Name, "");
      if(!apUp) debug_puts("SoftAP start FAILED\n");
      ip = WiFi.softAPIP();
      AP_MODE_ACTIVE_TO.Reset();
      STA_RetryAt_ms = millis() + (OnOTAProbation() ? min(STA_Retry_ms, STA_RetryProbation_ms) : STA_Retry_ms);
      ConnStatus = Status_t::AP_MODE;
      if(entering || sta_status != logged_status)
        debug_printf("Waiting for connection in AP%s mode, IP:%s%s! (left STA status=%d)\n", keepSTA ? "+STA" : "",
          ip.toString().c_str(), apUp ? "" : " (softAP down)", sta_status);
      logged_status = sta_status;
#if defined(DO_OTA) && DO_OTA && defined(ESP32)
      // Only without credentials, where the portal is the device's whole job. With credentials an image
      // proves itself by joining: a softAP is no proof (at a reduced TxPower_qdBm the C3 SuperMini's
      // softAP was unreachable at 1 m), and confirming here would strand an image that cannot join.
      if(!keepSTA) ConfirmOTAImage();
#endif
    } // open_AP

    static String getIP() { return ip.toString(); }

    static const String &Greeting() {
      static String Resp;
      Resp.reserve(512);
      Resp = "Hello from <b>";
      Resp += Name;
      Resp += "</b> at IP: ";
      Resp += getIP();
      Resp += ", MAC: ";
      Resp += WiFi.macAddress();
      Resp += "<br>Flash (bytes): ";
      Resp += ESP.getFlashChipSize();
      Resp += ", Free Heap (bytes): ";
      Resp += ESP.getFreeHeap();
      if(WiFi.status() == WL_CONNECTED) {
        Resp += "<br>Connected to ";
        Resp += WiFi.SSID();
        Resp += " (BSSID: ";
        Resp += BSSIDtoString(WiFi.BSSID());
        Resp += ")";
      }
      if(WiFi.getMode() & WIFI_AP) Resp += ", (AP mode)";
      return Resp;
    } // Greeting

    static void StoreAUTH(const char *SSID, const char *Pass) {
      ssid = SSID;
      pass = Pass;

      File f = LittleFS.open(LittleFS_AUTH, "w");
      if(f) {
        f.print(SSID);
        f.print('\n');
        f.print(Pass);
        f.print('\n');
        debug_puts("Stored credentials\n");
      } else debug_puts("Failed to open stored credentials file!\n");
    } // StoreAUTH

    /// Erase the LittleFS-stored WiFi credentials so the device reverts to its
    /// compile-time default (or the /config softAP if built without one) on reboot.
    static void ForgetAUTH() {
      ssid = pass = "";
      if(LittleFS.remove(LittleFS_AUTH)) debug_puts("Erased stored credentials\n");
      else debug_puts("No stored credentials to erase\n");
    } // ForgetAUTH

    static void AsyncStartScanNetworks() {
      ConnStatus = Status_t::SCANNING;
      SetMode(WiFi.getMode() == WIFI_AP_STA ? WIFI_AP_STA : WIFI_STA); // keep a recovery softAP up while retrying
      scanNetworks(true);
    } // AsyncScanNetworks

    static void call_in_loop() {
      // this function si usual a state machine
      // OK, let's figure out what we are doing at the moment
      switch(ConnStatus) {
      case Status_t::CONNECTED: // I think I am connected
        if(WiFi.status() != WL_CONNECTED) AsyncStartScanNetworks();
        else {
          if(!OTA_IsInProgress && RescanTO.Expired()) AsyncStartScanNetworks();
        }
        break;
      case Status_t::AP_MODE:
        if(ssid.length() == 0) break; // nothing to join: the portal stays up
        // The station beside the softAP can still associate and get its lease after the park; the
        // promotion closes the softAP, so it waits out an upload through it.
        if(!OTA_IsInProgress && WiFi.status() == WL_CONNECTED && (uint32_t)WiFi.localIP() != 0) {
          ConfirmConnected();
          break;
        }
        // A scan hops channels under a softAP client, so one attached defers the retry, but only
        // up to AP_MODE_ACTIVE_TO: a phone left associated must not keep the device off the LAN.
        // An image on OTA probation never defers: only a join confirms it, within
        // OTA_ConfirmTimeout_ms. An upload through the softAP is never cut off by a scan.
        if(!OTA_IsInProgress && int32_t(millis() - STA_RetryAt_ms) >= 0 &&
          (WiFi.softAPgetStationNum() == 0 || AP_MODE_ACTIVE_TO.JustCheck() || OnOTAProbation()))
          AsyncStartScanNetworks();
        break;
      case Status_t::SCANNING:
        CheckScanAndTryToConnectToBestAP(ssid.c_str(), pass.c_str());
        if(ConnStatus == Status_t::SCANNING && millis() - ScanStart_ms > ScanBudget_ms) {
          if(WiFi.status() == WL_CONNECTED) ConfirmConnected();
          // Associated, scan finished, no lease yet: park with the portal up and retry after STA_Retry_ms; a
          // reboot would end in the same no-IP state without a softAP. On ESP8266 a scan still
          // RUNNING is wedged (scanDelete does not clear the scanning flag) and a retry would be
          // refused, so that case reboots, associated or not. On ESP32 ScanComplete() gives up at
          // 15 s and CheckScan parks, so only the park is reachable here.
          if(ConnStatus == Status_t::SCANNING && WiFi.status() == WL_CONNECTED &&
            ScanComplete() != WIFI_SCAN_RUNNING) {
            debug_puts("Associated without an IP for the scan budget\n");
            WiFi.scanDelete();
            open_AP();
          }
          if(ConnStatus == Status_t::SCANNING) {
            debug_puts("WiFi scan wedged -- rebooting to recover\n");
            delay(100);
            ESP.restart();
          }
        }
        break;
      case Status_t::TRYING_TO_CONNECT:
        switch(WiFi.status()) {
        case WL_CONNECTED:
          ConfirmConnected(); // also calls MDNS.notifyAPChange() once localIP is valid
          break;
        case WL_IDLE_STATUS:
        case WL_DISCONNECTED: // I am still trying to connect
          if(ConnectionTO.JustCheck()) open_AP();
          break;
        default: // WiFi.begin failed
          open_AP();
        }
        break;
      default:
        break;
      } // switch(ConnStatus)

#if defined(DO_OTA) && DO_OTA
      ArduinoOTA.handle();
      // Stall watchdog: ArduinoOTA does not reliably fire onError when an upload
      // dies mid-transfer (uploading host vanished, TCP wedged), so OTA_IsInProgress
      // can get stuck true -- which silently freezes any sketch that gates its work
      // on it (no sampling, no logging, web server still alive). If no OTA progress
      // for OTA_StallTimeout_ms, assume the upload is dead and reboot to recover.
      if(OTA_IsInProgress && (millis() - OTA_LastActivity_ms > OTA_StallTimeout_ms)) {
        debug_puts("OTA stalled -- rebooting to recover");
        ESP.restart();
      }
#if defined(ESP32)
      // Last-resort rollback: a freshly-flashed image not confirmed within OTA_ConfirmTimeout_ms
      // (with credentials: never joined; without: never opened the portal) reverts to last-good. A
      // router outage inside that window reverts a good image too; the old one still runs. (A
      // hang/crash is handled separately: the bootloader rolls back a PENDING_VERIFY image on reset.)
      if(RollbackPending && !OTA_IsInProgress && millis() > OTA_ConfirmTimeout_ms) { // an upload finishes first
        debug_puts("OTA image never confirmed -- rolling back to previous firmware\n");
        delay(100);
        esp_ota_mark_app_invalid_rollback_and_reboot(); // does not return on success
      }
#endif
#endif
#if defined(ESP8266)
      MDNS.update();
#endif
      // delay(1);
      yield();
    } // call_in_loop
  }; // struct StaticWiFi_Conn
} // namespace avp