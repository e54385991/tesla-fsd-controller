#!/usr/bin/env python3
"""Run Wi-Fi bridge state-machine & policy regression tests without hardware.

Compiles production functions extracted from include/mod_wifi_bridge.h against
a minimal host stub (with ASan + UBSan) to verify:
  * 12 s connect/DHCP timeout does not abort in-flight handshakes at 3 s
  * STA_DISCONNECTED events end attempts immediately and classify transient vs
    non-transient reasons (2 s fast same-SSID channel-hint retry vs backoff)
  * Async scan running pauses reconnect attempts
  * AP clients connected enforce >= 60 s backoff after failure
  * wifiBridgeRemoveNetwork keeps preferredIndex/activeIndex/nextTryIndex coherent
  * First boot and a reboot with saved DNS settings publish the AP policy inputs
  * FSD mock defaults to disabled and Wi-Fi bridge sets autoReconnect(false)

Run: python3 tests/run_wifi_bridge_checks.py
"""
from __future__ import annotations

import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
BRIDGE_SRC = (ROOT / "include/mod_wifi_bridge.h").read_text()
MAIN_SRC = (ROOT / "src/main.cpp").read_text()
FSD_SRC = (ROOT / "src/fsd_mock.cpp").read_text()
CLIENT_CFG_SRC = (ROOT / "src/client_config.cpp").read_text()


def extract_function(source: str, signature: str) -> str:
    start = source.index(signature)
    brace = source.index("{", start)
    depth = 1
    end = brace + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


