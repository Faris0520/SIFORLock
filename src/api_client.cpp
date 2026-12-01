#include "api_client.h"
#include "config.h"

#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <vector>

namespace {

constexpr size_t MAX_PENDING_LOGS = 50;
constexpr uint16_t DEFAULT_UNLOCK_SECONDS = 5;

struct PendingLog {
  String uid;
  bool granted;
  String reason;
  String at;  // ISO-8601 atau kosong (server akan pakai now())
};

Preferences prefs;
std::vector<String> authorizedUids;
std::vector<PendingLog> pendingLogs;

uint16_t unlockSeconds = DEFAULT_UNLOCK_SECONDS;
bool wasWifiConnected = false;

unsigned long lastSyncAttemptMs = 0;
unsigned long lastEnrollPollMs = 0;
unsigned long lastLogFlushMs = 0;
unsigned long lastWifiReconnectMs = 0;

bool enrollMode = false;
bool enrollJustStarted = false;

// Clock sync state (berdasarkan server_time dari /sync)
bool clockSynced = false;
int64_t syncedLocalEpoch = 0;
unsigned long syncedAtMillis = 0;
String syncedTzSuffix = "+07:00";

// ========================================
// TIME HELPERS (ISO-8601 WITHOUT TZ QUIRKS)
// ========================================

// Konversi tanggal sipil (YYYY-MM-DD) ke jumlah hari sejak 1970-01-01
int64_t daysFromCivil(int y, unsigned m, unsigned d) {
  y -= (m <= 2);
  const int era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return static_cast<int64_t>(era) * 146097 + static_cast<int64_t>(doe) - 719468;
}

// Konversi jumlah hari sejak 1970-01-01 ke tanggal sipil (YYYY-MM-DD)
void civilFromDays(int64_t z, int &y, unsigned &m, unsigned &d) {
  z += 719468;
  const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
  const unsigned doe = static_cast<unsigned>(z - era * 146097);
  const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  y = static_cast<int>(yoe) + static_cast<int>(era) * 400;
  const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  const unsigned mp = (5 * doy + 2) / 153;
  d = doy - (153 * mp + 2) / 5 + 1;
  m = mp + (mp < 10 ? 3 : -9);
  y += (m <= 2);
}

void updateClockFromServerTime(const char *iso8601) {
  if (!iso8601 || strlen(iso8601) < 19) return;

  int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
  if (sscanf(iso8601, "%4d-%2d-%2dT%2d:%2d:%2d",
             &year, &month, &day, &hour, &minute, &second) != 6) {
    return;
  }

  int64_t days = daysFromCivil(year, static_cast<unsigned>(month), static_cast<unsigned>(day));
  syncedLocalEpoch = days * 86400LL + hour * 3600LL + minute * 60LL + second;
  syncedAtMillis = millis();
  clockSynced = true;

  // Simpan suffix timezone dari server (mis. "+07:00" atau "Z")
  const char *tzPart = iso8601 + 19;
  if (*tzPart != '\0') {
    syncedTzSuffix = String(tzPart);
  }
}

String getCurrentIso8601() {
  if (!clockSynced) {
    return "";
  }

  uint32_t elapsedSec = (millis() - syncedAtMillis) / 1000UL;
  int64_t nowSec = syncedLocalEpoch + static_cast<int64_t>(elapsedSec);

  int64_t days = nowSec / 86400LL;
  int64_t rem = nowSec % 86400LL;
  if (rem < 0) {
    rem += 86400LL;
    days -= 1;
  }

  int year = 0;
  unsigned month = 0, day = 0;
  civilFromDays(days, year, month, day);

  unsigned hour = static_cast<unsigned>(rem / 3600LL);
  unsigned minute = static_cast<unsigned>((rem % 3600LL) / 60LL);
  unsigned second = static_cast<unsigned>(rem % 60LL);

  char buf[40];
  snprintf(buf, sizeof(buf), "%04d-%02u-%02uT%02u:%02u:%02u%s",
           year, month, day, hour, minute, second, syncedTzSuffix.c_str());
  return String(buf);
}

// ========================================
// NVS CACHE (OFFLINE WHITELIST)
// ========================================

void loadCacheFromNvs() {
  if (!prefs.begin("siforlock", true)) {
    return;
  }

  unlockSeconds = prefs.getUShort("unlock_sec", DEFAULT_UNLOCK_SECONDS);
  String joined = prefs.getString("uids", "");
  prefs.end();

  authorizedUids.clear();
  if (joined.length() == 0) {
    return;
  }

  int start = 0;
  while (start < static_cast<int>(joined.length())) {
    int comma = joined.indexOf(',', start);
    if (comma < 0) {
      String item = joined.substring(start);
      if (item.length() > 0) authorizedUids.push_back(item);
      break;
    }
    String item = joined.substring(start, comma);
    if (item.length() > 0) authorizedUids.push_back(item);
    start = comma + 1;
  }

  Serial.print("[API] Cache NVS dimuat: ");
  Serial.print(authorizedUids.size());
  Serial.print(" kartu, unlock ");
  Serial.print(unlockSeconds);
  Serial.println(" detik.");
}

void saveCacheToNvs() {
  if (!prefs.begin("siforlock", false)) {
    return;
  }

  String joined;
  joined.reserve(authorizedUids.size() * 15);
  for (size_t i = 0; i < authorizedUids.size(); i++) {
    if (i > 0) joined += ',';
    joined += authorizedUids[i];
  }

  prefs.putUShort("unlock_sec", unlockSeconds);
  prefs.putString("uids", joined);
  prefs.end();
}

// ========================================
// HTTP CLIENT HELPER
// ========================================

String buildEndpoint(const char *suffix) {
  String url = String(API_BASE_URL);
  while (url.endsWith("/")) {
    url.remove(url.length() - 1);
  }
  url += "/api/v1/doors/";
  url += DOOR_SLUG;
  url += suffix;
  return url;
}

bool beginHttp(HTTPClient &http, WiFiClient &plainClient, WiFiClientSecure &secureClient, const String &url) {
  http.setTimeout(HTTP_TIMEOUT_MS);
  if (url.startsWith("https://")) {
    secureClient.setInsecure();
    return http.begin(secureClient, url);
  }
  return http.begin(plainClient, url);
}

bool isValidApiUid(const String &uid) {
  size_t len = uid.length();
  if (len != 8 && len != 14) {
    return false;
  }
  for (size_t i = 0; i < len; i++) {
    char c = uid.charAt(i);
    bool isHex = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F');
    if (!isHex) return false;
  }
  return true;
}

// ========================================
// API OPERATIONS
// ========================================

bool flushPendingLogs() {
  if (pendingLogs.empty() || WiFi.status() != WL_CONNECTED) {
    return false;
  }

  lastLogFlushMs = millis();

  JsonDocument doc;
  JsonArray logsArr = doc["logs"].to<JsonArray>();

  const size_t batchCount = pendingLogs.size() > 100 ? 100 : pendingLogs.size();
  for (size_t i = 0; i < batchCount; i++) {
    JsonObject item = logsArr.add<JsonObject>();
    item["uid"] = pendingLogs[i].uid;
    item["granted"] = pendingLogs[i].granted;
    item["reason"] = pendingLogs[i].reason;
    if (pendingLogs[i].at.length() > 0) {
      item["at"] = pendingLogs[i].at;
    }
  }

  String body;
  serializeJson(doc, body);

  String url = buildEndpoint("/logs");
  HTTPClient http;
  WiFiClient plainClient;
  WiFiClientSecure secureClient;

  if (!beginHttp(http, plainClient, secureClient, url)) {
    Serial.println("[API] Gagal inisialisasi HTTP untuk POST /logs.");
    return false;
  }

  http.addHeader("Content-Type", "application/json");
  http.addHeader("Accept", "application/json");

  int statusCode = http.POST(body);
  String response = http.getString();
  http.end();

  if (statusCode == 200) {
    pendingLogs.erase(pendingLogs.begin(), pendingLogs.begin() + batchCount);
    Serial.print("[API] Log terkirim (");
    Serial.print(batchCount);
    Serial.print(" item). Response: ");
    Serial.println(response);
    return true;
  }

  Serial.print("[API] Gagal kirim log. HTTP ");
  Serial.print(statusCode);
  Serial.print(" | ");
  Serial.println(response);

  if (statusCode == 422) {
    // Payload ditolak validasi server; buang batch agar tidak menyumbat antrean
    pendingLogs.erase(pendingLogs.begin(), pendingLogs.begin() + batchCount);
  }

  return false;
}

void pollEnrollStatus() {
  if (WiFi.status() != WL_CONNECTED) {
    return;
  }

  lastEnrollPollMs = millis();

  String url = buildEndpoint("/enroll");
  HTTPClient http;
  WiFiClient plainClient;
  WiFiClientSecure secureClient;

  if (!beginHttp(http, plainClient, secureClient, url)) {
    return;
  }

  http.addHeader("Accept", "application/json");

  int statusCode = http.GET();
  if (statusCode != 200) {
    http.end();
    return;
  }

  String payload = http.getString();
  http.end();

  JsonDocument doc;
  if (deserializeJson(doc, payload)) {
    return;
  }

  bool serverEnrolling = doc["enrolling"] | false;
  if (serverEnrolling && !enrollMode) {
    enrollMode = true;
    enrollJustStarted = true;
    Serial.println("[ENROLL] Mode tambah kartu AKTIF! Tempelkan kartu yang ingin ditambahkan...");
  } else if (!serverEnrolling && enrollMode) {
    enrollMode = false;
    Serial.println("[ENROLL] Mode tambah kartu selesai/dibatalkan.");
  }
}

}  // namespace

