
/*
 * SmartScent Dispenser Firmware v2.1.0
 * ESP32-S3 DevKitC / Arduino-ESP32 Core 3.x
 *
 * GPIO2  - Atomizer driver control
 * GPIO3  - Fan control
 * GPIO1  - Water level sensor
 * GPIO5  - SHT40/SGP41 SDA
 * GPIO6  - SHT40/SGP41 SCL
 * GPIO47 - OLED SDA
 * GPIO48 - OLED SCL
 *
 * Requires existing config.h
 */

#include <Arduino.h>
#include <Wire.h>
#include <WiFi.h>
#include <WebServer.h>
#include <Preferences.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <ArduinoJson.h>
#include <math.h>
#include "config.h"

#ifndef SIMULATE_VOC
#define SIMULATE_VOC 0
#endif

#ifdef USE_CUSTOM_PWM
#undef USE_CUSTOM_PWM
#endif

#define USE_CUSTOM_PWM 0

#if !SIMULATE_VOC
#include <SensirionI2CSgp41.h>
#include <SensirionI2cSht4x.h>
#include <VOCGasIndexAlgorithm.h>
#ifndef SHT40_I2C_ADDR_44
#define SHT40_I2C_ADDR_44 0x44
#endif
#endif

// ==================================================
// 1. Hardware configuration
// ==================================================

const int ATOMIZER_PIN = 2;
const int FAN_PIN = 3;
const int WATER_SENSOR_PIN = 1;

const int SENSOR_I2C_SDA = 5;
const int SENSOR_I2C_SCL = 6;
const int OLED_I2C_SDA = 47;
const int OLED_I2C_SCL = 48;

#if USE_CUSTOM_PWM == 1
const uint32_t ATOMIZER_FREQ = 108000;
const uint8_t ATOMIZER_RES = 8;
const uint8_t DUTY_50 = 128;
const uint8_t DUTY_OFF = 0;
#endif

#define SCREEN_WIDTH 128
#define SCREEN_HEIGHT 64
#define OLED_RESET -1
#define OLED_ADDRESS 0x3C

const char* FW_VERSION = "2.1.0";

const unsigned long FAN_PRE_MS = 0UL;
const unsigned long FAN_POST_MS = 5000UL;
const unsigned long MILD_MIST_MS = 5000UL;
const unsigned long STRONG_MIST_MS = 15000UL;
const unsigned long MILD_COOLDOWN_S = 25UL;
const unsigned long STRONG_COOLDOWN_S = 15UL;
const unsigned long MAX_MIST_MS = 20000UL;
const unsigned long SETTLE_S = 30UL;
const uint32_t MAX_ON_PER_10MIN_S = 300UL;
const unsigned long BOOT_LOCKOUT_MS = 3000UL;

const int VOC_LOW = 100;
const int VOC_HIGH = 180;
const int VOC_HIGH_CLEAR = 170;

const unsigned long WATER_EMPTY_DEBOUNCE_MS = 300UL;
const unsigned long WATER_FULL_DEBOUNCE_MS = 2000UL;

const unsigned long STA_CONNECT_TIMEOUT_MS = 15000UL;
const unsigned long STA_RECONNECT_RETRY_MS = 15000UL;

const uint8_t MODE_MANUAL = 0;
const uint8_t MODE_TIMED = 1;
const uint8_t MODE_SENSOR = 2;
const uint8_t MODE_AUTO = 3;

const uint8_t PROFILE_MILD = 0;
const uint8_t PROFILE_STRONG = 1;

const uint8_t CYCLE_IDLE = 0;
const uint8_t CYCLE_FAN_PRE = 1;
const uint8_t CYCLE_MIST = 2;
const uint8_t CYCLE_FAN_POST = 3;

// ==================================================
// 2. Global objects and variables
// ==================================================

Adafruit_SSD1306 display(
  SCREEN_WIDTH, SCREEN_HEIGHT, &Wire1, OLED_RESET
);

WebServer server(80);
Preferences prefs;

#if !SIMULATE_VOC
SensirionI2CSgp41 sgp41;
SensirionI2cSht4x sht4x;
VOCGasIndexAlgorithm vocAlgo;

uint16_t sgpConditioningRemainS = 10;
bool sgpDetected = false;
bool sgpLastReadFailed = false;
#endif

bool powerOn = true;
uint8_t opMode = MODE_SENSOR;
uint8_t doseProfile = PROFILE_MILD;
uint16_t intervalMin = 180;
int32_t vocBaseline = 100;

bool hasWater = false;
bool highVocLock = false;
bool oledReady = false;
bool sht40Detected = false;

bool isFanOn = false;
bool isMisting = false;

uint8_t cycleStage = CYCLE_IDLE;
unsigned long stageStartMs = 0;
unsigned long activeMistTargetMs = MILD_MIST_MS;

