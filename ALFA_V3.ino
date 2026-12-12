#include <WiFi.h>
#include <WiFiMulti.h>
#include <WebServer.h>
#include <LittleFS.h>
#include <time.h>
#include <ESPmDNS.h>
#include <DNSServer.h>        // Requerido para Portal Cautivo en Modo Offline
#include <HTTPClient.h>       // Para API REST de Wavelog
#include <WiFiClientSecure.h> // Para HTTPS de Wavelog
#include <vector>
#include "web_ui.h"

// --- CONFIGURACIÓN DE RED & HOSTNAME ---
const char* ap_ssid = "POTA_LOGGER";
const char* mdns_name = "logger";

// --- CONFIGURACIÓN WAVELOG API ---
const char* wavelog_api_url = "https://YOUR_DOMAIN/index.php/api/qso"; // URL pointing to your Wavelog/Cloudlog QSO API endpoint
const char* wavelog_api_key = "YOUR_API_KEY_HERE";                     // Your Wavelog API key (Read/Write permissions required)
String currentStationId = "1"; // Perfil por defecto (se actualiza al seleccionar uno en la web)
bool hasSavedStationId = false;

// --- CONFIGURACIÓN DE PINES (LEDS) ---
const int LED_AZUL = 2;

// --- VARIABLES GLOBALES ---
bool isOfflineMode = false;
const byte DNS_PORT = 53;

WiFiMulti wifiMulti;
WebServer server(80);
DNSServer dnsServer; // Servidor DNS para interceptar peticiones en modo AP

const char* logFile = "/log.adi";
const char* queueFile = "/queue.adi";             // Cola para QSOs offline pendientes (formato: ID|<ADIF>)
const char* wifiFile = "/wifi.txt";               // Redes WiFi personalizadas
const char* stationIdFile = "/station_id.txt";    // ID del libro seleccionado en Wavelog
const char* stationsCacheFile = "/stations.json"; // Caché de perfiles de Wavelog para uso offline
const char* adifHeader = "<ADIF_VER:5>3.1.4 <PROGRAMID:18>ESP32_FIELD_LOGGER <PROGRAMVERSION:8>ALFA_V_3 <EOH>\n";

// Contadores en RAM para evitar escaneos repetidos en LittleFS
int cachedLogCount = 0;
int cachedQueueCount = 0;

// Sincronización asíncrona en Core 0 y mutex para acceso seguro a LittleFS
SemaphoreHandle_t fsMutex = nullptr;
SemaphoreHandle_t syncMutex = nullptr;
TaskHandle_t syncTaskHandle = nullptr;
volatile bool isSyncing = false;
volatile bool lastSyncOk = true;
String lastSyncMsg = "";

// Máquina de estados no bloqueante para parpadeo de confirmación del LED
uint8_t ledBlinkStep = 0;
unsigned long ledBlinkTimer = 0;

void triggerLedBlink() {
  ledBlinkStep = 1;
  ledBlinkTimer = millis();
  digitalWrite(LED_AZUL, LOW);
}

void serviceLedBlink() {
  if (ledBlinkStep == 0) return;
  unsigned long now = millis();
  if (ledBlinkStep == 1 && now - ledBlinkTimer >= 50) {
    digitalWrite(LED_AZUL, HIGH);
    ledBlinkStep = 2;
    ledBlinkTimer = now;
  } else if (ledBlinkStep == 2 && now - ledBlinkTimer >= 100) {
    digitalWrite(LED_AZUL, LOW);
    ledBlinkStep = 3;
    ledBlinkTimer = now;
  } else if (ledBlinkStep == 3 && now - ledBlinkTimer >= 100) {
    digitalWrite(LED_AZUL, HIGH);
    ledBlinkStep = 4;
    ledBlinkTimer = now;
  } else if (ledBlinkStep == 4 && now - ledBlinkTimer >= 100) {
    digitalWrite(LED_AZUL, !isOfflineMode ? HIGH : LOW);
    ledBlinkStep = 0;
  }
}

// --- FUNCIONES AUXILIARES ---
String escapeJson(const String& input) {
  String out;
  out.reserve(input.length() + 8);
  for (size_t i = 0; i < input.length(); i++) {
    char c = input[i];
    if (c == '\\') out += "\\\\";
    else if (c == '\"') out += "\\\"";
    else if (c == '\n') out += "\\n";
    else if (c == '\r') out += "\\r";
    else if (c == '\t') out += "\\t";
    else out += c;
  }
  return out;
}

String cleanString(String input, char charToRemove) {
  String output = "";
  for (size_t i = 0; i < input.length(); i++) {
    if (input[i] != charToRemove) output += input[i];
  }
  return output;
}

String adifTag(const String& tag, const String& value) {
  if (value.length() == 0) return "";
  return "<" + tag + ":" + String(value.length()) + ">" + value + " ";
}

String extractAdifField(const String& line, const String& upperLine, const char* upperTag) {
  String pattern;
  pattern.reserve(24);
  pattern = "<";
  pattern += upperTag;
  pattern += ":";
  int pos = upperLine.indexOf(pattern);
  if (pos < 0) return "";
  int colonPos = pos + pattern.length();
  int gtPos = upperLine.indexOf('>', colonPos);
  if (gtPos < 0) return "";
  int len = upperLine.substring(colonPos, gtPos).toInt();
  if (len <= 0) return "";
  int start = gtPos + 1;
  if (start >= (int)line.length()) return "";
  int end = min(start + len, (int)line.length());
  return line.substring(start, end);
}

String defaultRstForMode(const String& modeUpper) {
  if (modeUpper == "CW" || modeUpper == "RTTY" || modeUpper == "PSK31" ||
      modeUpper == "PSK63" || modeUpper == "BPSK" || modeUpper == "FT8" ||
      modeUpper == "FT4" || modeUpper == "JS8" || modeUpper == "MFSK" ||
      modeUpper == "OLIVIA" || modeUpper == "HELL") {
    return "599";
  }
  return "59";
}