// ========================================
// PUBLIC API FUNCTIONS
// ========================================

bool apiSyncNow() {
  if (WiFi.status() != WL_CONNECTED) {
    return false;
  }

  lastSyncAttemptMs = millis();

  String url = buildEndpoint("/sync");
  HTTPClient http;
  WiFiClient plainClient;
  WiFiClientSecure secureClient;

  if (!beginHttp(http, plainClient, secureClient, url)) {
    Serial.println("[API] Gagal inisialisasi HTTP untuk GET /sync.");
    return false;
  }

  http.addHeader("Accept", "application/json");

  int statusCode = http.GET();
  String payload = http.getString();
  http.end();

  if (statusCode != 200) {
    Serial.print("[API] Sync gagal. HTTP ");
    Serial.print(statusCode);
    if (payload.length() > 0) {
      Serial.print(" | ");
      Serial.print(payload);
    }
    Serial.println();
    return false;
  }

  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, payload);
  if (err) {
    Serial.print("[API] Gagal parse JSON /sync: ");
    Serial.println(err.c_str());
    return false;
  }

  const char *serverTime = doc["server_time"] | "";
  updateClockFromServerTime(serverTime);

  uint16_t newUnlockSec = doc["unlock_seconds"] | DEFAULT_UNLOCK_SECONDS;
  if (newUnlockSec == 0) newUnlockSec = DEFAULT_UNLOCK_SECONDS;

  std::vector<String> newUids;
  JsonArray uidsArr = doc["uids"].as<JsonArray>();
  for (JsonVariant v : uidsArr) {
    const char *uidStr = v.as<const char *>();
    if (uidStr && strlen(uidStr) > 0) {
      String uid(uidStr);
      uid.toUpperCase();
      newUids.push_back(uid);
    }
  }

  bool changed = (newUnlockSec != unlockSeconds) || (newUids != authorizedUids);
  unlockSeconds = newUnlockSec;
  authorizedUids = std::move(newUids);

  if (changed) {
    saveCacheToNvs();
  }

  Serial.print("[API] Sync OK | Kartu aktif: ");
  Serial.print(authorizedUids.size());
  Serial.print(" | Unlock: ");
  Serial.print(unlockSeconds);
  Serial.print("s | Server time: ");
  Serial.println(serverTime);

  return true;
}