def check_static_contracts() -> None:
    assert "WiFi.useStaticBuffers(true);" in MAIN_SRC, "Bridge must preserve sdkconfig STATIC_RX_BUFFER_NUM"
    assert "esp_task_wdt_reconfigure(" in MAIN_SRC, "IDF 5.x must reconfigure pre-initialized TWDT to 30s"
    assert "WiFi.setAutoReconnect(false);" in MAIN_SRC, "Bridge must disable Arduino autoReconnect"
    assert "esp_wifi_set_inactive_time(WIFI_IF_STA, 12);" in MAIN_SRC
    assert "wifiBridgeRegisterEvents();" in MAIN_SRC
    assert "wifiBridgeConfigureApIpAndDns();" in MAIN_SRC
    assert "client_config::serviceListeners();" in MAIN_SRC
    assert "uint8_t enabled = 0;" in FSD_SRC, "FSD mock Settings::enabled must default to 0"
    assert "bool enabled = false;" in FSD_SRC, "FSD mock State::enabled must default to false"
    assert "uint8_t autoOffOnHit = 0;" in FSD_SRC, "FSD mock autoOffOnHit must default to 0 (TeslaDG stays enabled)"
    assert "setListenersReady(true)" in CLIENT_CFG_SRC
    assert "setListenersReady(false)" in CLIENT_CFG_SRC
    dns_src = (ROOT / "include/mod_dns.h").read_text()
    assert "static_cast<uint32_t>(answer) != 0" in dns_src, "dnsSetFsdRedirect must reject 0.0.0.0"
    assert "vTaskDelay(pdMS_TO_TICKS(" in dns_src, "DNS waitForRequest must not busy-spin on error"
    for needle in ("dnsSetTempAllow(", "dnsClearTempAllow(", "dnsTempAllowService(",
                   "dnsTempAllowMatches(", "clampAnswerTtls("):
        assert needle in dns_src, f"mod_dns.h missing temporary allow primitive {needle}"
    assert "dnsClearTempAllow();" in FSD_SRC, "FSD hijack must cancel any api-prd temporary allow"
    assert "/api/wifi-bridge/temp-allow" in MAIN_SRC, "management API must expose the temporary allow endpoint"
    assert "dnsClearTempAllow();" in MAIN_SRC, "FSD enable must cancel the temporary allow window"

    pio = (ROOT / "platformio.ini").read_text()
    assert pio.count("-DIP_NAPT_TIMEOUT_MS_UDP=30000") == 4, "All 4 bridge envs must set 30s NAPT UDP timeout"
    assert pio.count("-DIP_NAPT_TIMEOUT_MS_TCP=600000") == 4, "All 4 bridge envs must set 10m NAPT TCP timeout"
    assert "TWAI_" not in pio, "CAN TWAI pins must be removed from platformio.ini"
    assert "[env:esp32]" not in pio and "[env:esp32s3-waveshare]" not in pio, "CAN-only envs must be removed"
    assert "DNSServer" not in MAIN_SRC and "driver/twai.h" not in MAIN_SRC and "canTask" not in MAIN_SRC
    assert "WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N" in MAIN_SRC, "SoftAP should drop legacy 802.11b"
    assert "strcmp(gDnsFilterCfg.blocklist, kTeslaMinBlockV6) == 0" in BRIDGE_SRC, "v6 blocklist must migrate to v8"
    assert "strcmp(gDnsFilterCfg.blocklist, kTeslaMinBlockV7) == 0" in BRIDGE_SRC, "v7 blocklist must migrate to v8"
    assert "strcmp(gDnsFilterCfg.allowlist, kTeslaMinAllowV8) == 0" in BRIDGE_SRC, "v8 allowlist must migrate to v10"
    assert "strcmp(gDnsFilterCfg.allowlist, kTeslaMinAllowV9) == 0" in BRIDGE_SRC, "v9 allowlist must migrate to v10"
    assert "kTeslaMinAllowV10);" in BRIDGE_SRC, "migration must land on the v10 allowlist"

    s3_cfg = (ROOT / "sdkconfig.esp32s3-waveshare-wifi").read_text()
    for needle in (
        "CONFIG_COMPILER_OPTIMIZATION_PERF=y",
        "CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ=240",
        "CONFIG_ESP_WIFI_STATIC_RX_BUFFER_NUM=16",
        "CONFIG_ESP_WIFI_RX_BA_WIN=16",
        "CONFIG_ESP_WIFI_TX_BA_WIN=16",
        "CONFIG_ESP_WIFI_EXTRA_IRAM_OPT=y",
        "CONFIG_LWIP_MAX_SOCKETS=24",
        "CONFIG_SPIRAM=y",
        "CONFIG_SPIRAM_IGNORE_NOTFOUND=y",
        "CONFIG_LWIP_UDP_RECVMBOX_SIZE=32",
        "CONFIG_LWIP_TCPIP_RECVMBOX_SIZE=64",
        "CONFIG_LWIP_TCP_SACK_OUT=y",
        "CONFIG_LWIP_TCPIP_TASK_AFFINITY_CPU1=y",
    ):
        assert needle in s3_cfg, f"sdkconfig.esp32s3-waveshare-wifi missing {needle}"
    assert "# CONFIG_LWIP_IPV6 is not set" in s3_cfg and "CONFIG_LWIP_IPV6=y" not in s3_cfg, "IPv6 must be disabled"
    assert "CONFIG_LWIP_IPV6_FORWARD=y" not in s3_cfg, "IPv6 forwarding must stay disabled"
    for needle in (
        "CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS=y",
        "CONFIG_FREERTOS_RUN_TIME_COUNTER_TYPE_U64=y",
    ):
        assert needle in s3_cfg, f"sdkconfig.esp32s3-waveshare-wifi missing {needle}"

    esp32_cfg = (ROOT / "sdkconfig.esp32-wifi").read_text()
    assert "CONFIG_LWIP_TCPIP_TASK_AFFINITY_CPU1=y" in esp32_cfg, "esp32-wifi must pin lwIP TCPIP to Core 1"
    assert "# CONFIG_LWIP_IPV6 is not set" in esp32_cfg and "CONFIG_LWIP_IPV6=y" not in esp32_cfg, "IPv6 must be disabled"
    assert "CONFIG_LWIP_IPV6_FORWARD=y" not in esp32_cfg, "IPv6 forwarding must stay disabled"
    assert "CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS=y" in esp32_cfg, "esp32-wifi must enable runtime stats for CPU%"
    assert "CONFIG_FREERTOS_RUN_TIME_COUNTER_TYPE_U64=y" in esp32_cfg, "esp32-wifi must use U64 runtime counters"

    ui_src = (ROOT / "include/web_ui_manage.h").read_text()
    for needle in ("cpu0Val", "cpu1Val", "memPct", "memUsedPct", "heapTotal"):
        assert needle in ui_src, f"web_ui_manage.h missing {needle}"
    assert 'id="tempAllowSec"' in ui_src and 'id="tempAllowDialog"' in ui_src, \
        "management page must expose the temporary allow controls"


