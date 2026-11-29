#pragma once
// ── WiFi bridge module ────────────────────────────────────────────────────────
// Manages up to 10 saved upstream networks, auto-reconnect, round-robin
// selection, NAPT (Network Address Port Translation) between AP clients and
// STA upstream, and one-shot scan results for the web UI.
//
// Requires mod_dns.h (for dnsIpPolicyService) and mod_thermal.h (for throttle
// level — slows retry when the chip overheats) to be included before this.
//
// Ported from pudge9527/tesla-fsd-wifi-controller main.cpp.

#ifdef WIFI_BRIDGE_ENABLED

#include <Arduino.h>
#include <WiFi.h>
#include <Preferences.h>
#include <cstring>

extern "C" {
#include <esp_idf_version.h>
#if ESP_IDF_VERSION_MAJOR >= 5
#include "esp_netif.h"
#else
#include "lwip/lwip_napt.h"
#endif
#include "esp_wifi.h"
}

#include "mod_dns.h"
#include "mod_thermal.h"

// Defined in main.cpp: restart the AP on channel 1 when AP-only mode is active.
extern void wifiBridgeForceApChannel1();

static constexpr uint32_t UPSTREAM_RETRY_THROTTLED_MS = 60000;
static constexpr uint32_t UPSTREAM_CONNECT_TIMEOUT_MS = 12000;
static constexpr uint32_t UPSTREAM_FAST_RETRY_DELAY_MS = 2000;
static constexpr uint8_t  MAX_UPSTREAM_NETWORKS = 10;

// Exponential-backoff schedule for repeated upstream connect failures.
// Indexed by consecutiveFailures - 1 and clamped to the last entry.
// Keep Arduino automatic reconnection disabled so the bridge owns the delays.
// Reset to 0 on successful connect or when the user re-saves the network list.
static constexpr uint32_t kUpstreamBackoffMs[] = {
    3000, 8000, 15000, 30000, 60000, 120000, 300000
};
static constexpr uint8_t kUpstreamBackoffSteps =
    sizeof(kUpstreamBackoffMs) / sizeof(kUpstreamBackoffMs[0]);

struct SavedUpstreamNetwork {
    char    ssid[33]    = {};
    char    pass[65]    = {};
    uint8_t lastChannel = 0;  // RAM-only last connected channel hint (1..13, 0=any)
};

enum class UpstreamState : uint8_t {
    Idle, Connecting, ObtainingIp, Connected, RetryWait, ThermalPaused,
    Disabled, NoNetworks, WaitingForScan,
};

enum class UpstreamFailure : uint8_t {
    None, Disconnect, StartFailed, ConnectTimeout, DhcpTimeout, LinkLost, IpLost,
};

enum class UpstreamScan : uint8_t { Idle, Starting, Running };
enum class UpstreamScanResult : uint8_t { Started, AlreadyRunning, Connecting, Failed };

struct UpstreamFailureInfo {
    UpstreamFailure kind = UpstreamFailure::None;
    uint8_t reason = 0;
    char ssid[33] = {};
};

struct UpstreamWiFiConfig {
    bool                 enabled                = false;
    SavedUpstreamNetwork networks[MAX_UPSTREAM_NETWORKS];
    uint8_t              networkCount           = 0;
    int8_t               activeIndex            = -1;
    uint8_t              nextTryIndex           = 0;
    bool                 applyRequested         = false;
    uint32_t             connectStartMillis     = 0;
    uint32_t             nextRetryMillis        = 0;
    uint32_t             lastConnectedSyncMillis = 0;
    uint8_t              consecutiveFailures    = 0;
    int8_t               preferredIndex         = -1;  // last network that connected; tried first after apply/boot
    UpstreamState        state                  = UpstreamState::Disabled;
    UpstreamScan         scan                   = UpstreamScan::Idle;
    bool                 fastRetryPending       = false;
    bool                 pendingDisconnectEvent = false;
    uint8_t              pendingDisconnectReason = 0;
    UpstreamFailureInfo  lastFailure;
    uint32_t             connectSuccessCount    = 0;
    uint32_t             disconnectCount        = 0;
    uint32_t             apClientJoinCount      = 0;
    uint32_t             apClientLeaveCount     = 0;
};

struct UpstreamNetworkStatus {
    char ssid[33];
    bool hasPass;
};

struct UpstreamStatus {
    UpstreamState state = UpstreamState::Disabled;
    bool enabled = false;
    uint8_t networkCount = 0;
    int8_t preferredIndex = -1;
    char ssid[33] = {};
    char retrySsid[33] = {};
    uint32_t retryInMs = 0;
    UpstreamFailureInfo lastFailure;
    uint32_t connectSuccessCount = 0;
    uint32_t disconnectCount = 0;
};

struct UpstreamStateLabel {
    const char* name;
    const char* text;
};

static UpstreamWiFiConfig gWifiBridgeCfg;
static bool               gNatEnabled = false;
static DNSWhitelistServer gDnsFilter;
static DNSFilterConfig    gDnsFilterCfg;

// Shared by the Arduino loop, Wi-Fi event callback and management API.
// Keep Wi-Fi driver calls, NVS and response serialization outside the mux.
static portMUX_TYPE gWifiBridgeMux = portMUX_INITIALIZER_UNLOCKED;

// ── Internal helpers ──────────────────────────────────────────────────────────
static inline void wifiBridgeCopyStr(char* dest, size_t size, const String& value) {
    memset(dest, 0, size);
    value.toCharArray(dest, size);
}

static inline String wifiBridgeJsonEscape(const String& value) {
    String escaped;
    escaped.reserve(value.length() + 8);
    for (size_t i = 0; i < value.length(); ++i) {
        char c = value[i];
        switch (c) {
            case '\\': escaped += "\\\\"; break;
            case '"':  escaped += "\\\""; break;
            case '\n': escaped += "\\n"; break;
            case '\r': break;
            case '\t': escaped += "\\t"; break;
            default:
                escaped += (static_cast<unsigned char>(c) < 0x20) ? ' ' : c;
                break;
        }
    }
    return escaped;
}

static inline bool wifiBridgeIsReservedSSID(const String& ssid, const char* apSsid) {
    return apSsid != nullptr && ssid.equals(apSsid);
}

static inline void wifiBridgeClearNetwork(SavedUpstreamNetwork& n) {
    n = SavedUpstreamNetwork{};
}

static inline void wifiBridgeClearAllNetworks() {
    for (uint8_t i = 0; i < MAX_UPSTREAM_NETWORKS; ++i) wifiBridgeClearNetwork(gWifiBridgeCfg.networks[i]);
    gWifiBridgeCfg.networkCount = 0;
    gWifiBridgeCfg.activeIndex = -1;
    gWifiBridgeCfg.nextTryIndex = 0;
}

static inline int wifiBridgeFindNetwork(const String& ssid) {
    for (uint8_t i = 0; i < gWifiBridgeCfg.networkCount; ++i) {
        if (ssid.equals(gWifiBridgeCfg.networks[i].ssid)) return i;
    }
    return -1;
}

static inline bool wifiBridgeAddOrUpdateNetwork(const String& ssidInput, const String& passInput, bool overwritePass, const char* apSsid) {
    String ssid = ssidInput;
    ssid.trim();

    if (ssid.isEmpty() || ssid.length() > 32 || passInput.length() > 63 ||
        wifiBridgeIsReservedSSID(ssid, apSsid)) {
        return false;
    }

    bool ok = true;
    portENTER_CRITICAL(&gWifiBridgeMux);
    int index = wifiBridgeFindNetwork(ssid);
    bool isNew = index < 0;

    if (isNew) {
        if (gWifiBridgeCfg.networkCount >= MAX_UPSTREAM_NETWORKS) {
            ok = false;
        } else {
            index = gWifiBridgeCfg.networkCount++;
            wifiBridgeClearNetwork(gWifiBridgeCfg.networks[index]);
            wifiBridgeCopyStr(gWifiBridgeCfg.networks[index].ssid, sizeof(gWifiBridgeCfg.networks[index].ssid), ssid);
        }
    }

    if (ok && (isNew || overwritePass)) {
        wifiBridgeCopyStr(gWifiBridgeCfg.networks[index].pass, sizeof(gWifiBridgeCfg.networks[index].pass), passInput);
    }
    portEXIT_CRITICAL(&gWifiBridgeMux);
    return ok;
}