bool cooldownActive = false;
unsigned long cooldownStartMs = 0;
unsigned long cooldownTotalMs = 0;
unsigned long lastSprayEndMs = 0;
bool hasSprayedOnce = false;

unsigned long timedStartMs = 0;
unsigned long readyStartMs = 0;

bool manualFanActive = false;
unsigned long manualFanStartMs = 0;
unsigned long manualFanDurationMs = 5000;

bool waterDebouncing = false;
bool waterPendingLevel = false;
unsigned long waterDebounceStartMs = 0;

const int THERMAL_BUCKETS = 60;
const unsigned long THERMAL_STEP_MS = 10000UL;
uint16_t mistMsBuckets[THERMAL_BUCKETS] = {0};

int currentThermalBucket = 0;
unsigned long lastThermalStepMs = 0;
unsigned long lastLoopMs = 0;

unsigned long lastSensorTickMs = 0;
bool vocReady = false;
int32_t vocIndex = 105;

float simVocSurge = 0.0f;
float simVocNoiseBase = 104.0f;

bool softApActive = false;
unsigned long staAttemptStartMs = 0;
unsigned long lastStaRetryMs = 0;
unsigned long lastOledMs = 0;

// ==================================================
// 3. Helpers
// ==================================================

const char* modeToStr(uint8_t mode) {
  switch (mode) {
    case MODE_MANUAL: return "MANUAL";
    case MODE_TIMED: return "TIMED";
    case MODE_SENSOR: return "SENSOR";
    case MODE_AUTO: return "AUTO";
    default: return "SENSOR";
  }
}

const char* profileToStr(uint8_t profile) {
  return profile == PROFILE_STRONG ? "STRONG" : "MILD";
}

unsigned long getMistDurationMs() {
  unsigned long duration =
    doseProfile == PROFILE_STRONG ?
    STRONG_MIST_MS : MILD_MIST_MS;

  return min(duration, MAX_MIST_MS);
}

unsigned long getCooldownDurationMs() {
  return (
    doseProfile == PROFILE_STRONG ?
    STRONG_COOLDOWN_S : MILD_COOLDOWN_S
  ) * 1000UL;
}

uint32_t getCooldownRemainingS(unsigned long now) {
  if (!cooldownActive) return 0;

  unsigned long elapsed = now - cooldownStartMs;
  if (elapsed >= cooldownTotalMs) return 0;

  return (cooldownTotalMs - elapsed + 999UL) / 1000UL;
}

uint32_t getNextTimedS(unsigned long now) {
  bool usesTimer =
    opMode == MODE_TIMED ||
    (opMode == MODE_AUTO && !vocReady);

  if (!powerOn || !usesTimer) return 0;

  unsigned long intervalMs =
    (unsigned long)intervalMin * 60000UL;

  if (now < timedStartMs) {
    return (uint32_t)intervalMin * 60UL;
  }

  unsigned long elapsed = now - timedStartMs;

  if (elapsed >= intervalMs) return 0;

  return (intervalMs - elapsed + 999UL) / 1000UL;
}

uint32_t getRollingMistMs() {
  uint32_t total = 0;

  for (int i = 0; i < THERMAL_BUCKETS; i++) {
    total += mistMsBuckets[i];
  }

  return total;
}

const char* getVocSourceStr() {
#if SIMULATE_VOC
  return "SIMULATED";
#else
  return sgpDetected ? "SGP41" : "NONE";
#endif
}

const char* getSgpStatusStr() {
#if SIMULATE_VOC
  return "SIMULATED";
#else
  return (!sgpDetected || sgpLastReadFailed) ?
         "FAIL" : "OK";
#endif
}

const char* getDerivedStateStr() {
  if (!powerOn) return "OFF";

  if (!hasWater || highVocLock) {
    return "LOCKED_OUT";
  }

  if (cycleStage == CYCLE_FAN_PRE ||
      cycleStage == CYCLE_MIST) {
    return "MISTING";
  }

  if (cooldownActive) return "COOLDOWN";

  return "IDLE";
}

const char* getPhaseStr() {
  switch (cycleStage) {
    case CYCLE_FAN_PRE: return "FAN_PRE";
    case CYCLE_MIST: return "MIST";
    case CYCLE_FAN_POST: return "FAN_POST";
    default: return "NONE";
  }
}

// ==================================================
// 4. Hardware outputs
// ==================================================

void writeAtomizer(bool on) {
  bool allowMist =
    on && powerOn && hasWater && !highVocLock;

#if USE_CUSTOM_PWM == 1
  ledcWrite(
    ATOMIZER_PIN,
    allowMist ? DUTY_50 : DUTY_OFF
  );
#else
  digitalWrite(
    ATOMIZER_PIN,
    allowMist ? HIGH : LOW
  );
#endif

  isMisting = allowMist;
}