String buildAdifEntry(String call, String mygrid, String band, String mode, String freq,
                      String freqRx, String bandRx, String rstS, String rstR, String grid,
                      String qsoDate, String qsoTime, String prog, String myref, String ref, String sat) {
  call.trim(); call.toUpperCase();
  mygrid.trim(); mygrid.toUpperCase();
  band.trim(); band.toLowerCase();
  mode.trim(); mode.toUpperCase();
  freq.trim(); freq.replace(',', '.');
  freqRx.trim(); freqRx.replace(',', '.');
  bandRx.trim(); bandRx.toLowerCase();
  rstS.trim(); rstR.trim();
  if (rstS.length() == 0) rstS = defaultRstForMode(mode);
  if (rstR.length() == 0) rstR = defaultRstForMode(mode);
  grid.trim(); grid.toUpperCase();
  qsoDate = cleanString(qsoDate, '-'); qsoDate.trim();
  qsoTime = cleanString(qsoTime, ':'); qsoTime.trim();
  prog.trim(); prog.toUpperCase();
  myref.trim(); myref.toUpperCase();
  ref.trim(); ref.toUpperCase();
  sat.trim(); sat.toUpperCase();

  String adif;
  adif.reserve(256);
  adif += adifTag("CALL", call);
  adif += adifTag("MY_GRIDSQUARE", mygrid);
  adif += adifTag("BAND", band);
  adif += adifTag("MODE", mode);
  adif += adifTag("FREQ", freq);
  adif += adifTag("RST_SENT", rstS);
  adif += adifTag("RST_RCVD", rstR);
  adif += adifTag("GRIDSQUARE", grid);
  adif += adifTag("QSO_DATE", qsoDate);
  adif += adifTag("TIME_ON", qsoTime);

  if (prog == "POTA") {
    if (myref.length() > 0) {
      adif += adifTag("MY_SIG", "POTA");
      adif += adifTag("MY_SIG_INFO", myref);
      adif += adifTag("MY_POTA_REF", myref);
    }
    if (ref.length() > 0) {
      adif += adifTag("SIG", "POTA");
      adif += adifTag("SIG_INFO", ref);
      adif += adifTag("POTA_REF", ref);
    }
  } else if (prog == "SOTA") {
    if (myref.length() > 0) {
      adif += adifTag("MY_SIG", "SOTA");
      adif += adifTag("MY_SIG_INFO", myref);
      adif += adifTag("MY_SOTA_REF", myref);
    }
    if (ref.length() > 0) {
      adif += adifTag("SIG", "SOTA");
      adif += adifTag("SIG_INFO", ref);
      adif += adifTag("SOTA_REF", ref);
    }
  } else if (prog == "SAT") {
    adif += adifTag("PROP_MODE", "SAT");
    adif += adifTag("SAT_NAME", sat);
    if (freqRx.length() > 0) {
      adif += adifTag("FREQ_RX", freqRx);
      adif += adifTag("BAND_RX", bandRx);
    }
  }

  adif += "<EOR>\n";
  return adif;
}

void refreshCachedCounts() {
  cachedLogCount = 0;
  cachedQueueCount = 0;

  if (LittleFS.exists(logFile)) {
    File f = LittleFS.open(logFile, "r");
    if (f) {
      while (f.available()) {
        String l = f.readStringUntil('\n');
        l.toUpperCase();
        if (l.indexOf("<EOR>") >= 0) cachedLogCount++;
      }
      f.close();
    }
  }

  if (LittleFS.exists(queueFile)) {
    File q = LittleFS.open(queueFile, "r");
    if (q) {
      while (q.available()) {
        String l = q.readStringUntil('\n');
        l.trim();
        if (l.length() > 10) cachedQueueCount++;
      }
      q.close();
    }
  }
}

std::vector<String> loadQueuedAdifList() {
  std::vector<String> list;
  if (cachedQueueCount == 0 || !LittleFS.exists(queueFile)) return list;
  File queue = LittleFS.open(queueFile, "r");
  if (!queue) return list;
  while (queue.available()) {
    String line = queue.readStringUntil('\n');
    line.trim();
    if (line.length() > 10) {
      int sepIndex = line.indexOf('|');
      String qsoAdif = (sepIndex > 0 && sepIndex < 15) ? line.substring(sepIndex + 1) : line;
      qsoAdif.trim();
      list.push_back(qsoAdif);
    }
  }
  queue.close();
  return list;
}

bool updateQueueEntry(const String& oldAdifTrimmed, const String& newAdifTrimmed, bool removeOnly) {
  if (!LittleFS.exists(queueFile)) return false;
  File queue = LittleFS.open(queueFile, "r");
  if (!queue) return false;
  File tmp = LittleFS.open("/queue_tmp.adi", FILE_WRITE);
  if (!tmp) { queue.close(); return false; }

  bool found = false;
  int remaining = 0;
  while (queue.available()) {
    String line = queue.readStringUntil('\n');
    line.trim();
    if (line.length() <= 10) continue;

    int sepIndex = line.indexOf('|');
    String stId = currentStationId;
    String qsoAdif = line;
    if (sepIndex > 0 && sepIndex < 15) {
      stId = line.substring(0, sepIndex);
      qsoAdif = line.substring(sepIndex + 1);
    }
    qsoAdif.trim();

    if (!found && qsoAdif == oldAdifTrimmed) {
      found = true;
      if (!removeOnly) {
        tmp.println(stId + "|" + newAdifTrimmed);
        remaining++;
      }
    } else {
      tmp.println(stId + "|" + qsoAdif);
      remaining++;
    }
  }
  queue.close();
  tmp.close();

  LittleFS.remove(queueFile);
  if (remaining > 0) {
    LittleFS.rename("/queue_tmp.adi", queueFile);
  } else {
    LittleFS.remove("/queue_tmp.adi");
  }
  cachedQueueCount = remaining;
  return found;
}