static inline bool wifiBridgeRemoveNetwork(const String& ssidInput) {
    String ssid = ssidInput;
    ssid.trim();

    portENTER_CRITICAL(&gWifiBridgeMux);
    int index = wifiBridgeFindNetwork(ssid);
    if (index < 0) {
        portEXIT_CRITICAL(&gWifiBridgeMux);
        return false;
    }

    for (uint8_t i = index; i + 1 < gWifiBridgeCfg.networkCount; ++i) {
        gWifiBridgeCfg.networks[i] = gWifiBridgeCfg.networks[i + 1];
    }
    if (gWifiBridgeCfg.networkCount > 0) {
        --gWifiBridgeCfg.networkCount;
        wifiBridgeClearNetwork(gWifiBridgeCfg.networks[gWifiBridgeCfg.networkCount]);
    }

    bool prefChanged = false;
    int8_t newPref = -1;
    if (gWifiBridgeCfg.networkCount == 0) {
        gWifiBridgeCfg.activeIndex = -1;
        gWifiBridgeCfg.nextTryIndex = 0;
        if (gWifiBridgeCfg.preferredIndex != -1) {
            gWifiBridgeCfg.preferredIndex = -1;
            prefChanged = true;
            newPref = -1;
        }
    } else {
        if (gWifiBridgeCfg.activeIndex == index) {
            gWifiBridgeCfg.activeIndex = -1;
        } else if (gWifiBridgeCfg.activeIndex > index) {
            --gWifiBridgeCfg.activeIndex;
        }
        if (gWifiBridgeCfg.preferredIndex == index) {
            gWifiBridgeCfg.preferredIndex = -1;
            prefChanged = true;
            newPref = -1;
        } else if (gWifiBridgeCfg.preferredIndex > index) {
            --gWifiBridgeCfg.preferredIndex;
            prefChanged = true;
            newPref = gWifiBridgeCfg.preferredIndex;
        }
        if (gWifiBridgeCfg.nextTryIndex > index) --gWifiBridgeCfg.nextTryIndex;
        if (gWifiBridgeCfg.nextTryIndex >= gWifiBridgeCfg.networkCount) {
            gWifiBridgeCfg.nextTryIndex = 0;
        }
    }
    portEXIT_CRITICAL(&gWifiBridgeMux);
    if (prefChanged) {
        Preferences p;
        if (p.begin("fsd", false)) {
            p.putChar("ub_pref", newPref);
            p.end();
        }
    }
    return true;
}

// Call with gWifiBridgeMux held.
static inline bool wifiBridgeValidNetworkIndex(int index) {
    return index >= 0 && index < gWifiBridgeCfg.networkCount;
}

static inline bool wifiBridgeIsConnecting(UpstreamState state) {
    return state == UpstreamState::Connecting || state == UpstreamState::ObtainingIp;
}

static inline bool wifiBridgeIsInactive(UpstreamState state) {
    return state == UpstreamState::Disabled || state == UpstreamState::NoNetworks;
}

static inline bool wifiBridgeIsTransientDisconnect(uint8_t reason) {
    switch (reason) {
        case WIFI_REASON_BEACON_TIMEOUT:
        case WIFI_REASON_AP_TSF_RESET:
        case WIFI_REASON_CONNECTION_FAIL:
#if defined(ESP_IDF_VERSION_MAJOR) && ESP_IDF_VERSION_MAJOR >= 6
        case WIFI_REASON_DISASSOC_DUE_TO_INACTIVITY:
#else
        case WIFI_REASON_ASSOC_EXPIRE:
#endif
        case WIFI_REASON_GROUP_KEY_UPDATE_TIMEOUT:
        case WIFI_REASON_ROAMING:
            return true;
        default:
            return false;
    }
}

static inline const char* wifiBridgeDisconnectReasonText(uint8_t reason) {
    switch (reason) {
        case 0:                                     return "none";
        case WIFI_REASON_AUTH_EXPIRE:               return "auth_expire";
#if defined(ESP_IDF_VERSION_MAJOR) && ESP_IDF_VERSION_MAJOR >= 6
        case WIFI_REASON_DISASSOC_DUE_TO_INACTIVITY:return "assoc_expire";
#else
        case WIFI_REASON_ASSOC_EXPIRE:              return "assoc_expire";
#endif
        case WIFI_REASON_ASSOC_LEAVE:               return "assoc_leave";
        case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:    return "4way_timeout";
        case WIFI_REASON_GROUP_KEY_UPDATE_TIMEOUT:  return "gtk_timeout";
        case WIFI_REASON_BEACON_TIMEOUT:            return "beacon_timeout";
        case WIFI_REASON_NO_AP_FOUND:               return "no_ap_found";
        case WIFI_REASON_AUTH_FAIL:                 return "auth_fail";
        case WIFI_REASON_ASSOC_FAIL:                return "assoc_fail";
        case WIFI_REASON_HANDSHAKE_TIMEOUT:         return "handshake_timeout";
        case WIFI_REASON_CONNECTION_FAIL:           return "connection_fail";
        case WIFI_REASON_AP_TSF_RESET:              return "ap_tsf_reset";
        case WIFI_REASON_ROAMING:                   return "roaming";
#if defined(ESP_IDF_VERSION_MAJOR) && ESP_IDF_VERSION_MAJOR >= 6
        case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
        case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
                                                    return "security_mismatch";
        case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD:
                                                    return "signal_too_weak";
#endif
        default:                                    return "other";
    }
}

static inline uint32_t wifiBridgeComputeBackoffMs(uint8_t failureIndex,
                                                  bool hasApStations,
                                                  bool thermalThrottled) {
    const uint8_t step = failureIndex < kUpstreamBackoffSteps ? failureIndex : kUpstreamBackoffSteps - 1;
    const uint32_t delayMs = kUpstreamBackoffMs[step];
    // After the second consecutive failure, limit off-channel time when the AP has clients.
    if ((thermalThrottled || (hasApStations && failureIndex > 0)) && delayMs < UPSTREAM_RETRY_THROTTLED_MS) {
        return UPSTREAM_RETRY_THROTTLED_MS;
    }
    return delayMs;
}

static inline void wifiBridgeOnEvent(arduino_event_t* ev) {
    if (!ev) return;
    portENTER_CRITICAL(&gWifiBridgeMux);
    switch (ev->event_id) {
        case ARDUINO_EVENT_WIFI_STA_DISCONNECTED: {
            const UpstreamState state = gWifiBridgeCfg.state;
            const auto& event = ev->event_info.wifi_sta_disconnected;
            const bool connecting = wifiBridgeIsConnecting(state);
            // The driver can report either code when we cancel a connection.
            const bool localLeave = state == UpstreamState::Connecting &&
                (event.reason == WIFI_REASON_ASSOC_LEAVE || event.reason == WIFI_REASON_STA_LEAVING);
            if (gWifiBridgeCfg.applyRequested || !gWifiBridgeCfg.enabled ||
                (!connecting && state != UpstreamState::Connected) ||
                localLeave || gWifiBridgeCfg.pendingDisconnectEvent) break;

            const int index = gWifiBridgeCfg.activeIndex;
            if (!wifiBridgeValidNetworkIndex(index)) break;
            const char* ssid = gWifiBridgeCfg.networks[index].ssid;
            if (event.ssid_len != 0 && (event.ssid_len != strlen(ssid) ||
                memcmp(ssid, event.ssid, event.ssid_len) != 0)) break;

            // Only the current attempt/link can report a failure. A late
            // disconnect after cancellation must leave its retry deadline alone.
            gWifiBridgeCfg.pendingDisconnectReason = event.reason;
            gWifiBridgeCfg.pendingDisconnectEvent = true;
            break;
        }
        case ARDUINO_EVENT_WIFI_AP_STACONNECTED:
            ++gWifiBridgeCfg.apClientJoinCount;
            break;
        case ARDUINO_EVENT_WIFI_AP_STADISCONNECTED:
            ++gWifiBridgeCfg.apClientLeaveCount;
            break;
        default:
            break;
    }
    portEXIT_CRITICAL(&gWifiBridgeMux);
}