PREAMBLE = r'''
#include <algorithm>
#include <cassert>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

struct String : std::string {
    using std::string::string;
    String(const std::string& v) : std::string(v) {}
    bool isEmpty() const { return empty(); }
    bool equals(const char* other) const { return other && std::strcmp(c_str(), other) == 0; }
    bool equals(const String& other) const { return *this == other; }
    void trim() {
        while (!empty() && std::isspace(static_cast<unsigned char>(back()))) pop_back();
        erase(begin(), std::find_if_not(begin(), end(), [](unsigned char c) { return std::isspace(c); }));
    }
    void toCharArray(char* dest, size_t cap) const {
        size_t n = std::min(size(), cap - 1);
        std::memcpy(dest, c_str(), n);
        dest[n] = '\0';
    }
};

enum wl_status_t { WL_IDLE_STATUS = 0, WL_NO_SSID_AVAIL = 1, WL_CONNECTED = 3, WL_CONNECT_FAILED = 4, WL_CONNECTION_LOST = 5, WL_DISCONNECTED = 6 };
enum { WIFI_SCAN_RUNNING = -1, WIFI_SCAN_FAILED = -2 };
#define ESP_IDF_VERSION_MAJOR 6
enum {
    WIFI_REASON_AUTH_EXPIRE = 2,
    WIFI_REASON_DISASSOC_DUE_TO_INACTIVITY = 4,
    WIFI_REASON_ASSOC_LEAVE = 8,
    WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT = 15,
    WIFI_REASON_GROUP_KEY_UPDATE_TIMEOUT = 16,
    WIFI_REASON_STA_LEAVING = 36,
    WIFI_REASON_BEACON_TIMEOUT = 200,
    WIFI_REASON_NO_AP_FOUND = 201,
    WIFI_REASON_AUTH_FAIL = 202,
    WIFI_REASON_ASSOC_FAIL = 203,
    WIFI_REASON_HANDSHAKE_TIMEOUT = 204,
    WIFI_REASON_CONNECTION_FAIL = 205,
    WIFI_REASON_AP_TSF_RESET = 206,
    WIFI_REASON_ROAMING = 207,
    WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY = 210,
    WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD = 211,
    WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD = 212,
};
enum {
    ARDUINO_EVENT_WIFI_STA_GOT_IP = 1,
    ARDUINO_EVENT_WIFI_STA_DISCONNECTED = 2,
    ARDUINO_EVENT_WIFI_AP_STACONNECTED = 3,
    ARDUINO_EVENT_WIFI_AP_STADISCONNECTED = 4,
};
struct arduino_event_t {
    int event_id = 0;
    struct {
        struct {
            uint8_t ssid[32] = {};
            uint8_t ssid_len = 0;
            uint8_t reason = 0;
        } wifi_sta_disconnected;
    } event_info;
};
typedef enum { WIFI_SECOND_CHAN_NONE = 0 } wifi_second_chan_t;
#define ESP_OK 0
static uint8_t gFakeChannel = 6;
static int esp_wifi_get_channel(uint8_t* ch, wifi_second_chan_t* sec) {
    *ch = gFakeChannel;
    if (sec) *sec = WIFI_SECOND_CHAN_NONE;
    return ESP_OK;
}

static uint32_t gNowMs = 0;
static uint32_t millis() { return gNowMs; }
static bool gThermalProtect = false;
static bool gThermalThrottle = false;
static bool thermalProtectActive() { return gThermalProtect; }
static bool thermalThrottleActive() { return gThermalThrottle; }
static int gForceCh1Calls = 0;
void wifiBridgeForceApChannel1() { ++gForceCh1Calls; }

struct FakeDns {
    int clearCalls = 0;
    void clearCache() { ++clearCalls; }
} gDnsFilter;

struct Preferences {
    static int8_t lastPref;
    inline static std::map<std::string, bool> booleans;
    inline static std::map<std::string, String> strings;
    bool begin(const char*, bool) { return true; }
    bool getBool(const char* key, bool fallback) const {
        const auto it = booleans.find(key);
        return it == booleans.end() ? fallback : it->second;
    }
    String getString(const char* key, const char* fallback) const {
        const auto it = strings.find(key);
        return it == strings.end() ? String(fallback) : it->second;
    }
    uint8_t getUChar(const char*, uint8_t fallback) const { return fallback; }
    int8_t getChar(const char*, int8_t fallback) const { return fallback; }
    void putBool(const char* key, bool value) { booleans[key] = value; }
    void putString(const char* key, const char* value) { strings[key] = String(value); }
    void putChar(const char*, int8_t v) { lastPref = v; }
    void end() {}
};
int8_t Preferences::lastPref = -1;

struct DNSFilterConfig {
    bool enabled = false;
    char allowlist[3072] = {}, blocklist[3072] = {};
};
DNSFilterConfig gDnsFilterCfg;
std::vector<DNSFilterConfig> publishedDnsConfigs;
void dnsPublishApInternetPolicy(const DNSFilterConfig& cfg) { publishedDnsConfigs.push_back(cfg); }
void dnsIpPolicySetMode(uint8_t) {}

struct BeginCall {
    std::string ssid;
    std::string pass;
    int32_t channel;
    uint32_t atMs;
};

struct FakeWiFi {
    wl_status_t st = WL_DISCONNECTED;
    std::string curSsid;
    int16_t scanState = WIFI_SCAN_FAILED;
    uint8_t apStations = 0;
    int disconnectCalls = 0;
    int scanCalls = 0;
    bool scanAccepted = true;
    bool connectAccepted = true;
    mutable int ssidCalls = 0;
    std::vector<BeginCall> begins;
    void (*eventCb)(arduino_event_t*) = nullptr;

    struct FakeSta {
        bool begin() const { return true; }
        bool connected() const;
        bool connect(const char* ssid, const char* pass, int32_t ch);
    } STA;

    bool isConnected() const { return st == WL_CONNECTED; }
    String SSID() const { ++ssidCalls; return String(curSsid); }
    int16_t scanComplete() const { return scanState; }
    void setScanActiveMinTime(uint32_t) {}
    int16_t scanNetworks(bool, bool, bool, uint32_t, uint8_t) {
        ++scanCalls;
        scanState = scanAccepted ? WIFI_SCAN_RUNNING : WIFI_SCAN_FAILED;
        return scanState;
    }
    uint8_t softAPgetStationNum() const { return apStations; }
    void disconnect(bool = false, bool = false) {
        ++disconnectCalls;
        st = WL_DISCONNECTED;
    }
    void disconnectAsync(bool off, bool erase) { disconnect(off, erase); }
    void onEvent(void (*cb)(arduino_event_t*)) { eventCb = cb; }
} WiFi;

bool FakeWiFi::FakeSta::connected() const { return WiFi.st == WL_CONNECTED || WiFi.st == WL_IDLE_STATUS; }
bool FakeWiFi::FakeSta::connect(const char* ssid, const char* pass, int32_t ch) {
    WiFi.begins.push_back({ssid, pass ? pass : "", ch, gNowMs});
    return WiFi.connectAccepted;
}

typedef int portMUX_TYPE;
static portMUX_TYPE gWifiBridgeMux = 0;
#define portENTER_CRITICAL(x) do { (void)(x); } while (0)
#define portEXIT_CRITICAL(x) do { (void)(x); } while (0)

'''