void writeFan(bool on) {
  bool allowFan = on && powerOn;

  digitalWrite(
    FAN_PIN,
    allowFan ? HIGH : LOW
  );

  isFanOn = allowFan;
}

// ==================================================
// 5. Preferences
// ==================================================

void savePreferences() {
  prefs.begin("smartscent", false);

  prefs.putBool("power", powerOn);
  prefs.putUChar("mode", opMode);
  prefs.putUChar("profile", doseProfile);
  prefs.putUShort("interval", intervalMin);
  prefs.putInt("baseline", vocBaseline);

  prefs.end();
}

void loadPreferences() {
  prefs.begin("smartscent", true);

  powerOn = prefs.getBool("power", true);
  opMode = prefs.getUChar("mode", MODE_SENSOR);
  doseProfile = prefs.getUChar("profile", PROFILE_MILD);
  intervalMin = prefs.getUShort("interval", 180);
  vocBaseline = prefs.getInt("baseline", 100);

  prefs.end();

  if (opMode > MODE_AUTO) opMode = MODE_SENSOR;

  if (doseProfile > PROFILE_STRONG) {
    doseProfile = PROFILE_MILD;
  }

  bool validInterval =
    (intervalMin == 180 || intervalMin == 360 ||
     intervalMin == 480 || intervalMin == 720 ||
     intervalMin >= 1440);
  if (!validInterval) {
    intervalMin = 180;
  }
}

// ==================================================
// 6. Water sensor
// ==================================================

void updateWaterDebounce(unsigned long now) {
  bool raw =
    digitalRead(WATER_SENSOR_PIN) == WATER_ACTIVE_LEVEL;

  if (raw == hasWater) {
    waterDebouncing = false;
    return;
  }

  if (!waterDebouncing || waterPendingLevel != raw) {
    waterDebouncing = true;
    waterPendingLevel = raw;
    waterDebounceStartMs = now;
    return;
  }

  unsigned long requiredMs =
    raw ? WATER_FULL_DEBOUNCE_MS :
          WATER_EMPTY_DEBOUNCE_MS;

  if (now - waterDebounceStartMs >= requiredMs) {
    hasWater = raw;
    waterDebouncing = false;

    Serial.printf(
      "[WATER] Reservoir: %s\n",
      hasWater ? "OK" : "EMPTY"
    );
  }
}

// ==================================================
// 7. Thermal safety
// ==================================================

void updateThermalBuckets(unsigned long now) {
  unsigned long dt = now - lastLoopMs;
  lastLoopMs = now;

  if (isMisting && dt > 0) {
    uint32_t updated =
      (uint32_t)mistMsBuckets[currentThermalBucket] + dt;

    mistMsBuckets[currentThermalBucket] =
      updated > 60000UL ? 60000 : updated;
  }

  while (now - lastThermalStepMs >= THERMAL_STEP_MS) {
    lastThermalStepMs += THERMAL_STEP_MS;

    currentThermalBucket =
      (currentThermalBucket + 1) % THERMAL_BUCKETS;

    mistMsBuckets[currentThermalBucket] = 0;
  }
}

// ==================================================
// 8. Spray cycle and safety
// ==================================================

void finishMistStartCooldown(unsigned long now) {
  writeAtomizer(false);

  hasSprayedOnce = true;
  lastSprayEndMs = now;

  cooldownActive = true;
  cooldownStartMs = now;
  cooldownTotalMs = getCooldownDurationMs();

  if (powerOn && FAN_POST_MS > 0) {
    cycleStage = CYCLE_FAN_POST;
    stageStartMs = now;
    writeFan(true);
  } else {
    cycleStage = CYCLE_IDLE;
    writeFan(false);
  }

  Serial.println("[SPRAY] Mist stopped. Cooldown started.");
}

void enforceSafetyInterlocks(unsigned long now) {
  if (!powerOn || !hasWater || highVocLock) {
    if (isMisting || cycleStage == CYCLE_MIST) {
      finishMistStartCooldown(now);
    }

    if (!powerOn) {
      writeAtomizer(false);
      writeFan(false);

      manualFanActive = false;
      cycleStage = CYCLE_IDLE;
      cooldownActive = false;
    }
    else if (cycleStage == CYCLE_FAN_PRE) {
      writeFan(false);
      cycleStage = CYCLE_IDLE;
    }
  }

  if (cycleStage == CYCLE_MIST &&
      now - stageStartMs >= MAX_MIST_MS) {
    Serial.println("[SAFETY] Maximum mist duration reached.");
    finishMistStartCooldown(now);
  }
}