static inline void wifiBridgeRegisterEvents() {
    static bool registered = false;
    if (registered) return;
    registered = true;
    WiFi.onEvent(wifiBridgeOnEvent);
}

static inline UpstreamScanResult wifiBridgeStartScan() {
    portENTER_CRITICAL(&gWifiBridgeMux);
    if (gWifiBridgeCfg.scan != UpstreamScan::Idle) {
        portEXIT_CRITICAL(&gWifiBridgeMux);
        return UpstreamScanResult::AlreadyRunning;
    }
    if (wifiBridgeIsConnecting(gWifiBridgeCfg.state)) {
        portEXIT_CRITICAL(&gWifiBridgeMux);
        return UpstreamScanResult::Connecting;
    }
    gWifiBridgeCfg.scan = UpstreamScan::Starting;
    portEXIT_CRITICAL(&gWifiBridgeMux);

    // Shorter off-channel dwell keeps the local AP responsive during the scan.
    WiFi.setScanActiveMinTime(40);
    const bool started = WiFi.scanNetworks(true, false, false, 120, 0) == WIFI_SCAN_RUNNING;
    portENTER_CRITICAL(&gWifiBridgeMux);
    gWifiBridgeCfg.scan = started ? UpstreamScan::Running : UpstreamScan::Idle;
    portEXIT_CRITICAL(&gWifiBridgeMux);
    return started ? UpstreamScanResult::Started : UpstreamScanResult::Failed;
}

static inline int16_t wifiBridgeScanResult() {
    portENTER_CRITICAL(&gWifiBridgeMux);
    const bool starting = gWifiBridgeCfg.scan == UpstreamScan::Starting;
    portEXIT_CRITICAL(&gWifiBridgeMux);
    return starting ? WIFI_SCAN_RUNNING : WiFi.scanComplete();
}

static inline void wifiBridgeServiceScan() {
    portENTER_CRITICAL(&gWifiBridgeMux);
    const bool running = gWifiBridgeCfg.scan == UpstreamScan::Running;
    portEXIT_CRITICAL(&gWifiBridgeMux);
    if (running && WiFi.scanComplete() != WIFI_SCAN_RUNNING) {
        portENTER_CRITICAL(&gWifiBridgeMux);
        gWifiBridgeCfg.scan = UpstreamScan::Idle;
        portEXIT_CRITICAL(&gWifiBridgeMux);
    }
}

static inline int32_t wifiBridgeTimeUntil(uint32_t deadline, uint32_t now) {
    return static_cast<int32_t>(deadline - now);
}

static inline void wifiBridgeScheduleRetry(uint32_t now, UpstreamFailure kind, bool retrySame = false) {
    const bool hasApClients = WiFi.softAPgetStationNum() > 0;
    const bool throttled = thermalThrottleActive();
    portENTER_CRITICAL(&gWifiBridgeMux);
    if (gWifiBridgeCfg.applyRequested || !gWifiBridgeCfg.enabled) {
        portEXIT_CRITICAL(&gWifiBridgeMux);
        return;
    }

    // Prefer a driver reason that arrived just before a locally detected failure.
    uint8_t reason = 0;
    if (gWifiBridgeCfg.pendingDisconnectEvent) {
        kind = UpstreamFailure::Disconnect;
        reason = gWifiBridgeCfg.pendingDisconnectReason;
        retrySame = gWifiBridgeCfg.state == UpstreamState::Connected &&
                    wifiBridgeIsTransientDisconnect(reason);
    }
    gWifiBridgeCfg.pendingDisconnectEvent = false;
    if (kind == UpstreamFailure::Disconnect) ++gWifiBridgeCfg.disconnectCount;

    gWifiBridgeCfg.lastFailure = {kind, reason, {}};
    const int index = gWifiBridgeCfg.activeIndex;
    if (wifiBridgeValidNetworkIndex(index)) {
        SavedUpstreamNetwork& network = gWifiBridgeCfg.networks[index];
        memcpy(gWifiBridgeCfg.lastFailure.ssid, network.ssid, sizeof(network.ssid));
        if (retrySame) gWifiBridgeCfg.nextTryIndex = static_cast<uint8_t>(index);
        else network.lastChannel = 0;
    }
    gWifiBridgeCfg.state = UpstreamState::RetryWait;
    gWifiBridgeCfg.fastRetryPending = retrySame;
    uint32_t delayMs = UPSTREAM_FAST_RETRY_DELAY_MS;
    if (!retrySame) {
        if (gWifiBridgeCfg.consecutiveFailures < kUpstreamBackoffSteps) {
            ++gWifiBridgeCfg.consecutiveFailures;
        }
        delayMs = wifiBridgeComputeBackoffMs(gWifiBridgeCfg.consecutiveFailures - 1, hasApClients, throttled);
    }
    gWifiBridgeCfg.nextRetryMillis = now + delayMs;
    portEXIT_CRITICAL(&gWifiBridgeMux);

    gDnsFilter.clearCache();
    if (kind != UpstreamFailure::IpLost) {
        // The Arduino core can retry its first failure even with autoReconnect
        // disabled. Cancel that attempt so the bridge's backoff still applies.
        WiFi.disconnectAsync(false, false);
    }
}

static inline void wifiBridgeStartConnect(uint32_t now) {
    SavedUpstreamNetwork network;
    portENTER_CRITICAL(&gWifiBridgeMux);
    if (gWifiBridgeCfg.applyRequested || !gWifiBridgeCfg.enabled ||
        gWifiBridgeCfg.networkCount == 0 || gWifiBridgeCfg.scan != UpstreamScan::Idle) {
        portEXIT_CRITICAL(&gWifiBridgeMux);
        return;
    }

    // Rotate through saved networks without an extra full-channel scan.
    const int index = wifiBridgeValidNetworkIndex(gWifiBridgeCfg.nextTryIndex) ? gWifiBridgeCfg.nextTryIndex : 0;
    network = gWifiBridgeCfg.networks[index];
    const int32_t channel = gWifiBridgeCfg.fastRetryPending && network.lastChannel <= 13 ? network.lastChannel : 0;
    gWifiBridgeCfg.activeIndex = index;
    gWifiBridgeCfg.nextTryIndex = (index + 1) % gWifiBridgeCfg.networkCount;
    gWifiBridgeCfg.state = UpstreamState::Connecting;
    gWifiBridgeCfg.fastRetryPending = false;
    gWifiBridgeCfg.connectStartMillis = now;
    portEXIT_CRITICAL(&gWifiBridgeMux);

    // The legacy WiFi.begin() returns the current status, which may still be
    // a failure from the preceding attempt. STA.connect() reports acceptance.
    if (!WiFi.STA.begin() || !WiFi.STA.connect(network.ssid, network.pass[0] ? network.pass : nullptr, channel)) {
        wifiBridgeScheduleRetry(millis(), UpstreamFailure::StartFailed);
    }
}

static inline void wifiBridgeSetEnabled(bool enabled) {
    portENTER_CRITICAL(&gWifiBridgeMux);
    gWifiBridgeCfg.enabled = enabled;
    portEXIT_CRITICAL(&gWifiBridgeMux);
}