TESTS = r'''
static void fireDisconnect(uint8_t reason, const char* ssid = nullptr) {
    arduino_event_t ev;
    ev.event_id = ARDUINO_EVENT_WIFI_STA_DISCONNECTED;
    auto& info = ev.event_info.wifi_sta_disconnected;
    info.reason = reason;
    if (ssid) {
        assert(strlen(ssid) <= sizeof(info.ssid));
        info.ssid_len = static_cast<uint8_t>(strlen(ssid));
        memcpy(info.ssid, ssid, info.ssid_len);
    }
    wifiBridgeOnEvent(&ev);
}

int main() {
    // First boot uses the default rules and persists the initialization marker.
    wifiBridgeLoadConfig();
    assert(Preferences::booleans.at("ub_init"));
    assert(publishedDnsConfigs.size() == 1);
    assert(publishedDnsConfigs.back().enabled);
    assert(std::strcmp(publishedDnsConfigs.back().allowlist, kTeslaMinAllowV10) == 0);

    Preferences::booleans["ub_dnsEn"] = false;
    Preferences::strings["ub_allow"] = "custom.example";
    gDnsFilterCfg = {};
    wifiBridgeLoadConfig();
    assert(publishedDnsConfigs.size() == 2);
    assert(!publishedDnsConfigs.back().enabled);
    assert(std::strcmp(publishedDnsConfigs.back().allowlist, "custom.example") == 0);

    Preferences::booleans["ub_dnsEn"] = true;
    Preferences::strings["ub_allow"] = "";
    gDnsFilterCfg = {};
    wifiBridgeLoadConfig();
    assert(publishedDnsConfigs.size() == 3);
    assert(publishedDnsConfigs.back().enabled && publishedDnsConfigs.back().allowlist[0] == '\0');

    std::string manyRules;
    for (int i = 0; i < 256; ++i) manyRules += "a" + std::to_string(i) + ".ex ";
    assert(wifiBridgeDnsRuleCount(manyRules.c_str()) == 256);

    // 1. Add 3 networks and test preferredIndex maintenance on removal.
    assert(wifiBridgeGetStatus().state == UpstreamState::Disabled);
    wifiBridgeSetEnabled(true);
    assert(wifiBridgeGetStatus().state == UpstreamState::NoNetworks);
    assert(wifiBridgeAddOrUpdateNetwork("HomeA", "pass1111", true, "fsd-esp32"));
    assert(wifiBridgeAddOrUpdateNetwork("PhoneB", "pass2222", true, "fsd-esp32"));
    assert(wifiBridgeAddOrUpdateNetwork("OfficeC", "pass3333", true, "fsd-esp32"));
    gWifiBridgeCfg.preferredIndex = 2;  // OfficeC
    assert(wifiBridgeRemoveNetwork("HomeA"));
    assert(gWifiBridgeCfg.networkCount == 2);
    assert(gWifiBridgeCfg.preferredIndex == 1);  // shifted to OfficeC's new index
    assert(Preferences::lastPref == 1);
    assert(wifiBridgeRemoveNetwork("OfficeC"));
    assert(gWifiBridgeCfg.preferredIndex == -1);
    assert(Preferences::lastPref == -1);

    // Re-add second network for state-machine tests: [PhoneB, BackupD].
    assert(wifiBridgeAddOrUpdateNetwork("BackupD", "pass4444", true, "fsd-esp32"));
    gWifiBridgeCfg.preferredIndex = 0;

    // 2. Applying credentials waits for the active manual scan, then tries the preferred SSID.
    gNowMs = 1000;
    serviceUpstreamWiFi();
    assert(WiFi.begins.empty());  // config saved by the management task before apply
    assert(wifiBridgeStartScan() == UpstreamScanResult::Started);
    assert(wifiBridgeStartScan() == UpstreamScanResult::AlreadyRunning);
    assert(wifiBridgeScanResult() == WIFI_SCAN_RUNNING);
    const int beforeApply = WiFi.disconnectCalls;
    wifiBridgeRequestApply();
    serviceUpstreamWiFi();
    assert(WiFi.begins.empty() && WiFi.disconnectCalls == beforeApply);
    assert(wifiBridgeGetStatus().state == UpstreamState::WaitingForScan);
    WiFi.scanState = WIFI_SCAN_FAILED;
    serviceUpstreamWiFi();
    assert(WiFi.disconnectCalls == beforeApply);  // applying from idle does not cancel STA
    assert(WiFi.begins.size() == 1);
    assert(WiFi.begins[0].ssid == "PhoneB" && WiFi.begins[0].channel == 0);
    assert(wifiBridgeGetStatus().state == UpstreamState::Connecting);
    assert(wifiBridgeStartScan() == UpstreamScanResult::Connecting);
    assert(WiFi.scanCalls == 1);

    // Reject local disconnects and delayed results from a different SSID.
    fireDisconnect(WIFI_REASON_ASSOC_LEAVE, "PhoneB");
    fireDisconnect(WIFI_REASON_STA_LEAVING);
    fireDisconnect(WIFI_REASON_AUTH_FAIL, "OfficeC");
    WiFi.st = WL_IDLE_STATUS;
    gNowMs = 4500;  // 3.5 s elapsed — previously aborted at 3 s!
    serviceUpstreamWiFi();
    assert(WiFi.begins.size() == 1);
    assert(wifiBridgeGetStatus().state == UpstreamState::ObtainingIp);
    assert(wifiBridgeGetStatus().lastFailure.kind == UpstreamFailure::None);

    gNowMs = 12999;  // 11.999 s elapsed — still waiting for DHCP
    serviceUpstreamWiFi();
    assert(WiFi.begins.size() == 1);

    // 3. An IPv4 address makes the station usable and resets failure state.
    gNowMs = 13000;
    WiFi.st = WL_CONNECTED;
    WiFi.curSsid = "PhoneB";
    gFakeChannel = 11;
    const int ssidBefore = WiFi.ssidCalls;
    serviceUpstreamWiFi();
    assert(wifiBridgeGetStatus().state == UpstreamState::Connected);
    assert(gWifiBridgeCfg.networks[0].lastChannel == 11);
    assert(gWifiBridgeCfg.consecutiveFailures == 0);
    assert(WiFi.ssidCalls == ssidBefore + 1);
    // Subsequent 10 ms ticks while connected must NOT poll WiFi.SSID() until 5 s elapses.
    gNowMs = 13010;
    serviceUpstreamWiFi();
    gNowMs = 17999;
    serviceUpstreamWiFi();
    assert(WiFi.ssidCalls == ssidBefore + 1);
    gNowMs = 18000;
    serviceUpstreamWiFi();
    assert(WiFi.ssidCalls == ssidBefore + 2);

    // 4. Transient BEACON_TIMEOUT while connected -> 2 s fast retry on SAME SSID + ch 11.
    WiFi.st = WL_DISCONNECTED;
    gNowMs = 20000;
    fireDisconnect(WIFI_REASON_BEACON_TIMEOUT, "PhoneB");
    serviceUpstreamWiFi();
    assert(gDnsFilter.clearCalls >= 1);
    assert(gWifiBridgeCfg.fastRetryPending);
    auto upstream = wifiBridgeGetStatus();
    assert(upstream.state == UpstreamState::RetryWait && upstream.retryInMs == 2000);
    assert(upstream.lastFailure.reason == WIFI_REASON_BEACON_TIMEOUT);
    assert(strcmp(upstream.retrySsid, "PhoneB") == 0);
    gNowMs = 21999;
    serviceUpstreamWiFi();
    assert(WiFi.begins.size() == 1);
    assert(wifiBridgeGetStatus().retryInMs == 1);
    gNowMs = 22000;
    serviceUpstreamWiFi();
    assert(WiFi.begins.size() == 2);
    assert(WiFi.begins[1].ssid == "PhoneB" && WiFi.begins[1].channel == 11);

    // 5. Fast retry fails with NO_AP_FOUND while AP client is attached -> clears ch hint,
    //    and after second failure enforces >= 60 s AP-client protection backoff.
    WiFi.apStations = 1;
    gNowMs = 23000;
    fireDisconnect(WIFI_REASON_NO_AP_FOUND, "PhoneB");
    serviceUpstreamWiFi();
    assert(gWifiBridgeCfg.networks[0].lastChannel == 0);
    assert(gWifiBridgeCfg.consecutiveFailures == 1);
    upstream = wifiBridgeGetStatus();
    assert(upstream.retryInMs == 3000);  // first failure
    assert(strcmp(upstream.retrySsid, "BackupD") == 0);
    assert(strcmp(upstream.lastFailure.ssid, "PhoneB") == 0);

    // Async scan running pauses retry even past deadline.
    assert(wifiBridgeStartScan() == UpstreamScanResult::Started);
    gNowMs = 30000;
    serviceUpstreamWiFi();
    assert(WiFi.begins.size() == 2);
    assert(wifiBridgeGetStatus().state == UpstreamState::WaitingForScan);
    assert(strcmp(wifiBridgeGetStatus().retrySsid, "BackupD") == 0);

    // Scan finishes -> retries BackupD; fails with AUTH_FAIL -> >= 60 s throttle with AP client.
    WiFi.scanState = WIFI_SCAN_FAILED;
    serviceUpstreamWiFi();
    assert(WiFi.begins.size() == 3);
    assert(WiFi.begins[2].ssid == "BackupD" && WiFi.begins[2].channel == 0);
    gNowMs = 31000;
    fireDisconnect(WIFI_REASON_AUTH_FAIL, "BackupD");
    serviceUpstreamWiFi();
    assert(gWifiBridgeCfg.consecutiveFailures == 2);
    assert(wifiBridgeGetStatus().retryInMs == 60000);
    assert(wifiBridgeGetStatus().lastFailure.reason == WIFI_REASON_AUTH_FAIL);

    // 6. Connect timeout (12 s) cleanly aborts a stalled DHCP attempt.
    gNowMs = 91000;
    serviceUpstreamWiFi();
    assert(WiFi.begins.size() == 4);
    assert(wifiBridgeGetStatus().state == UpstreamState::Connecting);
    assert(strcmp(wifiBridgeGetStatus().lastFailure.ssid, "BackupD") == 0);
    const int discBefore = WiFi.disconnectCalls;
    WiFi.apStations = 0;
    WiFi.st = WL_IDLE_STATUS;
    gNowMs = 91000 + UPSTREAM_CONNECT_TIMEOUT_MS;
    serviceUpstreamWiFi();
    upstream = wifiBridgeGetStatus();
    assert(upstream.state == UpstreamState::RetryWait && upstream.retryInMs == 15000);
    assert(upstream.lastFailure.kind == UpstreamFailure::DhcpTimeout && upstream.lastFailure.reason == 0);
    assert(WiFi.disconnectCalls == discBefore + 1);
    ++gNowMs;
    fireDisconnect(WIFI_REASON_ASSOC_LEAVE, "PhoneB");
    fireDisconnect(WIFI_REASON_STA_LEAVING, "PhoneB");
    fireDisconnect(WIFI_REASON_AUTH_FAIL, "PhoneB");
    serviceUpstreamWiFi();
    upstream = wifiBridgeGetStatus();
    assert(upstream.retryInMs == 14999 && gWifiBridgeCfg.consecutiveFailures == 3);
    assert(upstream.lastFailure.kind == UpstreamFailure::DhcpTimeout && upstream.disconnectCount == 3);

    // 7. Immediate driver rejection uses the real backoff, even if its deadline wraps to zero.
    WiFi.scanAccepted = false;
    assert(wifiBridgeStartScan() == UpstreamScanResult::Failed);
    WiFi.connectAccepted = false;
    gNowMs = UINT32_MAX - 2999;
    wifiBridgeRequestApply();
    serviceUpstreamWiFi();
    upstream = wifiBridgeGetStatus();
    assert(upstream.state == UpstreamState::RetryWait && upstream.retryInMs == 3000);
    assert(upstream.lastFailure.kind == UpstreamFailure::StartFailed);
    assert(gWifiBridgeCfg.nextRetryMillis == 0);
    const size_t starts = WiFi.begins.size();
    WiFi.connectAccepted = true;
    gNowMs = UINT32_MAX;
    serviceUpstreamWiFi();
    assert(WiFi.begins.size() == starts && wifiBridgeGetStatus().retryInMs == 1);
    gNowMs = 0;
    serviceUpstreamWiFi();
    assert(WiFi.begins.size() == starts + 1 && WiFi.begins.back().ssid == "BackupD");
    gNowMs = 12000;
    serviceUpstreamWiFi();
    assert(wifiBridgeGetStatus().lastFailure.kind == UpstreamFailure::ConnectTimeout);

    // 8. Thermal protection suspends an existing retry and resumes on the preferred network.
    gThermalProtect = true;
    serviceUpstreamWiFi();
    upstream = wifiBridgeGetStatus();
    assert(upstream.state == UpstreamState::ThermalPaused && upstream.retryInMs == 0 && !upstream.retrySsid[0]);
    gNowMs = 500000;
    serviceUpstreamWiFi();
    assert(WiFi.begins.size() == starts + 1);
    gThermalProtect = false;
    serviceUpstreamWiFi();
    assert(WiFi.begins.size() == starts + 2 && WiFi.begins.back().ssid == "PhoneB");
    WiFi.st = WL_CONNECTED;
    WiFi.curSsid = "PhoneB";
    serviceUpstreamWiFi();
    assert(wifiBridgeGetStatus().lastFailure.kind == UpstreamFailure::None);

    // 9. Recover IPv4 without reconnecting if DHCP returns during the grace interval.
    WiFi.st = WL_IDLE_STATUS;
    serviceUpstreamWiFi();
    assert(wifiBridgeGetStatus().lastFailure.kind == UpstreamFailure::IpLost);
    assert(wifiBridgeGetStatus().retryInMs == 2000);
    WiFi.st = WL_CONNECTED;
    ++gNowMs;
    serviceUpstreamWiFi();
    assert(wifiBridgeGetStatus().state == UpstreamState::Connected && WiFi.begins.size() == starts + 2);

    // 10. With no driver event, a lost link still retries the same SSID on its known channel.
    WiFi.st = WL_DISCONNECTED;
    serviceUpstreamWiFi();
    upstream = wifiBridgeGetStatus();
    assert(upstream.lastFailure.kind == UpstreamFailure::LinkLost && upstream.retryInMs == 2000);
    gNowMs += 2000;
    serviceUpstreamWiFi();
    assert(WiFi.begins.size() == starts + 3 && WiFi.begins.back().ssid == "PhoneB");
    assert(WiFi.begins.back().channel == gFakeChannel);
    wifiBridgeSetEnabled(false);
    wifiBridgeRequestApply();
    serviceUpstreamWiFi();
    assert(wifiBridgeGetStatus().state == UpstreamState::Disabled);
    assert(wifiBridgeGetStatus().lastFailure.kind == UpstreamFailure::None);

    // Backoff policy and status code mappings.
    assert(wifiBridgeComputeBackoffMs(0, false, false) == 3000);
    assert(wifiBridgeComputeBackoffMs(1, false, false) == 8000);
    assert(wifiBridgeComputeBackoffMs(1, true, false) == 60000);
    assert(wifiBridgeComputeBackoffMs(0, false, true) == 60000);
    assert(wifiBridgeComputeBackoffMs(99, false, false) == 300000);
    assert(strcmp(wifiBridgeDisconnectReasonText(WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD), "security_mismatch") == 0);
    assert(strcmp(wifiBridgeDisconnectReasonText(WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD), "signal_too_weak") == 0);
    assert(strcmp(wifiBridgeDisconnectReasonText(250), "other") == 0);
    assert(strcmp(wifiBridgeFailureName(UpstreamFailure::DhcpTimeout), "dhcp_timeout") == 0);
    assert(strcmp(wifiBridgeStateLabel(UpstreamState::RetryWait).name, "retry_wait") == 0);
    assert(strcmp(wifiBridgeStateLabel(UpstreamState::ObtainingIp).text, "正在获取 IP") == 0);

    // Per-core CPU% & RAM% math checks (rounding, clamping, stuck-idle guard).
    assert(sysStatsComputeUsagePct(0, 0, false) == 0.0f);
    assert(sysStatsComputeUsagePct(0, 2000000ULL, true) == 0.0f);
    assert(sysStatsComputeUsagePct(0, 2000000ULL, false) == 100.0f);
    assert(sysStatsComputeUsagePct(2000000ULL, 2000000ULL, false) == 0.0f);
    assert(sysStatsComputeUsagePct(2500000ULL, 2000000ULL, false) == 0.0f);
    assert(sysStatsComputeUsagePct(1500000ULL, 2000000ULL, false) == 25.0f);
    assert(sysStatsComputeUsagePct(1754000ULL, 2000000ULL, false) > 12.25f &&
           sysStatsComputeUsagePct(1754000ULL, 2000000ULL, false) < 12.35f);
    assert(sysStatsComputeUsagePct(1753000ULL, 2000000ULL, false) > 12.35f &&
           sysStatsComputeUsagePct(1753000ULL, 2000000ULL, false) < 12.45f);
    assert(sysStatsComputeMemPct(0, 0) == 0.0f);
    assert(sysStatsComputeMemPct(100000, 100000) == 0.0f);
    assert(sysStatsComputeMemPct(120000, 100000) == 0.0f);
    assert(sysStatsComputeMemPct(0, 100000) == 100.0f);
    assert(sysStatsComputeMemPct(25000, 100000) == 75.0f);

    std::puts("Wi-Fi bridge state machine + resource metrics: all checks passed");
    return 0;
}
'''


