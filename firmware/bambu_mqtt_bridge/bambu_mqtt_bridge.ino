/*
 * Bambu Cloud Monitor — Headless ESP32 → BunkerM MQTT Bridge (v1.0)
 * Hardware: ESP32-S3 (also auto-supports ESP32-C3 SuperMini & ESP32-WROOM)
 *
 * Bridges read-only Bambu Lab LAN telemetry (MQTTS :8883) to a remote
 * BunkerM MQTT broker so a Cloudflare-hosted web dashboard can display
 * live print status from anywhere in the world.
 *
 * Configuration:
 *   Copy .env.example -> .env, fill in your values, then run:
 *     .\scripts\sync-env.ps1
 *   to generate firmware/bambu_mqtt_bridge/secrets.h (gitignored).
 *
 * Reference:
 *   Telemetry parser & alert decoder adapted from
 *   esp32-wireless-timelapse-capture/sketches/bambu_monitor/bambu_monitor.ino
 */

#include <WiFi.h>
#include <WiFiUdp.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <esp_random.h>
#include <strings.h>

#if __has_include("secrets.h")
  #include "secrets.h"
#else
  #warning "secrets.h not found — using secrets.example.h placeholder values. Run scripts/sync-env.ps1 first."
  #include "secrets.example.h"
#endif

// ==========================================
// Board-Specific Hardware Definitions
// ==========================================
#if defined(CONFIG_IDF_TARGET_ESP32C3)
  const int LED_PIN         = 8;     // Built-in Blue LED (active LOW)
  const bool LED_ACTIVE_LOW = true;
  #define BOARD_VARIANT_NAME "ESP32-C3 SuperMini"
#elif defined(CONFIG_IDF_TARGET_ESP32S3)
  const int LED_PIN         = 21;
  const bool LED_ACTIVE_LOW = false;
  #define BOARD_VARIANT_NAME "ESP32-S3"
#else
  const int LED_PIN         = 2;     // Standard built-in Blue LED (active HIGH)
  const bool LED_ACTIVE_LOW = false;
  #define BOARD_VARIANT_NAME "ESP32-WROOM"
#endif

// ==========================================
// Publish & Reconnect Timings
// ==========================================
static const unsigned long MIN_PUBLISH_INTERVAL_MS   = 500UL;
static const unsigned long ACTIVE_HEARTBEAT_MS       = 5000UL;
static const unsigned long IDLE_HEARTBEAT_MS         = 15000UL;
static const unsigned long BAMBU_RETRY_INTERVAL_MS   = 10000UL;
static const unsigned long BUNKER_RETRY_INTERVAL_MS  = 5000UL;
static const unsigned long ARP_KEEPALIVE_INTERVAL_MS = 45000UL;
static const unsigned long STATUS_LOG_INTERVAL_MS    = 15000UL;

// ==========================================
// Topics (built once in setup())
// ==========================================
char topicBambuReport[96]  = "";
char topicBambuRequest[96] = "";
char topicStatus[128]      = "";
char topicAvail[128]       = "";
char topicCmd[128]         = "";

// ==========================================
// Bambu Telemetry State (fixed buffers avoid heap fragmentation)
// ==========================================
int currentLayer = -1;
int totalLayers = 0;
char gcodeState[16] = "IDLE";
char prevGcodeState[16] = "IDLE";

int mcPercent = 0;
bool hasMcPercent = false;
int remainingMinutes = 0;
bool hasRemainingTime = false;
unsigned long lastRemainingUpdateMs = 0;
char subtaskName[192] = "";
float nozzleTemp = 0.0f;
float nozzleTargetTemp = 0.0f;
float bedTemp = 0.0f;
float bedTargetTemp = 0.0f;
float chamberTemp = 0.0f;
bool hasChamberTemp = false;
int speedLevel = 2; // 1=Silent, 2=Standard, 3=Sport, 4=Ludicrous
int speedMag = 100;
int partFanPct = 0;
char filamentType[24] = "";
char filamentColor[12] = "";
char filamentSource[24] = "";
int stageCur = -1;
uint32_t printError = 0;
char hmsCode[24] = "";

unsigned long lastPushAllMs = 0;
unsigned long lastTelemetryMs = 0;
unsigned long lastBunkerPublishMs = 0;
bool statusDirty = false;
bool forceImmediatePublish = false;

// ==========================================
// Network & MQTT Clients
// ==========================================
WiFiClientSecure bambuTls;
PubSubClient bambuMqtt(bambuTls);

#if BUNKERM_USE_TLS
  WiFiClientSecure bunkerNet;
#else
  WiFiClient bunkerNet;
#endif
PubSubClient bunkerMqtt(bunkerNet);

WiFiUDP arpKeepaliveUdp;