static inline void wifiBridgeRequestApply() {
    portENTER_CRITICAL(&gWifiBridgeMux);
    gWifiBridgeCfg.applyRequested = true;
    portEXIT_CRITICAL(&gWifiBridgeMux);
}

// Call with gWifiBridgeMux held.
static inline void wifiBridgeResetConnection(UpstreamState state) {
    gWifiBridgeCfg.state = state;
    gWifiBridgeCfg.activeIndex = -1;
    gWifiBridgeCfg.nextTryIndex = wifiBridgeValidNetworkIndex(gWifiBridgeCfg.preferredIndex)
        ? static_cast<uint8_t>(gWifiBridgeCfg.preferredIndex) : 0;
    gWifiBridgeCfg.consecutiveFailures = 0;
    gWifiBridgeCfg.fastRetryPending = false;
    gWifiBridgeCfg.pendingDisconnectEvent = false;
    gWifiBridgeCfg.lastFailure = {};
}

static inline void wifiBridgeApplyConfig() {
    const bool protect = thermalProtectActive();
    portENTER_CRITICAL(&gWifiBridgeMux);
    const UpstreamState state =
        !gWifiBridgeCfg.enabled ? UpstreamState::Disabled :
        gWifiBridgeCfg.networkCount == 0 ? UpstreamState::NoNetworks :
        protect ? UpstreamState::ThermalPaused : UpstreamState::Idle;
    const bool apOnly = wifiBridgeIsInactive(state);
    if (!gWifiBridgeCfg.applyRequested ||
        (!apOnly && !protect && gWifiBridgeCfg.scan != UpstreamScan::Idle)) {
        portEXIT_CRITICAL(&gWifiBridgeMux);
        return;
    }
    gWifiBridgeCfg.applyRequested = false;
    const bool stationActive = wifiBridgeIsConnecting(gWifiBridgeCfg.state) ||
                               gWifiBridgeCfg.state == UpstreamState::Connected;
    wifiBridgeResetConnection(state);
    portEXIT_CRITICAL(&gWifiBridgeMux);

    if (stationActive || WiFi.STA.connected()) WiFi.disconnect(false, true);
    gDnsFilter.clearCache();
    if (apOnly || protect) wifiBridgeForceApChannel1();
}

static inline void wifiBridgeServiceConnected(uint32_t now) {
    portENTER_CRITICAL(&gWifiBridgeMux);
    if (gWifiBridgeCfg.applyRequested || !gWifiBridgeCfg.enabled || gWifiBridgeCfg.pendingDisconnectEvent) {
        portEXIT_CRITICAL(&gWifiBridgeMux);
        return;
    }
    if (gWifiBridgeCfg.state != UpstreamState::Connected) {
        gWifiBridgeCfg.state = UpstreamState::Connected;
        gWifiBridgeCfg.lastFailure = {};
        gWifiBridgeCfg.consecutiveFailures = 0;
        gWifiBridgeCfg.fastRetryPending = false;
        ++gWifiBridgeCfg.connectSuccessCount;
    } else if (now - gWifiBridgeCfg.lastConnectedSyncMillis < 5000u) {
        portEXIT_CRITICAL(&gWifiBridgeMux);
        return;
    }
    gWifiBridgeCfg.lastConnectedSyncMillis = now;
    portEXIT_CRITICAL(&gWifiBridgeMux);

    // Refresh the channel hint in case the upstream moved to a new channel.
    const String currentSsid = WiFi.SSID();
    uint8_t channel = 0;
    wifi_second_chan_t second = WIFI_SECOND_CHAN_NONE;
    if (esp_wifi_get_channel(&channel, &second) != ESP_OK) channel = 0;

    bool preferredChanged = false;
    portENTER_CRITICAL(&gWifiBridgeMux);
    const int index = wifiBridgeFindNetwork(currentSsid);
    if (index >= 0 && !gWifiBridgeCfg.applyRequested) {
        gWifiBridgeCfg.activeIndex = index;
        if (channel >= 1 && channel <= 13) gWifiBridgeCfg.networks[index].lastChannel = channel;
        if (gWifiBridgeCfg.preferredIndex != index) {
            gWifiBridgeCfg.preferredIndex = index;
            preferredChanged = true;
        }
    }
    portEXIT_CRITICAL(&gWifiBridgeMux);

    if (preferredChanged) {
        Preferences p;
        if (p.begin("fsd", false)) {
            p.putChar("ub_pref", static_cast<int8_t>(index));
            p.end();
        }
    }
}

static inline void serviceUpstreamWiFi() {
    wifiBridgeServiceScan();
    wifiBridgeApplyConfig();

    const bool protect = thermalProtectActive();
    portENTER_CRITICAL(&gWifiBridgeMux);
    // The management task saves changes before asking the loop to apply them.
    // Stay inactive until then so enabling the uplink starts a single attempt.
    if (gWifiBridgeCfg.applyRequested || wifiBridgeIsInactive(gWifiBridgeCfg.state) ||
        !gWifiBridgeCfg.enabled || gWifiBridgeCfg.networkCount == 0) {
        portEXIT_CRITICAL(&gWifiBridgeMux);
        return;
    }
    if (protect) {
        const bool entering = gWifiBridgeCfg.state != UpstreamState::ThermalPaused;
        if (entering) wifiBridgeResetConnection(UpstreamState::ThermalPaused);
        portEXIT_CRITICAL(&gWifiBridgeMux);
        if (entering) {
            WiFi.disconnect(false, true);
            gDnsFilter.clearCache();
        }
        return;
    }
    if (gWifiBridgeCfg.state == UpstreamState::ThermalPaused) gWifiBridgeCfg.state = UpstreamState::Idle;
    const UpstreamState state = gWifiBridgeCfg.state;
    const uint32_t connectStart = gWifiBridgeCfg.connectStartMillis;
    const uint32_t retryAt = gWifiBridgeCfg.nextRetryMillis;
    const bool disconnected = gWifiBridgeCfg.pendingDisconnectEvent;
    const bool waitingForIpRecovery = gWifiBridgeCfg.lastFailure.kind == UpstreamFailure::IpLost;
    portEXIT_CRITICAL(&gWifiBridgeMux);

    const uint32_t now = millis();
    if (disconnected) {
        wifiBridgeScheduleRetry(now, UpstreamFailure::Disconnect);
        return;
    }

    const bool connecting = wifiBridgeIsConnecting(state);
    if ((connecting || state == UpstreamState::Connected ||
         (state == UpstreamState::RetryWait && waitingForIpRecovery)) && WiFi.isConnected()) {
        wifiBridgeServiceConnected(now);
        return;
    }
    if (connecting) {
        const bool associated = WiFi.STA.connected();
        if (now - connectStart >= UPSTREAM_CONNECT_TIMEOUT_MS) {
            wifiBridgeScheduleRetry(now, associated ? UpstreamFailure::DhcpTimeout : UpstreamFailure::ConnectTimeout);
        } else if (associated != (state == UpstreamState::ObtainingIp)) {
            portENTER_CRITICAL(&gWifiBridgeMux);
            gWifiBridgeCfg.state = associated ? UpstreamState::ObtainingIp : UpstreamState::Connecting;
            portEXIT_CRITICAL(&gWifiBridgeMux);
        }
        return;
    }
    if (state == UpstreamState::Connected) {
        // The station may lose IPv4 while still associated. Give DHCP a chance
        // to recover before restarting the same SSID.
        const UpstreamFailure kind = WiFi.STA.connected() ? UpstreamFailure::IpLost : UpstreamFailure::LinkLost;
        wifiBridgeScheduleRetry(now, kind, true);
        return;
    }
    if (state != UpstreamState::RetryWait || wifiBridgeTimeUntil(retryAt, now) <= 0) {
        wifiBridgeStartConnect(now);
    }
}