void initLittleFS() {
  if (!LittleFS.begin(true)) {
    Serial.println("Error mounting LittleFS");
    return;
  }
  if (!LittleFS.exists(logFile)) {
    File file = LittleFS.open(logFile, FILE_WRITE);
    if (file) {
      file.print(adifHeader);
      file.close();
    }
  }
  if (LittleFS.exists(stationIdFile)) {
    File f = LittleFS.open(stationIdFile, "r");
    if (f) {
      String savedId = f.readStringUntil('\n');
      savedId.trim();
      if (savedId.length() > 0) {
        currentStationId = savedId;
        hasSavedStationId = true;
        Serial.println("ID de libro Wavelog recuperado de memoria: " + currentStationId);
      }
      f.close();
    }
  }
  refreshCachedCounts();
}

void saveStationId(String id) {
  id.trim();
  if (id.length() == 0) return;
  currentStationId = id;
  hasSavedStationId = true;
  File f = LittleFS.open(stationIdFile, FILE_WRITE);
  if (f) {
    f.println(currentStationId);
    f.close();
  }
}

void loadSavedWiFi() {
  if (LittleFS.exists(wifiFile)) {
    File file = LittleFS.open(wifiFile, "r");
    Serial.println("Loading saved custom WiFi networks...");
    while (file.available()) {
      String ssid = file.readStringUntil('\n');
      String pass = file.readStringUntil('\n');
      ssid.trim();
      pass.trim();
      if (ssid.length() > 0) {
        wifiMulti.addAP(ssid.c_str(), pass.c_str());
        Serial.println(" - Network added: " + ssid);
      }
    }
    file.close();
  }
}

// --- CONSULTA DE LIBROS / PERFILES DE WAVELOG ---
String getStationInfoUrl() {
  String url = String(wavelog_api_url);
  url.trim();
  if (url.endsWith("/")) url.remove(url.length() - 1);
  if (url.endsWith("/qso")) url.remove(url.length() - 4);
  return url + "/station_info/" + String(wavelog_api_key);
}

String fetchWavelogStations(bool forceRefresh) {
  bool online = (WiFi.status() == WL_CONNECTED && !isOfflineMode);
  String stationsJson = "[]";

  if (!forceRefresh && LittleFS.exists(stationsCacheFile)) {
    File cache = LittleFS.open(stationsCacheFile, "r");
    if (cache) {
      String cachedData = cache.readString();
      cachedData.trim();
      if (cachedData.startsWith("[")) {
        stationsJson = cachedData;
        cache.close();
        return "{\"selected\":\"" + escapeJson(currentStationId) + "\",\"hasSaved\":" + String(hasSavedStationId ? "true" : "false") + ",\"online\":" + String(online ? "true" : "false") + ",\"stations\":" + stationsJson + "}";
      }
      cache.close();
    }
  }

  if (online) {
    WiFiClientSecure client;
    client.setInsecure();
    HTTPClient https;
    https.setTimeout(5000);

    String infoUrl = getStationInfoUrl();
    Serial.println("Consultando libros disponibles en Wavelog...");

    if (https.begin(client, infoUrl)) {
      int httpCode = https.GET();
      if (httpCode >= 200 && httpCode < 300) {
        String payload = https.getString();
        payload.trim();
        if (payload.startsWith("[")) {
          stationsJson = payload;
          File cache = LittleFS.open(stationsCacheFile, FILE_WRITE);
          if (cache) {
            cache.print(stationsJson);
            cache.close();
          }
          Serial.println("Perfiles de Wavelog guardados en caché local.");
        } else {
          Serial.println("Respuesta inesperada en station_info: " + payload);
        }
      } else {
        Serial.printf("Error al consultar station_info: HTTP %d\n", httpCode);
      }
      https.end();
    }
  }

  if (stationsJson == "[]" && LittleFS.exists(stationsCacheFile)) {
    File cache = LittleFS.open(stationsCacheFile, "r");
    if (cache) {
      String cachedData = cache.readString();
      cachedData.trim();
      if (cachedData.startsWith("[")) stationsJson = cachedData;
      cache.close();
    }
  }

  return "{\"selected\":\"" + escapeJson(currentStationId) + "\",\"hasSaved\":" + String(hasSavedStationId ? "true" : "false") + ",\"online\":" + String(online ? "true" : "false") + ",\"stations\":" + stationsJson + "}";
}

// --- FUNCIÓN DE ENVÍO A WAVELOG (API REST) ---
bool sendQsoToWavelog(String adifString, String targetStationId) {
  if (WiFi.status() == WL_CONNECTED) {
    WiFiClientSecure client;
    client.setInsecure();
    HTTPClient https;
    https.setTimeout(5000);

    Serial.println("Enviando QSO a Wavelog (Libro ID: " + targetStationId + ")...");

    if (https.begin(client, wavelog_api_url)) {
      https.addHeader("Content-Type", "application/json");
      adifString.trim();

      String jsonPayload;
      jsonPayload.reserve(adifString.length() + 128);
      jsonPayload = "{\"key\":\"" + escapeJson(String(wavelog_api_key)) + "\",";
      jsonPayload += "\"station_profile_id\":\"" + escapeJson(targetStationId) + "\",";
      jsonPayload += "\"type\":\"adif\",";
      jsonPayload += "\"string\":\"" + escapeJson(adifString) + "\"}";

      int httpResponseCode = https.POST(jsonPayload);
      String respBody = https.getString();
      https.end();

      if (httpResponseCode >= 200 && httpResponseCode < 300) {
        Serial.printf("Respuesta Wavelog API: Éxito (Código %d)\n", httpResponseCode);
        return true;
      } else {
        Serial.printf("Error enviando a Wavelog: Código HTTP %d - %s\n", httpResponseCode, respBody.c_str());
      }
    } else {
      Serial.println("Error de conexión con el servidor de Wavelog.");
    }
  } else {
    Serial.println("No hay WiFi. El QSO solo se guardará en memoria local.");
  }
  return false;
}