const char* tryStartSpray(
  unsigned long now,
  const char* trigger
) {
  if ((uint32_t)(now - readyStartMs) < BOOT_LOCKOUT_MS) {
    return "BUSY";
  }

  if (!powerOn) return "POWER_OFF";
  if (!hasWater) return "TANK_EMPTY";
  if (highVocLock) return "HIGH_VOC_LOCK";

  if (cycleStage == CYCLE_FAN_PRE ||
      cycleStage == CYCLE_MIST) {
    return "BUSY";
  }

  if (cooldownActive &&
      now - cooldownStartMs < cooldownTotalMs) {
    return "COOLDOWN_ACTIVE";
  }

  unsigned long plannedMist = getMistDurationMs();

  if (getRollingMistMs() + plannedMist >
      MAX_ON_PER_10MIN_S * 1000UL) {
    return "THERMAL_LIMIT";
  }

  manualFanActive = false;
  activeMistTargetMs = plannedMist;
  timedStartMs = now;

  if (FAN_PRE_MS > 0) {
    cycleStage = CYCLE_FAN_PRE;
    stageStartMs = now;

    writeFan(true);
    writeAtomizer(false);
  }
  else {
    cycleStage = CYCLE_MIST;
    stageStartMs = now;

    writeFan(true);
    writeAtomizer(true);
  }

  Serial.printf(
    "[SPRAY] Started (%s, profile=%s, mist=%lums)\n",
    trigger,
    profileToStr(doseProfile),
    activeMistTargetMs
  );

  return "";
}

void updateSprayMachine(unsigned long now) {
  if (cooldownActive &&
      now - cooldownStartMs >= cooldownTotalMs) {
    cooldownActive = false;
  }

  if (manualFanActive) {
    if (!powerOn ||
        now - manualFanStartMs >= manualFanDurationMs) {
      manualFanActive = false;

      if (cycleStage == CYCLE_IDLE) {
        writeFan(false);
      }
    }
  }

  switch (cycleStage) {
    case CYCLE_FAN_PRE:
      if (now - stageStartMs >= FAN_PRE_MS) {
        cycleStage = CYCLE_MIST;
        stageStartMs = now;

        writeFan(true);
        writeAtomizer(true);
      }
      break;

    case CYCLE_MIST:
      if (now - stageStartMs >= activeMistTargetMs) {
        finishMistStartCooldown(now);
      }
      break;

    case CYCLE_FAN_POST:
      if (now - stageStartMs >= FAN_POST_MS) {
        cycleStage = CYCLE_IDLE;

        if (!manualFanActive) {
          writeFan(false);
        }
      }
      break;

    case CYCLE_IDLE:
    default:
      if (!manualFanActive && isFanOn) {
        writeFan(false);
      }
      break;
  }
}

// ==================================================
// 9. Timed mode
// ==================================================

void updateTimedMode(unsigned long now) {
  if (!powerOn) return;

  if ((uint32_t)(now - readyStartMs) < BOOT_LOCKOUT_MS) {
    return;
  }

  bool shouldRunTimed =
    opMode == MODE_TIMED ||
    (opMode == MODE_AUTO && !vocReady);

  if (!shouldRunTimed) return;

  unsigned long intervalMs =
    (unsigned long)intervalMin * 60000UL;

  if (now < timedStartMs) {
    timedStartMs = now;
    return;
  }

  if (now - timedStartMs < intervalMs) {
    return;
  }

  const char* err = tryStartSpray(now, "TIMED");

  if (err[0] == '\0') {
    timedStartMs = now;
  }
  else {
    static unsigned long lastRejectLogMs = 0;

    if (now - lastRejectLogMs >= 5000UL) {
      Serial.printf(
        "[TIMED] Spray blocked: %s\n", err
      );
      lastRejectLogMs = now;
    }
  }
}

// ==================================================
// 10. Sensor reading
// ==================================================

bool probeI2CAddress(uint8_t address) {
  Wire.beginTransmission(address);
  return Wire.endTransmission() == 0;
}