static inline void syncNATState() {
    const bool shouldEnable = WiFi.isConnected();
    if (gNatEnabled == shouldEnable) return;

#if ESP_IDF_VERSION_MAJOR >= 5
    // IDF 5.x exposes NAPT through esp_netif; verify return status so a
    // transient failure retries on the next loop tick.
    esp_netif_t* apNetif = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    if (!apNetif) return;
    if (shouldEnable) {
        if (esp_netif_napt_enable(apNetif) != ESP_OK) return;
    } else {
        esp_netif_napt_disable(apNetif);
        gDnsFilter.clearCache();
    }
#else
    // Must pass address in network byte order — lwip compares netif->ip_addr.addr
    // directly (u32_t in NBO). Arduino IPAddress' uint32_t conversion already
    // returns NBO on little-endian targets.
    uint32_t apAddrNbo = static_cast<uint32_t>(WiFi.softAPIP());
    if (apAddrNbo == 0) return;
    ip_napt_enable(static_cast<u32_t>(apAddrNbo), shouldEnable ? 1 : 0);
    if (!shouldEnable) gDnsFilter.clearCache();
#endif
    gNatEnabled = shouldEnable;
}

// ── NVS persistence ───────────────────────────────────────────────────────────
// Uses the "fsd" namespace (shared with main.cpp) and its own key prefixes
// (ub_*) to avoid collision.

// Tesla 推荐方案 — 当前 (v10): 基础服务 + 百度地图 + QQ/网易云/Apple Music
// + 豆包（Doubao）相关域名 + 阿里云 NTP + QQ 音乐补充域名。
// v10 相比 v9：新增 gtimg.com / aisee.tv / lrts.me / myapp.com。
// v9 相比 v8：新增 ntp1/2/3.aliyun.com，保证车机时间同步可用。
// v7 相比 v6：把 connman.vn.cloud.tesla.cn 加回白名单首位（用户指定）；
// www.tesla.cn 仍不放行。黑名单沿用 v6（含 assistant-api.prd.cnn1）。
// 默认额外放行车机常用流媒体，避免音乐/导航因白名单过窄而不可用。
//
// ⚠️ 关于两个特殊域名：
//   • hermes-prd.vn.cloud.tesla.cn：默认不放行（无车控版更安全）。仅 Model
//     3/Y 可能需要开启；Model S/X 不开启也会请求配置，且 S/X 请勿开启。
//     管理页可勾选「hermes 远程车控」，运行时只追加 hermes-prd 到白名单
//     最后一项；hermes-stream / hermes-x2-api / signaling 仍阻断。可能
//     触发 Tesla 风控甚至封禁，请谨慎使用。
//   • api-prd.vn.cloud.tesla.cn：默认放入黑名单。车机恢复出厂设置后，如
//     QQ 音乐无法显示扫码登录 / 网易云音乐异常，可能需要先把它加入白名单
//     （同长度时白名单优先，因此可同时保留黑名单条目）。放行后 Tesla 云端
//     可能改写 FSD 配置，需自行承担该风险；音乐软件恢复后应立刻移回黑名单
//     或断开 Wi-Fi。
//
// ⚠️ 一键恢复默认通过 /api/wifi-bridge/set?dnsReset=allow|block|all 直接使用
//    本文件的 kTeslaMinAllowV10 / kTeslaMinBlockV8，前端不再维护重复的预设常量。
// v10 默认 allowlist：在 v9 基础上补齐 QQ 音乐实际使用的 4 个未被父域覆盖的
// 域名——gtimg.com（thirdparty.gtimg.com 等腾讯 CDN）、aisee.tv（全民K歌
// 音频）、lrts.me（懒人听书）、myapp.com（NS 为 qq.com，QQ 音乐 SDK 下载）。
// 其余 38 条已由 qq.com / tencentmusic.com / bdycdn.cn 父域覆盖，不重复添加。
static const char* kTeslaMinAllowV10 =
    "connman.vn.cloud.tesla.cn nav-prd-maps.tesla.cn media-server-me.tesla.cn maps-cn-prd.go.tesla.services volcengine.com volces.com volcengineapi.com volccdn.com baidu.com bdimg.com bcebos.com qq.com qlogo.cn gtimg.cn gtimg.com qpic.cn tencentmusic.com bdycdn.cn qplaycloud.y.qq.com y.gtimg.cn y.qq.com stat6.y.qq.com music-file.y.qq.com qpic.y.qq.com isure6.stream.qqmusic.qq.com isure6-stream-qqmusic.a.bdycdn.cn aisee.tv lrts.me myapp.com 163.com 126.com 126.net netease.com 163jiasu.com 163yun.com *.apple.com mzstatic.com doubao.com doubao.cn doubaoapps.com doubaocdn.com butterflyai.cn butterfly-static.cn picpic-ai.cn pixeldance.com byteimg.com bytescm.com bytednsdoc.com pstatp.com snssdk.com bytedance.com ntp1.aliyun.com ntp2.aliyun.com ntp3.aliyun.com";

// v9 默认 allowlist — 仅用于识别未自定义过的配置并迁移到 v10
static const char* kTeslaMinAllowV9 =
    "connman.vn.cloud.tesla.cn nav-prd-maps.tesla.cn media-server-me.tesla.cn maps-cn-prd.go.tesla.services volcengine.com volces.com volcengineapi.com volccdn.com baidu.com bdimg.com bcebos.com qq.com qlogo.cn gtimg.cn qpic.cn tencentmusic.com bdycdn.cn qplaycloud.y.qq.com y.gtimg.cn y.qq.com stat6.y.qq.com music-file.y.qq.com qpic.y.qq.com isure6.stream.qqmusic.qq.com isure6-stream-qqmusic.a.bdycdn.cn 163.com 126.com 126.net netease.com 163jiasu.com 163yun.com *.apple.com mzstatic.com doubao.com doubao.cn doubaoapps.com doubaocdn.com butterflyai.cn butterfly-static.cn picpic-ai.cn pixeldance.com byteimg.com bytescm.com bytednsdoc.com pstatp.com snssdk.com bytedance.com ntp1.aliyun.com ntp2.aliyun.com ntp3.aliyun.com";

// v8 默认 allowlist — 仅用于识别未自定义过的配置并迁移到 v10
static const char* kTeslaMinAllowV8 =
    "connman.vn.cloud.tesla.cn nav-prd-maps.tesla.cn media-server-me.tesla.cn maps-cn-prd.go.tesla.services volcengine.com volces.com volcengineapi.com volccdn.com baidu.com bdimg.com bcebos.com qq.com qlogo.cn gtimg.cn qpic.cn tencentmusic.com bdycdn.cn qplaycloud.y.qq.com y.gtimg.cn y.qq.com stat6.y.qq.com music-file.y.qq.com qpic.y.qq.com isure6.stream.qqmusic.qq.com isure6-stream-qqmusic.a.bdycdn.cn 163.com 126.com 126.net netease.com 163jiasu.com 163yun.com *.apple.com mzstatic.com doubao.com doubao.cn doubaoapps.com doubaocdn.com butterflyai.cn butterfly-static.cn picpic-ai.cn pixeldance.com byteimg.com bytescm.com bytednsdoc.com pstatp.com snssdk.com bytedance.com";

// v7 默认 allowlist — 仅用于识别未自定义过的配置并迁移到 v10
static const char* kTeslaMinAllowV7 =
    "connman.vn.cloud.tesla.cn nav-prd-maps.tesla.cn media-server-me.tesla.cn maps-cn-prd.go.tesla.services volcengine.com volces.com volcengineapi.com volccdn.com baidu.com bdimg.com bcebos.com qq.com qlogo.cn gtimg.cn qpic.cn tencentmusic.com bdycdn.cn 163.com 126.com 126.net netease.com 163jiasu.com 163yun.com *.apple.com mzstatic.com doubao.com doubao.cn doubaoapps.com doubaocdn.com butterflyai.cn butterfly-static.cn picpic-ai.cn pixeldance.com byteimg.com bytescm.com bytednsdoc.com pstatp.com snssdk.com bytedance.com";