// --- LÓGICA DE SINCRONIZACIÓN DE LA COLA (SEGURA CON MUTEX Y NO BLOQUEANTE) ---
void processQueueOnce(int& successCount, int& failCount, String& message) {
  successCount = 0;
  failCount = 0;

  if (isOfflineMode || WiFi.status() != WL_CONNECTED) {
    message = "Error: No hay conexión a Internet. Conéctate a un WiFi primero.";
    lastSyncOk = false;
    lastSyncMsg = message;
    return;
  }

  int skip = 0;
  while (true) {
    String qsoStationId = currentStationId;
    String qsoAdif = "";
    bool hasItem = false;

    if (fsMutex) xSemaphoreTake(fsMutex, portMAX_DELAY);
    if (LittleFS.exists(queueFile)) {
      File queue = LittleFS.open(queueFile, "r");
      if (queue) {
        int seen = 0;
        while (queue.available()) {
          String line = queue.readStringUntil('\n');
          line.trim();
          if (line.length() > 10) {
            if (seen == skip) {
              int sepIndex = line.indexOf('|');
              if (sepIndex > 0 && sepIndex < 15) {
                qsoStationId = line.substring(0, sepIndex);
                qsoAdif = line.substring(sepIndex + 1);
              } else {
                qsoAdif = line;
              }
              qsoAdif.trim();
              hasItem = true;
              break;
            }
            seen++;
          }
        }
        queue.close();
      }
    }
    if (fsMutex) xSemaphoreGive(fsMutex);

    if (!hasItem) break;

    if (sendQsoToWavelog(qsoAdif + "\n", qsoStationId)) {
      if (fsMutex) xSemaphoreTake(fsMutex, portMAX_DELAY);
      updateQueueEntry(qsoAdif, "", true);
      if (fsMutex) xSemaphoreGive(fsMutex);
      successCount++;
      vTaskDelay(pdMS_TO_TICKS(30));
    } else {
      failCount++;
      skip++;
    }
  }

  if (successCount == 0 && failCount == 0) {
    message = "No hay QSOs pendientes de sincronizar.";
  } else {
    message = "Sincronización completada. Subidos: " + String(successCount) + ", Fallidos: " + String(failCount);
  }
  lastSyncOk = (failCount == 0);
  lastSyncMsg = message;
  Serial.println(message);
}

void wavelogSyncTask(void* param) {
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    vTaskDelay(pdMS_TO_TICKS(300)); // Pequeña pausa para dejar responder al WebServer y agrupar pileups
    if (isOfflineMode || WiFi.status() != WL_CONNECTED || cachedQueueCount == 0) continue;
    if (syncMutex && xSemaphoreTake(syncMutex, 0) == pdTRUE) {
      isSyncing = true;
      int up = 0, fl = 0;
      String msg;
      processQueueOnce(up, fl, msg);
      isSyncing = false;
      xSemaphoreGive(syncMutex);
    }
  }
}

// --- CONTROLADORES DE RUTAS WEB ---
void handleRoot() {
  static const String uiEtag = String("\"v5-") + String(HTML_GZ_LEN) + "-" + String(__TIME__) + "\"";
  server.sendHeader("ETag", uiEtag);
  server.sendHeader("Cache-Control", "no-cache");
  if (server.hasHeader("If-None-Match") && server.header("If-None-Match") == uiEtag) {
    server.send(304, "text/plain", "");
    return;
  }
  server.sendHeader("Content-Encoding", "gzip");
  server.send_P(200, "text/html; charset=utf-8", (const char*)HTML_GZ, HTML_GZ_LEN);
}

void handleGetStations() {
  bool forceRefresh = (server.hasArg("refresh") && server.arg("refresh") == "1");
  server.send(200, "application/json", fetchWavelogStations(forceRefresh));
}

void handleSetStation() {
  if (server.hasArg("station_id")) {
    saveStationId(server.arg("station_id"));
    Serial.println("Libro activo de Wavelog cambiado a ID: " + currentStationId);
    server.send(200, "text/plain", "OK");
  } else {
    server.send(400, "text/plain", "Missing station_id");
  }
}

void handleSyncStatus() {
  bool online = (WiFi.status() == WL_CONNECTED && !isOfflineMode);
  String json = "{\"pendingCount\":" + String(cachedQueueCount) +
                ",\"syncing\":" + String(isSyncing ? "true" : "false") +
                ",\"lastOk\":" + String(lastSyncOk ? "true" : "false") +
                ",\"online\":" + String(online ? "true" : "false") +
                ",\"message\":\"" + escapeJson(lastSyncMsg) + "\"}";
  server.send(200, "application/json", json);
}

void handleSync() {
  int uploaded = 0, failed = 0;
  String msg;
  if (syncMutex && xSemaphoreTake(syncMutex, pdMS_TO_TICKS(10000)) == pdTRUE) {
    isSyncing = true;
    processQueueOnce(uploaded, failed, msg);
    isSyncing = false;
    xSemaphoreGive(syncMutex);
  } else {
    msg = "Sincronización ya en curso.";
  }
  bool ok = (!isOfflineMode && WiFi.status() == WL_CONNECTED && failed == 0);
  String json = "{\"ok\":" + String(ok ? "true" : "false") +
                ",\"uploaded\":" + String(uploaded) +
                ",\"failed\":" + String(failed) +
                ",\"pendingCount\":" + String(cachedQueueCount) +
                ",\"message\":\"" + escapeJson(msg) + "\"}";
  server.send(200, "application/json", json);
}

void handleGetTime() {
  time_t now;
  time(&now);
  struct tm timeinfo;
  gmtime_r(&now, &timeinfo);

  char dateStr[16];
  char timeStr[16];
  strftime(dateStr, sizeof(dateStr), "%Y-%m-%d", &timeinfo);
  strftime(timeStr, sizeof(timeStr), "%H:%M:%S", &timeinfo);

  String json = "{\"date\":\"" + String(dateStr) + "\",\"time\":\"" + String(timeStr) + "\"}";
  server.send(200, "application/json", json);
}