// ==========================================
// Helpers
// ==========================================
static void copyStrTrunc(char* dst, size_t dstSize, const char* src) {
  if (!dst || dstSize == 0) return;
  if (!src) {
    dst[0] = '\0';
    return;
  }
  strncpy(dst, src, dstSize - 1);
  dst[dstSize - 1] = '\0';
}

static void formatIp(const IPAddress& ip, char* buf, size_t len) {
  snprintf(buf, len, "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
}

void ledOn()  { digitalWrite(LED_PIN, LED_ACTIVE_LOW ? LOW : HIGH); }
void ledOff() { digitalWrite(LED_PIN, LED_ACTIVE_LOW ? HIGH : LOW); }

void applyWifiRadioInit() {
#if defined(CONFIG_IDF_TARGET_ESP32C3)
  WiFi.setTxPower(WIFI_POWER_15dBm);
#endif
  WiFi.STA.bandwidth(WIFI_BW20);
}

void applyWifiPostConnect() {
  WiFi.setSleep(false);
  WiFi.STA.setInactiveTime(15);
}

void sendGatewayArpKeepalive() {
  IPAddress gw = WiFi.gatewayIP();
  if (gw == IPAddress(0, 0, 0, 0)) return;
  if (arpKeepaliveUdp.beginPacket(gw, 9)) {
    uint8_t zero = 0;
    arpKeepaliveUdp.write(&zero, 1);
    arpKeepaliveUdp.endPacket();
  }
}

// ==========================================
// Bambu Stage & Alert Decoding (from bambu_monitor.ino)
// ==========================================
const char* getStageLabel(int stg, const char* state) {
  if (strcmp(state, "IDLE") == 0 || strcmp(state, "FINISH") == 0 || strcmp(state, "FAILED") == 0) return "";
  switch (stg) {
    case 1:  return "Auto Bed Leveling";
    case 2:  return "Heating Heatbed";
    case 3:  return "Sweeping XY Mech";
    case 4:  return "Changing Filament";
    case 5:  return "M400 Pause";
    case 6:  return "Filament Runout";
    case 7:  return "Heating Nozzle";
    case 8:  return "Calibrating Extrusion";
    case 9:  return "Scanning Bed";
    case 10: return "Checking First Layer";
    case 11: return "Identifying Plate";
    case 12: return "Calibrating Lidar";
    case 13: return "Homing Toolhead";
    case 14: return "Cleaning Nozzle";
    case 15: return "Checking Nozzle Temp";
    case 16:
    case 17: return "Paused by User";
    case 19: return "Calibrating Flow";
    case 22: return "Unloading Filament";
    case 24: return "Loading Filament";
    case 25: return "Motor Noise Calib.";
    case 255:
    case 0:  return (strcmp(state, "RUNNING") == 0) ? "Printing" : "";
    default: return (strcmp(state, "PREPARE") == 0) ? "Preparing" : "";
  }
}

void formatPrintErrorCode(uint32_t err, char* buf, size_t len) {
  uint16_t hi = (err >> 16) & 0xFFFF;
  uint16_t lo = err & 0xFFFF;
  snprintf(buf, len, "%04X-%04X", hi, lo);
}

const char* decodeAlertMessage(const char* code) {
  if (!code || code[0] == '\0') return "";
  if (strcmp(code, "0300-8001") == 0) return "Print paused manually from the printer or slicer.";
  if (strcmp(code, "0300-8002") == 0) return "Possible first-layer issue detected. Check the print bed before resuming.";
  if (strcmp(code, "0300-8003") == 0) return "Possible print failure detected. Inspect the print before resuming.";
  if (strcmp(code, "0300-8004") == 0 || strstr(code, "-8011") != nullptr) return "Filament ran out. Load a new spool to continue printing.";
  if (strcmp(code, "0300-8005") == 0) return "Toolhead front cover came loose. Reattach the cover to resume.";
  if (strcmp(code, "0300-8006") == 0) return "Build plate alignment check failed. Make sure the plate is seated properly.";
  if (strcmp(code, "0300-400C") == 0) return "Print was cancelled.";
  if (strcmp(code, "0700-8001") == 0 || strstr(code, "8010") != nullptr || strncmp(code, "1200-8000", 9) == 0) {
    return "Filament may be tangled or stuck. Check the spool and feed tube.";
  }
  return "";
}

void getAlertReason(char* outMsg, size_t msgLen, char* outCode, size_t codeLen, char* outLevel, size_t levelLen) {
  outMsg[0] = '\0';
  outCode[0] = '\0';
  outLevel[0] = '\0';

  if (hmsCode[0] != '\0') {
    copyStrTrunc(outCode, codeLen, hmsCode);
    copyStrTrunc(outLevel, levelLen, (strcmp(gcodeState, "PAUSE") == 0) ? "warn" : "error");
    const char* msg = decodeAlertMessage(hmsCode);
    copyStrTrunc(outMsg, msgLen, msg[0] != '\0' ? msg : "Printer reported an alert. Check the printer screen for details.");
    return;
  }

  if (printError != 0) {
    formatPrintErrorCode(printError, outCode, codeLen);
    copyStrTrunc(outLevel, levelLen, (strcmp(gcodeState, "PAUSE") == 0) ? "warn" : "error");
    const char* msg = decodeAlertMessage(outCode);
    copyStrTrunc(outMsg, msgLen, msg[0] != '\0' ? msg : "Printer reported an error. Check the printer screen for details.");
    return;
  }

  if (strcmp(gcodeState, "PAUSE") == 0 || stageCur == 6 || stageCur == 16 || stageCur == 23 ||
      stageCur == 26 || stageCur == 27 || stageCur == 30 || stageCur == 32) {
    copyStrTrunc(outLevel, levelLen, "warn");
    const char* msg = nullptr;
    switch (stageCur) {
      case 5:
      case 30: msg = "Print paused by print instructions (waiting to resume)."; break;
      case 6:  msg = "Filament ran out. Load a new spool to continue printing."; break;
      case 16: msg = "Print paused manually from the printer or slicer."; break;
      case 23: msg = "Motor skipped a step. Check the print head path for obstructions."; break;
      case 26: msg = "AMS unit disconnected. Check the AMS cable connection."; break;
      case 27: msg = "Cooling fan speed is too low. Check for obstructions."; break;
      case 32: msg = "Nozzle or cutter sensor needs attention. Check the toolhead."; break;
      default: msg = "Print is paused. Check the printer screen to resume."; break;
    }
    copyStrTrunc(outMsg, msgLen, msg);
    return;
  }

  if (strcmp(gcodeState, "FAILED") == 0) {
    copyStrTrunc(outLevel, levelLen, "error");
    copyStrTrunc(outMsg, msgLen, "Print stopped due to an error. Check the printer screen.");
  }
}

// ==========================================
// Bambu Printer MQTT Requests & Parsing
// ==========================================
void requestPushAll(bool force = false) {
  if (!bambuMqtt.connected() || topicBambuRequest[0] == '\0') return;
  unsigned long now = millis();
  if (!force && lastPushAllMs != 0 && (now - lastPushAllMs < 5000UL)) return;
  lastPushAllMs = now;

  const char* payload = "{\"pushing\":{\"sequence_id\":\"0\",\"command\":\"pushall\"}}";
  if (bambuMqtt.publish(topicBambuRequest, payload)) {
    Serial.println("[BAMBU] Requested full printer snapshot (pushall).");
  }
}

void bambuCallback(char* topic, byte* payload, unsigned int length) {
  (void)topic;
  static JsonDocument filter;
  static bool filterInit = false;
  if (!filterInit) {
    JsonObject pFilter = filter["print"].to<JsonObject>();
    pFilter["gcode_state"] = true;
    pFilter["layer_num"] = true;
    pFilter["total_layer_num"] = true;
    pFilter["mc_percent"] = true;
    pFilter["mc_remaining_time"] = true;
    pFilter["subtask_name"] = true;
    pFilter["gcode_file"] = true;
    pFilter["nozzle_temper"] = true;
    pFilter["nozzle_target_temper"] = true;
    pFilter["bed_temper"] = true;
    pFilter["bed_target_temper"] = true;
    pFilter["chamber_temper"] = true;
    pFilter["spd_lvl"] = true;
    pFilter["spd_mag"] = true;
    pFilter["cooling_fan_speed"] = true;
    pFilter["vt_tray"]["tray_type"] = true;
    pFilter["vt_tray"]["tray_color"] = true;
    pFilter["ams"]["tray_now"] = true;
    pFilter["ams"]["ams"][0]["tray"][0]["tray_type"] = true;
    pFilter["ams"]["ams"][0]["tray"][0]["tray_color"] = true;
    pFilter["stg_cur"] = true;
    pFilter["print_error"] = true;
    pFilter["hms"][0]["attr"] = true;
    pFilter["hms"][0]["code"] = true;

    filter["gcode_state"] = true;
    filter["layer_num"] = true;
    filter["total_layer_num"] = true;
    filter["mc_percent"] = true;
    filter["mc_remaining_time"] = true;
    filter["subtask_name"] = true;
    filter["gcode_file"] = true;
    filter["nozzle_temper"] = true;
    filter["nozzle_target_temper"] = true;
    filter["bed_temper"] = true;
    filter["bed_target_temper"] = true;
    filter["chamber_temper"] = true;
    filter["spd_lvl"] = true;
    filter["spd_mag"] = true;
    filter["cooling_fan_speed"] = true;
    filter["vt_tray"]["tray_type"] = true;
    filter["vt_tray"]["tray_color"] = true;
    filter["ams"]["tray_now"] = true;
    filter["ams"]["ams"][0]["tray"][0]["tray_type"] = true;
    filter["ams"]["ams"][0]["tray"][0]["tray_color"] = true;
    filter["stg_cur"] = true;
    filter["print_error"] = true;
    filter["hms"][0]["attr"] = true;
    filter["hms"][0]["code"] = true;
    filterInit = true;
  }

  JsonDocument doc;
  DeserializationError error = deserializeJson(doc, payload, length, DeserializationOption::Filter(filter));
  if (error) return;

  JsonObject printObj = doc["print"].is<JsonObject>() ? doc["print"].as<JsonObject>() : doc.as<JsonObject>();
  lastTelemetryMs = millis();
  statusDirty = true;

  if (printObj["gcode_state"].is<const char*>()) {
    const char* newState = printObj["gcode_state"].as<const char*>();
    if (newState && strcmp(gcodeState, newState) != 0) {
      copyStrTrunc(prevGcodeState, sizeof(prevGcodeState), gcodeState);
      copyStrTrunc(gcodeState, sizeof(gcodeState), newState);
      forceImmediatePublish = true;
      if (strcmp(gcodeState, "IDLE") == 0 || strcmp(gcodeState, "FINISH") == 0) {
        remainingMinutes = 0;
        if (strcmp(gcodeState, "FINISH") == 0) {
          mcPercent = 100;
          hasMcPercent = true;
        }
      }
      if (strcmp(gcodeState, "RUNNING") == 0) {
        printError = 0;
        hmsCode[0] = '\0';
      }
    }
  }

  if (printObj["mc_percent"].is<int>()) {
    int nextPct = constrain(printObj["mc_percent"].as<int>(), 0, 100);
    if (nextPct != mcPercent || !hasMcPercent) forceImmediatePublish = true;
    mcPercent = nextPct;
    hasMcPercent = true;
  }

  if (printObj["mc_remaining_time"].is<int>()) {
    int rem = printObj["mc_remaining_time"].as<int>();
    remainingMinutes = rem < 0 ? 0 : rem;
    lastRemainingUpdateMs = millis();
    hasRemainingTime = true;
  }

  if (printObj["subtask_name"].is<const char*>()) {
    const char* name = printObj["subtask_name"].as<const char*>();
    if (name && name[0] != '\0') {
      copyStrTrunc(subtaskName, sizeof(subtaskName), name);
    } else if (strcmp(gcodeState, "IDLE") == 0) {
      subtaskName[0] = '\0';
    }
  } else if (printObj["gcode_file"].is<const char*>()) {
    const char* file = printObj["gcode_file"].as<const char*>();
    if (file && file[0] != '\0' && subtaskName[0] == '\0') {
      const char* slash = strrchr(file, '/');
      copyStrTrunc(subtaskName, sizeof(subtaskName), slash ? (slash + 1) : file);
    }
  }

  if (printObj["nozzle_temper"].is<float>() || printObj["nozzle_temper"].is<int>()) {
    nozzleTemp = printObj["nozzle_temper"].as<float>();
  }
  if (printObj["nozzle_target_temper"].is<float>() || printObj["nozzle_target_temper"].is<int>()) {
    nozzleTargetTemp = printObj["nozzle_target_temper"].as<float>();
  }
  if (printObj["bed_temper"].is<float>() || printObj["bed_temper"].is<int>()) {
    bedTemp = printObj["bed_temper"].as<float>();
  }
  if (printObj["bed_target_temper"].is<float>() || printObj["bed_target_temper"].is<int>()) {
    bedTargetTemp = printObj["bed_target_temper"].as<float>();
  }
  if (printObj["chamber_temper"].is<float>() || printObj["chamber_temper"].is<int>()) {
    float ct = printObj["chamber_temper"].as<float>();
    chamberTemp = ct;
    bool noChamberSensor = (strncasecmp(BAMBU_SERIAL, "030", 3) == 0 ||
                            strncasecmp(BAMBU_SERIAL, "039", 3) == 0 ||
                            strncasecmp(BAMBU_SERIAL, "01S", 3) == 0);
    if (!noChamberSensor && ct > 5.5f) {
      hasChamberTemp = true;
    }
  }

  if (printObj["spd_lvl"].is<int>()) speedLevel = printObj["spd_lvl"].as<int>();
  if (printObj["spd_mag"].is<int>()) speedMag = printObj["spd_mag"].as<int>();

  if (!printObj["cooling_fan_speed"].isNull()) {
    int rawFan = printObj["cooling_fan_speed"].is<const char*>()
      ? atoi(printObj["cooling_fan_speed"].as<const char*>())
      : printObj["cooling_fan_speed"].as<int>();
    if (rawFan < 0) rawFan = 0;
    partFanPct = (rawFan <= 15) ? constrain((int)lround(rawFan * 100.0f / 15.0f), 0, 100) : constrain(rawFan, 0, 100);
  }

  if (printObj["ams"].is<JsonObject>() || printObj["vt_tray"].is<JsonObject>()) {
    int slot = -1;
    if (printObj["ams"]["tray_now"].is<const char*>()) {
      const char* tn = printObj["ams"]["tray_now"].as<const char*>();
      if (tn && tn[0] != '\0') slot = atoi(tn);
    } else if (printObj["ams"]["tray_now"].is<int>()) {
      slot = printObj["ams"]["tray_now"].as<int>();
    }

    bool resolved = false;
    if (slot >= 0 && slot != 254 && slot != 255) {
      int amsIdx = slot / 4;
      int trayIdx = slot % 4;
      JsonArray amsUnits = printObj["ams"]["ams"].as<JsonArray>();
      if (!amsUnits.isNull() && amsIdx >= 0 && amsIdx < (int)amsUnits.size()) {
        JsonArray trays = amsUnits[amsIdx]["tray"].as<JsonArray>();
        if (!trays.isNull() && trayIdx >= 0 && trayIdx < (int)trays.size()) {
          const char* tType = trays[trayIdx]["tray_type"] | "";
          const char* tCol  = trays[trayIdx]["tray_color"] | "";
          if (tType[0] != '\0') {
            copyStrTrunc(filamentType, sizeof(filamentType), tType);
            if (strlen(tCol) >= 6) {
              snprintf(filamentColor, sizeof(filamentColor), "#%.6s", tCol);
            } else {
              filamentColor[0] = '\0';
            }
            snprintf(filamentSource, sizeof(filamentSource), "AMS Slot %d", slot + 1);
            resolved = true;
          }
        }
      }
    }

    if (!resolved && printObj["vt_tray"].is<JsonObject>()) {
      const char* tType = printObj["vt_tray"]["tray_type"] | "";
      const char* tCol  = printObj["vt_tray"]["tray_color"] | "";
      if (tType[0] != '\0') {
        copyStrTrunc(filamentType, sizeof(filamentType), tType);
        if (strlen(tCol) >= 6) {
          snprintf(filamentColor, sizeof(filamentColor), "#%.6s", tCol);
        } else {
          filamentColor[0] = '\0';
        }
        copyStrTrunc(filamentSource, sizeof(filamentSource), "Ext. Spool");
      }
    }
  }

  if (printObj["stg_cur"].is<int>()) {
    int nextStage = printObj["stg_cur"].as<int>();
    if (nextStage != stageCur) forceImmediatePublish = true;
    stageCur = nextStage;
  }

  if (printObj["print_error"].is<uint32_t>() || printObj["print_error"].is<int>()) {
    uint32_t nextErr = printObj["print_error"].as<uint32_t>();
    if (nextErr != printError) forceImmediatePublish = true;
    printError = nextErr;
  }

  if (printObj["hms"].is<JsonArray>()) {
    char prevHms[24];
    copyStrTrunc(prevHms, sizeof(prevHms), hmsCode);
    JsonArray hmsArr = printObj["hms"].as<JsonArray>();
    if (hmsArr.size() > 0 && hmsArr[0].is<JsonObject>()) {
      uint32_t attr = hmsArr[0]["attr"] | 0;
      uint32_t code = hmsArr[0]["code"] | 0;
      if (attr != 0 || code != 0) {
        snprintf(hmsCode, sizeof(hmsCode), "%04X-%04X-%04X-%04X",
                 (unsigned int)((attr >> 16) & 0xFFFF), (unsigned int)(attr & 0xFFFF),
                 (unsigned int)((code >> 16) & 0xFFFF), (unsigned int)(code & 0xFFFF));
      } else {
        hmsCode[0] = '\0';
      }
    } else {
      hmsCode[0] = '\0';
    }
    if (strcmp(prevHms, hmsCode) != 0) forceImmediatePublish = true;
  }

  if (printObj["total_layer_num"].is<int>()) {
    totalLayers = printObj["total_layer_num"].as<int>();
  }
  if (printObj["layer_num"].is<int>()) {
    int incomingLayer = printObj["layer_num"].as<int>();
    if (incomingLayer != currentLayer) {
      currentLayer = incomingLayer;
      forceImmediatePublish = true;
      Serial.printf("[BAMBU] Layer %d/%d | %d%% | ETA: %dm | State: %s\n",
                    currentLayer, totalLayers, mcPercent, remainingMinutes, gcodeState);
    }
  }
}

// ==========================================
// BunkerM MQTT Publishing & Command Handler
// ==========================================
void bunkerCallback(char* topic, byte* payload, unsigned int length) {
  (void)topic;
  if (length == 0 || length >= 64) return;
  char cmd[64];
  memcpy(cmd, payload, length);
  cmd[length] = '\0';

  if (strcasecmp(cmd, "refresh") == 0 || strstr(cmd, "\"refresh\"") != nullptr) {
    Serial.println("[BUNKERM] Received remote 'refresh' command.");
    requestPushAll(false);
    forceImmediatePublish = true;
  }
}

bool publishStatusToBunker() {
  if (!bunkerMqtt.connected()) return false;

  JsonDocument doc;
  doc["serial"] = BAMBU_SERIAL;
  doc["layer"] = currentLayer;
  doc["total_layers"] = totalLayers;
  doc["state"] = gcodeState;
  doc["mqtt"] = bambuMqtt.connected();

  char ipStr[16];
  bool wifiUp = (WiFi.status() == WL_CONNECTED);
  if (wifiUp) {
    formatIp(WiFi.localIP(), ipStr, sizeof(ipStr));
  } else {
    copyStrTrunc(ipStr, sizeof(ipStr), "0.0.0.0");
  }
  doc["esp_ip"] = ipStr;
  doc["wifi_rssi"] = wifiUp ? WiFi.RSSI() : 0;

  doc["has_telemetry"] = (lastTelemetryMs > 0);
  doc["subtask"] = subtaskName;
  doc["mc_percent"] = mcPercent;
  doc["has_mc_percent"] = hasMcPercent;
  doc["remaining_min"] = remainingMinutes;
  doc["has_remaining"] = hasRemainingTime;
  doc["remaining_age_ms"] = hasRemainingTime ? (millis() - lastRemainingUpdateMs) : 0;
  doc["nozzle_temp"] = nozzleTemp;
  doc["nozzle_target"] = nozzleTargetTemp;
  doc["bed_temp"] = bedTemp;
  doc["bed_target"] = bedTargetTemp;
  doc["chamber_temp"] = chamberTemp;
  doc["has_chamber"] = hasChamberTemp;
  doc["speed_lvl"] = speedLevel;
  doc["speed_mag"] = speedMag;
  doc["part_fan"] = partFanPct;
  doc["stage_label"] = getStageLabel(stageCur, gcodeState);
  doc["filament_type"] = filamentType;
  doc["filament_color"] = filamentColor;
  doc["filament_source"] = filamentSource;

  char alertReason[128];
  char alertCode[24];
  char alertLevel[12];
  getAlertReason(alertReason, sizeof(alertReason), alertCode, sizeof(alertCode), alertLevel, sizeof(alertLevel));
  doc["alert_active"] = (alertReason[0] != '\0');
  doc["alert_reason"] = alertReason;
  doc["alert_code"] = alertCode;
  doc["alert_level"] = alertLevel;

  uint32_t heapTotal = ESP.getHeapSize();
  uint32_t heapFree  = ESP.getFreeHeap();
  uint32_t heapUsed  = (heapTotal > heapFree) ? (heapTotal - heapFree) : 0;
  uint32_t flashUsed = ESP.getSketchSize();
  uint32_t flashTotal = flashUsed + ESP.getFreeSketchSpace();
  doc["heap_used"] = heapUsed;
  doc["heap_total"] = heapTotal;
  doc["flash_used"] = flashUsed;
  doc["flash_total"] = flashTotal;
  doc["uptime_ms"] = millis();

  static char jsonBuf[1536];
  size_t len = serializeJson(doc, jsonBuf, sizeof(jsonBuf));
  if (len == 0 || len >= sizeof(jsonBuf)) {
    Serial.println("[BUNKERM] Error: status JSON exceeded buffer size.");
    return false;
  }

  bool ok = bunkerMqtt.publish(topicStatus, reinterpret_cast<const uint8_t*>(jsonBuf), len, true);
  if (ok) {
    lastBunkerPublishMs = millis();
    statusDirty = false;
    forceImmediatePublish = false;
  } else {
    Serial.println("[BUNKERM] Failed to publish status JSON.");
  }
  return ok;
}

void maybePublishStatus(unsigned long now) {
  if (!bunkerMqtt.connected()) return;
  bool isActive = (strcmp(gcodeState, "RUNNING") == 0 ||
                   strcmp(gcodeState, "PREPARE") == 0 ||
                   strcmp(gcodeState, "PAUSE") == 0);
  unsigned long heartbeatMs = isActive ? ACTIVE_HEARTBEAT_MS : IDLE_HEARTBEAT_MS;

  bool elapsedMin = (now - lastBunkerPublishMs >= MIN_PUBLISH_INTERVAL_MS);
  bool elapsedHeartbeat = (now - lastBunkerPublishMs >= heartbeatMs);

  if ((forceImmediatePublish && elapsedMin) ||
      (statusDirty && elapsedMin && (now - lastBunkerPublishMs >= 2000UL)) ||
      elapsedHeartbeat) {
    publishStatusToBunker();
  }
}

// ==========================================
// Connection Managers
// ==========================================
void reconnectBambuMqtt() {
  if (bambuMqtt.connected() || WiFi.status() != WL_CONNECTED) return;
  if (strlen(BAMBU_PRINTER_IP) == 0 || strlen(BAMBU_SERIAL) == 0) return;

  static unsigned long lastAttempt = 0;
  if (lastAttempt != 0 && (millis() - lastAttempt < BAMBU_RETRY_INTERVAL_MS)) return;
  lastAttempt = millis();

  Serial.printf("[BAMBU] Connecting to %s:8883...\n", BAMBU_PRINTER_IP);
  bambuTls.stop();
  char clientId[32];
  snprintf(clientId, sizeof(clientId), "BambuBridge-%04lX", (unsigned long)(esp_random() & 0xFFFF));

  if (bambuMqtt.connect(clientId, "bblp", BAMBU_ACCESS_CODE)) {
    Serial.println("[BAMBU] Connected to printer broker!");
    bambuMqtt.subscribe(topicBambuReport);
    Serial.printf("[BAMBU] Subscribed: %s\n", topicBambuReport);
    requestPushAll(true);
    forceImmediatePublish = true;
  } else {
    bambuTls.stop();
    Serial.printf("[BAMBU] Failed (rc=%d). Retrying in %lus...\n",
                  bambuMqtt.state(), BAMBU_RETRY_INTERVAL_MS / 1000UL);
  }
}

void reconnectBunkerMqtt() {
  if (bunkerMqtt.connected() || WiFi.status() != WL_CONNECTED) return;
  if (strlen(BUNKERM_HOST) == 0) return;

  static unsigned long lastAttempt = 0;
  if (lastAttempt != 0 && (millis() - lastAttempt < BUNKER_RETRY_INTERVAL_MS)) return;
  lastAttempt = millis();

  Serial.printf("[BUNKERM] Connecting to %s:%d (TLS=%s)...\n",
                BUNKERM_HOST, BUNKERM_MQTT_PORT, BUNKERM_USE_TLS ? "on" : "off");
  bunkerNet.stop();
  char clientId[40];
  snprintf(clientId, sizeof(clientId), "esp32-bambu-%04lX", (unsigned long)(esp_random() & 0xFFFF));

  const char* user = (strlen(BUNKERM_ESP_USERNAME) > 0) ? BUNKERM_ESP_USERNAME : nullptr;
  const char* pass = (strlen(BUNKERM_ESP_PASSWORD) > 0) ? BUNKERM_ESP_PASSWORD : nullptr;

  bool connected = bunkerMqtt.connect(
    clientId,
    user,
    pass,
    topicAvail,
    0,      // QoS 0
    true,   // retain LWT
    "offline"
  );

  if (connected) {
    Serial.println("[BUNKERM] Connected to BunkerM broker!");
    bunkerMqtt.publish(topicAvail, "online", true);
    bunkerMqtt.subscribe(topicCmd);
    Serial.printf("[BUNKERM] Subscribed: %s | Publishing: %s\n", topicCmd, topicStatus);
    publishStatusToBunker();
  } else {
    bunkerNet.stop();
    Serial.printf("[BUNKERM] Failed (rc=%d). Retrying in %lus...\n",
                  bunkerMqtt.state(), BUNKER_RETRY_INTERVAL_MS / 1000UL);
  }
}

// ==========================================
// Setup & Loop
// ==========================================
void setup() {
  pinMode(LED_PIN, OUTPUT);
  ledOff();

  Serial.begin(115200);
#if defined(ARDUINO_USB_CDC_ON_BOOT) && ARDUINO_USB_CDC_ON_BOOT
  Serial.setTxTimeoutMs(5);
#endif
  unsigned long start = millis();
  while (!Serial && (millis() - start < 2000)) {
    delay(10);
  }

  Serial.println("\n\n=============================================");
  Serial.println(">>> Bambu Cloud Monitor — MQTT Bridge v1.0 <<<");
  Serial.printf(">>> Board: %s\n", BOARD_VARIANT_NAME);
  Serial.println("=============================================");

  // Build MQTT topics
  snprintf(topicBambuReport,  sizeof(topicBambuReport),  "device/%s/report",  BAMBU_SERIAL);
  snprintf(topicBambuRequest, sizeof(topicBambuRequest), "device/%s/request", BAMBU_SERIAL);
  snprintf(topicStatus,       sizeof(topicStatus),       "%s/%s/status",       BUNKERM_TOPIC_PREFIX, BAMBU_SERIAL);
  snprintf(topicAvail,        sizeof(topicAvail),        "%s/%s/availability", BUNKERM_TOPIC_PREFIX, BAMBU_SERIAL);
  snprintf(topicCmd,          sizeof(topicCmd),          "%s/%s/cmd",          BUNKERM_TOPIC_PREFIX, BAMBU_SERIAL);

  // Connect Wi-Fi
  WiFi.mode(WIFI_STA);
  WiFi.setHostname("bambu-mqtt-bridge");
  WiFi.setAutoReconnect(true);
  applyWifiRadioInit();

  Serial.printf("[WIFI] Connecting to '%s'...\n", WIFI_SSID);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  unsigned long wifiWait = millis();
  while (WiFi.status() != WL_CONNECTED && (millis() - wifiWait < 15000UL)) {
    delay(250);
  }
  if (WiFi.status() == WL_CONNECTED) {
    applyWifiPostConnect();
    Serial.printf("[WIFI] Connected! IP: %s | RSSI: %d dBm\n",
                  WiFi.localIP().toString().c_str(), WiFi.RSSI());
  } else {
    Serial.println("[WIFI] Not connected yet; continuing and retrying in loop().");
  }

  // Bambu LAN MQTTS client
  bambuTls.setInsecure();
  bambuTls.setTimeout(2000);
  bambuTls.setHandshakeTimeout(3);
  bambuMqtt.setServer(BAMBU_PRINTER_IP, 8883);
  if (!bambuMqtt.setBufferSize(28672)) {
    bambuMqtt.setBufferSize(16384);
  }
  bambuMqtt.setSocketTimeout(2);
  bambuMqtt.setKeepAlive(15);
  bambuMqtt.setCallback(bambuCallback);

  // BunkerM MQTT client
#if BUNKERM_USE_TLS
  bunkerNet.setInsecure();
  bunkerNet.setTimeout(2000);
  bunkerNet.setHandshakeTimeout(4);
#else
  bunkerNet.setTimeout(2000);
#endif
  bunkerMqtt.setServer(BUNKERM_HOST, BUNKERM_MQTT_PORT);
  bunkerMqtt.setBufferSize(2048);
  bunkerMqtt.setSocketTimeout(2);
  bunkerMqtt.setKeepAlive(20);
  bunkerMqtt.setCallback(bunkerCallback);

  Serial.println("[READY] Bridge armed. Waiting for printer & BunkerM...");
}

void loop() {
  unsigned long now = millis();
  bool wifiUp = (WiFi.status() == WL_CONNECTED);

  static bool wasWifiUp = false;
  static unsigned long lastWifiRetry = 0;
  static unsigned long lastArp = 0;

  if (!wifiUp) {
    if (wasWifiUp) {
      wasWifiUp = false;
      Serial.println("[WIFI] Lost connection.");
      if (bambuMqtt.connected()) bambuMqtt.disconnect();
      if (bunkerMqtt.connected()) bunkerMqtt.disconnect();
      bambuTls.stop();
      bunkerNet.stop();
    }
    if (now - lastWifiRetry >= 15000UL) {
      lastWifiRetry = now;
      Serial.println("[WIFI] Reconnecting...");
      WiFi.reconnect();
    }
  } else {
    if (!wasWifiUp) {
      wasWifiUp = true;
      applyWifiPostConnect();
      Serial.printf("[WIFI] Up! IP: %s | RSSI: %d dBm\n",
                    WiFi.localIP().toString().c_str(), WiFi.RSSI());
    }

    if (now - lastArp >= ARP_KEEPALIVE_INTERVAL_MS) {
      lastArp = now;
      sendGatewayArpKeepalive();
    }

    if (!bambuMqtt.connected()) {
      reconnectBambuMqtt();
    } else {
      bambuMqtt.loop();
    }

    if (!bunkerMqtt.connected()) {
      reconnectBunkerMqtt();
    } else {
      bunkerMqtt.loop();
    }

    maybePublishStatus(now);
  }

  // LED Heartbeat: solid ON when both brokers are connected, short blink otherwise
  static unsigned long lastBlink = 0;
  static unsigned long blinkOffUntil = 0;
  if (blinkOffUntil != 0 && (long)(now - blinkOffUntil) >= 0) {
    blinkOffUntil = 0;
    ledOn();
  }
  if (now - lastBlink >= 1000UL) {
    lastBlink = now;
    if (wifiUp && bambuMqtt.connected() && bunkerMqtt.connected()) {
      blinkOffUntil = 0;
      ledOn();
    } else {
      ledOff();
      blinkOffUntil = now + 100;
    }
  }

  static unsigned long lastLog = 0;
  if (now - lastLog >= STATUS_LOG_INTERVAL_MS) {
    lastLog = now;
    Serial.printf("[STATUS] WiFi: %s (%d dBm) | Bambu: %s | BunkerM: %s | State: %s | %d%% | HeapFree: %lu B\n",
                  wifiUp ? "OK" : "DOWN",
                  wifiUp ? WiFi.RSSI() : 0,
                  bambuMqtt.connected() ? "OK" : "DOWN",
                  bunkerMqtt.connected() ? "OK" : "DOWN",
                  gcodeState,
                  mcPercent,
                  (unsigned long)ESP.getFreeHeap());
  }

  delay(1);
}