// v6 默认 allowlist — 仅用于识别未自定义过的配置并迁移到 v10
static const char* kTeslaMinAllowV6 =
    "nav-prd-maps.tesla.cn media-server-me.tesla.cn maps-cn-prd.go.tesla.services volcengine.com volces.com volcengineapi.com volccdn.com baidu.com bdimg.com bcebos.com qq.com qlogo.cn gtimg.cn qpic.cn tencentmusic.com bdycdn.cn 163.com 126.com 126.net netease.com 163jiasu.com 163yun.com *.apple.com mzstatic.com doubao.com doubao.cn doubaoapps.com doubaocdn.com butterflyai.cn butterfly-static.cn picpic-ai.cn pixeldance.com byteimg.com bytescm.com bytednsdoc.com pstatp.com snssdk.com bytedance.com";

// v5 默认 allowlist — 仅用于识别未自定义过的配置并迁移到 v10
static const char* kTeslaMinAllowV5 =
    "connman.vn.cloud.tesla.cn nav-prd-maps.tesla.cn media-server-me.tesla.cn maps-cn-prd.go.tesla.services www.tesla.cn volcengine.com volces.com volcengineapi.com volccdn.com baidu.com bdimg.com bcebos.com qq.com qlogo.cn gtimg.cn qpic.cn tencentmusic.com bdycdn.cn 163.com 126.com 126.net netease.com 163jiasu.com 163yun.com *.apple.com mzstatic.com doubao.com doubao.cn doubaoapps.com doubaocdn.com butterflyai.cn butterfly-static.cn picpic-ai.cn pixeldance.com byteimg.com bytescm.com bytednsdoc.com pstatp.com snssdk.com bytedance.com";

// v4 默认 allowlist — 仅用于识别未自定义过的配置并迁移
static const char* kTeslaMinAllowV4 =
    "connman.vn.cloud.tesla.cn nav-prd-maps.tesla.cn media-server-me.tesla.cn maps-cn-prd.go.tesla.services volcengine.com volces.com volcengineapi.com volccdn.com api.map.baidu.com lc.map.baidu.com newvector.map.baidu.com route.map.baidu.com newclient.map.baidu.com tracknavi.baidu.com itsmap3.baidu.com app.navi.baidu.com mapapip0.bdimg.com mapapisp0.bdimg.com automap0.bdimg.com baidunavi.cdn.bcebos.com lbsnavi.cdn.bcebos.com enlargeroad-view.su.bcebos.com qplaycloud.y.qq.com y.gtimg.cn y.qq.com stat6.y.qq.com music-file.y.qq.com qpic.y.qq.com isure6.stream.qqmusic.qq.com isure6-stream-qqmusic.a.bdycdn.cn music.163.com music.126.net aod-ssl.itunes.apple.com api.music.apple.com is1-ssl.mzstatic.com play.itunes.apple.com isure6-stream-xyy6.tencentmusic.com www.baidu.com www.qq.com *.tencentmusic.com www.tesla.cn";

// v3 默认 allowlist（含 hermes-prd / signaling / api-prd）— 用于一次性迁移识别
static const char* kTeslaMinAllowV3 =
    "connman.vn.cloud.tesla.cn nav-prd-maps.tesla.cn hermes-prd.vn.cloud.tesla.cn signaling.vn.cloud.tesla.cn api-prd.vn.cloud.tesla.cn media-server-me.tesla.cn www.tesla.cn maps-cn-prd.go.tesla.services volcengine.com volces.com volcengineapi.com volccdn.com api.map.baidu.com lc.map.baidu.com newvector.map.baidu.com route.map.baidu.com newclient.map.baidu.com tracknavi.baidu.com itsmap3.baidu.com app.navi.baidu.com mapapip0.bdimg.com mapapisp0.bdimg.com automap0.bdimg.com baidunavi.cdn.bcebos.com lbsnavi.cdn.bcebos.com enlargeroad-view.su.bcebos.com";

// v1.4.11 – v1.4.24 的默认 allowlist — 用于一次性迁移识别
static const char* kTeslaMinAllowV2 =
    "connman.vn.cloud.tesla.cn nav-prd-maps.tesla.cn hermes-prd.vn.cloud.tesla.cn signaling.vn.cloud.tesla.cn media-server-me.tesla.cn www.tesla.cn maps-cn-prd.go.tesla.services volcengine.com volces.com volcengineapi.com volccdn.com api.map.baidu.com lc.map.baidu.com newvector.map.baidu.com route.map.baidu.com newclient.map.baidu.com tracknavi.baidu.com itsmap3.baidu.com app.navi.baidu.com mapapip0.bdimg.com mapapisp0.bdimg.com automap0.bdimg.com baidunavi.cdn.bcebos.com lbsnavi.cdn.bcebos.com enlargeroad-view.su.bcebos.com";

// v1.4.10 及之前的默认 allowlist — 用于一次性迁移识别
static const char* kTeslaMinAllowV1 =
    "connman.vn.cloud.tesla.cn nav-prd-maps.tesla.cn hermes-prd.vn.cloud.tesla.cn signaling.vn.cloud.tesla.cn media-server-me.tesla.cn www.tesla.cn maps-cn-prd.go.tesla.services volcengine.com volces.com volcengineapi.com volccdn.com";

// v8 默认黑名单（外网）：v7 的控车/配置、母舰、语音助手、遥测、hermes、
// 文件与升级端点全部保留，并按实车 DNS 抓包补齐：
//   • api-ap-prd / device-api / hermes-x2-api / signaling / streaming；
//   • tesla.services.vn.cloud.tesla.cn（str01/02/03 流媒体）；
//   • vehicle-files.tesla.cn、firmware.tesla.cn；
//   • amazonaws.com（全球区）与 Hermes 快照 S3（中国区 + 全球区）。
// FSD 劫持开启时其中 mothership/api-prd 由本地 443/4567 接管；劫持关闭时
// 按黑名单阻断，避免车机直连外网被云端改写配置。
// hermes-prd 默认也在这里；启用「hermes 远程车控」时前端会把它从黑名单
// 临时移除，关闭车控后再加回。
// 注：api-prd/api-ap-prd/device-api 与 str01-03 当前共用同一个 ELB IP，
// 显式列出用于后续 IP 变化、IP 层缓存与审计可读性。
static const char* kTeslaMinBlockV8 =
    "api-prd.vn.cloud.tesla.cn api-ap-prd.vn.cloud.tesla.cn device-api.prd.cn.vn.cloud.tesla.cn mothership.vn.teslamotors.com mothership.vn.cloud.tesla.cn assistant-api.prd.cnn1.vn.cloud.tesla.cn apigateway-x2-trigger.tesla.cn hermes-prd.vn.cloud.tesla.cn hermes-stream-prd.vn.cloud.tesla.cn hermes-x2-api.prd.vn.cloud.tesla.cn signaling.vn.cloud.tesla.cn telemetry-prd.vn.cloud.tesla.cn streaming.vn.cloud.tesla.cn tesla.services.vn.cloud.tesla.cn vehicle-files.prd.cnn1.vn.cloud.tesla.cn vehicle-files.prd.cn1.vn.cloud.tesla.cn vehicle-files.tesla.cn upgrade.vn.cloud.tesla.cn firmware.tesla.cn amazonaws.com.cn amazonaws.com tesla-hermes-snapshot-motors.s3.cn-north-1.amazonaws.com.cn tesla-hermes-snapshot-motors.s3.amazonaws.com";