void handleSetTime() {
  if (server.hasArg("sysdate") && server.hasArg("systime")) {
    int yr, mo, dy, hr, mn, sec = 0;
    sscanf(server.arg("sysdate").c_str(), "%d-%d-%d", &yr, &mo, &dy);
    sscanf(server.arg("systime").c_str(), "%d:%d:%d", &hr, &mn, &sec);

    struct tm t = {0};
    t.tm_year = yr - 1900;
    t.tm_mon = mo - 1;
    t.tm_mday = dy;
    t.tm_hour = hr;
    t.tm_min = mn;
    t.tm_sec = sec;

    time_t timeSinceEpoch = mktime(&t);
    struct timeval now = { .tv_sec = timeSinceEpoch };
    settimeofday(&now, NULL);
  }
  server.sendHeader("Location", "/");
  server.send(303);
}

void handleAddWiFi() {
  if (server.hasArg("ssid") && server.hasArg("password")) {
    String ssid = server.arg("ssid");
    String pass = server.arg("password");
    ssid.trim(); pass.trim();
    if (ssid.length() > 0) {
      File f = LittleFS.open(wifiFile, FILE_APPEND);
      if (f) {
        f.println(ssid);
        f.println(pass);
        f.close();
        wifiMulti.addAP(ssid.c_str(), pass.c_str());
        Serial.println("New WiFi network saved: " + ssid);
      }
    }
  }
  server.sendHeader("Location", "/");
  server.send(303);
  delay(1000);
  ESP.restart();
}

void handleScanWiFi() {
  int n = WiFi.scanNetworks(false, true);
  String json = "[";
  if (n > 0) {
    bool first = true;
    for (int i = 0; i < n; ++i) {
      String ssid = WiFi.SSID(i);
      if (ssid.length() > 0) {
        if (!first) json += ",";
        json += "{\"ssid\":\"" + escapeJson(ssid) + "\",\"rssi\":" + String(WiFi.RSSI(i)) + "}";
        first = false;
      }
    }
  }
  json += "]";
  server.send(200, "application/json", json);
  WiFi.scanDelete();
}

void handleGetSavedWiFi() {
  String json = "[";
  if (LittleFS.exists(wifiFile)) {
    File file = LittleFS.open(wifiFile, "r");
    bool first = true;
    while (file.available()) {
      String ssid = file.readStringUntil('\n');
      String pass = file.readStringUntil('\n');
      ssid.trim(); pass.trim();
      if (ssid.length() > 0) {
        if (!first) json += ",";
        json += "\"" + escapeJson(ssid) + "\"";
        first = false;
      }
    }
    file.close();
  }
  json += "]";
  server.send(200, "application/json", json);
}

void handleDeleteWiFi() {
  if (server.hasArg("ssid")) {
    String targetSSID = server.arg("ssid");
    if (LittleFS.exists(wifiFile)) {
      File file = LittleFS.open(wifiFile, "r");
      File tempFile = LittleFS.open("/wifi_tmp.txt", FILE_WRITE);
      bool modified = false;
      while (file.available()) {
        String ssid = file.readStringUntil('\n');
        String pass = file.readStringUntil('\n');
        ssid.trim(); pass.trim();
        if (ssid.length() > 0) {
          if (ssid == targetSSID) {
            modified = true;
            Serial.println("Deleting network: " + ssid);
          } else {
            tempFile.println(ssid);
            tempFile.println(pass);
          }
        }
      }
      file.close();
      tempFile.close();
      if (modified) {
        LittleFS.remove(wifiFile);
        LittleFS.rename("/wifi_tmp.txt", wifiFile);
      } else {
        LittleFS.remove("/wifi_tmp.txt");
      }
    }
  }
  server.send(200, "text/plain", "Network deleted. Rebooting...");
  delay(1000);
  ESP.restart();
}