void apiSetup() {
  loadCacheFromNvs();

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  Serial.print("[WIFI] Menghubungkan ke ");
  Serial.print(WIFI_SSID);

  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 8000) {
    delay(250);
    Serial.print(".");
  }
  Serial.println();

  if (WiFi.status() == WL_CONNECTED) {
    wasWifiConnected = true;
    Serial.print("[WIFI] Terhubung! IP: ");
    Serial.println(WiFi.localIP());
    apiSyncNow();
  } else {
    wasWifiConnected = false;
    lastWifiReconnectMs = millis();
    Serial.println("[WIFI] Belum terhubung, berjalan dalam mode offline (pakai cache NVS).");
  }
}

void apiLoop() {
  bool connected = (WiFi.status() == WL_CONNECTED);

  if (connected && !wasWifiConnected) {
    wasWifiConnected = true;
    Serial.print("[WIFI] Terhubung kembali! IP: ");
    Serial.println(WiFi.localIP());
    apiSyncNow();
    flushPendingLogs();
    return;
  }

  if (!connected) {
    if (wasWifiConnected) {
      wasWifiConnected = false;
      Serial.println("[WIFI] Koneksi terputus.");
    }

    if (millis() - lastWifiReconnectMs >= WIFI_RECONNECT_MS) {
      lastWifiReconnectMs = millis();
      Serial.println("[WIFI] Mencoba reconnect...");
      WiFi.disconnect();
      WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    }
    return;
  }

  if (millis() - lastSyncAttemptMs >= SYNC_INTERVAL_MS) {
    apiSyncNow();
  }

  if (millis() - lastEnrollPollMs >= ENROLL_POLL_INTERVAL_MS) {
    pollEnrollStatus();
  }

  if (!pendingLogs.empty() && millis() - lastLogFlushMs >= LOG_FLUSH_INTERVAL_MS) {
    flushPendingLogs();
  }
}