// v7 默认黑名单 — 仅用于识别未自定义过的配置并迁移到 v8
static const char* kTeslaMinBlockV7 =
    "api-prd.vn.cloud.tesla.cn mothership.vn.teslamotors.com mothership.vn.cloud.tesla.cn assistant-api.prd.cnn1.vn.cloud.tesla.cn telemetry-prd.vn.cloud.tesla.cn hermes-stream-prd.vn.cloud.tesla.cn hermes-prd.vn.cloud.tesla.cn apigateway-x2-trigger.tesla.cn vehicle-files.prd.cnn1.vn.cloud.tesla.cn vehicle-files.prd.cn1.vn.cloud.tesla.cn upgrade.vn.cloud.tesla.cn amazonaws.com.cn";

// v6 默认黑名单 — 仅用于识别未自定义过的配置并迁移到 v8
static const char* kTeslaMinBlockV6 =
    "api-prd.vn.cloud.tesla.cn mothership.vn.teslamotors.com mothership.vn.cloud.tesla.cn assistant-api.prd.cnn1.vn.cloud.tesla.cn";

// v5 默认黑名单 — 仅用于识别未自定义过的配置并迁移到 v8
static const char* kTeslaMinBlockV5 =
    "api-prd.vn.cloud.tesla.cn mothership.vn.teslamotors.com mothership.vn.cloud.tesla.cn";

// v4 默认黑名单 — 仅用于识别未自定义过的配置并迁移到 v8
static const char* kTeslaMinBlockV4 =
    "api-prd.vn.cloud.tesla.cn";

// 旧版默认黑名单 — 仅用于识别未自定义过的配置并迁移到 v8
static const char* kTeslaMinBlockV3 =
    "tesla.cn tesla.com teslamotors.com tesla.services";

static inline void wifiBridgeLoadConfig() {
    Preferences p;
    p.begin("fsd", true);
    wifiBridgeClearAllNetworks();
    gWifiBridgeCfg.enabled = p.getBool("ub_en", false);
    uint8_t n = p.getUChar("ub_cnt", 0);
    for (uint8_t i = 0; i < n && i < MAX_UPSTREAM_NETWORKS; ++i) {
        char ssidKey[10]; char passKey[10];
        snprintf(ssidKey, sizeof(ssidKey), "ub_s%u", i);
        snprintf(passKey, sizeof(passKey), "ub_p%u", i);
        String ssid = p.getString(ssidKey, "");
        String pass = p.getString(passKey, "");
        if (!ssid.isEmpty() && pass.length() <= 63) {
            wifiBridgeAddOrUpdateNetwork(ssid, pass, true, nullptr);
        }
    }
    gDnsFilterCfg.enabled = p.getBool("ub_dnsEn", false);
    wifiBridgeCopyStr(gDnsFilterCfg.allowlist, sizeof(gDnsFilterCfg.allowlist), p.getString("ub_allow", ""));
    wifiBridgeCopyStr(gDnsFilterCfg.blocklist, sizeof(gDnsFilterCfg.blocklist), p.getString("ub_block", ""));
    const bool legacyIpBlk = p.getBool("ub_ipBlk", false);
    const uint8_t savedIpMode = p.getUChar("ub_ipMod", legacyIpBlk ? 1u : 0u);
    dnsIpPolicySetMode(savedIpMode <= 2u ? savedIpMode : 0u);
    // Last-known-good network index (-1 = no preference yet). Used to bias
    // the first connect attempt after boot toward the network that succeeded
    // last time, instead of always starting round-robin from index 0.
    int8_t pref = p.getChar("ub_pref", -1);
    gWifiBridgeCfg.preferredIndex = (pref >= 0 && pref < gWifiBridgeCfg.networkCount) ? pref : -1;
    bool initialized = p.getBool("ub_init", false);
    p.end();

    // First-run safety: default DNS filter ON with Tesla-recommended preset so
    // a user who forgets to configure before connecting their car to the bridge
    // still benefits from cloud-side protection. User can turn off later —
    // the ub_init flag persists so we never overwrite their choices.
    if (!initialized) {
        gDnsFilterCfg.enabled = true;
        wifiBridgeCopyStr(gDnsFilterCfg.allowlist, sizeof(gDnsFilterCfg.allowlist), kTeslaMinAllowV10);
        wifiBridgeCopyStr(gDnsFilterCfg.blocklist, sizeof(gDnsFilterCfg.blocklist), kTeslaMinBlockV8);
        dnsPublishApInternetPolicy(gDnsFilterCfg);
        Preferences p2;
        p2.begin("fsd", false);
        p2.putBool("ub_dnsEn", true);
        p2.putString("ub_allow", gDnsFilterCfg.allowlist);
        p2.putString("ub_block", gDnsFilterCfg.blocklist);
        p2.putBool("ub_init", true);
        p2.end();
        return;
    }

    // Migration: 老用户如果 allowlist 完全等于 v1~v9 默认值（未自定义过），
    // 自动升级到 v10（补齐 QQ 音乐 gtimg.com/aisee.tv/lrts.me/myapp.com）。
    // 黑名单只要仍是旧默认值（v3~v7）就升级到 v8（新增 api-ap/hermes-x2/
    // 流媒体/OTA 与 AWS/S3 端点）；用户改过则不动。
    bool allowChanged = false;
    bool blockChanged = false;
    if (strcmp(gDnsFilterCfg.allowlist, kTeslaMinAllowV1) == 0 ||
        strcmp(gDnsFilterCfg.allowlist, kTeslaMinAllowV2) == 0 ||
        strcmp(gDnsFilterCfg.allowlist, kTeslaMinAllowV3) == 0 ||
        strcmp(gDnsFilterCfg.allowlist, kTeslaMinAllowV4) == 0 ||
        strcmp(gDnsFilterCfg.allowlist, kTeslaMinAllowV5) == 0 ||
        strcmp(gDnsFilterCfg.allowlist, kTeslaMinAllowV6) == 0 ||
        strcmp(gDnsFilterCfg.allowlist, kTeslaMinAllowV7) == 0 ||
        strcmp(gDnsFilterCfg.allowlist, kTeslaMinAllowV8) == 0 ||
        strcmp(gDnsFilterCfg.allowlist, kTeslaMinAllowV9) == 0) {
        wifiBridgeCopyStr(gDnsFilterCfg.allowlist, sizeof(gDnsFilterCfg.allowlist), kTeslaMinAllowV10);
        allowChanged = true;
    }
    if (strcmp(gDnsFilterCfg.blocklist, kTeslaMinBlockV3) == 0 ||
        strcmp(gDnsFilterCfg.blocklist, kTeslaMinBlockV4) == 0 ||
        strcmp(gDnsFilterCfg.blocklist, kTeslaMinBlockV5) == 0 ||
        strcmp(gDnsFilterCfg.blocklist, kTeslaMinBlockV6) == 0 ||
        strcmp(gDnsFilterCfg.blocklist, kTeslaMinBlockV7) == 0) {
        wifiBridgeCopyStr(gDnsFilterCfg.blocklist, sizeof(gDnsFilterCfg.blocklist), kTeslaMinBlockV8);
        blockChanged = true;
    }
    dnsPublishApInternetPolicy(gDnsFilterCfg);
    if (allowChanged || blockChanged) {
        Preferences p3;
        p3.begin("fsd", false);
        if (allowChanged) p3.putString("ub_allow", gDnsFilterCfg.allowlist);
        if (blockChanged) p3.putString("ub_block", gDnsFilterCfg.blocklist);
        p3.end();
    }
}