// --- GET /getlog (STREAMING JSON EN CHUNKS) ---
void handleGetLog() {
  bool online = (WiFi.status() == WL_CONNECTED && !isOfflineMode);
  if (fsMutex) xSemaphoreTake(fsMutex, portMAX_DELAY);
  std::vector<String> queuedList = loadQueuedAdifList();

  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "application/json", "");

  String chunk;
  chunk.reserve(1280);
  chunk = "{\"online\":" + String(online ? "true" : "false") +
          ",\"pendingCount\":" + String(cachedQueueCount) +
          ",\"freeHeap\":" + String(ESP.getFreeHeap()) +
          ",\"qsos\":[";

  int idx = 0;
  if (LittleFS.exists(logFile)) {
    File file = LittleFS.open(logFile, "r");
    if (file) {
      bool first = true;
      while (file.available()) {
        String line = file.readStringUntil('\n');
        line.trim();
        String upper = line;
        upper.toUpperCase();
        if (upper.indexOf("<EOR>") < 0) continue;

        String call = extractAdifField(line, upper, "CALL");
        String mygrid = extractAdifField(line, upper, "MY_GRIDSQUARE");
        String band = extractAdifField(line, upper, "BAND");
        band.toLowerCase();
        String mode = extractAdifField(line, upper, "MODE");
        String freq = extractAdifField(line, upper, "FREQ");
        String freqRx = extractAdifField(line, upper, "FREQ_RX");
        String bandRx = extractAdifField(line, upper, "BAND_RX");
        bandRx.toLowerCase();
        String rstS = extractAdifField(line, upper, "RST_SENT");
        String rstR = extractAdifField(line, upper, "RST_RCVD");
        String grid = extractAdifField(line, upper, "GRIDSQUARE");
        String date = extractAdifField(line, upper, "QSO_DATE");
        String timeStr = extractAdifField(line, upper, "TIME_ON");

        String propMode = extractAdifField(line, upper, "PROP_MODE");
        String sat = extractAdifField(line, upper, "SAT_NAME");
        String mySig = extractAdifField(line, upper, "MY_SIG");
        String sig = extractAdifField(line, upper, "SIG");
        String myPota = extractAdifField(line, upper, "MY_POTA_REF");
        String pota = extractAdifField(line, upper, "POTA_REF");
        String mySota = extractAdifField(line, upper, "MY_SOTA_REF");
        String sota = extractAdifField(line, upper, "SOTA_REF");
        String mySigInfo = extractAdifField(line, upper, "MY_SIG_INFO");
        String sigInfo = extractAdifField(line, upper, "SIG_INFO");

        String prog = "";
        String myref = "";
        String ref = "";
        propMode.toUpperCase(); mySig.toUpperCase(); sig.toUpperCase();

        if (propMode == "SAT" || sat.length() > 0) {
          prog = "SAT";
        } else if (mySig == "POTA" || sig == "POTA" || myPota.length() > 0 || pota.length() > 0) {
          prog = "POTA";
          myref = myPota.length() > 0 ? myPota : mySigInfo;
          ref = pota.length() > 0 ? pota : sigInfo;
        } else if (mySig == "SOTA" || sig == "SOTA" || mySota.length() > 0 || sota.length() > 0) {
          prog = "SOTA";
          myref = mySota.length() > 0 ? mySota : mySigInfo;
          ref = sota.length() > 0 ? sota : sigInfo;
        }

        bool queued = false;
        for (size_t i = 0; i < queuedList.size(); i++) {
          if (queuedList[i] == line) { queued = true; break; }
        }

        if (!first) chunk += ",";
        chunk += "{\"index\":" + String(idx) +
                 ",\"call\":\"" + escapeJson(call) + "\"" +
                 ",\"mygrid\":\"" + escapeJson(mygrid) + "\"" +
                 ",\"band\":\"" + escapeJson(band) + "\"" +
                 ",\"mode\":\"" + escapeJson(mode) + "\"" +
                 ",\"freq\":\"" + escapeJson(freq) + "\"" +
                 ",\"freq_rx\":\"" + escapeJson(freqRx) + "\"" +
                 ",\"band_rx\":\"" + escapeJson(bandRx) + "\"" +
                 ",\"rst_s\":\"" + escapeJson(rstS) + "\"" +
                 ",\"rst_r\":\"" + escapeJson(rstR) + "\"" +
                 ",\"grid\":\"" + escapeJson(grid) + "\"" +
                 ",\"date\":\"" + escapeJson(date) + "\"" +
                 ",\"time\":\"" + escapeJson(timeStr) + "\"" +
                 ",\"prog\":\"" + escapeJson(prog) + "\"" +
                 ",\"myref\":\"" + escapeJson(myref) + "\"" +
                 ",\"ref\":\"" + escapeJson(ref) + "\"" +
                 ",\"sat\":\"" + escapeJson(sat) + "\"" +
                 ",\"queued\":" + String(queued ? "true" : "false") + "}";

        if (chunk.length() >= 1024) {
          server.sendContent(chunk);
          chunk = "";
        }
        first = false;
        idx++;
      }
      file.close();
    }
  }

  cachedLogCount = idx;
  if (fsMutex) xSemaphoreGive(fsMutex);
  chunk += "],\"totalCount\":" + String(idx) + "}";
  server.sendContent(chunk);
  server.sendContent("");
}

// --- LOGGING INSTANTÁNEO LOCAL-FIRST (POST /log) ---
void handleLog() {
  if (!server.hasArg("call") || !server.hasArg("band") || !server.hasArg("mode") || !server.hasArg("freq")) {
    server.send(400, "application/json", "{\"ok\":false,\"error\":\"Missing form data\"}");
    return;
  }

  String adifEntry = buildAdifEntry(
    server.arg("call"), server.arg("mygrid"), server.arg("band"), server.arg("mode"),
    server.arg("freq"), server.arg("freq_rx"), server.arg("band_rx"),
    server.arg("rst_s"), server.arg("rst_r"), server.arg("grid"),
    server.arg("qsodate"), server.arg("qsotime"),
    server.arg("prog"), server.arg("myref"), server.arg("ref"), server.arg("sat")
  );

  int qsoIndex = 0;
  bool writeOk = false;

  if (fsMutex) xSemaphoreTake(fsMutex, portMAX_DELAY);
  qsoIndex = cachedLogCount;
  File file = LittleFS.open(logFile, FILE_APPEND);
  if (file) {
    file.print(adifEntry);
    file.close();
    cachedLogCount++;
    writeOk = true;

    File queue = LittleFS.open(queueFile, FILE_APPEND);
    if (queue) {
      String cleanAdif = adifEntry;
      cleanAdif.trim();
      queue.println(currentStationId + "|" + cleanAdif);
      queue.close();
      cachedQueueCount++;
    }
  }
  if (fsMutex) xSemaphoreGive(fsMutex);

  if (!writeOk) {
    server.send(500, "application/json", "{\"ok\":false,\"error\":\"LittleFS write error\"}");
    return;
  }

  triggerLedBlink();
  bool asyncSync = (!isOfflineMode && WiFi.status() == WL_CONNECTED && syncTaskHandle != nullptr);
  if (asyncSync) {
    xTaskNotifyGive(syncTaskHandle);
  }

  String json = "{\"ok\":true,\"synced\":false,\"queued\":true,\"asyncSync\":" +
                String(asyncSync ? "true" : "false") +
                ",\"pendingCount\":" + String(cachedQueueCount) +
                ",\"index\":" + String(qsoIndex) + "}";
  server.send(200, "application/json", json);
}