def sanitizer_flags(cxx: str) -> list[str]:
    with tempfile.TemporaryDirectory(prefix="san-probe-") as tmp:
        probe = Path(tmp) / "p.cpp"
        out = Path(tmp) / "p"
        probe.write_text("int main(){return 0;}\n")
        r = subprocess.run([cxx, "-fsanitize=address,undefined", str(probe), "-o", str(out)],
                           capture_output=True)
        return ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"] if r.returncode == 0 else []


def main() -> None:
    check_static_contracts()
    signatures = [
        "static inline void wifiBridgeCopyStr(",
        "static inline bool wifiBridgeIsReservedSSID(",
        "static inline void wifiBridgeClearNetwork(",
        "static inline void wifiBridgeClearAllNetworks(",
        "static inline int wifiBridgeFindNetwork(",
        "static inline bool wifiBridgeAddOrUpdateNetwork(",
        "static inline bool wifiBridgeRemoveNetwork(",
        "static inline bool wifiBridgeValidNetworkIndex(",
        "static inline bool wifiBridgeIsConnecting(",
        "static inline bool wifiBridgeIsInactive(",
        "static inline bool wifiBridgeIsTransientDisconnect(",
        "static inline const char* wifiBridgeDisconnectReasonText(",
        "static inline uint32_t wifiBridgeComputeBackoffMs(",
        "static inline void wifiBridgeOnEvent(",
        "static inline UpstreamScanResult wifiBridgeStartScan(",
        "static inline int16_t wifiBridgeScanResult(",
        "static inline void wifiBridgeServiceScan(",
        "static inline int32_t wifiBridgeTimeUntil(",
        "static inline void wifiBridgeScheduleRetry(",
        "static inline void wifiBridgeStartConnect(",
        "static inline void wifiBridgeSetEnabled(",
        "static inline void wifiBridgeRequestApply(",
        "static inline void wifiBridgeResetConnection(",
        "static inline void wifiBridgeApplyConfig(",
        "static inline void wifiBridgeServiceConnected(",
        "static inline void serviceUpstreamWiFi(",
        "static inline UpstreamStatus wifiBridgeGetStatus(",
        "static inline UpstreamStateLabel wifiBridgeStateLabel(",
        "static inline const char* wifiBridgeFailureName(",
        "static inline size_t wifiBridgeDnsRuleCount(",
    ]
    declarations = BRIDGE_SRC[BRIDGE_SRC.index("static constexpr uint32_t UPSTREAM_RETRY_THROTTLED_MS"):
                              BRIDGE_SRC.index("static bool               gNatEnabled")]
    extracted = declarations + "\n".join(extract_function(BRIDGE_SRC, s) for s in signatures)
    load_signature = "static inline void wifiBridgeLoadConfig("
    extracted += "\n" + BRIDGE_SRC[BRIDGE_SRC.index("static const char* kTeslaMinAllowV10"):
                                    BRIDGE_SRC.index(load_signature)]
    extracted += extract_function(BRIDGE_SRC, load_signature)
    sys_stats_src = (ROOT / "include/mod_sys_stats.h").read_text()
    extracted += "\n" + extract_function(sys_stats_src, "static inline float sysStatsComputeUsagePct(")
    extracted += "\n" + extract_function(sys_stats_src, "static inline float sysStatsComputeMemPct(")
    cxx = os.environ.get("CXX", "c++")
    san = sanitizer_flags(cxx)
    with tempfile.TemporaryDirectory(prefix="wifi-bridge-checks-") as tmp:
        src = Path(tmp) / "bridge.cpp"
        bin_path = Path(tmp) / "bridge"
        src.write_text(PREAMBLE + extracted + TESTS)
        subprocess.run(
            [cxx, "-std=gnu++26", "-Wall", "-Wextra", "-Werror",
             *san, str(src), "-o", str(bin_path)],
            check=True,
        )
        subprocess.run([str(bin_path)], check=True)


if __name__ == "__main__":
    main()