static inline void wifiBridgeSaveConfig() {
    // Snapshot networks[] under mux so HTTP handlers can't mutate the array
    // mid-iteration (torn ssid/pass strings in NVS). Allocate exact count on
    // heap to keep async_tcp stack lean; fall back to per-entry copy on OOM.
    bool     snapEnabled = false;
    uint8_t  snapCount   = 0;
    SavedUpstreamNetwork* snapNetworks = static_cast<SavedUpstreamNetwork*>(
        malloc(sizeof(SavedUpstreamNetwork) * MAX_UPSTREAM_NETWORKS));
    portENTER_CRITICAL(&gWifiBridgeMux);
    snapEnabled = gWifiBridgeCfg.enabled;
    snapCount   = gWifiBridgeCfg.networkCount;
    if (snapNetworks) {
        for (uint8_t i = 0; i < snapCount && i < MAX_UPSTREAM_NETWORKS; ++i) {
            snapNetworks[i] = gWifiBridgeCfg.networks[i];
        }
    }
    portEXIT_CRITICAL(&gWifiBridgeMux);

    Preferences p;
    p.begin("fsd", false);
    p.putBool("ub_en", snapEnabled);
    p.putUChar("ub_cnt", snapCount);
    for (uint8_t i = 0; i < MAX_UPSTREAM_NETWORKS; ++i) {
        char ssidKey[10]; char passKey[10];
        snprintf(ssidKey, sizeof(ssidKey), "ub_s%u", i);
        snprintf(passKey, sizeof(passKey), "ub_p%u", i);
        if (i < snapCount) {
            if (snapNetworks) {
                p.putString(ssidKey, snapNetworks[i].ssid);
                p.putString(passKey, snapNetworks[i].pass);
            } else {
                SavedUpstreamNetwork one;
                bool valid = false;
                portENTER_CRITICAL(&gWifiBridgeMux);
                if (i < gWifiBridgeCfg.networkCount) {
                    one = gWifiBridgeCfg.networks[i];
                    valid = true;
                }
                portEXIT_CRITICAL(&gWifiBridgeMux);
                if (valid) {
                    p.putString(ssidKey, one.ssid);
                    p.putString(passKey, one.pass);
                } else {
                    p.remove(ssidKey);
                    p.remove(passKey);
                }
            }
        } else {
            p.remove(ssidKey);
            p.remove(passKey);
        }
    }
    free(snapNetworks);
    p.putBool("ub_dnsEn", gDnsFilterCfg.enabled);
    p.putString("ub_allow", gDnsFilterCfg.allowlist);
    p.putString("ub_block", gDnsFilterCfg.blocklist);
    const uint8_t ipMode = dnsIpPolicyGetMode();
    p.putBool("ub_ipBlk", ipMode != 0);
    p.putUChar("ub_ipMod", ipMode);
    p.end();
}

// ── Management status ────────────────────────────────────────────────────────
static inline UpstreamStatus wifiBridgeGetStatus(UpstreamNetworkStatus* networks = nullptr) {
    UpstreamStatus status;
    portENTER_CRITICAL(&gWifiBridgeMux);
    status.enabled = gWifiBridgeCfg.enabled;
    status.networkCount = gWifiBridgeCfg.networkCount;
    status.preferredIndex = gWifiBridgeCfg.preferredIndex;
    status.connectSuccessCount = gWifiBridgeCfg.connectSuccessCount;
    status.disconnectCount = gWifiBridgeCfg.disconnectCount;
    if (networks) {
        for (uint8_t i = 0; i < status.networkCount; ++i) {
            const auto& network = gWifiBridgeCfg.networks[i];
            memcpy(networks[i].ssid, network.ssid, sizeof(network.ssid));
            networks[i].hasPass = network.pass[0] != '\0';
        }
    }

    if (!status.enabled) {
        status.state = UpstreamState::Disabled;
    } else if (status.networkCount == 0) {
        status.state = UpstreamState::NoNetworks;
    } else if (gWifiBridgeCfg.state == UpstreamState::ThermalPaused) {
        status.state = UpstreamState::ThermalPaused;
    } else {
        status.state = gWifiBridgeCfg.applyRequested || wifiBridgeIsInactive(gWifiBridgeCfg.state)
            ? UpstreamState::Idle : gWifiBridgeCfg.state;
        if (status.state != UpstreamState::Idle) {
            status.lastFailure = gWifiBridgeCfg.lastFailure;
            const int index = gWifiBridgeCfg.activeIndex;
            if (wifiBridgeValidNetworkIndex(index)) {
                memcpy(status.ssid, gWifiBridgeCfg.networks[index].ssid, sizeof(status.ssid));
            }
        }
        if (status.state == UpstreamState::RetryWait) {
            const int32_t remaining = wifiBridgeTimeUntil(gWifiBridgeCfg.nextRetryMillis, millis());
            if (remaining > 0) status.retryInMs = static_cast<uint32_t>(remaining);
        }
        if (gWifiBridgeCfg.scan != UpstreamScan::Idle &&
            (status.state == UpstreamState::Idle ||
             (status.state == UpstreamState::RetryWait && status.retryInMs == 0))) {
            status.state = UpstreamState::WaitingForScan;
        }
        if (status.state == UpstreamState::RetryWait ||
            (status.state == UpstreamState::WaitingForScan && !gWifiBridgeCfg.applyRequested)) {
            const int next = wifiBridgeValidNetworkIndex(gWifiBridgeCfg.nextTryIndex)
                ? gWifiBridgeCfg.nextTryIndex : 0;
            memcpy(status.retrySsid, gWifiBridgeCfg.networks[next].ssid, sizeof(status.retrySsid));
        }
    }
    portEXIT_CRITICAL(&gWifiBridgeMux);
    return status;
}

static inline UpstreamStateLabel wifiBridgeStateLabel(UpstreamState state) {
    switch (state) {
        case UpstreamState::Disabled:       return {"disabled", "未启用"};
        case UpstreamState::NoNetworks:     return {"no_networks", "未配置热点"};
        case UpstreamState::ThermalPaused:  return {"thermal_paused", "过热保护中"};
        case UpstreamState::WaitingForScan: return {"waiting_for_scan", "等待扫描完成"};
        case UpstreamState::Connecting:     return {"connecting", "连接中"};
        case UpstreamState::ObtainingIp:    return {"obtaining_ip", "正在获取 IP"};
        case UpstreamState::Connected:      return {"connected", "已连接"};
        case UpstreamState::RetryWait:      return {"retry_wait", "等待重试"};
        case UpstreamState::Idle:          return {"idle", "准备连接"};
    }
    return {"idle", "准备连接"};
}

static inline const char* wifiBridgeFailureName(UpstreamFailure failure) {
    switch (failure) {
        case UpstreamFailure::Disconnect:     return "disconnect";
        case UpstreamFailure::StartFailed:    return "start_failed";
        case UpstreamFailure::ConnectTimeout: return "connect_timeout";
        case UpstreamFailure::DhcpTimeout:    return "dhcp_timeout";
        case UpstreamFailure::LinkLost:       return "link_lost";
        case UpstreamFailure::IpLost:         return "ip_lost";
        case UpstreamFailure::None:          return "none";
    }
    return "none";
}

static inline const char* wifiBridgeNatStatusText() {
    if (gNatEnabled) return "已启用";
    if (WiFi.isConnected()) return "待启用";
    return "未连接上游";
}

static inline const char* wifiBridgeSignalText(int32_t rssi) {
    if (rssi >= -55) return "优秀";
    if (rssi >= -67) return "良好";
    if (rssi >= -75) return "一般";
    return "较弱";
}

static inline size_t wifiBridgeDnsRuleCount(const char* rules) {
    size_t count = 0;
    if (rules == nullptr) return 0;
    const char* cursor = rules;
    while (*cursor) {
        while (*cursor && (isspace(static_cast<unsigned char>(*cursor)) || *cursor == ',' || *cursor == ';')) ++cursor;
        if (!*cursor) break;
        ++count;
        while (*cursor && !(isspace(static_cast<unsigned char>(*cursor)) || *cursor == ',' || *cursor == ';')) ++cursor;
    }
    return count;
}

#endif // WIFI_BRIDGE_ENABLED