void tickSensors1Hz(unsigned long now) {
  sht40Detected = probeI2CAddress(0x44);

#if SIMULATE_VOC
  if (isMisting) {
    simVocSurge = min(
      65.0f, simVocSurge + 3.2f
    );
  }
  else {
    simVocSurge *= 0.972f;

    if (simVocSurge < 0.2f) {
      simVocSurge = 0;
    }
  }

  int jitter = random(-2, 3);

  simVocNoiseBase +=
    random(-10, 11) * 0.05f;

  simVocNoiseBase =
    constrain(simVocNoiseBase, 96.0f, 114.0f);

  vocIndex = round(
    simVocNoiseBase + simVocSurge + jitter
  );

  vocIndex = constrain(vocIndex, 1, 500);
  vocReady = true;

#else
  uint16_t compRh = 0x8000;
  uint16_t compT = 0x6666;

  if (sht40Detected) {
    float tempC = 25.0f;
    float rhPct = 50.0f;

    uint16_t shtErr =
      sht4x.measureHighPrecision(tempC, rhPct);

    if (shtErr == 0) {
      float tTick =
        (tempC + 45.0f) * 65535.0f / 175.0f;

      float rTick =
        rhPct * 65535.0f / 100.0f;

      compT = (uint16_t)constrain(
        (long)round(tTick), 0L, 65535L
      );

      compRh = (uint16_t)constrain(
        (long)round(rTick), 0L, 65535L
      );
    }
  }

  sgpDetected = probeI2CAddress(0x59);

  if (sgpDetected) {
    uint16_t srawVoc = 0;
    uint16_t srawNox = 0;
    uint16_t err = 0;

    if (sgpConditioningRemainS > 0) {
      err = sgp41.executeConditioning(
        compRh, compT, srawVoc
      );

      if (err == 0) {
        sgpConditioningRemainS--;
        (void)vocAlgo.process(srawVoc);
      }

      sgpLastReadFailed = err != 0;
      vocReady = false;
    }
    else {
      err = sgp41.measureRawSignals(
        compRh, compT, srawVoc, srawNox
      );

      sgpLastReadFailed = err != 0;

      if (err == 0) {
        int32_t outIndex =
          vocAlgo.process(srawVoc);

        if (outIndex > 0) {
          vocIndex = outIndex;
          vocReady = true;
        }
        else {
          vocReady = false;
        }
      }
      else {
        vocReady = false;
      }
    }
  }
  else {
    vocReady = false;
    sgpLastReadFailed = true;
  }
#endif

  if (vocReady) {
    if (vocIndex >= VOC_HIGH) {
      highVocLock = true;
    }
    else if (vocIndex < VOC_HIGH_CLEAR) {
      highVocLock = false;
    }
  }

  if (powerOn &&
      (uint32_t)(now - readyStartMs) >= BOOT_LOCKOUT_MS &&
      vocReady) {

    bool sensorMode =
      opMode == MODE_SENSOR ||
      opMode == MODE_AUTO;

    if (sensorMode &&
        vocIndex < VOC_LOW &&
        hasWater &&
        !highVocLock) {

      bool settled =
        !hasSprayedOnce ||
        now - lastSprayEndMs >= SETTLE_S * 1000UL;

      if (settled &&
          !cooldownActive &&
          cycleStage == CYCLE_IDLE) {
        tryStartSpray(now, "SENSOR");
      }
    }
  }
}

// ==================================================
// 11. Telemetry JSON
// ==================================================

String buildTelemetryJson() {
  unsigned long now = millis();

  JsonDocument doc;

  doc["device_id"] = DEVICE_ID;
  doc["fw"] = FW_VERSION;
  doc["uptime_s"] = (uint32_t)(now / 1000UL);

  doc["power"] = powerOn;
  doc["mode"] = modeToStr(opMode);
  doc["profile"] = profileToStr(doseProfile);
  doc["interval_min"] = intervalMin;

  const char* stateStr = getDerivedStateStr();

  doc["state"] = stateStr;
  doc["phase"] = getPhaseStr();
  doc["status"] = stateStr;

  doc["water"] = hasWater;
  doc["water_gpio_raw"] =
    digitalRead(WATER_SENSOR_PIN);

  doc["fan"] = isFanOn;
  doc["mist"] = isMisting;
  doc["fan_test_active"] = manualFanActive;

  if (vocReady) {
    doc["voc_index"] = vocIndex;
  }
  else {
    doc["voc_index"] = nullptr;
  }

  doc["voc_ready"] = vocReady;
  doc["voc_source"] = getVocSourceStr();
  doc["baseline"] = vocBaseline;

  JsonObject thresholds =
    doc["thresholds"].to<JsonObject>();

  thresholds["low"] = VOC_LOW;
  thresholds["high"] = VOC_HIGH;

  JsonObject lockObj =
    doc["lock"].to<JsonObject>();

  lockObj["empty_tank"] = !hasWater;
  lockObj["high_voc"] = highVocLock;

  doc["cooldown_remaining_s"] =
    getCooldownRemainingS(now);

  doc["next_timed_s"] =
    getNextTimedS(now);

  JsonObject profiles =
    doc["profiles"].to<JsonObject>();

  JsonObject mild =
    profiles["MILD"].to<JsonObject>();

  mild["mist_s"] = MILD_MIST_MS / 1000UL;
  mild["cooldown_s"] = MILD_COOLDOWN_S;

  JsonObject strong =
    profiles["STRONG"].to<JsonObject>();

  strong["mist_s"] = STRONG_MIST_MS / 1000UL;
  strong["cooldown_s"] = STRONG_COOLDOWN_S;

  JsonObject sensors =
    doc["sensors"].to<JsonObject>();

  sensors["sgp41"] = getSgpStatusStr();
  sensors["sht40"] =
    sht40Detected ? "OK" : "MISSING";

  doc["rssi"] =
    WiFi.status() == WL_CONNECTED ?
    WiFi.RSSI() : 0;

  String output;
  serializeJson(doc, output);

  return output;
}

// ==================================================
// 12. HTTP API
// ==================================================

