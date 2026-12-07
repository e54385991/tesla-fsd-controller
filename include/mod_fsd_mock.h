#pragma once
// ── FSD payload interception (feature_configuration) ─────────────────────────
// ESP32 port of TeslaDG/app/fsd_mock.py (hotspot chain):
//   DNS: api-prd.vn.cloud.tesla.cn -> ESP32 AP
//   443: any path ending in /feature_configuration -> payload.json + X-Checksum
// Logs are kept in RAM only (no SPIFFS writes); payload/config persist.
//
// Only compiled into the ESP32-S3 Wi-Fi bridge build (needs esp_https_server).

#include <sdkconfig.h>

#if defined(WIFI_BRIDGE_ENABLED) && defined(CONFIG_IDF_TARGET_ESP32S3) && defined(CONFIG_ESP_HTTPS_SERVER_ENABLE)

#include <Arduino.h>
#include <esp_err.h>
#include <stddef.h>
#include <stdint.h>

struct httpd_req;
struct esp_tls;

namespace fsd_mock {

// PC TeslaDG chain: 443 is the TLS FSD listener; 4567 is the plaintext
// mothership reverse listener (svc/stack.py reverse:http://<ip>:4567).
constexpr uint16_t kMothershipHttpPort = 4567;

constexpr size_t kPayloadCapacity = 2049;      // compact payload limit (<= 2048 B)
constexpr size_t kPayloadInputCapacity = 4096; // raw (pretty-printed) JSON upload limit before compacting
constexpr size_t kHostCapacity = 96;
constexpr size_t kRecentHitCapacity = 8;    // RAM ring, not persisted
constexpr size_t kHandshakeCapacity = 6;    // RAM ring, not persisted
constexpr size_t kConfigHistoryCapacity = 5; // last 5 下发记录, persisted to NVS
constexpr size_t kTimelineCapacity = 5;      // last 5 下发时间线 entries, persisted to NVS
constexpr size_t kLastResponseCapacity = 2100;  // full 2020B CN preset payload + headroom

enum class Mode : uint8_t {
    Reply = 0,
    Observe = 1,
};

// Mirrors the fields written by fsd_mock.py to hits.jsonl. ts is ISO local
// time when the clock is valid, otherwise "up:<seconds>".
struct Hit {
    char kind[8] = {};          // HIT / OBSERVE / FLOW
    char ts[32] = {};
    char client[46] = {};
    char method[8] = {};
    char url[160] = {};
    char host[64] = {};
    char userAgent[32] = {};
    char httpVersion[16] = {};
    char vin[18] = {};
    char reqMd5[33] = {};
    char reqCtype[32] = {};
    char reqHead[65] = {};
    char md5[33] = {};
    char respCtype[32] = {};
    char respHead[33] = {};
    char mode[8] = {};
    uint32_t reqBytes = 0;
    uint32_t bytes = 0;
    uint32_t atMs = 0;
    uint16_t status = 0;
};

// Mirrors handshake.log entries: handshake_ok / handshake_failed.
struct ConfigChange {
    char ts[32] = {};
    char source[16] = {};
    char md5[33] = {};
    char prevMd5[33] = {};
    uint32_t bytes = 0;
    uint16_t fields = 0;
};

// Persisted timeline entry combining config changes ("CFG") and vehicle
// /feature_configuration pulls ("HIT" / "OBSERVE") across reboots.
struct TimelineEntry {
    uint32_t reqBytes = 0;
    uint32_t bytes = 0;
    uint16_t fields = 0;
    uint16_t status = 0;
    char kind[8] = {};          // "CFG" / "HIT" / "OBSERVE"
    char ts[32] = {};
    char source[16] = {};       // CFG source: config / payload / preset / api
    char method[8] = {};        // HIT/OBSERVE HTTP method
    char vin[18] = {};          // HIT/OBSERVE vehicle VIN
    char reqHead[65] = {};      // HIT/OBSERVE request body head
    char md5[33] = {};
    char mode[8] = {};          // HIT/OBSERVE mode: reply / observe
    char httpVersion[16] = {};  // HIT/OBSERVE HTTP version
};

struct Handshake {
    char event[20] = {};
    char ts[32] = {};
    char client[46] = {};
    char sni[64] = {};
    char alpn[16] = {};
    char tls[16] = {};
    char cipher[48] = {};
    char error[64] = {};
    char firstRequest[80] = {};
};
static_assert(sizeof(Handshake::event) > sizeof("handshake_failed"),
              "Handshake::event must hold handshake_failed without truncation");

void installLogHook();
void begin();
void setListenersReady(bool ready);
void resyncDnsRedirect();
void startProxyWorker();
void stopProxyWorker();

void noteHandshake(const struct esp_tls* tls);
void noteHandshakeError(const struct esp_tls* tls);
void noteHandshakeFailure(const char* error);
void noteAutoDisabled();
void getHandshakeSummary(uint32_t* ok, uint32_t* fail,
                         char* tls, size_t tlsCapacity,
                         char* error, size_t errorCapacity);

bool isFeatureConfigurationUri(const char* uri);
esp_err_t handleRequest(struct httpd_req* request);
esp_err_t forwardPassthrough(struct httpd_req* request);

bool enabled();
bool autoOffOnHit();
bool autoHermesOffOnHit();
bool takeAutoHermesOffRequest();
Mode mode();
const char* modeName();
const char* host();
size_t payloadBytes();
size_t payloadFields();
const char* payloadMd5();
size_t copyPayload(char* output, size_t capacity,
                   char* md5Out = nullptr, size_t* fieldsOut = nullptr);

bool setEnabled(bool value);
bool setAutoOffOnHit(bool value);
bool setAutoHermesOffOnHit(bool value);
bool setMode(const char* value);
bool setHost(const char* value);
bool setPayload(const char* json, size_t length, char* error, size_t errorSize,
                const char* source = "api");
bool loadPreset(const char* name, char* error, size_t errorSize);

void clearHits();
void clearHandshakes();
uint32_t hitCount();
uint32_t observeCount();
uint32_t flowCount();
uint32_t dnsRedirectCount();
uint32_t autoDisabledCount();

// Streams `"fsdMock":{...}` (without leading comma) for /api/wifi-bridge/status.
void appendStatusJson(Print& out);

// RAM log export (JSONL) for /api/fsd-mock/hits and /handshakes.
void appendHitsJsonl(Print& out);
void appendHandshakesJsonl(Print& out);
void appendConfigHistoryJsonl(Print& out);
void appendTimelineJsonl(Print& out);

size_t recentHits(Hit* out, size_t capacity);
size_t recentHandshakes(Handshake* out, size_t capacity);

}  // namespace fsd_mock

#endif  // WIFI_BRIDGE_ENABLED && ESP32S3 && ESP_HTTPS_SERVER