// --- EDITAR QSO (POST /editqso) ---
void handleEditQso() {
  if (!server.hasArg("index") || !server.hasArg("call") || !server.hasArg("band") || !server.hasArg("mode") || !server.hasArg("freq")) {
    server.send(400, "application/json", "{\"ok\":false,\"error\":\"Missing parameters\"}");
    return;
  }
  int targetIdx = server.arg("index").toInt();
  if (targetIdx < 0 || !LittleFS.exists(logFile)) {
    server.send(404, "application/json", "{\"ok\":false,\"error\":\"Not found\"}");
    return;
  }

  String newAdif = buildAdifEntry(
    server.arg("call"), server.arg("mygrid"), server.arg("band"), server.arg("mode"),
    server.arg("freq"), server.arg("freq_rx"), server.arg("band_rx"),
    server.arg("rst_s"), server.arg("rst_r"), server.arg("grid"),
    server.arg("qsodate"), server.arg("qsotime"),
    server.arg("prog"), server.arg("myref"), server.arg("ref"), server.arg("sat")
  );
  String newAdifTrimmed = newAdif;
  newAdifTrimmed.trim();

  if (fsMutex) xSemaphoreTake(fsMutex, portMAX_DELAY);
  File in = LittleFS.open(logFile, "r");
  File out = LittleFS.open("/log_tmp.adi", FILE_WRITE);
  if (!in || !out) {
    if (in) in.close();
    if (out) out.close();
    if (fsMutex) xSemaphoreGive(fsMutex);
    server.send(500, "application/json", "{\"ok\":false,\"error\":\"FS error\"}");
    return;
  }

  int currentIdx = 0;
  bool found = false;
  String oldAdifTrimmed = "";

  while (in.available()) {
    String line = in.readStringUntil('\n');
    String upper = line;
    upper.toUpperCase();
    if (upper.indexOf("<EOR>") >= 0) {
      if (currentIdx == targetIdx) {
        found = true;
        oldAdifTrimmed = line;
        oldAdifTrimmed.trim();
        out.print(newAdif);
      } else {
        out.println(line);
      }
      currentIdx++;
    } else {
      if (line.length() > 0) out.println(line);
    }
  }
  in.close();
  out.close();

  if (!found) {
    LittleFS.remove("/log_tmp.adi");
    if (fsMutex) xSemaphoreGive(fsMutex);
    server.send(404, "application/json", "{\"ok\":false,\"error\":\"Index out of range\"}");
    return;
  }

  LittleFS.remove(logFile);
  LittleFS.rename("/log_tmp.adi", logFile);
  cachedLogCount = currentIdx;

  bool wasQueued = updateQueueEntry(oldAdifTrimmed, newAdifTrimmed, false);
  if (fsMutex) xSemaphoreGive(fsMutex);

  String json = "{\"ok\":true,\"wasQueued\":" + String(wasQueued ? "true" : "false") +
                ",\"pendingCount\":" + String(cachedQueueCount) +
                ",\"totalCount\":" + String(currentIdx) + "}";
  server.send(200, "application/json", json);
}

// --- BORRAR QSO (POST /deleteqso) ---
void handleDeleteQso() {
  if (!server.hasArg("index")) {
    server.send(400, "application/json", "{\"ok\":false,\"error\":\"Missing index\"}");
    return;
  }
  int targetIdx = server.arg("index").toInt();
  if (targetIdx < 0 || !LittleFS.exists(logFile)) {
    server.send(404, "application/json", "{\"ok\":false,\"error\":\"Not found\"}");
    return;
  }

  if (fsMutex) xSemaphoreTake(fsMutex, portMAX_DELAY);
  File in = LittleFS.open(logFile, "r");
  File out = LittleFS.open("/log_tmp.adi", FILE_WRITE);
  if (!in || !out) {
    if (in) in.close();
    if (out) out.close();
    if (fsMutex) xSemaphoreGive(fsMutex);
    server.send(500, "application/json", "{\"ok\":false,\"error\":\"FS error\"}");
    return;
  }

  int currentIdx = 0;
  int totalRemaining = 0;
  bool found = false;
  String oldAdifTrimmed = "";

  while (in.available()) {
    String line = in.readStringUntil('\n');
    String upper = line;
    upper.toUpperCase();
    if (upper.indexOf("<EOR>") >= 0) {
      if (currentIdx == targetIdx) {
        found = true;
        oldAdifTrimmed = line;
        oldAdifTrimmed.trim();
      } else {
        out.println(line);
        totalRemaining++;
      }
      currentIdx++;
    } else {
      if (line.length() > 0) out.println(line);
    }
  }
  in.close();
  out.close();

  if (!found) {
    LittleFS.remove("/log_tmp.adi");
    if (fsMutex) xSemaphoreGive(fsMutex);
    server.send(404, "application/json", "{\"ok\":false,\"error\":\"Index out of range\"}");
    return;
  }

  LittleFS.remove(logFile);
  LittleFS.rename("/log_tmp.adi", logFile);
  cachedLogCount = totalRemaining;

  bool wasQueued = updateQueueEntry(oldAdifTrimmed, "", true);
  if (fsMutex) xSemaphoreGive(fsMutex);

  String json = "{\"ok\":true,\"wasQueued\":" + String(wasQueued ? "true" : "false") +
                ",\"pendingCount\":" + String(cachedQueueCount) +
                ",\"totalCount\":" + String(totalRemaining) + "}";
  server.send(200, "application/json", json);
}

void handleDownload() {
  if (fsMutex) xSemaphoreTake(fsMutex, portMAX_DELAY);
  File file = LittleFS.open(logFile, "r");
  if (!file) {
    if (fsMutex) xSemaphoreGive(fsMutex);
    server.send(404, "text/plain", "Log file not found.");
    return;
  }
  server.sendHeader("Content-Type", "application/octet-stream");
  server.sendHeader("Content-Disposition", "attachment; filename=\"FWCUBE_pota_log.adi\"");
  server.sendHeader("Cache-Control", "no-store");
  server.sendHeader("Connection", "close");
  server.streamFile(file, "application/octet-stream");
  file.close();
  if (fsMutex) xSemaphoreGive(fsMutex);
}