void sendErrorJson(
  int httpCode,
  const char* code,
  uint32_t remainingS
) {
  JsonDocument doc;

  doc["ok"] = false;
  doc["error"] = code;

  if (strcmp(code, "COOLDOWN_ACTIVE") == 0) {
    doc["remaining_s"] = remainingS;
  }

  String output;
  serializeJson(doc, output);

  server.send(
    httpCode, "application/json", output
  );
}

void handleRoot() {
  String msg = String(DEVICE_ID) +
    " API v2: /telemetry, /api/control";

  server.send(200, "text/plain", msg);
}

void handleTelemetry() {
  server.sendHeader(
    "Access-Control-Allow-Origin", "*"
  );

  server.send(
    200, "application/json", buildTelemetryJson()
  );
}

void handleControlOptions() {
  server.sendHeader(
    "Access-Control-Allow-Origin", "*"
  );

  server.sendHeader(
    "Access-Control-Allow-Methods",
    "POST, OPTIONS"
  );

  server.sendHeader(
    "Access-Control-Allow-Headers",
    "Content-Type, X-Api-Key"
  );

  server.send(204);
}

void handleControlPost() {
  server.sendHeader(
    "Access-Control-Allow-Origin", "*"
  );

  if (!server.hasHeader("X-Api-Key") ||
      server.header("X-Api-Key") != String(API_KEY)) {

    sendErrorJson(401, "UNAUTHORIZED", 0);
    return;
  }

  String body = server.arg("plain");

  if (body.length() == 0 || body.length() > 512) {
    sendErrorJson(400, "INVALID_VALUE", 0);
    return;
  }

  JsonDocument req;

  DeserializationError parseErr =
    deserializeJson(req, body);

  if (parseErr ||
      !req["command"].is<const char*>()) {

    sendErrorJson(400, "INVALID_COMMAND", 0);
    return;
  }

  const char* cmd = req["command"];
  unsigned long now = millis();

  if (strcmp(cmd, "POWER") == 0) {
    if (!req["value"].is<bool>()) {
      sendErrorJson(400, "INVALID_VALUE", 0);
      return;
    }

    powerOn = req["value"].as<bool>();

    if (!powerOn) {
      writeAtomizer(false);
      writeFan(false);

      manualFanActive = false;
      cycleStage = CYCLE_IDLE;
      cooldownActive = false;
    }
    else {
      timedStartMs = now;
    }

    savePreferences();
  }

  else if (strcmp(cmd, "SET_MODE") == 0) {
    if (!req["mode"].is<const char*>()) {
      sendErrorJson(400, "INVALID_VALUE", 0);
      return;
    }

    const char* mode = req["mode"];

    if (strcmp(mode, "MANUAL") == 0) {
      opMode = MODE_MANUAL;
    }
    else if (strcmp(mode, "TIMED") == 0) {
      opMode = MODE_TIMED;
    }
    else if (strcmp(mode, "SENSOR") == 0) {
      opMode = MODE_SENSOR;
    }
    else if (strcmp(mode, "AUTO") == 0) {
      opMode = MODE_AUTO;
    }
    else {
      sendErrorJson(400, "INVALID_VALUE", 0);
      return;
    }

    timedStartMs = now;
    savePreferences();
  }

  else if (strcmp(cmd, "SET_PROFILE") == 0) {
    if (!req["profile"].is<const char*>()) {
      sendErrorJson(400, "INVALID_VALUE", 0);
      return;
    }

    const char* profile = req["profile"];

    if (strcmp(profile, "MILD") == 0) {
      doseProfile = PROFILE_MILD;
    }
    else if (strcmp(profile, "STRONG") == 0) {
      doseProfile = PROFILE_STRONG;
    }
    else {
      sendErrorJson(400, "INVALID_VALUE", 0);
      return;
    }

    savePreferences();
  }

  else if (strcmp(cmd, "SET_INTERVAL") == 0) {
    if (!req["minutes"].is<int>()) {
      sendErrorJson(400, "INVALID_VALUE", 0);
      return;
    }

    int mins = req["minutes"].as<int>();

    bool validInterval =
      (mins == 180 || mins == 360 ||
       mins == 480 || mins == 720 ||
       (mins >= 1440 && mins <= 65535));
    if (!validInterval) {
      sendErrorJson(400, "INVALID_VALUE", 0);
      return;
    }

    intervalMin = (uint16_t)mins;
    timedStartMs = now;

    savePreferences();
  }

  else if (strcmp(cmd, "SPRAY_NOW") == 0) {
    const char* sprayErr =
      tryStartSpray(now, "MANUAL");

    if (sprayErr[0] != '\0') {
      uint32_t remaining =
        strcmp(sprayErr, "COOLDOWN_ACTIVE") == 0 ?
        getCooldownRemainingS(now) : 0;

      sendErrorJson(409, sprayErr, remaining);
      return;
    }
  }

  else if (strcmp(cmd, "FAN") == 0) {
    if (!req["value"].is<bool>()) {
      sendErrorJson(400, "INVALID_VALUE", 0);
      return;
    }

    bool turnOn = req["value"].as<bool>();

    if (!powerOn) {
      sendErrorJson(409, "POWER_OFF", 0);
      return;
    }

    if (cycleStage == CYCLE_FAN_PRE ||
        cycleStage == CYCLE_MIST ||
        cycleStage == CYCLE_FAN_POST) {

      sendErrorJson(409, "BUSY", 0);
      return;
    }

    if (turnOn) {
      int durS =
        req["duration_s"].is<int>() ?
        req["duration_s"].as<int>() : 5;

      if (durS < 1 || durS > 10) {
        sendErrorJson(400, "INVALID_VALUE", 0);
        return;
      }

      manualFanActive = true;
      manualFanStartMs = now;
      manualFanDurationMs =
        (unsigned long)durS * 1000UL;

      writeFan(true);
    }
    else {
      manualFanActive = false;
      writeFan(false);
    }
  }

  else if (strcmp(cmd, "SET_BASELINE") == 0) {
    if (!vocReady) {
      sendErrorJson(409, "BUSY", 0);
      return;
    }

    vocBaseline = vocIndex;
    savePreferences();
  }

  else {
    sendErrorJson(400, "INVALID_COMMAND", 0);
    return;
  }

  String response =
    "{\"ok\":true,\"result\":\"ACCEPTED\",\"state\":" +
    buildTelemetryJson() + "}";

  server.send(
    200, "application/json", response
  );
}