bool apiIsCardAuthorized(const String &uid) {
  for (const String &allowed : authorizedUids) {
    if (allowed.equalsIgnoreCase(uid)) {
      return true;
    }
  }
  return false;
}

uint16_t apiGetUnlockSeconds() {
  return unlockSeconds;
}

void apiRecordAccess(const String &uid, bool granted) {
  String normalized = uid;
  normalized.toUpperCase();

  if (!isValidApiUid(normalized)) {
    Serial.print("[API] UID tidak sesuai format server (harus 4 atau 7 byte hex): ");
    Serial.println(normalized);
    return;
  }

  if (pendingLogs.size() >= MAX_PENDING_LOGS) {
    pendingLogs.erase(pendingLogs.begin());
  }

  PendingLog entry;
  entry.uid = normalized;
  entry.granted = granted;
  entry.reason = granted ? "ok" : "unknown_card";
  entry.at = getCurrentIso8601();

  pendingLogs.push_back(entry);

  if (WiFi.status() == WL_CONNECTED) {
    flushPendingLogs();
  } else {
    Serial.print("[API] Offline - log diantrekan (total antrean: ");
    Serial.print(pendingLogs.size());
    Serial.println(").");
  }
}

bool apiIsEnrollMode() {
  return enrollMode;
}

bool apiConsumeEnrollStarted() {
  if (!enrollJustStarted) {
    return false;
  }
  enrollJustStarted = false;
  return true;
}

bool apiSubmitEnrollCard(const String &uid) {
  String normalized = uid;
  normalized.toUpperCase();

  if (!isValidApiUid(normalized)) {
    Serial.print("[ENROLL] UID tidak valid (harus 4 atau 7 byte hex): ");
    Serial.println(normalized);
    return false;
  }

  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("[ENROLL] Tidak bisa kirim kartu, WiFi tidak terhubung.");
    return false;
  }

  JsonDocument doc;
  doc["uid"] = normalized;

  String body;
  serializeJson(doc, body);

  String url = buildEndpoint("/enroll");
  HTTPClient http;
  WiFiClient plainClient;
  WiFiClientSecure secureClient;

  if (!beginHttp(http, plainClient, secureClient, url)) {
    Serial.println("[ENROLL] Gagal inisialisasi HTTP untuk POST /enroll.");
    return false;
  }

  http.addHeader("Content-Type", "application/json");
  http.addHeader("Accept", "application/json");

  int statusCode = http.POST(body);
  String response = http.getString();
  http.end();

  enrollMode = false;

  if (statusCode == 200) {
    Serial.print("[ENROLL] Kartu berhasil dikirim ke server: ");
    Serial.println(normalized);
    return true;
  }

  Serial.print("[ENROLL] Gagal kirim kartu. HTTP ");
  Serial.print(statusCode);
  Serial.print(" | ");
  Serial.println(response);
  return false;
}

bool apiIsWifiConnected() {
  return WiFi.status() == WL_CONNECTED;
}

size_t apiGetAuthorizedCardCount() {
  return authorizedUids.size();
}