void handleClear() {
  if (fsMutex) xSemaphoreTake(fsMutex, portMAX_DELAY);
  LittleFS.remove(logFile);
  LittleFS.remove(queueFile);
  File file = LittleFS.open(logFile, FILE_WRITE);
  if (file) {
    file.print(adifHeader);
    file.close();
  }
  cachedLogCount = 0;
  cachedQueueCount = 0;
  if (fsMutex) xSemaphoreGive(fsMutex);
  server.send(200, "text/plain", "Cleared");
}

void handleReboot() {
  server.send(200, "text/plain", "Rebooting...");
  delay(500);
  ESP.restart();
}

// --- SETUP & LOOP ---
void setup() {
  Serial.begin(115200);
  delay(500);

  pinMode(LED_AZUL, OUTPUT);
  digitalWrite(LED_AZUL, LOW);

  Serial.println("\n===========================================================");
  Serial.println("  ESP32 FIELD LOGGER ALFA V3 (c) 2026 by EA1FWG            ");
  Serial.println("           licensed under CC BY-NC-ND 4.0                  ");
  Serial.println("            visit www.fwcubelabs.radiogalena.es            ");
  Serial.println("===========================================================\n");

  fsMutex = xSemaphoreCreateMutex();
  syncMutex = xSemaphoreCreateMutex();

  initLittleFS();

  Serial.println("Initializing WiFi Scanner...");
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);

  wifiMulti.addAP("YOUR_WIFI_SSID", "YOUR_WIFI_PASSWORD"); // Change this to your home or phone hotspot WiFi details!

  loadSavedWiFi();

  Serial.println("Scanning and connecting to strongest known network...");
  int attempts = 0;
  while (wifiMulti.run() != WL_CONNECTED && attempts < 30) {
    digitalWrite(LED_AZUL, HIGH); delay(250);
    digitalWrite(LED_AZUL, LOW); delay(250);
    Serial.print(".");
    attempts++;
  }

  if (WiFi.status() == WL_CONNECTED) {
    isOfflineMode = false;
    WiFi.setSleep(false);
    digitalWrite(LED_AZUL, HIGH);

    Serial.print("\nConnected to: ");
    Serial.println(WiFi.SSID());
    Serial.print("IP Address: ");
    Serial.println(WiFi.localIP());

    if (!MDNS.begin(mdns_name)) {
      Serial.println("Error setting up MDNS responder!");
    } else {
      Serial.println("mDNS responder started.");
      Serial.print("Access Logger at: http://");
      Serial.print(mdns_name);
      Serial.println(".local");
    }

    Serial.println("Syncing time via NTP...");
    configTime(0, 0, "pool.ntp.org", "time.nist.gov");

    int retry = 0;
    while (time(nullptr) < 1000000000 && retry < 15) {
      delay(500);
      Serial.print(".");
      retry++;
    }
    if (time(nullptr) > 1000000000) {
      Serial.println("\nTime synced successfully!");
    } else {
      Serial.println("\nNTP timeout. Will rely on browser fallback.");
    }

    fetchWavelogStations(true);
  } else {
    isOfflineMode = true;
    digitalWrite(LED_AZUL, LOW);
    Serial.println("\nNo known networks found. Starting Offline Access Point...");

    WiFi.mode(WIFI_AP_STA);
    WiFi.disconnect();
    delay(100);
    WiFi.softAP(ap_ssid);
    dnsServer.start(DNS_PORT, "*", WiFi.softAPIP());
    MDNS.begin(mdns_name);

    Serial.print("Connect to WiFi network 'POTA_LOGGER', then go to: http://");
    Serial.print(mdns_name);
    Serial.println(".local");
    Serial.print("(Or fall back to http://");
    Serial.print(WiFi.softAPIP());
    Serial.println(")");
  }

  server.on("/", HTTP_GET, handleRoot);
  server.on("/generate_204", HTTP_GET, handleRoot);
  server.on("/getstations", HTTP_GET, handleGetStations);
  server.on("/setstation", HTTP_POST, handleSetStation);
  server.on("/getlog", HTTP_GET, handleGetLog);
  server.on("/log", HTTP_POST, handleLog);
  server.on("/editqso", HTTP_POST, handleEditQso);
  server.on("/deleteqso", HTTP_POST, handleDeleteQso);
  server.on("/sync", HTTP_GET, handleSync);
  server.on("/syncstatus", HTTP_GET, handleSyncStatus);
  server.on("/gettime", HTTP_GET, handleGetTime);
  server.on("/settime", HTTP_POST, handleSetTime);
  server.on("/download", HTTP_GET, handleDownload);
  server.on("/clear", HTTP_GET, handleClear);
  server.on("/addwifi", HTTP_POST, handleAddWiFi);
  server.on("/scanwifi", HTTP_GET, handleScanWiFi);
  server.on("/getsavedwifi", HTTP_GET, handleGetSavedWiFi);
  server.on("/deletewifi", HTTP_POST, handleDeleteWiFi);
  server.on("/reboot", HTTP_GET, handleReboot);

  server.onNotFound(handleRoot);

  xTaskCreatePinnedToCore(wavelogSyncTask, "wlSync", 8192, NULL, 1, &syncTaskHandle, 0);
  if (!isOfflineMode && cachedQueueCount > 0 && syncTaskHandle != nullptr) {
    xTaskNotifyGive(syncTaskHandle);
  }

  const char* headerKeys[] = {"If-None-Match"};
  server.collectHeaders(headerKeys, 1);
  server.enableDelay(false);
  server.begin();
  Serial.println("Web Server Started.");
  Serial.printf("Free Heap: %u bytes\n", ESP.getFreeHeap());
}

void loop() {
  if (isOfflineMode) {
    dnsServer.processNextRequest();
  }
  server.handleClient();
  serviceLedBlink();
  delay(2);
}