// ==================================================
// 13. Wi-Fi
// ==================================================

void startSoftAP() {
  if (softApActive) return;

  WiFi.mode(WIFI_AP_STA);

  String apSsid =
    String("Fragrance-") + DEVICE_ID;

  if (strlen(SOFTAP_PASS) > 0) {
    WiFi.softAP(
      apSsid.c_str(), SOFTAP_PASS
    );
  }
  else {
    WiFi.softAP(apSsid.c_str());
  }

  softApActive = true;

  Serial.print("[WIFI] SoftAP active: ");
  Serial.println(WiFi.softAPIP());
}

void initWifi() {
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);

  IPAddress ip(STATIC_IP_BYTES);
  IPAddress gw(STATIC_GW_BYTES);
  IPAddress sn(STATIC_SN_BYTES);
  IPAddress dns(STATIC_DNS_BYTES);

  if (!WiFi.config(ip, gw, sn, dns)) {
    Serial.println("[WIFI] Static IP configuration failed.");
  }

  WiFi.begin(WIFI_STA_SSID, WIFI_STA_PASS);
  staAttemptStartMs = millis();

  Serial.println("[WIFI] Connecting...");

  while (
    WiFi.status() != WL_CONNECTED &&
    millis() - staAttemptStartMs <
      STA_CONNECT_TIMEOUT_MS
  ) {
    delay(250);
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.print("[WIFI] Connected! IP: ");
    Serial.println(WiFi.localIP());
  }
  else {
    Serial.println("[WIFI] Connection timeout.");

#if USE_SOFTAP_FALLBACK
    startSoftAP();
#endif
  }
}

void maintainWifi(unsigned long now) {
  if (WiFi.status() == WL_CONNECTED) {
    if (softApActive) {
      WiFi.softAPdisconnect(true);
      softApActive = false;

      Serial.println("[WIFI] STA recovered.");
    }

    return;
  }

  if (now - lastStaRetryMs >=
      STA_RECONNECT_RETRY_MS) {

    lastStaRetryMs = now;

    Serial.println("[WIFI] Reconnecting...");

    WiFi.disconnect(false);
    WiFi.begin(WIFI_STA_SSID, WIFI_STA_PASS);
  }

#if USE_SOFTAP_FALLBACK
  if (!softApActive &&
      now - staAttemptStartMs >=
        STA_CONNECT_TIMEOUT_MS) {
    startSoftAP();
  }
#endif
}

// ==================================================
// 14. OLED display
// ==================================================

void updateOLED(unsigned long now) {
  if (!oledReady) return;

  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  display.setTextSize(1);

  display.setCursor(0, 0);
  display.print(DEVICE_ID);
  display.print(" | ");
  display.println(modeToStr(opMode));

  display.setCursor(0, 11);

  if (WiFi.status() == WL_CONNECTED) {
    display.print("STA: ");
    display.println(WiFi.localIP());
  }
  else if (softApActive) {
    display.print("AP: ");
    display.println(WiFi.softAPIP());
  }
  else {
    display.println("WiFi: Connecting...");
  }

  display.setCursor(0, 23);
  display.print("Tank: ");

  display.println(
    hasWater ? "OK" : "EMPTY (LOCK)"
  );

  display.setCursor(0, 34);
  display.print("VOC: ");

  if (vocReady) {
    display.print(vocIndex);
  }
  else {
    display.print("WARMUP");
  }

#if SIMULATE_VOC
  display.println(" (SIM)");
#else
  display.println(
    highVocLock ? " LOCK" : ""
  );
#endif

  display.setCursor(0, 48);
  display.setTextSize(2);
  display.println(getDerivedStateStr());

  display.display();

  (void)now;
}

// ==================================================
// 15. Setup
// ==================================================

void setup() {
  // Default all outputs OFF.

  pinMode(FAN_PIN, OUTPUT);
  digitalWrite(FAN_PIN, LOW);

#if USE_CUSTOM_PWM == 1
  if (!ledcAttach(
      ATOMIZER_PIN,
      ATOMIZER_FREQ,
      ATOMIZER_RES
  )) {
    Serial.println(
      "[ERROR] Atomizer PWM setup failed."
    );
  }

  ledcWrite(ATOMIZER_PIN, DUTY_OFF);

#else
  pinMode(ATOMIZER_PIN, OUTPUT);
  digitalWrite(ATOMIZER_PIN, LOW);
#endif

  pinMode(WATER_SENSOR_PIN, INPUT_PULLUP);

  hasWater =
    digitalRead(WATER_SENSOR_PIN) ==
    WATER_ACTIVE_LEVEL;

  Serial.begin(115200);
  delay(200);

  Serial.println();
  Serial.println("==============================");
  Serial.println(" SmartScent Firmware v2.1.0");
  Serial.println("==============================");

  loadPreferences();

  Wire.begin(
    SENSOR_I2C_SDA,
    SENSOR_I2C_SCL
  );

  Wire1.begin(
    OLED_I2C_SDA,
    OLED_I2C_SCL
  );

  if (display.begin(
      SSD1306_SWITCHCAPVCC,
      OLED_ADDRESS,
      true,
      false
  )) {
    oledReady = true;

    display.clearDisplay();
    display.setTextSize(1);
    display.setTextColor(SSD1306_WHITE);

    display.setCursor(0, 12);
    display.println(DEVICE_ID);
    display.println("Connecting WiFi...");
    display.display();
  }

#if !SIMULATE_VOC
  sht4x.begin(Wire, SHT40_I2C_ADDR_44);
  sgp41.begin(Wire);
#endif

  initWifi();

  server.on(
    "/", HTTP_GET, handleRoot
  );

  server.on(
    "/telemetry",
    HTTP_GET,
    handleTelemetry
  );

  server.on(
    "/api/control",
    HTTP_OPTIONS,
    handleControlOptions
  );

  server.on(
    "/api/control",
    HTTP_POST,
    handleControlPost
  );

  const char* headers[] = {
    "X-Api-Key"
  };

  server.collectHeaders(headers, 1);

  server.begin();

  Serial.println(
    "[HTTP] Server started on port 80."
  );

  unsigned long bootMs = millis();

  lastLoopMs = bootMs;
  lastThermalStepMs = bootMs;
  lastSensorTickMs = bootMs;
  timedStartMs = bootMs;
  readyStartMs = bootMs;

  Serial.printf(
    "[BOOT] Water GPIO1 raw=%d, active=%d, water=%s\n",
    digitalRead(WATER_SENSOR_PIN),
    WATER_ACTIVE_LEVEL,
    hasWater ? "YES" : "NO"
  );

  Serial.printf(
    "[BOOT] Mode=%s, Power=%s\n",
    modeToStr(opMode),
    powerOn ? "ON" : "OFF"
  );

  Serial.printf(
    "[BOOT] PWM=%d, SIMULATE_VOC=%d\n",
    USE_CUSTOM_PWM,
    SIMULATE_VOC
  );

  Serial.println(
    "[BOOT] Verify water sensor wet/empty behavior."
  );
}

// ==================================================
// 16. Main loop
// ==================================================

void loop() {
  unsigned long now = millis();

  updateThermalBuckets(now);
  updateWaterDebounce(now);

  enforceSafetyInterlocks(now);

  // Process HTTP commands.
  server.handleClient();

  // Critical fix:
  // Refresh timestamp after HTTP processing.
  now = millis();

  updateWaterDebounce(now);
  enforceSafetyInterlocks(now);

  updateSprayMachine(now);
  updateTimedMode(now);

  // Read sensors approximately once per second.
  if (now - lastSensorTickMs >= 1000UL) {
    lastSensorTickMs += 1000UL;

    if (now - lastSensorTickMs > 3000UL) {
      lastSensorTickMs = now;
    }

    tickSensors1Hz(now);
  }

  maintainWifi(now);

  // OLED refresh every 200 ms.
  if (now - lastOledMs >= 200UL) {
    lastOledMs = now;
    updateOLED(now);
  }
}
