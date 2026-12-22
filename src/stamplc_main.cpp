/**
 * RandeSolar StamPLC - Industrial Solar Station & Inverter Guard
 *
 * Target: M5Stack StamPLC (ESP32-S3FN8 / StampS3A)
 * Hardware:
 *  - 9–36V DC Direct Power Input (wired directly to 12V battery bank)
 *  - 1.14" Color LCD Display (ST7789v2) & 3 Physical Pushbuttons (A, B, C)
 *  - 2x Industrial Relays: Relay 1 for 230V Inverter Remote Switch Logic
 *  - Passive BLE scanner with hardware AES-128-CTR decryption for Victron MPPT 75|15
 *  - Onboard LittleFS flash ring-buffer for offline resilience
 *  - WebServer on port 80 with REST API & Relay Remote Control
 *  - HiveMQ MQTT & Supabase Cloud Logger
 */

#include <Arduino.h>
#include <M5StamPLC.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <ArduinoOTA.h>
#include <Update.h>
#include <PubSubClient.h>
#include <NimBLEDevice.h>
#include "mbedtls/aes.h"
#include <time.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <ArduinoJson.h>
#include "secrets.h"
#include <OneWire.h>
#include <DallasTemperature.h>
#include <esp_task_wdt.h>
#include <esp_system.h>

static const char* FW_VERSION = "2.7.12-autarky-inv-off";
static Preferences g_prefs;
static bool g_wdtActive = false;

inline void feedWdt() {
    if (g_wdtActive) esp_task_wdt_reset();
}

const char* getResetReasonStr(esp_reset_reason_t r) {
    switch (r) {
        case ESP_RST_POWERON:  return "PowerOn";
        case ESP_RST_SW:       return "SW";
        case ESP_RST_PANIC:    return "Panic";
        case ESP_RST_INT_WDT:  return "IntWDT";
        case ESP_RST_TASK_WDT: return "TaskWDT";
        case ESP_RST_WDT:      return "WDT";
        case ESP_RST_DEEPSLEEP:return "DeepSleep";
        case ESP_RST_BROWNOUT: return "Brownout";
        default:               return "Other";
    }
}

// ==================== DALLAS 1-WIRE TEMPERATURE SENSORS ====================
// StamPLC Grove Port A (RED): Pin 1 = GPIO 1 (DATA), Pin 3 = 5V, Pin 4 = GND
#define ONE_WIRE_BUS 1

static OneWire           g_oneWire(ONE_WIRE_BUS);
static DallasTemperature g_dallasSensors(&g_oneWire);

static uint8_t       g_dallasCount       = 0;
static float         g_dallasTemp1       = -999.0f;
static float         g_dallasTemp2       = -999.0f;
static DeviceAddress g_dallasAddr1       = {0};
static DeviceAddress g_dallasAddr2       = {0};
static uint32_t      g_lastDallasReqMs   = 0;
static bool          g_dallasReqPending  = false;
static float         g_plcInternalTemp   = 0.0f;

void scanDallasSensors();
void updateDallasSensors();

// ==================== STAMPLC HARDWARE STATE ====================
static bool g_relay1_inverter = false; // Relay 1: Inverter Front Switch (N.O.)
static bool g_relay2_aux      = false; // Relay 2 Coil (false = de-energized, true = energized)
static bool g_led_strip_on    = true;  // 12V LED Strip on Relay 2 NC (lit when coil is de-energized / 0)
static bool g_relay3_net_on   = true;  // 12V Wi-Fi Router on Relay 3 NC (powered ON when coil is 0 / de-energized)
static bool g_relay3_coil     = false; // Relay 3 Coil (false = de-energized/ON, true = energized/OFF)
static uint32_t g_netResetUntilMs = 0; // Non-blocking 4s power-cycle timer for Relay 3
static uint8_t g_lcd_page     = 0;     // 0 = Coconut, 1 = Solar, 2 = Network, 3 = 5G, 4 = Weather, 5 = Temp
static unsigned long g_lastLcdUpdate = 0;

// ==================== AUTARKIE 2.0 (3-TIER ON RELAY 3 NC) ====================
// Tier 0: MANUAL      (Anwesend — Relay 3 always ON)
// Tier 1: LIVE_24_7   (>= 12.00V — Relay 3 always ON, 0W coil)
// Tier 2: ECO_5M_1H   (11.70..12.00V — ON while sun >= 10W, else 5m ON / 55m OFF)
// Tier 3: FROST_SLEEP (< 11.70V — Relay 3 OFF, StamPLC logs to LittleFS v2)
static bool     g_autarkyMode         = false;       // Loaded from NVS in setup()
static bool     g_autarkyInBurst      = false;       // True while inside Eco 5m burst / solar bonus
static uint8_t  g_autarkyTier         = 0;           // 0=MANUAL, 1=LIVE_24_7, 2=ECO_5M_1H, 3=FROST_SLEEP
static uint32_t g_autarkyCycleStartMs = 0;           // Eco 60m cycle anchor
static uint32_t g_autarkyBurstStartMs = 0;           // Eco 5m burst anchor
static uint32_t g_lowVolt1200SinceMs  = 0;           // 15m debounce for <12.00V
static uint32_t g_lowVolt1170SinceMs  = 0;           // 15m debounce for <11.70V
static uint32_t g_invLow1180SinceMs   = 0;           // 15m debounce for Inverter R1 <11.80V
static uint32_t g_invLow1110SinceMs   = 0;           // 5m debounce for Inverter R1 <11.10V
static uint32_t g_lastInverterActivityMs = 0;        // Last physical StamPLC button / R1 ON timestamp
static const uint32_t INV_INACTIVITY_OFF_MS = 86400000UL; // 24 hours auto-OFF
static uint32_t g_recovVoltSinceMs    = 0;           // 5m debounce for recovery
static uint32_t g_lastSolarActiveMs   = 0;           // 10m cloud hold for daytime solar bonus
static uint32_t g_lastNetHealthyMs    = 0;           // Self-healing watchdog health timestamp
static uint32_t g_lastAutoNetResetMs  = 0;           // Rate-limit auto Relay 3 resets to 1/hr
static uint32_t g_netResetCount       = 0;
static uint32_t g_netOffSinceMs       = 0;           // Tracks continuous Relay 3 OFF duration
static bool     g_checkin24hActive    = false;       // True during 24h auto safety check-in
static bool     g_checkin24hNotified  = false;       // True after Telegram check-in ping sent
static uint32_t g_checkin24hStartMs   = 0;           // Start timestamp of 5m check-in window
static uint32_t g_lastLocalButtonMs   = 0;           // Physical StamPLC button press presence guard
static uint32_t g_lastPageTouchMs     = 0;           // Last button touch for 60s Page 0 auto-return
static const uint32_t PAGE0_AUTO_RETURN_MS = 60000UL; // 60 seconds
static const uint32_t CHECKIN_24H_INTERVAL_MS = 86400000UL; // 24 hours
static const uint32_t CHECKIN_24H_WINDOW_MS   = 300000UL;   // 5 minutes

bool isSolarDayActive() {
    return (g_lastSolarActiveMs > 0 && (millis() - g_lastSolarActiveMs < 600000UL));
}

const char* getAutarkyTierStr() {
    if (!g_autarkyMode || g_autarkyTier == 0) return "MANUAL";
    if (g_autarkyTier == 1) return "LIVE_24_7";
    if (g_autarkyTier == 2) return isSolarDayActive() ? "ECO_SOLAR" : "ECO_5M_1H";
    if (g_autarkyTier == 3) return "FROST_SLEEP";
    return "MANUAL";
}

void updateAutarkySchedule();
void updateNetSelfHealWatchdog();

// Wi-Fi Watchdog State (active non-blocking reconnect + hard STA reset)
static bool     g_wifiWasConnected   = false;
static bool     g_netServicesStarted = false;
static uint32_t g_wifiReconnectCount = 0;
static uint32_t g_wifiRetryAttempts  = 0;
static uint32_t g_lastWifiRetryMs    = 0;

void saveAutarkyPref(bool enabled) {
    g_prefs.begin("randesolar", false);
    g_prefs.putBool("autarky", enabled);
    g_prefs.end();
}

bool loadAutarkyPref() {
    g_prefs.begin("randesolar", true);
    bool val = g_prefs.getBool("autarky", false);
    g_prefs.end();
    return val;
}

void saveInverterPref(bool on) {
    g_prefs.begin("randesolar", false);
    if (g_prefs.getBool("inv_on", false) != on) {
        g_prefs.putBool("inv_on", on);
    }
    g_prefs.end();
}

bool loadInverterPref() {
    g_prefs.begin("randesolar", true);
    bool val = g_prefs.getBool("inv_on", false);
    g_prefs.end();
    return val;
}

void saveLastWifiPref(const char* ssid, const char* pass) {
    g_prefs.begin("randesolar", false);
    g_prefs.putString("wifi_ssid", ssid);
    g_prefs.putString("wifi_pass", pass);
    g_prefs.end();
}

bool loadLastWifiPref(String& outSsid, String& outPass) {
    g_prefs.begin("randesolar", true);
    outSsid = g_prefs.getString("wifi_ssid", "");
    outPass = g_prefs.getString("wifi_pass", "");
    g_prefs.end();
    return outSsid.length() > 0;
}

static uint8_t  g_stripPulseRemaining = 0;
static uint32_t g_lastStripPulseMs = 0;

static String g_activeSsid = "";
static String g_activePass = "";

// Live LCD Activity Banner (displayed across all pages when events occur)
static String   g_lastActivity = "BOOT OK";
static uint32_t g_lastActivityMs = 0;
static uint16_t g_lastActivityColor = TFT_GREEN;

// ==================== DOUBLE BUFFERING FOR ZERO FLICKER ====================
static M5Canvas g_canvas(&M5StamPLC.Display());
static bool g_canvas_ready = false;

inline LovyanGFX& getDisplayTarget() {
    if (g_canvas_ready) {
        return g_canvas;
    }
    return M5StamPLC.Display();
}

void setLcdActivity(const char* tag, uint16_t color = TFT_CYAN) {
    g_lastActivity = tag;
    g_lastActivityMs = millis();
    g_lastActivityColor = color;
}

void setLedStrip(bool on) {
    g_led_strip_on = on;
    // Relay 2 is wired to NC (Normally Closed):
    // When coil is de-energized (false / 0), NC is closed -> LED strip is powered ON!
    // When coil is energized (true / 1), NC is open -> LED strip is powered OFF!
    bool coilState = !on;
    g_relay2_aux = coilState;
    M5StamPLC.writePlcRelay(1, coilState);
    Serial.printf("[StamPLC ⚡] 12V LED Strip (Relay 2 NC) -> %s (Coil: %s)\n",
                  on ? "ON" : "OFF", coilState ? "ENERGIZED/OPEN" : "DE-ENERGIZED/CLOSED");
    setLcdActivity(on ? "STRIP: ON" : "STRIP: OFF", on ? TFT_YELLOW : TFT_DARKGREY);
}

void setNetRouter(bool on) {
    g_relay3_net_on = on;
    bool coilState = !on; // NC contact: coil 0 = Router ON (0W coil draw)
    g_relay3_coil = coilState;
    M5StamPLC.writePlcRelay(2, coilState);
    Serial.printf("[StamPLC 📡] 12V Router (Relay 3 NC) -> %s (Coil: %s)\n",
                  on ? "ON" : "OFF", coilState ? "ENERGIZED/OPEN" : "DE-ENERGIZED/CLOSED");
    setLcdActivity(on ? "NET: ON" : "NET: OFF", on ? TFT_CYAN : TFT_RED);
}

void triggerNetRouterReset() {
    setNetRouter(false);
    g_netResetUntilMs = millis() + 4000UL;
    setLcdActivity("NET RESET", TFT_ORANGE);
}

void triggerStripPulse(uint8_t count = 3) {
    g_stripPulseRemaining = count * 2;
    g_lastStripPulseMs = millis();
    setLcdActivity("STRIP BEAT", TFT_YELLOW);
}

void setPlcRelay(uint8_t relayIdx, bool state) {
    if (relayIdx == 0) {
        g_relay1_inverter = state;
        g_lastInverterActivityMs = state ? millis() : 0;
        saveInverterPref(state);
        M5StamPLC.writePlcRelay(0, state);
        Serial.printf("[StamPLC ⚡] Relay 1 (Inverter) -> %s\n", state ? "ON" : "OFF");
        setLcdActivity(state ? "INV: ON" : "INV: OFF", state ? TFT_GREEN : TFT_RED);
    } else if (relayIdx == 1) {
        setLedStrip(state);
    } else if (relayIdx == 2) {
        setNetRouter(state);
    }
}



// ==================== TELEMETRY STATE ====================
struct SolarData {
    uint16_t solar_power = 0;
    float battery_voltage = 0.0f;
    float battery_current = 0.0f;
    uint32_t yield_today_wh = 0;
    float external_load = 0.0f;
    uint8_t charge_state = 0;
    uint8_t charger_error = 0;
    int rssi = 0;
    float panel_voltage = 0.0f; // Vpv from ADC divider (Solar Panel Voltage)
    unsigned long last_seen_ms = 0;
    bool has_data = false;
};

const char* getChargeStateName(uint8_t state);
const char* getChargeStateGerman(uint8_t state);

// ==================== CONFIGURATION ====================
static const char* MDNS_HOST     = "stamplc";

// Telegram Bot Configuration
static const char* TELEGRAM_BOT_TOKEN = SECRETS_TELEGRAM_BOT_TOKEN;
static const char* TELEGRAM_CHAT_ID   = SECRETS_TELEGRAM_CHAT_ID;
void sendTelegramMessage(const String& text, const char* targetChatId = TELEGRAM_CHAT_ID);
static int64_t g_lastTelegramUpdateId = 0;
static char g_telegramDebugLog[256] = "No check yet";
static int g_telegramLastHttpCode = 0;
static uint32_t g_telegramLastCheckMs = 0;
static String g_telegramLastCmd = "";
static int g_telegramLastSendCode = 0;

// Supabase Cloud History Logger
static const char* SUPABASE_URL = SECRETS_SUPABASE_URL;
static const char* SUPABASE_KEY = SECRETS_SUPABASE_KEY;

// Daily Analytics Tracking (reset every midnight)
static uint16_t g_peakPowerToday = 0;
static float g_minBattToday = 99.0f;
static float g_maxBattToday = 0.0f;
static int g_lastReportDay = -1;
static int g_currentMday = -1;

void scanDallasSensors() {
    g_dallasSensors.begin();
    g_dallasSensors.setWaitForConversion(false);
    g_dallasCount = g_dallasSensors.getDeviceCount();
    memset(g_dallasAddr1, 0, sizeof(DeviceAddress));
    memset(g_dallasAddr2, 0, sizeof(DeviceAddress));
    if (g_dallasCount > 0) {
        g_dallasSensors.getAddress(g_dallasAddr1, 0);
        g_dallasSensors.setResolution(g_dallasAddr1, 11);
    }
    if (g_dallasCount > 1) {
        g_dallasSensors.getAddress(g_dallasAddr2, 1);
        g_dallasSensors.setResolution(g_dallasAddr2, 11);
    }
    g_dallasSensors.requestTemperatures();
    g_dallasReqPending = true;
    g_lastDallasReqMs = millis();
    g_plcInternalTemp = M5StamPLC.getTemp();
    Serial.printf("[1-Wire 🌡️] Bus scanned: found %u device(s) on GPIO 1 (Port A)\n", g_dallasCount);
}

void updateDallasSensors() {
    uint32_t now = millis();
    static uint32_t lastPlcCheck = 0;
    if (now - lastPlcCheck >= 2000) {
        lastPlcCheck = now;
        g_plcInternalTemp = M5StamPLC.getTemp();
    }

    if (g_dallasReqPending) {
        if (now - g_lastDallasReqMs >= 400) {
            g_dallasCount = g_dallasSensors.getDeviceCount();
            if (g_dallasCount > 0) {
                float t1 = g_dallasSensors.getTempCByIndex(0);
                if (t1 > -55.0f && t1 < 125.0f && t1 != 85.0f) {
                    g_dallasTemp1 = t1;
                }
            }
            if (g_dallasCount > 1) {
                float t2 = g_dallasSensors.getTempCByIndex(1);
                if (t2 > -55.0f && t2 < 125.0f && t2 != 85.0f) {
                    g_dallasTemp2 = t2;
                }
            }
            g_dallasReqPending = false;
        }
    } else {
        if (now - g_lastDallasReqMs >= 2000) {
            g_dallasSensors.requestTemperatures();
            g_dallasReqPending = true;
            g_lastDallasReqMs = now;
        }
    }
}

// ==================== PANEL VOLTAGE ADC (SOLAR PV VOLTAGE) ====================
// Voltage divider: Solar(+) ---[ 100k ]---+---[ 4.7k ]--- Solar(-) / GND
//                                         |
//                                    GPIO 4 (ADC1_CH3 on ESP32-S3)
#define SOLAR_ADC_PIN 4
static const float SOLAR_DIVIDER_R1 = 100000.0f; // 100k Ohm
static const float SOLAR_DIVIDER_R2 = 4700.0f;   // 4.7k Ohm
static const float SOLAR_ADC_SCALE  = (SOLAR_DIVIDER_R1 + SOLAR_DIVIDER_R2) / SOLAR_DIVIDER_R2; // ~22.28

float readSolarPanelVoltage() {
    uint32_t mvSum = 0;
    const int SAMPLES = 16;
    for (int i = 0; i < SAMPLES; i++) {
        mvSum += analogReadMilliVolts(SOLAR_ADC_PIN);
        delayMicroseconds(50);
    }
    float pinVolts = (mvSum / (float)SAMPLES) / 1000.0f;
    float panelVolts = pinVolts * SOLAR_ADC_SCALE;
    return (panelVolts >= 1.5f) ? panelVolts : 0.0f;
}

// ==================== OFFLINE RESILIENT FLASH STORAGE (LittleFS) ====================
// Compact 20-byte binary record (v2) with Dallas 1-Wire temperatures
struct __attribute__((packed)) OfflineSolarRecord {
    uint32_t timestamp;      // Unix timestamp (or uptime sec if NTP not available)
    uint16_t solar_power;    // Watts
    uint16_t battery_voltage;// V * 100 (e.g. 1252 = 12.52V)
    int16_t  battery_current;// A * 10 (e.g. 25 = 2.5A)
    uint32_t yield_today_wh; // Wh today
    uint8_t  charge_state;   // 0=Off, 3=Bulk, 4=Abs, 5=Float
    uint8_t  flags;          // Bit 0: NTP valid, Bit 1: temp_dallas1 valid, Bit 2: temp_dallas2 valid, Bits 3-4: autarky_tier (0..3), Bit 5: relay3_net, Bit 6: autarky meta valid
    int16_t  temp_dallas1;   // Celsius * 10 (e.g. 86 = 8.6 C), -9990 = invalid
    int16_t  temp_dallas2;   // Celsius * 10, -9990 = invalid
};

static const char* OFFLINE_BUFFER_PATH = "/solar_buffer_v2.bin";
static const size_t MAX_OFFLINE_RECORDS = 28000; // ~560 KB of flash (~38.8 days of 2-min samples)
static uint32_t g_bufferedRecordCount = 0;
static bool g_littleFsReady = false;

extern WebServer server;

void initOfflineStorage() {
    if (!LittleFS.begin(true)) {
        Serial.println("[LittleFS ❌] Mount failed!");
        g_littleFsReady = false;
        return;
    }
    g_littleFsReady = true;
    if (LittleFS.exists(OFFLINE_BUFFER_PATH)) {
        File f = LittleFS.open(OFFLINE_BUFFER_PATH, "r");
        if (f) {
            g_bufferedRecordCount = f.size() / sizeof(OfflineSolarRecord);
            f.close();
            Serial.printf("[LittleFS 💾] Mounted! Buffered records waiting for sync: %u\n", g_bufferedRecordCount);
        }
    } else {
        Serial.println("[LittleFS 💾] Mounted fresh buffer.");
    }
}

void storeOfflineRecord(const SolarData& d) {
    if (!g_littleFsReady || !d.has_data) return;

    uint32_t nowMs = millis();

    // Ring-buffer overflow protection: if buffer reaches MAX_OFFLINE_RECORDS, trim the oldest 15%
    if (g_bufferedRecordCount >= MAX_OFFLINE_RECORDS) {
        Serial.println("[LittleFS ⚠️] Buffer full (35,000 records)! Trimming oldest ~16% to preserve newest data...");
        File fRead = LittleFS.open(OFFLINE_BUFFER_PATH, "r");
        if (fRead) {
            size_t total = fRead.size() / sizeof(OfflineSolarRecord);
            size_t dropCount = total / 6; // Drop oldest ~16% (~5800 records)
            fRead.seek(dropCount * sizeof(OfflineSolarRecord));
            File fTemp = LittleFS.open("/temp_buf.bin", "w");
            if (fTemp) {
                uint8_t chunk[512];
                while (fRead.available()) {
                    size_t r = fRead.read(chunk, sizeof(chunk));
                    fTemp.write(chunk, r);
                }
                fTemp.close();
            }
            fRead.close();
            LittleFS.remove(OFFLINE_BUFFER_PATH);
            LittleFS.rename("/temp_buf.bin", OFFLINE_BUFFER_PATH);
            g_bufferedRecordCount = total - dropCount;
        }
    }

    OfflineSolarRecord rec;
    time_t nowTime = time(nullptr);
    if (nowTime > 1700000000) {
        rec.timestamp = (uint32_t)nowTime;
        rec.flags = 1; // Real NTP
    } else {
        rec.timestamp = (uint32_t)(nowMs / 1000);
        rec.flags = 0; // Uptime relative
    }

    rec.solar_power = d.solar_power;
    rec.battery_voltage = (uint16_t)(d.battery_voltage * 100.0f);
    rec.battery_current = (int16_t)(d.battery_current * 10.0f);
    rec.yield_today_wh = d.yield_today_wh;
    rec.charge_state = d.charge_state;

    if (g_dallasTemp1 > -50.0f && g_dallasTemp1 < 125.0f) {
        rec.temp_dallas1 = (int16_t)roundf(g_dallasTemp1 * 10.0f);
        rec.flags |= 2;
    } else {
        rec.temp_dallas1 = -9990;
    }

    if (g_dallasTemp2 > -50.0f && g_dallasTemp2 < 125.0f) {
        rec.temp_dallas2 = (int16_t)roundf(g_dallasTemp2 * 10.0f);
        rec.flags |= 4;
    } else {
        rec.temp_dallas2 = -9990;
    }

    // Store Autarkie 2.0 tier & Relay 3 state inside free flags bits (same 20-byte struct)
    rec.flags |= 0x40; // Bit 6: autarky_tier & relay3_net metadata valid
    rec.flags |= ((g_autarkyTier & 0x03) << 3);
    if (g_relay3_net_on) rec.flags |= 0x20;

    // Append to file
    File f = LittleFS.open(OFFLINE_BUFFER_PATH, "a");
    if (f) {
        f.write((uint8_t*)&rec, sizeof(OfflineSolarRecord));
        f.close();
        g_bufferedRecordCount++;
        Serial.printf("[LittleFS 📦] Buffered record #%u to flash (%u W, %.2f V, %.1f A, T1=%.1f C)\n", 
            g_bufferedRecordCount, d.solar_power, d.battery_voltage, d.battery_current,
            (rec.flags & 2) ? (rec.temp_dallas1 / 10.0f) : -999.0f);
    }
}

// Drain and sync buffered offline records to Supabase when Wi-Fi is restored
void drainOfflineRecordsToCloud() {
    if (!g_littleFsReady || WiFi.status() != WL_CONNECTED || g_bufferedRecordCount == 0) return;

    time_t nowTime = time(nullptr);
    if (nowTime < 1700000000) return; // Wait for NTP so all records get a valid ISO created_at
    uint32_t uptimeSec = millis() / 1000;

    File f = LittleFS.open(OFFLINE_BUFFER_PATH, "r");
    if (!f) return;

    size_t totalRecords = f.size() / sizeof(OfflineSolarRecord);
    if (totalRecords == 0) {
        f.close();
        LittleFS.remove(OFFLINE_BUFFER_PATH);
        g_bufferedRecordCount = 0;
        return;
    }

    Serial.printf("[LittleFS 🔄] Starting cloud sync for %u buffered records...\n", (unsigned int)totalRecords);

    // Read and upload in fast bulk batches of 50 records
    const size_t BATCH_SIZE = 50;
    OfflineSolarRecord batch[BATCH_SIZE];

    WiFiClientSecure secClient;
    secClient.setInsecure();
    secClient.setTimeout(8);
    secClient.setHandshakeTimeout(8);

    size_t recordsProcessed = 0;
    while (f.available() >= (int)sizeof(OfflineSolarRecord) && recordsProcessed < 500) { // Sync up to 500 records per 2-min cycle
        size_t count = 0;
        for (size_t i = 0; i < BATCH_SIZE && f.available() >= (int)sizeof(OfflineSolarRecord); i++) {
            if (f.read((uint8_t*)&batch[i], sizeof(OfflineSolarRecord)) == sizeof(OfflineSolarRecord)) {
                count++;
            }
        }

        if (count > 0) {
            String jsonArray = "[";
            jsonArray.reserve(count * 300);
            for (size_t i = 0; i < count; i++) {
                char item[380];
                float v = batch[i].battery_voltage / 100.0f;
                float a = batch[i].battery_current / 10.0f;

                char t1Str[16], t2Str[16];
                if (batch[i].flags & 2) snprintf(t1Str, sizeof(t1Str), "%.1f", batch[i].temp_dallas1 / 10.0f);
                else strncpy(t1Str, "null", sizeof(t1Str));

                if (batch[i].flags & 4) snprintf(t2Str, sizeof(t2Str), "%.1f", batch[i].temp_dallas2 / 10.0f);
                else strncpy(t2Str, "null", sizeof(t2Str));

                char tierStr[8], r3Str[8];
                if (batch[i].flags & 0x40) {
                    snprintf(tierStr, sizeof(tierStr), "%u", (unsigned int)((batch[i].flags >> 3) & 0x03));
                    strncpy(r3Str, (batch[i].flags & 0x20) ? "true" : "false", sizeof(r3Str));
                } else {
                    strncpy(tierStr, "null", sizeof(tierStr));
                    strncpy(r3Str, "null", sizeof(r3Str));
                }
                
                time_t recTime;
                if (batch[i].flags & 1) {
                    recTime = batch[i].timestamp;
                } else {
                    uint32_t ageSec = (uptimeSec >= batch[i].timestamp) ? (uptimeSec - batch[i].timestamp) : 0;
                    recTime = nowTime - ageSec;
                }
                struct tm tmInfo;
                gmtime_r(&recTime, &tmInfo);
                char timeIso[32];
                strftime(timeIso, sizeof(timeIso), "%Y-%m-%dT%H:%M:%SZ", &tmInfo);

                snprintf(item, sizeof(item),
                    "{\"created_at\":\"%s\",\"solar_power\":%u,\"battery_voltage\":%.2f,\"battery_current\":%.2f,"
                    "\"yield_today_wh\":%lu,\"charge_state\":%u,\"state_str\":\"%s\","
                    "\"temp_dallas1\":%s,\"temp_dallas2\":%s,\"autarky_tier\":%s,\"relay3_net\":%s}",
                    timeIso, batch[i].solar_power, v, a,
                    (unsigned long)batch[i].yield_today_wh, batch[i].charge_state, getChargeStateName(batch[i].charge_state),
                    t1Str, t2Str, tierStr, r3Str
                );

                jsonArray += item;
                if (i < count - 1) jsonArray += ",";
            }
            jsonArray += "]";

            feedWdt();
            HTTPClient http;
            http.setConnectTimeout(4500);
            http.setTimeout(6500);
            if (http.begin(secClient, SUPABASE_URL)) {
                http.addHeader("Content-Type", "application/json");
                http.addHeader("apikey", SUPABASE_KEY);
                String authHeader = "Bearer " + String(SUPABASE_KEY);
                http.addHeader("Authorization", authHeader.c_str());
                http.addHeader("Prefer", "return=minimal");

                int code = http.POST((uint8_t*)jsonArray.c_str(), jsonArray.length());
                if (code == 200 || code == 201) {
                    recordsProcessed += count;
                    Serial.printf("[LittleFS ✅] Synced batch of %u records to Supabase!\n", (unsigned int)count);
                } else {
                    Serial.printf("[LittleFS ⚠️] Batch sync returned HTTP %d\n", code);
                    http.end();
                    break; // Stop and retry later
                }
                http.end();
            }
        }
        server.handleClient();
        ArduinoOTA.handle();
        feedWdt();
        delay(50);
        yield();
    }

    f.close();

    // If all records were processed, clean up the file
    if (recordsProcessed >= totalRecords) {
        LittleFS.remove(OFFLINE_BUFFER_PATH);
        g_bufferedRecordCount = 0;
        Serial.println("[LittleFS 🧹] All offline records successfully synced! Flash buffer emptied.");
    } else if (recordsProcessed > 0) {
        // Truncate file by rewriting remaining records
        File fRead = LittleFS.open(OFFLINE_BUFFER_PATH, "r");
        if (fRead) {
            fRead.seek(recordsProcessed * sizeof(OfflineSolarRecord));
            File fTemp = LittleFS.open("/temp_buf.bin", "w");
            if (fTemp) {
                uint8_t chunk[256];
                while (fRead.available()) {
                    size_t r = fRead.read(chunk, sizeof(chunk));
                    fTemp.write(chunk, r);
                }
                fTemp.close();
            }
            fRead.close();
            LittleFS.remove(OFFLINE_BUFFER_PATH);
            LittleFS.rename("/temp_buf.bin", OFFLINE_BUFFER_PATH);
            g_bufferedRecordCount = totalRecords - recordsProcessed;
        }
    }
}

// Internet Latency & Diagnostics Tracking
static uint32_t g_netPingMs = 0;      // TCP handshake to 1.1.1.1:53
static uint32_t g_gwPingMs = 0;       // TCP handshake to local router/gateway
static uint32_t g_dnsMs = 0;          // DNS lookup time for Cloudflare
static uint32_t g_ttfbMs = 0;         // HTTP Time-To-First-Byte
void measureLatency();

// Teltonika TRB500 5G Gateway Telemetry (192.168.2.1 ubus JSON-RPC)
static bool     g_cellHasData = false;
static int      g_cellRsrp = 0;         // Reference Signal Received Power in dBm (e.g. -94 dBm)
static int      g_cellSinr = 0;         // Signal-to-Interference-plus-Noise Ratio in dB (e.g. -2 dB)
static int      g_cellRsrq = 0;         // Reference Signal Received Quality in dB (e.g. -14 dB)
static int      g_cellQual = 0;         // Signal Quality in % (e.g. 37%)
static float    g_cellTemp = 0.0f;      // Modem temperature in °C (e.g. 25.0 °C)
static String   g_cellMode = "";        // e.g. "5G-NSA"
static String   g_cellBand = "";        // e.g. "LTE B3 + 5G N1"
static String   g_cellOperator = "";    // e.g. "GoMo"
static String   g_cellId = "";          // Cell ID e.g. "29858817"
static float    g_cellDownMbps = 0.0f;  // Real 5G WAN Download from TRB500 Ookla test
static float    g_cellUpMbps = 0.0f;    // Real 5G WAN Upload from TRB500 Ookla test
static String   g_cellSpeedState = "FINISHED"; // "FINISHED", "TESTING_DOWNLOAD", "TESTING_UPLOAD"
static uint32_t g_lastSpeedtestEpoch = 0;      // Epoch timestamp of last completed speedtest
static uint32_t g_lastCellFetchMs = 0;
static String   g_ubusToken = "";
static uint32_t g_ubusTokenExpires = 0;
void fetchTeltonika5GMetrics(bool force = false);
bool triggerRouterSpeedtest();

// Local Microclimate Tracking (Open-Meteo / MeteoSwiss ICON-CH Underes Ätzisloo 189)
static float g_wxTemp = 0.0f;
static float g_wxSolarWm2 = 0.0f;
static int g_wxCloudPct = 0;
static float g_wxRainMm = 0.0f;
static float g_wxWindKmh = 0.0f;
static int g_wxHumidity = 0;
static float g_wxPressure = 0.0f;
static bool g_wxHasData = false;
static uint32_t g_lastWxFetchMs = 0;
void fetchMeteoSwissWeather(bool force = false);

// HiveMQ Broker
static const char* MQTT_BROKER         = "broker.hivemq.com";
static const int   MQTT_PORT           = 1883;
static const char* MQTT_TOPIC          = "randelab/solar/telemetry";
static const char* MQTT_TOPIC_WIFI     = "randelab/solar/wifi";
static const char* MQTT_TOPIC_WIFI_CMD = "randelab/solar/wifi/cmd";
static const char* MQTT_TOPIC_CMD      = "randelab/solar/cmd";
static const char* MQTT_TOPIC_ACK      = "randelab/solar/ack";

void mqttCallback(char* topic, byte* payload, unsigned int length);
String performWifiScanJson();
void triggerWifiScanAndPublish();

static const char* TARGET_MAC = VICTRON_TARGET_MAC;
#define ENCRYPTION_KEY VICTRON_ENCRYPTION_KEY

static const uint16_t VICTRON_MFG_ID = 0x02E1;

// ==================== ONBOARD WS2812 NEOPIXEL (GPIO 48) ====================
#ifndef RGB_BUILTIN
#define RGB_BUILTIN 48
#endif

static uint32_t g_lastTxFlashMs = 0;
static uint32_t g_ledOverrideUntilMs = 0;
static uint8_t  g_ledOverrideR = 0;
static uint8_t  g_ledOverrideG = 0;
static uint8_t  g_ledOverrideB = 0;
static bool     g_ledOverrideStrobe = false;

void setPixel(uint8_t r, uint8_t g, uint8_t b) {
    M5StamPLC.setStatusLight(r, g, b);
}

void triggerTxFlash() {
    g_lastTxFlashMs = millis();
}

void updateNeoPixel();

// ==================== VINTAGE BYTEBEAT SYNTHESIZER ====================
// Algorithmic 1-liner chiptunes played on the StamPLC piezo speaker (STAMPLC_PIN_BUZZ / GPIO 44)
static int      g_bbTuneId = 0;          // 0 = Idle, 1 = Viznut Classic, 2 = Sierpinski Harmony, 3 = Cyberpunk Groove, 4 = Bitshift Madness, 5 = Acid 303
static uint32_t g_bbStartMs = 0;
static uint32_t g_bbDurationMs = 0;
static uint32_t g_bbLastStepMs = 0;
static uint32_t g_bbStepIntervalMs = 70; // ~14 Hz step rate
static uint32_t g_bbT = 0;               // Time counter for formula
static uint32_t g_bbTStep = 64;          // Phase step per tick

// Melodic Quantization Scale (A minor / Pentatonic with octave extensions)
static const uint16_t BB_SCALE[24] = {
    196, 220, 247, 262, 294, 330, 349, 392,
    440, 494, 523, 587, 659, 698, 784, 880,
    988, 1047, 1175, 1319, 1397, 1568, 1760, 1976
};

void startByteBeat(int tuneId, uint32_t durationSec = 10) {
    if (tuneId <= 0 || tuneId > 5) {
        g_bbTuneId = 0;
        M5StamPLC.noTone();
        return;
    }
    g_bbTuneId = tuneId;
    g_bbStartMs = millis();
    g_bbDurationMs = durationSec * 1000;
    g_bbLastStepMs = 0;
    g_bbT = 1000; // Start at non-zero phase where motifs are rich

    switch (tuneId) {
        case 1: g_bbStepIntervalMs = 65; g_bbTStep = 60; break;  // Viznut Classic
        case 2: g_bbStepIntervalMs = 80; g_bbTStep = 55; break;  // Sierpinski
        case 3: g_bbStepIntervalMs = 60; g_bbTStep = 50; break;  // Cyberfunk
        case 4: g_bbStepIntervalMs = 70; g_bbTStep = 45; break;  // Bitshift Madness
        case 5: g_bbStepIntervalMs = 50; g_bbTStep = 40; break;  // Acid 303
        default: g_bbStepIntervalMs = 70; g_bbTStep = 50; break;
    }
    setLcdActivity("BYTEBEAT 🎵", TFT_MAGENTA);
    Serial.printf("[ByteBeat 🎵] Started Tune #%d for %us\n", tuneId, durationSec);
}

void stopByteBeat() {
    if (g_bbTuneId > 0) {
        g_bbTuneId = 0;
        M5StamPLC.noTone();
        Serial.println("[ByteBeat 🛑] Stopped");
    }
}

void updateByteBeat() {
    if (g_bbTuneId <= 0) return;

    uint32_t now = millis();
    if (now - g_bbStartMs >= g_bbDurationMs) {
        stopByteBeat();
        return;
    }

    if (now - g_bbLastStepMs >= g_bbStepIntervalMs) {
        g_bbLastStepMs = now;
        uint32_t t = g_bbT;
        g_bbT += g_bbTStep;

        uint8_t b = 0;
        switch (g_bbTuneId) {
            case 1: // Viznut Classic: (t * 5 & t >> 7) | (t * 3 & t >> 10)
                b = (uint8_t)(((t * 5) & (t >> 7)) | ((t * 3) & (t >> 10)));
                break;
            case 2: // Sierpinski Harmony: t * ((t >> 12 | t >> 8) & 63 & t >> 4)
                b = (uint8_t)(t * (((t >> 12) | (t >> 8)) & 63 & (t >> 4)));
                break;
            case 3: // Cyberfunk Groove: (t * 5 & t >> 5) | (t * 3 & t >> 8)
                b = (uint8_t)(((t * 5) & (t >> 5)) | ((t * 3) & (t >> 8)));
                break;
            case 4: // Bitshift Madness: (t >> 7 | t | t >> 6) * 10 + 4 * (t & t >> 13 | t >> 6)
                b = (uint8_t)(((t >> 7) | t | (t >> 6)) * 10 + 4 * ((t & (t >> 13)) | (t >> 6)));
                break;
            case 5: // Acid 303: (t * (t >> 8 | t >> 9) & 46 & t >> 8) ^ (t & t >> 13 | t >> 6)
                b = (uint8_t)(((t * ((t >> 8) | (t >> 9)) & 46 & (t >> 8)) ^ ((t & (t >> 13)) | (t >> 6))));
                break;
            default:
                b = 0;
                break;
        }

        // Rhythmic rests on low bits for funky staccato gating
        if ((b & 0x07) == 0 || b == 0) {
            M5StamPLC.noTone();
        } else {
            uint16_t freq = BB_SCALE[b % 24];
            M5StamPLC.tone(freq, g_bbStepIntervalMs - 10);
        }
    }
}

static SolarData g_data;
static volatile bool g_newDataAvailable = false;
static portMUX_TYPE g_mux = portMUX_INITIALIZER_UNLOCKED;

void updateAutarkySchedule() {
    uint32_t now = millis();

    // Always track daytime solar activity (10m cloud hold)
    if (g_data.has_data && (g_data.solar_power >= 10 || g_data.charge_state >= 3)) {
        g_lastSolarActiveMs = now;
    }

    // Always guard Relay 1 (6000W Inverter) against deep discharge with 2-stage sag debounce
    // Stage 1: <11.80V continuously for 15 min (ignores power-tool / kettle voltage sag)
    // Stage 2: <11.10V continuously for  5 min (emergency cutoff)
    if (g_relay1_inverter && g_data.has_data && g_data.battery_voltage > 5.0f) {
        if (g_data.battery_voltage < 11.80f) {
            if (g_invLow1180SinceMs == 0) g_invLow1180SinceMs = now;
        } else {
            g_invLow1180SinceMs = 0;
        }
        if (g_data.battery_voltage < 11.10f) {
            if (g_invLow1110SinceMs == 0) g_invLow1110SinceMs = now;
        } else {
            g_invLow1110SinceMs = 0;
        }

        if (g_invLow1110SinceMs > 0 && (now - g_invLow1110SinceMs >= 300000UL)) {
            Serial.printf("[Autarky 🔴] Emergency: Battery %.2f V < 11.10 V for 5m! Cutting Inverter Relay 1.\n", g_data.battery_voltage);
            setPlcRelay(0, false);
            M5StamPLC.tone(800, 200);
            setLcdActivity("LOW BATT!", TFT_RED);
            g_invLow1110SinceMs = 0;
            g_invLow1180SinceMs = 0;
            if (WiFi.status() == WL_CONNECTED) {
                char msg[200];
                snprintf(msg, sizeof(msg),
                    "🔴 *Inverter (R1) NOT-ABSCHALTUNG:* Akku lag 5 Min. unter `11.10 V` (aktuell `%.2f V`).",
                    g_data.battery_voltage);
                sendTelegramMessage(msg);
            }
        } else if (g_invLow1180SinceMs > 0 && (now - g_invLow1180SinceMs >= 900000UL)) {
            Serial.printf("[Autarky 🟠] Battery %.2f V < 11.80 V for 15m! Cutting Inverter Relay 1.\n", g_data.battery_voltage);
            setPlcRelay(0, false);
            M5StamPLC.tone(800, 200);
            setLcdActivity("LOW BATT!", TFT_RED);
            g_invLow1180SinceMs = 0;
            g_invLow1110SinceMs = 0;
            if (WiFi.status() == WL_CONNECTED) {
                char msg[220];
                snprintf(msg, sizeof(msg),
                    "🟠 *Inverter (R1) Unterspannungsschutz:* Akku lag 15 Min. unter `11.80 V` (aktuell `%.2f V`).",
                    g_data.battery_voltage);
                sendTelegramMessage(msg);
            }
        }
    } else {
        g_invLow1180SinceMs = 0;
        g_invLow1110SinceMs = 0;
    }

    // 24h Inactivity Auto-OFF for Relay 1 (6000W Inverter):
    // Any physical StamPLC button press (A/B/C) resets this 24h timer.
    if (g_relay1_inverter) {
        if (g_lastInverterActivityMs == 0) g_lastInverterActivityMs = now;
        if (now - g_lastInverterActivityMs >= INV_INACTIVITY_OFF_MS) {
            Serial.println("[Inverter 💤] 24h without physical button press! Auto-cutting Relay 1.");
            setPlcRelay(0, false);
            M5StamPLC.tone(800, 200);
            setLcdActivity("INV 24H OFF", TFT_ORANGE);
            if (WiFi.status() == WL_CONNECTED) {
                sendTelegramMessage("💤 *Inverter (R1) 24h Auto-AUS:*\nSeit 24 Stunden wurde keine Taste am StamPLC gedrückt — 230V Inverter (Relais 1) wurde automatisch abgeschaltet.");
            }
        }
    }

    // 24h Auto-Checkin safety net: if Relay 3 stays OFF continuously for 24h
    // (whether in FROST_SLEEP or left OFF locally in MANUAL mode), wake for 5m
    // to poll Telegram for setup changes, notify user, and drain LittleFS.
    if (g_checkin24hActive) {
        if (!g_checkin24hNotified && WiFi.status() == WL_CONNECTED) {
            g_checkin24hNotified = true;
            char msg[260];
            snprintf(msg, sizeof(msg),
                "📡 *24h Sicherheits-Checkin (RandeLab):*\nAkku: `%.2f V` | Modus: `%s` | Puffer: %u\nIch bin für 5 Min. online für Telegram-Befehle (z.B. `/autarky off`).",
                g_data.battery_voltage, getAutarkyTierStr(), (unsigned int)g_bufferedRecordCount);
            sendTelegramMessage(msg);
        }
        if (now - g_checkin24hStartMs >= CHECKIN_24H_WINDOW_MS) {
            g_checkin24hActive = false;
            g_checkin24hNotified = false;
            if (!g_autarkyMode || g_autarkyTier == 3) {
                setNetRouter(false);
                g_netOffSinceMs = now;
                setLcdActivity("24H DONE", TFT_NAVY);
            }
        }
    } else if (!g_relay3_net_on && g_netResetUntilMs == 0) {
        if (g_netOffSinceMs == 0) g_netOffSinceMs = now;
        if (now - g_netOffSinceMs >= CHECKIN_24H_INTERVAL_MS) {
            g_checkin24hActive = true;
            g_checkin24hNotified = false;
            g_checkin24hStartMs = now;
            g_netOffSinceMs = 0;
            setNetRouter(true);
            setLcdActivity("24H CHECKIN", TFT_CYAN);
            Serial.println("[Autarky 2.0 📡] 24h Net-OFF safety check-in! Waking Relay 3 for 5m.");
        }
    } else if (g_relay3_net_on) {
        g_netOffSinceMs = 0;
    }

    if (!g_autarkyMode) {
        g_autarkyTier = 0;
        g_autarkyInBurst = false;
        g_lowVolt1200SinceMs = 0;
        g_lowVolt1170SinceMs = 0;
        g_recovVoltSinceMs = 0;
        return;
    }

    // Initialize into 24/7 Live tier when enabled
    if (g_autarkyTier == 0) {
        g_autarkyTier = 1;
        g_autarkyInBurst = false;
        g_lowVolt1200SinceMs = 0;
        g_lowVolt1170SinceMs = 0;
        g_recovVoltSinceMs = 0;
        if (!g_relay3_net_on && g_netResetUntilMs == 0) setNetRouter(true);
    }

    float v = g_data.battery_voltage;
    bool hasValidV = (g_data.has_data && v > 5.0f);
    bool localBtnPresence = (g_lastLocalButtonMs > 0 && (now - g_lastLocalButtonMs < 21600000UL)); // 6h hold
    bool presentLoad = (g_relay1_inverter || g_data.external_load > 1.0f || localBtnPresence);
    bool solarDay = isSolarDayActive();

    // Debounce timers for voltage drops (ignore while Inverter/present load is active or sun is shining)
    if (hasValidV && v < 12.00f && !presentLoad && !solarDay) {
        if (g_lowVolt1200SinceMs == 0) g_lowVolt1200SinceMs = now;
    } else {
        g_lowVolt1200SinceMs = 0;
    }

    if (hasValidV && v < 11.70f && !presentLoad && !solarDay) {
        if (g_lowVolt1170SinceMs == 0) g_lowVolt1170SinceMs = now;
    } else {
        g_lowVolt1170SinceMs = 0;
    }

    // Tier transitions with 15-min drop debounce and 5-min recovery debounce
    if (g_autarkyTier == 1) {
        g_recovVoltSinceMs = 0;
        if (!g_relay3_net_on && g_netResetUntilMs == 0) setNetRouter(true);

        if (g_lowVolt1200SinceMs > 0 && (now - g_lowVolt1200SinceMs >= 900000UL)) {
            g_autarkyTier = 2;
            g_autarkyCycleStartMs = now;
            g_autarkyBurstStartMs = now;
            g_autarkyInBurst = false;
            g_lowVolt1200SinceMs = 0;
            Serial.printf("[Autarky 2.0 🟡] Battery %.2fV < 12.00V for 15m -> ECO (5m/1h + Solar Bonus)\n", v);
            if (WiFi.status() == WL_CONNECTED) {
                char msg[260];
                snprintf(msg, sizeof(msg),
                    "🟡 *Autarkie 2.0: ECO-MODUS aktiv*\n"
                    "Akku lag 15 Min. unter `12.00 V` (aktuell `%.2f V`).\n"
                    "12V-Netz (R3) läuft tagsüber bei Sonne weiter, nachts *5m AN / 55m AUS*.", v);
                sendTelegramMessage(msg);
            }
            setNetRouter(false);
            setLcdActivity("A2: ECO 55m", TFT_YELLOW);
        }
    } else if (g_autarkyTier == 2) {
        // Check recovery to 24/7 Live (>= 12.35V for 5m or FLOAT)
        if (hasValidV && (v >= 12.35f || g_data.charge_state == 5)) {
            if (g_recovVoltSinceMs == 0) g_recovVoltSinceMs = now;
            if (now - g_recovVoltSinceMs >= 300000UL) {
                g_autarkyTier = 1;
                g_autarkyInBurst = false;
                g_recovVoltSinceMs = 0;
                if (!g_relay3_net_on && g_netResetUntilMs == 0) setNetRouter(true);
                Serial.printf("[Autarky 2.0 🟢] Battery recovered (%.2fV) -> 24/7 LIVE\n", v);
                if (WiFi.status() == WL_CONNECTED) {
                    char msg[220];
                    snprintf(msg, sizeof(msg),
                        "🟢 *Autarkie 2.0: 24/7 LIVE wieder aktiv!*\nAkku erholt auf `%.2f V`. 12V-Netz (R3) bleibt dauerhaft AN.", v);
                    sendTelegramMessage(msg);
                }
                setLcdActivity("A2: 24/7 ON", TFT_GREEN);
                return;
            }
        } else {
            g_recovVoltSinceMs = 0;
        }

        // Check drop to Frost Sleep (< 11.70V for 15m)
        if (g_lowVolt1170SinceMs > 0 && (now - g_lowVolt1170SinceMs >= 900000UL)) {
            g_autarkyTier = 3;
            g_autarkyInBurst = false;
            g_lowVolt1170SinceMs = 0;
            Serial.printf("[Autarky 2.0 🔴] Battery %.2fV < 11.70V for 15m -> FROST_SLEEP\n", v);
            if (WiFi.status() == WL_CONNECTED) {
                char msg[260];
                snprintf(msg, sizeof(msg),
                    "🔴 *Autarkie 2.0: FROSTSCHUTZ-SCHLAF*\n"
                    "Akku lag 15 Min. unter `11.70 V` (aktuell `%.2f V`).\n"
                    "12V-Netz (R3) wird abgeschaltet, bis Sonne wieder auf `>= 12.15 V` lädt. StamPLC loggt lokal weiter!", v);
                sendTelegramMessage(msg);
            }
            setNetRouter(false);
            setLcdActivity("A2: SLEEP", TFT_RED);
            return;
        }

        // Daytime Solar Bonus: keep Relay 3 ON continuously while sun is active
        if (solarDay) {
            if (!g_relay3_net_on && g_netResetUntilMs == 0) {
                setNetRouter(true);
                setLcdActivity("A2: SUN ON", TFT_YELLOW);
            }
            g_autarkyInBurst = true;
            g_autarkyBurstStartMs = now;
            g_autarkyCycleStartMs = now;
        } else if (g_autarkyInBurst) {
            // Active 5-minute burst (extended up to 15 min max while draining LittleFS buffer)
            uint32_t elapsedBurst = now - g_autarkyBurstStartMs;
            bool needDrain = (g_bufferedRecordCount > 0 && WiFi.status() == WL_CONNECTED);
            uint32_t maxBurst = needDrain ? 900000UL : 300000UL;
            if (elapsedBurst >= maxBurst) {
                g_autarkyInBurst = false;
                setNetRouter(false);
                Serial.printf("[Autarky 2.0 💤] Eco burst done (%lus, buf=%u). Relay 3 OFF for ~55m.\n",
                    (unsigned long)(elapsedBurst / 1000), (unsigned int)g_bufferedRecordCount);
                setLcdActivity("A2: ECO OFF", TFT_NAVY);
            }
        } else {
            // Sleeping window (60-minute total cycle)
            if (now - g_autarkyCycleStartMs >= 3600000UL || g_autarkyCycleStartMs == 0) {
                g_autarkyCycleStartMs = now;
                g_autarkyBurstStartMs = now;
                g_autarkyInBurst = true;
                setNetRouter(true);
                Serial.println("[Autarky 2.0 ⚡] Hourly Eco burst! Relay 3 (12V Net) ON for 5m.");
                setLcdActivity("A2: ECO 5m", TFT_GREEN);
            }
        }
    } else if (g_autarkyTier == 3) {
        g_autarkyInBurst = false;
        if (g_relay3_net_on && g_netResetUntilMs == 0 && !g_checkin24hActive) setNetRouter(false);

        if (hasValidV && v >= 12.15f) {
            if (g_recovVoltSinceMs == 0) g_recovVoltSinceMs = now;
            if (now - g_recovVoltSinceMs >= 300000UL) {
                g_autarkyTier = 2;
                g_recovVoltSinceMs = 0;
                g_checkin24hActive = false;
                g_checkin24hNotified = false;
                g_netOffSinceMs = 0;
                g_autarkyCycleStartMs = now;
                g_autarkyBurstStartMs = now;
                g_autarkyInBurst = true;
                setNetRouter(true);
                Serial.printf("[Autarky 2.0 🟡] Battery recovered from Frost Sleep (%.2fV) -> ECO\n", v);
                setLcdActivity("A2: ECO 5m", TFT_YELLOW);
            }
        } else {
            g_recovVoltSinceMs = 0;
        }
    }
}

void updateNetSelfHealWatchdog() {
    uint32_t now = millis();
    if (WiFi.status() == WL_CONNECTED && g_netPingMs > 0) {
        g_lastNetHealthyMs = now;
    }
    if (g_relay3_net_on && g_netResetUntilMs == 0 && g_lastNetHealthyMs > 0) {
        if ((now - g_lastNetHealthyMs >= 1200000UL) &&
            (g_lastAutoNetResetMs == 0 || (now - g_lastAutoNetResetMs >= 3600000UL))) {
            g_lastAutoNetResetMs = now;
            g_netResetCount++;
            Serial.printf("[NetWatchdog 🔄] 20m unhealthy internet! Triggering auto Relay 3 reset #%u\n",
                (unsigned int)g_netResetCount);
            triggerNetRouterReset();
        }
    }
}

WiFiClient espClient;
PubSubClient mqttClient(espClient);
WebServer server(80);

// Solar Charger States (English & German)
const char* getChargeStateName(uint8_t state) {
    switch (state) {
        case 0: return "OFF";
        case 2: return "FAULT";
        case 3: return "BULK";
        case 4: return "ABSORPTION";
        case 5: return "FLOAT";
        case 252: return "EXTERNAL CONTROL";
        default: return "UNKNOWN";
    }
}

const char* getChargeStateGerman(uint8_t state) {
    switch (state) {
        case 0: return "AUS";
        case 2: return "FEHLER";
        case 3: return "HAUPTLADUNG";
        case 4: return "NACHLADUNG";
        case 5: return "ERHALTUNGSLADUNG";
        case 252: return "EXT. STEUERUNG";
        default: return "UNBEKANNT";
    }
}

// State-Aware Battery SoC Estimation (Lead-Acid / AGM with Victron 3-stage charging compensation)
int estimateBatterySoC(float v, float chargeCurrent = 0.0f, float loadCurrent = 0.0f, uint8_t chargeState = 0) {
    if (v < 5.0f) return 0;
    if (chargeState == 5) return 100; // Float -> full
    if (chargeState == 4) { // Absorption (80% - 95%)
        float taper = constrain(chargeCurrent / 5.0f, 0.0f, 1.0f);
        return (int)constrain(round(95.0f - taper * 15.0f), 80.0f, 95.0f);
    }
    if (chargeState == 3 || chargeCurrent > 0.4f) { // Bulk (15% - 80%)
        float bulkSoC = 15.0f;
        if (v >= 14.2f) bulkSoC = 80.0f;
        else if (v >= 13.6f) bulkSoC = 70.0f + ((v - 13.6f) / 0.6f) * 10.0f;
        else if (v >= 13.0f) bulkSoC = 55.0f + ((v - 13.0f) / 0.6f) * 15.0f;
        else if (v >= 12.5f) bulkSoC = 35.0f + ((v - 12.5f) / 0.5f) * 20.0f;
        else if (v >= 12.0f) bulkSoC = 15.0f + ((v - 12.0f) / 0.5f) * 20.0f;
        else bulkSoC = constrain(((v - 11.2f) / 0.8f) * 15.0f, 5.0f, 15.0f);
        return (int)constrain(round(bulkSoC), 5.0f, 80.0f);
    }

    // Resting / discharging with load sag compensation (~0.03 Ohm)
    float vComp = v + (loadCurrent * 0.03f);
    struct OcvPoint { float v; int soc; };
    static const OcvPoint table[10] = {
        {12.75f, 100}, {12.60f, 90}, {12.50f, 80}, {12.40f, 70},
        {12.30f, 60},  {12.20f, 50}, {12.10f, 40}, {12.00f, 30},
        {11.85f, 15},  {11.60f, 0}
    };
    if (vComp >= table[0].v) return 100;
    if (vComp <= table[9].v) return 0;
    for (int i = 0; i < 9; i++) {
        if (vComp <= table[i].v && vComp >= table[i+1].v) {
            float frac = (vComp - table[i+1].v) / (table[i].v - table[i+1].v);
            return (int)round(table[i+1].soc + frac * (table[i].soc - table[i+1].soc));
        }
    }
    return 50;
}

// Decrypt Victron BLE Instant Readout payload
bool decryptVictronPayload(const uint8_t* encPayload, size_t encLen, uint16_t iv, const uint8_t* key, uint8_t* outDecrypted) {
    if (encLen < 12) return false;
    if (encPayload[0] != key[0]) return false;

    uint8_t block0[16] = {0};
    block0[0] = iv & 0xFF;
    block0[1] = (iv >> 8) & 0xFF;

    uint8_t keystream[16] = {0};
    mbedtls_aes_context aes;
    mbedtls_aes_init(&aes);
    mbedtls_aes_setkey_enc(&aes, key, 128);
    mbedtls_aes_crypt_ecb(&aes, MBEDTLS_AES_ENCRYPT, block0, keystream);
    mbedtls_aes_free(&aes);

    size_t payloadLen = encLen - 1;
    if (payloadLen > 16) payloadLen = 16;
    for (size_t i = 0; i < payloadLen; i++) {
        outDecrypted[i] = encPayload[1 + i] ^ keystream[i];
    }
    return true;
}

// BLE Callback
class VictronScanCallbacks : public NimBLEScanCallbacks {
    void onDiscovered(const NimBLEAdvertisedDevice* advertisedDevice) override {
        std::string addrStr = advertisedDevice->getAddress().toString();
        if (strcasecmp(addrStr.c_str(), TARGET_MAC) != 0) return;

        std::string mfgData = advertisedDevice->getManufacturerData();
        if (mfgData.length() < 19) return;

        const uint8_t* data = (const uint8_t*)mfgData.data();
        size_t len = mfgData.length();

        uint16_t mfgId = data[0] | (data[1] << 8);
        if (mfgId != VICTRON_MFG_ID) return;
        if (data[2] != 0x10) return;
        if (data[6] != 0x01) return;

        uint16_t iv = data[7] | (data[8] << 8);
        const uint8_t* encData = &data[9];
        size_t encLen = len - 9;

        uint8_t decrypted[16] = {0};
        if (!decryptVictronPayload(encData, encLen, iv, ENCRYPTION_KEY, decrypted)) {
            return;
        }

        uint8_t chargeState = decrypted[0];
        uint8_t chargerError = decrypted[1];

        int16_t vBattRaw = (int16_t)(decrypted[2] | (decrypted[3] << 8));
        float batteryVoltage = (vBattRaw != 0x7FFF) ? (vBattRaw / 100.0f) : 0.0f;

        int16_t iBattRaw = (int16_t)(decrypted[4] | (decrypted[5] << 8));
        float batteryCurrent = (iBattRaw != 0x7FFF) ? (iBattRaw / 10.0f) : 0.0f;

        uint16_t yieldRaw = decrypted[6] | (decrypted[7] << 8);
        uint32_t yieldTodayWh = (yieldRaw != 0xFFFF) ? (yieldRaw * 10) : 0;

        uint16_t solarPowerRaw = decrypted[8] | (decrypted[9] << 8);
        uint16_t solarPower = (solarPowerRaw != 0xFFFF) ? solarPowerRaw : 0;

        uint16_t loadRaw = (decrypted[10] | (decrypted[11] << 8)) & 0x01FF;
        float externalLoad = (loadRaw != 0x01FF) ? (loadRaw / 10.0f) : 0.0f;

        int rssi = advertisedDevice->getRSSI();

        float panelVoltage = readSolarPanelVoltage();

        portENTER_CRITICAL(&g_mux);
        g_data.solar_power = solarPower;
        g_data.battery_voltage = batteryVoltage;
        g_data.battery_current = batteryCurrent;
        g_data.yield_today_wh = yieldTodayWh;
        g_data.external_load = externalLoad;
        g_data.charge_state = chargeState;
        g_data.charger_error = chargerError;
        g_data.rssi = rssi;
        g_data.panel_voltage = panelVoltage;
        g_data.last_seen_ms = millis();
        g_data.has_data = true;
        g_newDataAvailable = true;

        if (solarPower > g_peakPowerToday) g_peakPowerToday = solarPower;
        if (batteryVoltage > 5.0f) {
            if (g_minBattToday > 50.0f || batteryVoltage < g_minBattToday) g_minBattToday = batteryVoltage;
            if (batteryVoltage > g_maxBattToday) g_maxBattToday = batteryVoltage;
        }
        portEXIT_CRITICAL(&g_mux);
        setLcdActivity("BLE RX", TFT_GREEN);

        if (panelVoltage > 1.0f) {
            Serial.printf("[☀️ BEACON] Solar: %uW (PV: %.1fV) | Batt: %.2fV, %.1fA | State: %s (%s) | Yield: %uWh | RSSI: %ddBm\n",
                solarPower, panelVoltage, batteryVoltage, batteryCurrent, getChargeStateName(chargeState), getChargeStateGerman(chargeState), yieldTodayWh, rssi);
        } else {
            Serial.printf("[☀️ BEACON] Solar: %uW | Batt: %.2fV, %.1fA | State: %s (%s) | Yield: %uWh | RSSI: %ddBm\n",
                solarPower, batteryVoltage, batteryCurrent, getChargeStateName(chargeState), getChargeStateGerman(chargeState), yieldTodayWh, rssi);
        }
    }
};

static VictronScanCallbacks scanCallbacks;

// ==================== WEB DASHBOARD (HTML in Flash) ====================
static const char INDEX_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="de">
<head>
  <meta charset="UTF-8">
  <meta name="viewport" content="width=device-width, initial-scale=1.0">
  <title>RandeSolar • Kraftwerk Studio</title>
  <link rel="preconnect" href="https://fonts.googleapis.com">
  <link rel="preconnect" href="https://fonts.gstatic.com" crossorigin>
  <link href="https://fonts.googleapis.com/css2?family=UnifrakturCook:wght@700&display=swap" rel="stylesheet">
  <style>
    :root {
      --bg: #0B0014; --panel: #16032A; --text: #FFEAF4; --muted: #E3A0C0;
      --border: #FF6BB5; --pink: #FF6BB5; --cyan: #00F5FF; --green: #39FF14; --yellow: #FFD400;
      --shadow: 0 0 15px rgba(255, 107, 181, 0.6);
      --font-main: monospace, sans-serif;
      --font-gothic: 'UnifrakturCook', serif;
    }
    body.theme-dresden-dark {
      --bg: #080808; --panel: #151515; --text: #ffffff; --muted: #aaaaaa;
      --border: #666666; --pink: #ffffff; --cyan: #dddddd; --green: #eeeeee; --yellow: #cccccc;
      --shadow: 0 0 20px rgba(255, 255, 255, 0.4), inset 0 0 10px rgba(255, 255, 255, 0.2);
    }
    body.theme-dresden {
      --bg: #d1cfc7; --panel: #e6e4df; --text: #1a1a1a; --muted: #5a574f;
      --border: #8c887e; --pink: #1a1a1a; --cyan: #4f4f4f; --green: #2b2b2b; --yellow: #616161;
      --shadow: 3px 3px 6px rgba(0, 0, 0, 0.25);
    }
    body.theme-randen {
      --bg: #F4ECD8; --panel: #FFFAF0; --text: #2C251D; --muted: #7A6A58;
      --border: #5C4B3A; --pink: #8B0000; --cyan: #3d5a80; --green: #4A6B3D; --yellow: #8A6A1F;
      --shadow: 4px 4px 0 #5C4B3A;
    }
    body.theme-tropical {
      --bg: #051a05; --panel: #0a220a; --text: #e0ffe0; --muted: #5ccc5c;
      --border: #2e8b57; --pink: #ff00ff; --cyan: #00ffcc; --green: #33ff66; --yellow: #facc15;
      --shadow: 0 0 15px rgba(255, 0, 255, 0.4);
    }
    body.theme-coconut {
      --bg: #05100A; --panel: #08180F; --text: #4DFF88; --muted: #2E9455;
      --border: #1F6B3C; --pink: #33FF66; --cyan: #7CFFA8; --green: #B8FFD0; --yellow: #FFB000;
      --shadow: 0 0 10px rgba(77, 255, 136, 0.4);
    }

    body.theme-dresden-dark h1,
    body.theme-dresden-dark h2,
    body.theme-dresden-dark .pill,
    body.theme-dresden h1,
    body.theme-dresden h2,
    body.theme-dresden .pill {
      font-family: var(--font-gothic) !important;
      letter-spacing: 1.5px;
      font-size: 1.4rem;
    }
    body.theme-dresden-dark h1 {
      font-size: 2.2rem;
      text-shadow: 0 0 20px rgba(255, 255, 255, 0.9), 0 0 35px rgba(255, 255, 255, 0.6);
      transform: none !important;
    }
    body.theme-dresden h1 {
      font-size: 2.2rem;
      transform: none !important;
      text-shadow: 1px 1px 0 rgba(255,255,255,0.7);
    }

    * { box-sizing: border-box; margin: 0; padding: 0; font-family: var(--font-main); }
    body { background-color: var(--bg); color: var(--text); padding: 18px; transition: all 0.25s; }
    .wrapper { max-width: 920px; margin: 0 auto; display: flex; flex-direction: column; gap: 16px; }
    .header { display: flex; justify-content: space-between; align-items: center; flex-wrap: wrap; gap: 12px; border-bottom: 2px dashed var(--border); padding-bottom: 12px; }
    h1 { color: var(--pink); font-size: 1.8rem; transform: skew(-2deg); }
    .controls { display: flex; gap: 8px; align-items: center; }
    select { padding: 5px 10px; background: var(--panel); color: var(--text); border: 2px solid var(--border); border-radius: 4px; font-weight: bold; cursor: pointer; }
    .grid { display: grid; grid-template-columns: repeat(auto-fit, minmax(200px, 1fr)); gap: 14px; }
    .panel { background: var(--panel); border: 2px solid var(--border); border-top: 4px solid var(--cyan); border-radius: 6px; padding: 14px; box-shadow: var(--shadow); }
    .panel h2 { color: var(--green); font-size: 0.95rem; text-transform: uppercase; border-bottom: 1px dashed var(--border); padding-bottom: 6px; margin-bottom: 8px; }
    .val { font-size: 2.7rem; font-weight: bold; line-height: 1.1; }
    .unit { font-size: 1rem; color: var(--muted); }
    .sub { display: flex; justify-content: space-between; margin-top: 10px; font-size: 0.8rem; color: var(--muted); border-top: 1px solid var(--border); padding-top: 6px; }
    .bar { height: 6px; background: rgba(0,0,0,0.3); border-radius: 3px; overflow: hidden; margin: 8px 0; border: 1px solid var(--border); }
    .bar-fill { height: 100%; background: linear-gradient(90deg, var(--cyan), var(--green)); transition: width 0.4s; }
    .pill { display: inline-block; padding: 4px 10px; border: 2px solid var(--border); border-radius: 4px; font-weight: bold; font-size: 1.1rem; }
    .footer { text-align: center; font-size: 0.75rem; color: var(--muted); margin-top: 10px; }
  </style>
</head>
<body class="theme-dresden-dark">
  <div class="wrapper">
    <div class="header">
      <div>
        <h1 id="lblTitle">RandeSolar Kraftwerk</h1>
        <small id="lblSubtitle" style="color:var(--muted)">AUTONOME PHOTOVOLTAIK-STEUERUNG</small>
      </div>
      <div class="controls">
        <label id="lblTheme">Stil:</label>
        <select id="themeSelect" onchange="applyTheme(this.value)">
          <option value="dresden-dark" selected>Kongreß Dresden (Nacht) 🇩🇪</option>
          <option value="dresden">Kongreß Dresden (Altpapier) 🇩🇪</option>
          <option value="randen">Randen</option>
          <option value="pinkograph">Pinkograph</option>
          <option value="tropical">Deep Jungle Dark</option>
          <option value="coconut">Coconut Phosphor</option>
        </select>
      </div>
    </div>

    <div class="grid">
      <div class="panel" style="border-top-color: var(--yellow)">
        <h2 id="lblPanelSolar">Solarmodul (Photovoltaik)</h2>
        <div class="val"><span id="solarPower">--</span> <span class="unit">W</span></div>
        <div class="sub"><span id="lblYield">Tagesertrag:</span><b id="yieldToday" style="color:var(--text)">-- kWh</b></div>
      </div>

      <div class="panel" style="border-top-color: var(--cyan)">
        <h2 id="lblPanelBattery">Batteriespeicher (12V)</h2>
        <div class="val"><span id="batteryVoltage">--</span> <span class="unit">V</span></div>
        <div class="bar"><div id="batteryBar" class="bar-fill" style="width: 50%"></div></div>
        <div class="sub"><span id="lblSoc">Ladezustand:</span><b id="estSoc" style="color:var(--text)">-- %</b></div>
      </div>

      <div class="panel" style="border-top-color: var(--pink)">
        <h2 id="lblPanelCurrent">Ladestrom & Fluß</h2>
        <div class="val"><span id="batteryCurrent">--</span> <span class="unit">A</span></div>
        <div class="sub"><span id="lblFlow">Leistung:</span><b id="flowWatts" style="color:var(--text)">-- W</b></div>
      </div>

      <div class="panel" style="border-top-color: var(--green)">
        <h2 id="lblPanelState">Regler-Zustand</h2>
        <div style="margin: 6px 0;"><span class="pill" id="chargeState">--</span></div>
        <div class="sub"><span id="lblLoad">Lastanschluß:</span><b id="externalLoad" style="color:var(--text)">-- A</b></div>
      </div>
    </div>

    <div class="panel" style="border-top-color: var(--yellow)">
      <h2 id="lblLedTitle">💡 Onboard Status-LED (WS2812 Farbcodes)</h2>
      <div style="display:grid; grid-template-columns: repeat(auto-fit, minmax(220px, 1fr)); gap:10px; margin-top:8px; font-size:0.8rem; line-height:1.4;">
        <div style="display:flex; align-items:center; gap:8px;">
          <span style="display:inline-block; width:12px; height:12px; min-width:12px; border-radius:50%; background:#FFD400; box-shadow:0 0 6px #FFD400;"></span>
          <span><b>Sonnengelb:</b> Solar-Erzeugung (>0W)</span>
        </div>
        <div style="display:flex; align-items:center; gap:8px;">
          <span style="display:inline-block; width:12px; height:12px; min-width:12px; border-radius:50%; background:#00E676; box-shadow:0 0 6px #00E676;"></span>
          <span><b>Smaragdgrün:</b> Erhaltungsladung (Float 100%)</span>
        </div>
        <div style="display:flex; align-items:center; gap:8px;">
          <span style="display:inline-block; width:12px; height:12px; min-width:12px; border-radius:50%; background:#00F5FF; box-shadow:0 0 6px #00F5FF;"></span>
          <span><b>Türkis:</b> Nachladung (Absorption)</span>
        </div>
        <div style="display:flex; align-items:center; gap:8px;">
          <span style="display:inline-block; width:12px; height:12px; min-width:12px; border-radius:50%; background:#B388FF; box-shadow:0 0 6px #B388FF;"></span>
          <span><b>Purpur:</b> Hauptladung (Bulk)</span>
        </div>
        <div style="display:flex; align-items:center; gap:8px;">
          <span style="display:inline-block; width:12px; height:12px; min-width:12px; border-radius:50%; background:#00838F; box-shadow:0 0 6px #00838F;"></span>
          <span><b>Dezentes Petrol:</b> Standby / Nacht (0W)</span>
        </div>
        <div style="display:flex; align-items:center; gap:8px;">
          <span style="display:inline-block; width:12px; height:12px; min-width:12px; border-radius:50%; background:#00E5FF; box-shadow:0 0 8px #00E5FF;"></span>
          <span><b>Cyan-Puls:</b> 40ms Heartbeat alle 5s (MQTT Tx)</span>
        </div>
      </div>
    </div>

    <!-- Hyper-Localized Weather & Solar Radiation (Underes Ätzisloo 189, Merishausen / Randen) -->
    <div class="panel" style="border-top-color: var(--yellow)">
      <div style="display:flex; justify-content:space-between; align-items:center; border-bottom:1px dashed var(--border); padding-bottom:6px; margin-bottom:10px; flex-wrap:wrap; gap:6px;">
        <h2 id="lblPanelWeather" style="border:none; margin:0; padding:0;">🌤️ Mikroklima & Solar-Strahlung • Underes Ätzisloo 189</h2>
        <span style="font-size:0.72rem; color:var(--muted); font-family:monospace;">47.7701°N, 8.5738°E • ~857m ü.M. (MeteoSwiss ICON)</span>
      </div>
      <div style="display:grid; grid-template-columns: repeat(auto-fit, minmax(175px, 1fr)); gap:10px; font-size:0.82rem;">
        <div style="padding:8px; border:1px solid var(--border); border-radius:4px;">
          <div style="color:var(--muted); font-size:0.72rem;">🌡️ AUSSENTEMP. (ÄTZISLOO)</div>
          <div style="font-size:1.35rem; font-weight:bold; color:var(--yellow);"><span id="wxIcon">⛅</span> <span id="wxTemp">--</span> °C</div>
          <div style="font-size:0.72rem; color:var(--muted); margin-top:2px;"><span id="wxDesc">Lade Wetter...</span> (Gef. <span id="wxApparent">--</span>°)</div>
        </div>
        <div style="padding:8px; border:1px solid var(--border); border-radius:4px;">
          <div style="color:var(--muted); font-size:0.72rem;">☀️ SONNENSTRAHLUNG (GTI)</div>
          <div style="font-size:1.35rem; font-weight:bold; color:var(--pink);"><span id="wxSolarWm2">--</span> <small style="font-size:0.75rem;">W/m²</small></div>
          <div style="font-size:0.72rem; color:var(--muted); margin-top:2px;">Direkt <span id="wxDirectWm2">--</span> • Diffus <span id="wxDiffuseWm2">--</span></div>
        </div>
        <div style="padding:8px; border:1px solid var(--border); border-radius:4px;">
          <div style="color:var(--muted); font-size:0.72rem;">🌫️ BEWÖLKUNG & HOCHNEBEL</div>
          <div style="font-size:1.35rem; font-weight:bold; color:var(--cyan);"><span id="wxCloudTotal">--</span> <small style="font-size:0.75rem;">%</small></div>
          <div style="font-size:0.72rem; color:var(--muted); margin-top:2px;">Tief <span id="wxCloudLow">--</span>% • Mitt <span id="wxCloudMid">--</span>% • Hoch <span id="wxCloudHigh">--</span>%</div>
        </div>
        <div style="padding:8px; border:1px solid var(--border); border-radius:4px;">
          <div style="color:var(--muted); font-size:0.72rem;">💨 WIND & BÖEN (RANDEN)</div>
          <div style="font-size:1.15rem; font-weight:bold; color:var(--green);"><span id="wxWindSpeed">--</span> km/h <small style="color:var(--muted); font-size:0.75rem;">(<span id="wxWindDir">--</span>)</small></div>
          <div style="font-size:0.72rem; color:var(--muted); margin-top:2px;">Böen bis <span id="wxWindGusts">--</span> km/h</div>
        </div>
        <div style="padding:8px; border:1px solid var(--border); border-radius:4px;">
          <div style="color:var(--muted); font-size:0.72rem;">💧 FEUCHTE & DRUCK</div>
          <div style="font-size:1.15rem; font-weight:bold;"><span id="wxHumidity">--</span>% <small style="color:var(--muted); font-size:0.75rem;">• <span id="wxPressure">--</span> hPa</small></div>
          <div style="font-size:0.72rem; color:var(--muted); margin-top:2px;">Taupunkt <span id="wxDewPoint">--</span>°C • Regen <span id="wxPrecip">0.0</span> mm</div>
        </div>
        <div style="padding:8px; border:1px solid var(--border); border-radius:4px;">
          <div style="color:var(--muted); font-size:0.72rem;">🌅 SONNENLAUF & PROGNOSE</div>
          <div style="font-size:1.1rem; font-weight:bold; color:var(--yellow); margin-top:2px;">☀️↑ <span id="wxSunrise">--:--</span> • 🌙↓ <span id="wxSunset">--:--</span></div>
          <div style="font-size:0.72rem; color:var(--muted); margin-top:2px;">Heute <span id="wxTempMin">--</span>°/<span id="wxTempMax">--</span>°C • ☀️ <span id="wxSunHours">--</span>h</div>
        </div>
      </div>
    </div>

    <div class="panel" style="border-top-color: var(--cyan)">
      <div style="display:flex; justify-content:space-between; align-items:center; border-bottom:1px dashed var(--border); padding-bottom:6px; margin-bottom:10px;">
        <h2 id="lblPanelNet" style="border:none; margin:0; padding:0;">🚀 5G-Mobilfunk & ESP32-S3 Netzwerk-Diagnose</h2>
        <button id="btnSpeedtest" onclick="runSpeedtest()" style="padding:4px 10px; background:var(--pink); color:var(--bg); border:none; border-radius:4px; font-weight:bold; cursor:pointer; font-size:0.78rem;">🔄 Live Sync</button>
      </div>
      <div style="display:grid; grid-template-columns: repeat(auto-fit, minmax(175px, 1fr)); gap:10px; font-size:0.82rem;">
        <div style="padding:8px; border:1px solid var(--border); border-radius:4px; background:rgba(0,0,0,0.15);">
          <div style="color:var(--muted); font-size:0.72rem;">⬇️ 5G ROUTER DOWNLOAD</div>
          <div style="font-size:1.35rem; font-weight:bold; color:var(--cyan);"><span id="cellDown">--</span> <small style="font-size:0.75rem;">Mbit/s</small></div>
          <div style="font-size:0.72rem; color:var(--muted); margin-top:2px;">TRB500 Nativer Ookla Test</div>
        </div>
        <div style="padding:8px; border:1px solid var(--border); border-radius:4px; background:rgba(0,0,0,0.15);">
          <div style="color:var(--muted); font-size:0.72rem;">⬆️ 5G ROUTER UPLOAD</div>
          <div style="font-size:1.35rem; font-weight:bold; color:var(--pink);"><span id="cellUp">--</span> <small style="font-size:0.75rem;">Mbit/s</small></div>
          <div style="font-size:0.72rem; color:var(--muted); margin-top:2px;">Snapdragon X55 WAN Uplink</div>
        </div>
        <div style="padding:8px; border:1px solid var(--border); border-radius:4px; background:rgba(0,0,0,0.15);">
          <div style="color:var(--muted); font-size:0.72rem;">📡 5G GATEWAY (TRB500)</div>
          <div style="font-size:1.25rem; font-weight:bold; color:var(--yellow);"><span id="cellRsrp">--</span> <small style="font-size:0.75rem;">dBm</small></div>
          <div style="font-size:0.72rem; color:var(--muted); margin-top:2px;">SINR <span id="cellSinr">--</span> dB • Güte <span id="cellQual">--</span>%</div>
        </div>
        <div style="padding:8px; border:1px solid var(--border); border-radius:4px; background:rgba(0,0,0,0.15);">
          <div style="color:var(--muted); font-size:0.72rem;">🏢 5G BAND & OPERATOR</div>
          <div style="font-size:1.1rem; font-weight:bold; color:var(--green);"><span id="cellOperator">--</span> <small style="font-size:0.75rem; color:var(--muted);">(<span id="cellMode">--</span>)</small></div>
          <div style="font-size:0.72rem; color:var(--muted); margin-top:2px;"><span id="cellBand">--</span> • Cell <span id="cellId">--</span></div>
        </div>
        <div style="padding:8px; border:1px solid var(--border); border-radius:4px;">
          <div style="color:var(--muted); font-size:0.72rem;">🏓 PING (INTERNET / ROUTER)</div>
          <div style="font-size:1.15rem; font-weight:bold; color:var(--green);"><span id="netPing">--</span> ms <small style="color:var(--muted); font-size:0.75rem;">/ GW <span id="gwPing">--</span> ms</small></div>
        </div>
        <div style="padding:8px; border:1px solid var(--border); border-radius:4px;">
          <div style="color:var(--muted); font-size:0.72rem;">🔍 DNS & HTTP TTFB</div>
          <div style="font-size:1.15rem; font-weight:bold; color:var(--yellow);">DNS <span id="dnsMs">--</span> ms <small style="color:var(--muted); font-size:0.75rem;">/ TTFB <span id="ttfbMs">--</span> ms</small></div>
        </div>
        <div style="padding:8px; border:1px solid var(--border); border-radius:4px;">
          <div style="color:var(--muted); font-size:0.72rem;">📶 WLAN SIGNAL & KANAL</div>
          <div style="font-size:1.15rem; font-weight:bold;"><span id="wifiRssi">--</span> dBm <small style="color:var(--muted); font-size:0.75rem;">(<span id="wifiQual">--</span>% • Ch <span id="wifiCh">--</span>)</small></div>
        </div>
        <div style="padding:8px; border:1px solid var(--border); border-radius:4px;">
          <div style="color:var(--muted); font-size:0.72rem;">🌡️ ROUTER & ESP32 CHIP</div>
          <div style="font-size:1.15rem; font-weight:bold;"><span id="chipTemp">--</span> °C <small style="color:var(--muted); font-size:0.75rem;">(Modem: <span id="cellTemp">--</span>°C)</small></div>
        </div>
      </div>
      <div class="sub" style="margin-top:10px; display:flex; flex-wrap:wrap; gap:14px;">
        <span><b>Victron BLE:</b> cb:06:61:60:5a:c2 (<span id="bleRssi">--</span> dBm)</span>
        <span><b>ESP32-IP:</b> <span id="ipAddr">--</span></span>
        <span><b>Gateway:</b> <span id="gwAddr">--</span></span>
        <span><b>RAM:</b> <span id="freeHeap">--</span> KB frei</span>
        <span><b>MQTT:</b> broker.hivemq.com</span>
        <span><b>Empfang:</b> <span id="beaconAge">--</span></span>
        <span><a id="tgBotLink" href="https://t.me/RandeSolarBot" target="_blank" style="color:var(--cyan);text-decoration:none;font-weight:bold;">✈️ Telegram Bot</a></span>
        <span><a href="/update" style="color:var(--pink);text-decoration:none;font-weight:bold;">⚡ OTA Firmware Update</a></span>
      </div>
    </div>
    <div class="footer" id="lblFooter">RandeSolar • Mechatronische Kunstwerkstatt RandeLab</div>
  </div>

  <script>
    const setT = (id, val) => { const n = document.getElementById(id); if (n && val !== undefined && val !== null) n.textContent = val; };
    const dict = {
      de: {
        title: "RandeSolar Kraftwerk",
        subtitle: "AUTONOME PHOTOVOLTAIK-STEUERUNG (MPPT 75|15)",
        theme: "Stil:",
        panelSolar: "Solarmodul (Photovoltaik)",
        yield: "Tagesertrag:",
        panelBattery: "Batteriespeicher (12V Akkumulator)",
        soc: "Ladezustand:",
        panelCurrent: "Ladestrom & Leistungsfluß",
        flow: "Leistung:",
        panelState: "Laderegler-Zustand",
        load: "Lastanschluß:",
        panelDiag: "Systemdiagnose & Funknetz",
        footer: "RandeSolar • Mechatronische Kunstwerkstatt RandeLab",
        states: { 0: "AUS", 2: "FEHLER", 3: "HAUPTLADUNG", 4: "NACHLADUNG", 5: "ERHALTUNG", 252: "EXT. STEUERUNG" }
      },
      en: {
        title: "RandeSolar ESP32",
        subtitle: "STANDALONE VIC-MPPT 75|15 ACCESS POINT",
        theme: "Theme:",
        panelSolar: "Solar Array (PV)",
        yield: "Yield Today:",
        panelBattery: "Battery Storage (12V)",
        soc: "Est. SOC:",
        panelCurrent: "Charge Flow",
        flow: "Power Flow:",
        panelState: "Controller State",
        load: "Load Port:",
        panelDiag: "Diagnostics & Network",
        footer: "RandeSolar • openBrushograph Mechatronics",
        states: { 0: "OFF", 2: "FAULT", 3: "BULK", 4: "ABSORPTION", 5: "FLOAT", 252: "EXT CONTROL" }
      }
    };

    let curLang = "de";

    function applyTheme(th) {
      document.body.className = "theme-" + th;
      localStorage.setItem("randesolar-esp-theme", th);

      curLang = (th.startsWith("dresden") || th === "randen") ? "de" : "en";
      const l = dict[curLang];

      document.getElementById("lblTitle").textContent = l.title;
      document.getElementById("lblSubtitle").textContent = l.subtitle;
      document.getElementById("lblTheme").textContent = l.theme;
      document.getElementById("lblPanelSolar").textContent = l.panelSolar;
      document.getElementById("lblYield").textContent = l.yield;
      document.getElementById("lblPanelBattery").textContent = l.panelBattery;
      document.getElementById("lblSoc").textContent = l.soc;
      document.getElementById("lblPanelCurrent").textContent = l.panelCurrent;
      document.getElementById("lblFlow").textContent = l.flow;
      document.getElementById("lblPanelState").textContent = l.panelState;
      document.getElementById("lblLoad").textContent = l.load;
      const elDiag = document.getElementById("lblPanelDiag") || document.getElementById("lblPanelNet");
      if (elDiag) elDiag.textContent = l.panelDiag;
      document.getElementById("lblFooter").textContent = l.footer;
    }

    async function runSpeedtest() {
      const btn = document.getElementById('btnSpeedtest');
      if (btn) { btn.disabled = true; btn.textContent = '⏳ Messe...'; }
      try {
        await fetch('/api/speedtest');
        await update();
      } catch (e) { console.error(e); }
      if (btn) { btn.disabled = false; btn.textContent = '🔄 Live Speedtest'; }
    }

    async function update() {
      try {
        const res = await fetch('/api/live');
        const d = await res.json();
        if (!d.has_data) return;

        setT('solarPower', d.solar_power);
        setT('yieldToday', (d.yield_today_wh / 1000).toFixed(2) + ' kWh');
        setT('batteryVoltage', d.battery_voltage.toFixed(2));

        let soc = 50;
        if (d.charge_state === 5) soc = 100;
        else if (d.charge_state === 4) soc = 88;
        else if (d.charge_state === 3 || d.battery_current > 0.4) {
          if (d.battery_voltage >= 14.2) soc = 80;
          else if (d.battery_voltage >= 13.0) soc = Math.round(55 + ((d.battery_voltage - 13.0) / 1.2) * 25);
          else soc = Math.round(Math.min(50, Math.max(10, ((d.battery_voltage - 11.8) / 1.2) * 50)));
        } else {
          soc = Math.round(Math.min(100, Math.max(0, ((d.battery_voltage - 11.6) / 1.15) * 100)));
        }
        const bBar = document.getElementById('batteryBar');
        if (bBar) bBar.style.width = soc + '%';
        const stageLabel = (d.charge_state === 5) ? 'Float' : (d.charge_state === 4) ? 'Absorp.' : (d.charge_state === 3) ? 'Bulk' : 'Ruhe';
        setT('estSoc', soc + '% (' + stageLabel + ')');

        setT('batteryCurrent', d.battery_current.toFixed(1));
        setT('flowWatts', (d.battery_voltage * d.battery_current).toFixed(1) + ' W');

        const stateMap = dict[curLang].states;
        const stStr = stateMap[d.charge_state] || d.state_str;
        setT('chargeState', stStr);

        setT('externalLoad', d.external_load.toFixed(1) + ' A');
        setT('bleRssi', d.ble_rssi);
        setT('wifiRssi', d.wifi_rssi);
        if (d.wifi_quality_pct !== undefined) setT('wifiQual', d.wifi_quality_pct);
        if (d.wifi_channel !== undefined) setT('wifiCh', d.wifi_channel);
        setT('ipAddr', d.ip);
        if (d.gateway_ip) setT('gwAddr', d.gateway_ip);
        if (d.chip_temp !== undefined) setT('chipTemp', d.chip_temp.toFixed(1));
        if (d.free_heap_kb !== undefined) setT('freeHeap', d.free_heap_kb);

        const downSpeed = (d.cell_down_mbps !== undefined && d.cell_down_mbps > 0) ? d.cell_down_mbps : d.net_mbps;
        const upSpeed = (d.cell_up_mbps !== undefined && d.cell_up_mbps > 0) ? d.cell_up_mbps : d.net_up_mbps;
        if (downSpeed !== undefined && downSpeed > 0) {
          setT('cellDown', downSpeed.toFixed(2));
          setT('netDown', downSpeed.toFixed(2));
        }
        if (upSpeed !== undefined && upSpeed > 0) {
          setT('cellUp', upSpeed.toFixed(2));
          setT('netUp', upSpeed.toFixed(2));
        }

        if (d.net_ping_ms !== undefined) setT('netPing', d.net_ping_ms);
        if (d.gw_ping_ms !== undefined) setT('gwPing', d.gw_ping_ms);
        if (d.dns_ms !== undefined) setT('dnsMs', d.dns_ms);
        if (d.ttfb_ms !== undefined) setT('ttfbMs', d.ttfb_ms);

        if (d.cell_has_data) {
          setT('cellRsrp', d.cell_rsrp);
          setT('cellSinr', d.cell_sinr);
          setT('cellBand', d.cell_band);
          setT('cellQual', d.cell_qual);
          setT('cellOperator', d.cell_operator);
          setT('cellMode', d.cell_mode);
          setT('cellId', d.cell_id);
          if (d.cell_temp !== undefined) setT('cellTemp', d.cell_temp.toFixed(1));
        }
        setT('beaconAge', d.age_sec + (curLang === 'de' ? ' Sek.' : 's ago'));
      } catch (e) {
        console.error('Update error:', e);
      }
    }

    const savedTheme = localStorage.getItem("randesolar-esp-theme") || "pinkograph";
    document.getElementById("themeSelect").value = savedTheme;
    applyTheme(savedTheme);

    const WMO_MAP = {
      0: { de: "Wolkenlos", en: "Clear sky", icon: "☀️" },
      1: { de: "Überwiegend heiter", en: "Mainly clear", icon: "🌤️" },
      2: { de: "Teilweise bewölkt", en: "Partly cloudy", icon: "⛅" },
      3: { de: "Bedeckt", en: "Overcast", icon: "☁️" },
      45: { de: "Nebel", en: "Fog", icon: "🌫️" },
      48: { de: "Reifnebel / Hochnebel", en: "Depositing rime fog", icon: "🌫️" },
      51: { de: "Leichter Nieselregen", en: "Light drizzle", icon: "🌦️" },
      61: { de: "Leichter Regen", en: "Slight rain", icon: "🌦️" },
      63: { de: "Mässiger Regen", en: "Moderate rain", icon: "🌧️" },
      65: { de: "Starker Regen", en: "Heavy rain", icon: "🌧️" },
      71: { de: "Schneefall", en: "Snow", icon: "🌨️" },
      80: { de: "Regenschauer", en: "Rain showers", icon: "🌦️" },
      95: { de: "Gewitter", en: "Thunderstorm", icon: "⛈️" }
    };

    function getWindDir(deg) {
      if (deg === undefined) return "--";
      const s = ["N","NNO","NO","ONO","O","OSO","SO","SSO","S","SSW","SW","WSW","W","WNW","NW","NNW"];
      return s[Math.round(deg / 22.5) % 16];
    }

    async function fetchWeather() {
      try {
        const url = 'https://api.open-meteo.com/v1/forecast?latitude=47.7701&longitude=8.5738&elevation=857&current=temperature_2m,relative_humidity_2m,apparent_temperature,precipitation,weather_code,cloud_cover,cloud_cover_low,cloud_cover_mid,cloud_cover_high,surface_pressure,wind_speed_10m,wind_direction_10m,wind_gusts_10m,shortwave_radiation,direct_normal_irradiance,diffuse_radiation,global_tilted_irradiance&daily=temperature_2m_max,temperature_2m_min,sunrise,sunset,sunshine_duration&timezone=Europe%2FZurich&tilt=35';
        const res = await fetch(url);
        if (!res.ok) return;
        const d = await res.json();
        const cur = d.current;
        const daily = d.daily;
        if (!cur) return;

        const wmo = WMO_MAP[cur.weather_code] || { de: "Unbestimmt", en: "Unknown", icon: "🌤️" };
        const setT = (id, val) => { const n = document.getElementById(id); if (n) n.textContent = val; };

        setT('wxIcon', wmo.icon);
        setT('wxTemp', cur.temperature_2m !== undefined ? cur.temperature_2m.toFixed(1) : '--');
        setT('wxDesc', curLang === 'de' ? wmo.de : wmo.en);
        setT('wxApparent', cur.apparent_temperature !== undefined ? cur.apparent_temperature.toFixed(1) : '--');

        const gti = cur.global_tilted_irradiance !== undefined ? Math.round(cur.global_tilted_irradiance) : Math.round(cur.shortwave_radiation || 0);
        setT('wxSolarWm2', gti);
        setT('wxDirectWm2', cur.direct_normal_irradiance !== undefined ? Math.round(cur.direct_normal_irradiance) : '--');
        setT('wxDiffuseWm2', cur.diffuse_radiation !== undefined ? Math.round(cur.diffuse_radiation) : '--');

        setT('wxCloudTotal', cur.cloud_cover !== undefined ? cur.cloud_cover : '--');
        setT('wxCloudLow', cur.cloud_cover_low !== undefined ? cur.cloud_cover_low : '--');
        setT('wxCloudMid', cur.cloud_cover_mid !== undefined ? cur.cloud_cover_mid : '--');
        setT('wxCloudHigh', cur.cloud_cover_high !== undefined ? cur.cloud_cover_high : '--');

        setT('wxWindSpeed', cur.wind_speed_10m !== undefined ? Math.round(cur.wind_speed_10m) : '--');
        setT('wxWindDir', getWindDir(cur.wind_direction_10m));
        setT('wxWindGusts', cur.wind_gusts_10m !== undefined ? Math.round(cur.wind_gusts_10m) : '--');

        setT('wxHumidity', cur.relative_humidity_2m !== undefined ? cur.relative_humidity_2m : '--');
        setT('wxPressure', cur.surface_pressure !== undefined ? Math.round(cur.surface_pressure) : '--');
        setT('wxPrecip', cur.precipitation !== undefined ? cur.precipitation.toFixed(1) : '0.0');

        if (cur.temperature_2m !== undefined && cur.relative_humidity_2m !== undefined) {
          const a = 17.27, b = 237.7;
          const alpha = ((a * cur.temperature_2m) / (b + cur.temperature_2m)) + Math.log(cur.relative_humidity_2m / 100.0);
          setT('wxDewPoint', ((b * alpha) / (a - alpha)).toFixed(1));
        }

        if (daily) {
          if (daily.sunrise && daily.sunrise[0]) setT('wxSunrise', daily.sunrise[0].substring(11, 16));
          if (daily.sunset && daily.sunset[0]) setT('wxSunset', daily.sunset[0].substring(11, 16));
          if (daily.temperature_2m_min && daily.temperature_2m_min[0] !== undefined) setT('wxTempMin', Math.round(daily.temperature_2m_min[0]));
          if (daily.temperature_2m_max && daily.temperature_2m_max[0] !== undefined) setT('wxTempMax', Math.round(daily.temperature_2m_max[0]));
          if (daily.sunshine_duration && daily.sunshine_duration[0] !== undefined) setT('wxSunHours', (daily.sunshine_duration[0] / 3600).toFixed(1));
        }
      } catch (e) {
        console.warn('Weather fetch:', e);
      }
    }

    fetchWeather();
    setInterval(fetchWeather, 120000);

    fetch('https://api.telegram.org/bot8600149990:AAGGHL_USsmi_PfzPFBDIvoFgQx-rmvXIkc/getMe')
      .then(r => r.json())
      .then(j => {
        if (j.ok && j.result && j.result.username) {
          const el = document.getElementById('tgBotLink');
          if (el) { el.href = 'https://t.me/' + j.result.username; el.textContent = '✈️ @' + j.result.username; }
        }
      }).catch(() => {});

    setInterval(update, 2000);
    update();
  </script>
</body>
</html>
)rawliteral";

// ==================== WEB OTA UPDATE PAGE ====================
static const char OTA_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="de">
<head>
  <meta charset="UTF-8">
  <meta name="viewport" content="width=device-width, initial-scale=1.0">
  <title>RandeSolar • OTA Firmware Update</title>
  <style>
    body { background: #0B0014; color: #FFEAF4; font-family: monospace, sans-serif; display: flex; justify-content: center; align-items: center; min-height: 90vh; margin: 0; padding: 18px; }
    .card { background: #16032A; border: 2px solid #FF6BB5; border-top: 4px solid #00F5FF; border-radius: 6px; padding: 24px; max-width: 460px; width: 100%; box-shadow: 0 0 15px rgba(255, 107, 181, 0.5); }
    h1 { color: #FF6BB5; font-size: 1.4rem; margin: 0 0 8px 0; }
    p { color: #E3A0C0; font-size: 0.85rem; margin: 0 0 18px 0; line-height: 1.4; }
    input[type=file] { width: 100%; padding: 10px; background: #0B0014; color: #FFEAF4; border: 1px dashed #FF6BB5; border-radius: 4px; margin-bottom: 14px; cursor: pointer; }
    button { width: 100%; padding: 10px; background: #FF6BB5; color: #0B0014; border: none; border-radius: 4px; font-weight: bold; font-size: 1rem; cursor: pointer; }
    button:disabled { opacity: 0.5; cursor: not-allowed; }
    .bar { height: 10px; background: #0B0014; border: 1px solid #FF6BB5; border-radius: 4px; overflow: hidden; margin-top: 14px; display: none; }
    .fill { height: 100%; width: 0%; background: linear-gradient(90deg, #00F5FF, #39FF14); transition: width 0.2s; }
    #status { margin-top: 10px; font-size: 0.85rem; color: #00F5FF; text-align: center; }
    .back { display: inline-block; margin-top: 16px; color: #E3A0C0; font-size: 0.8rem; text-decoration: none; }
  </style>
</head>
<body>
  <div class="card">
    <h1>⚡ RandeSolar OTA Update</h1>
    <p>Wähle eine kompilierte <code>firmware.bin</code> Datei aus (<code>.pio/build/esp32-s3-devkitc-1/firmware.bin</code>), um den ESP32-S3 drahtlos zu aktualisieren.</p>
    <form id="otaForm">
      <input type="file" id="fileInput" name="update" accept=".bin" required>
      <button type="submit" id="btnUpload">Firmware flashen</button>
    </form>
    <div class="bar" id="progBar"><div class="fill" id="progFill"></div></div>
    <div id="status"></div>
    <a class="back" href="/">← Zurück zum Dashboard</a>
  </div>
  <script>
    const form = document.getElementById('otaForm');
    form.onsubmit = function(e) {
      e.preventDefault();
      const file = document.getElementById('fileInput').files[0];
      if (!file) return;
      const btn = document.getElementById('btnUpload');
      const bar = document.getElementById('progBar');
      const fill = document.getElementById('progFill');
      const status = document.getElementById('status');
      btn.disabled = true;
      bar.style.display = 'block';
      status.textContent = 'Übertrage Firmware...';

      const xhr = new XMLHttpRequest();
      xhr.open('POST', '/update', true);
      xhr.upload.onprogress = function(ev) {
        if (ev.lengthComputable) {
          const pct = Math.round((ev.loaded / ev.total) * 100);
          fill.style.width = pct + '%';
          status.textContent = 'Upload: ' + pct + '% (' + Math.round(ev.loaded / 1024) + ' KB)';
        }
      };
      xhr.onload = function() {
        if (xhr.status === 200) {
          fill.style.width = '100%';
          status.style.color = '#39FF14';
          status.textContent = '✅ Update erfolgreich! ESP32-S3 startet neu...';
          setTimeout(() => { location.href = '/'; }, 6000);
        } else {
          status.style.color = '#FF3860';
          status.textContent = '❌ Fehler: ' + xhr.responseText;
          btn.disabled = false;
        }
      };
      xhr.onerror = function() {
        status.style.color = '#FF3860';
        status.textContent = '❌ Verbindungsfehler beim Upload.';
        btn.disabled = false;
      };
      const data = new FormData();
      data.append('update', file);
      xhr.send(data);
    };
  </script>
</body>
</html>
)rawliteral";

// ==================== REST API HANDLERS ====================
void handleRoot() {
    server.send(200, "text/html", INDEX_HTML);
}

void handleOtaPage() {
    server.send(200, "text/html", OTA_HTML);
}

void drawOtaLcdScreen(const char* title, uint8_t pct) {
    auto& dsp = getDisplayTarget();
    dsp.startWrite();
    if (pct == 0) {
        dsp.fillScreen(TFT_BLACK);
        dsp.setTextColor(TFT_MAGENTA, TFT_BLACK);
        dsp.setTextSize(2);
        dsp.setCursor(10, 16);
        dsp.print(title);
        dsp.setTextColor(TFT_WHITE, TFT_BLACK);
        dsp.setTextSize(1);
        dsp.setCursor(10, 44);
        dsp.print("Receiving firmware wirelessly...");
        dsp.drawRect(10, 68, 220, 22, TFT_WHITE);
    }
    int barW = (pct * 216) / 100;
    dsp.fillRect(12, 70, barW, 18, TFT_CYAN);
    dsp.setTextColor(TFT_YELLOW, TFT_BLACK);
    dsp.setTextSize(2);
    dsp.setCursor(100, 102);
    dsp.printf("%u%%", pct);
    dsp.endWrite();
    if (g_canvas_ready) {
        g_canvas.pushSprite(0, 0);
    }
}

void handleOtaUploadDone() {
    server.sendHeader("Connection", "close");
    if (Update.hasError()) {
        server.send(500, "text/plain", Update.errorString());
    } else {
        server.send(200, "text/plain", "OK");
        delay(400);
        ESP.restart();
    }
}

void handleOtaUploadChunk() {
    HTTPUpload& upload = server.upload();
    if (upload.status == UPLOAD_FILE_START) {
        Serial.printf("[WebOTA] Update Start: %s\n", upload.filename.c_str());
        NimBLEDevice::getScan()->stop();
        setPixel(25, 0, 25); // Magenta during OTA
        drawOtaLcdScreen("WEB BROWSER OTA", 0);
        if (!Update.begin(UPDATE_SIZE_UNKNOWN)) {
            Update.printError(Serial);
        }
    } else if (upload.status == UPLOAD_FILE_WRITE) {
        if (Update.write(upload.buf, upload.currentSize) != upload.currentSize) {
            Update.printError(Serial);
        }
    } else if (upload.status == UPLOAD_FILE_END) {
        if (Update.end(true)) {
            Serial.printf("[WebOTA] Update Success: %u bytes. Rebooting...\n", upload.totalSize);
            setPixel(0, 40, 10);
            auto& dsp = M5StamPLC.Display();
            dsp.fillScreen(TFT_BLACK);
            dsp.setTextColor(TFT_GREEN, TFT_BLACK);
            dsp.setTextSize(2);
            dsp.setCursor(10, 40);
            dsp.print("OTA SUCCESS!");
            dsp.setTextSize(1);
            dsp.setCursor(10, 70);
            dsp.print("Rebooting new firmware...");
            M5StamPLC.tone(1800, 100); delay(120);
            M5StamPLC.tone(2400, 150);
        } else {
            Update.printError(Serial);
            setPixel(40, 0, 0);
            NimBLEDevice::getScan()->start(0, false);
        }
    }
}

void setupOTA() {
    ArduinoOTA.setHostname(MDNS_HOST);

    ArduinoOTA.onStart([]() {
        if (g_wdtActive) { esp_task_wdt_delete(NULL); g_wdtActive = false; }
        NimBLEDevice::getScan()->stop();
        setPixel(25, 0, 25); // Magenta indicator for OTA start
        drawOtaLcdScreen("ARDUINO OTA", 0);
        Serial.println("\n[ArduinoOTA] Starting wireless update...");
    });
    ArduinoOTA.onEnd([]() {
        setPixel(0, 40, 10); // Green on finish
        auto& dsp = M5StamPLC.Display();
        dsp.fillScreen(TFT_BLACK);
        dsp.setTextColor(TFT_GREEN, TFT_BLACK);
        dsp.setTextSize(2);
        dsp.setCursor(10, 40);
        dsp.print("OTA SUCCESS!");
        dsp.setTextSize(1);
        dsp.setCursor(10, 70);
        dsp.print("Rebooting new firmware...");
        M5StamPLC.tone(1800, 100); delay(120);
        M5StamPLC.tone(2400, 150);
        Serial.println("\n[ArduinoOTA] Update complete! Rebooting...");
    });
    ArduinoOTA.onProgress([](unsigned int progress, unsigned int total) {
        uint8_t pct = (progress * 100) / (total ? total : 1);
        setPixel(20, 0, (uint8_t)map(pct, 0, 100, 5, 45));
        drawOtaLcdScreen("ARDUINO OTA", pct);
        Serial.printf("[ArduinoOTA] Progress: %u%%\r", pct);
    });
    ArduinoOTA.onError([](ota_error_t error) {
        if (!g_wdtActive) { esp_task_wdt_add(NULL); g_wdtActive = true; }
        setPixel(40, 0, 0);
        auto& dsp = M5StamPLC.Display();
        dsp.fillScreen(TFT_BLACK);
        dsp.setTextColor(TFT_RED, TFT_BLACK);
        dsp.setTextSize(2);
        dsp.setCursor(10, 40);
        dsp.print("OTA FAILED!");
        Serial.printf("\n[ArduinoOTA] Error[%u]\n", error);
        NimBLEDevice::getScan()->start(0, false);
    });

    ArduinoOTA.begin();
    Serial.printf("[OTA] Ready at %s.local:3232 and http://%s.local/update\n", MDNS_HOST, MDNS_HOST);
}

void handleRelayApi() {
    if (server.hasArg("r") && server.hasArg("state")) {
        int r = server.arg("r").toInt();
        String s = server.arg("state");
        bool state = (s.toInt() == 1 || s == "true" || s == "on");
        if (s == "toggle") {
            if (r == 1) state = !g_relay1_inverter;
            else if (r == 2) state = !g_led_strip_on;
            else if (r == 3) state = !g_relay3_net_on;
        }
        if (r == 3 && !state) {
            server.send(403, "application/json", "{\"status\":\"blocked\",\"action\":\"net\",\"reason\":\"remote_off_disabled\",\"relay3_net\":true}");
            return;
        }
        if (r == 1) setPlcRelay(0, state);
        else if (r == 2) setLedStrip(state);
        else if (r == 3) {
            g_checkin24hActive = false;
            g_checkin24hNotified = false;
            g_netOffSinceMs = 0;
            setNetRouter(true);
        }
        char resp[200];
        snprintf(resp, sizeof(resp), "{\"status\":\"ok\",\"relay\":%d,\"state\":%s,\"inverter\":%s,\"led_strip\":%s,\"relay3_net\":%s}",
                 r, state ? "true" : "false", g_relay1_inverter ? "true" : "false",
                 g_led_strip_on ? "true" : "false", g_relay3_net_on ? "true" : "false");
        server.send(200, "application/json", resp);
    } else if (server.hasArg("net")) {
        String s = server.arg("net");
        if (s == "reset") {
            triggerNetRouterReset();
            server.send(200, "application/json", "{\"status\":\"ok\",\"action\":\"net_reset\",\"relay3_net\":false}");
        } else {
            bool state = (s == "1" || s == "true" || s == "on");
            if (s == "toggle") state = !g_relay3_net_on;
            if (!state) {
                server.send(403, "application/json", "{\"status\":\"blocked\",\"action\":\"net\",\"reason\":\"remote_off_disabled\",\"relay3_net\":true}");
                return;
            }
            g_checkin24hActive = false;
            g_checkin24hNotified = false;
            g_netOffSinceMs = 0;
            setNetRouter(true);
            char resp[160];
            snprintf(resp, sizeof(resp), "{\"status\":\"ok\",\"action\":\"net\",\"relay3_net\":%s}",
                     g_relay3_net_on ? "true" : "false");
            server.send(200, "application/json", resp);
        }
    } else if (server.hasArg("strip")) {
        String s = server.arg("strip");
        bool state = (s == "1" || s == "true" || s == "on");
        if (s == "toggle") state = !g_led_strip_on;
        setLedStrip(state);
        char resp[160];
        snprintf(resp, sizeof(resp), "{\"status\":\"ok\",\"action\":\"strip\",\"led_strip\":%s}",
                 g_led_strip_on ? "true" : "false");
        server.send(200, "application/json", resp);
    } else if (server.hasArg("pulse")) {
        int count = server.arg("pulse").toInt();
        triggerStripPulse(count > 0 ? count : 3);
        server.send(200, "application/json", "{\"status\":\"ok\",\"action\":\"pulse\"}");
    } else if (server.hasArg("autarky")) {
        String s = server.arg("autarky");
        g_autarkyMode = (s == "1" || s == "true" || s == "on");
        saveAutarkyPref(g_autarkyMode);
        g_lowVolt1200SinceMs = 0;
        g_lowVolt1170SinceMs = 0;
        g_recovVoltSinceMs = 0;
        g_checkin24hActive = false;
        g_checkin24hNotified = false;
        g_netOffSinceMs = 0;
        g_autarkyInBurst = false;
        if (g_autarkyMode) {
            g_autarkyTier = 1;
            g_autarkyCycleStartMs = millis();
            g_autarkyBurstStartMs = millis();
            g_lastLocalButtonMs = 0;
            if (g_relay1_inverter) setPlcRelay(0, false);
            if (!g_relay3_net_on && g_netResetUntilMs == 0) setNetRouter(true);
        } else {
            g_autarkyTier = 0;
            if (!g_relay3_net_on && g_netResetUntilMs == 0) setNetRouter(true);
        }
        char resp[260];
        snprintf(resp, sizeof(resp),
            "{\"status\":\"ok\",\"action\":\"autarky\",\"autarky_mode\":%s,\"autarky_tier\":%u,\"autarky_tier_str\":\"%s\",\"relay3_net\":%s,\"inverter\":%s}",
            g_autarkyMode ? "true" : "false", (unsigned int)g_autarkyTier, getAutarkyTierStr(),
            g_relay3_net_on ? "true" : "false", g_relay1_inverter ? "true" : "false");
        server.send(200, "application/json", resp);
    } else {
        char resp[320];
        snprintf(resp, sizeof(resp),
            "{\"relay1_inverter\":%s,\"relay2_coil\":%s,\"led_strip\":%s,\"relay3_net\":%s,\"autarky_mode\":%s,\"autarky_burst\":%s,\"autarky_tier\":%u,\"autarky_tier_str\":\"%s\",\"net_resets\":%u}",
            g_relay1_inverter ? "true" : "false", g_relay2_aux ? "true" : "false", g_led_strip_on ? "true" : "false",
            g_relay3_net_on ? "true" : "false", g_autarkyMode ? "true" : "false", g_autarkyInBurst ? "true" : "false",
            (unsigned int)g_autarkyTier, getAutarkyTierStr(), (unsigned int)g_netResetCount);
        server.send(200, "application/json", resp);
    }
}

void drawLcdHeader(const char* title, const char* pageStr) {
    auto& dsp = getDisplayTarget();
    dsp.fillScreen(TFT_BLACK);
    dsp.setTextColor(TFT_CYAN, TFT_BLACK);
    dsp.setTextSize(1);
    dsp.setCursor(4, 4);
    dsp.printf("%s %s", title, pageStr);

    // Live Activity Tag in Top Right (x=136..238)
    if (millis() - g_lastActivityMs < 3000) {
        dsp.fillRect(136, 2, 100, 14, g_lastActivityColor);
        dsp.setTextColor(TFT_BLACK, g_lastActivityColor);
        dsp.setTextSize(1);
        dsp.setCursor(140, 5);
        dsp.printf(" %s", g_lastActivity.c_str());
    } else if (g_checkin24hActive) {
        dsp.fillRect(136, 2, 100, 14, TFT_DARKGREEN);
        dsp.setTextColor(TFT_CYAN, TFT_DARKGREEN);
        dsp.setTextSize(1);
        dsp.setCursor(142, 5);
        dsp.print("24H CHECKIN");
    } else {
        if (g_autarkyMode) {
            uint32_t now = millis();
            if (g_autarkyTier == 1) {
                dsp.fillRect(136, 2, 100, 14, TFT_DARKGREEN);
                dsp.setTextColor(TFT_WHITE, TFT_DARKGREEN);
                dsp.setCursor(142, 5);
                dsp.print("A2: 24/7 LIVE");
            } else if (g_autarkyTier == 2 && isSolarDayActive()) {
                dsp.fillRect(136, 2, 100, 14, TFT_DARKGREEN);
                dsp.setTextColor(TFT_YELLOW, TFT_DARKGREEN);
                dsp.setCursor(142, 5);
                dsp.print("A2: ECO+SUN");
            } else if (g_autarkyTier == 2 && g_autarkyInBurst) {
                dsp.fillRect(136, 2, 100, 14, TFT_NAVY);
                dsp.setTextColor(TFT_GREEN, TFT_NAVY);
                dsp.setCursor(140, 5);
                uint32_t el = now - g_autarkyBurstStartMs;
                uint32_t rem = (el < 300000UL) ? (300000UL - el) / 1000 : 0;
                dsp.printf("A2:ECO %us", (unsigned int)rem);
            } else if (g_autarkyTier == 2) {
                dsp.fillRect(136, 2, 100, 14, TFT_NAVY);
                dsp.setTextColor(TFT_CYAN, TFT_NAVY);
                dsp.setCursor(140, 5);
                uint32_t el = now - g_autarkyCycleStartMs;
                uint32_t remMin = (el < 3600000UL) ? (3600000UL - el) / 60000UL + 1 : 0;
                dsp.printf("A2:ECO %um", (unsigned int)remMin);
            } else {
                dsp.fillRect(136, 2, 100, 14, TFT_MAROON);
                dsp.setTextColor(TFT_WHITE, TFT_MAROON);
                dsp.setCursor(142, 5);
                dsp.print("A2: FROST SLP");
            }
        } else if (g_relay1_inverter) {
            dsp.fillRect(146, 2, 90, 14, TFT_DARKGREEN);
            dsp.setTextColor(TFT_WHITE, TFT_DARKGREEN);
            dsp.setCursor(150, 5);
            dsp.print("INV 230V: ON ");
        } else {
            dsp.fillRect(146, 2, 90, 14, g_relay3_net_on ? TFT_NAVY : TFT_MAROON);
            dsp.setTextColor(g_relay3_net_on ? TFT_CYAN : TFT_WHITE, g_relay3_net_on ? TFT_NAVY : TFT_MAROON);
            dsp.setCursor(150, 5);
            dsp.print(g_relay3_net_on ? "12V NET: ON  " : "12V NET: OFF ");
        }
    }
    dsp.drawFastHLine(0, 18, 240, TFT_DARKGREY);
}

void drawNeonCoconutLogo(int cx, int cy, float battVolts, float battCurrent, float extLoad, uint8_t chargeState) {
    auto& dsp = getDisplayTarget();

    // 1. Outside Pinion Wheel: Shows Battery Charge % (0..100%) in Hackteria Neon Pink!
    // Active teeth radiate with thick neon glow + white-hot core.
    // Inactive teeth glow with a soft dusky pink tube (pleasant neon contrast, not black).
    int soc = estimateBatterySoC(battVolts, battCurrent, extLoad, chargeState);
    int activeTeeth = 0;
    if (chargeState == 5 || soc >= 97) {
        activeTeeth = 7; // Full circle
    } else if (soc >= 85) {
        activeTeeth = 6;
    } else if (soc >= 70) {
        activeTeeth = 5;
    } else if (soc >= 55) {
        activeTeeth = 4; // Half-way mark (teeth up to 12 o'clock center)
    } else if (soc >= 40) {
        activeTeeth = 3;
    } else if (soc >= 25) {
        activeTeeth = 2;
    } else if (soc >= 10) {
        activeTeeth = 1;
    } else {
        activeTeeth = 0; // Critical low (<10%)
    }

    // Bright Neon Pink (powered glowing neon tube)
    uint16_t brightGlow  = dsp.color565(160, 0, 80);
    uint16_t brightCore  = dsp.color565(255, 30, 150);
    uint16_t brightHot   = dsp.color565(255, 230, 245);

    // Dim Soft Dusky Pink (inactive teeth - visible neon pink, not harsh dark charcoal)
    uint16_t dimGlow     = dsp.color565(70, 10, 38);
    uint16_t dimCore     = dsp.color565(180, 45, 105);

    // OSHW Pinion Wheel: 7 Teeth, bottom open throat (curving inward into coconut)
    const float R_OUT = 47.0f;
    const float R_IN  = 36.0f;
    const float teethDeg[7] = { 135.0f, 180.0f, 225.0f, 270.0f, 315.0f, 360.0f, 405.0f };

    // Throat bottom-left (starts at cx - 14, cy + 38 to cx - 22, cy + 30)
    bool throatL_bright = (activeTeeth > 0);
    if (throatL_bright) {
        dsp.drawLine(cx - 15, cy + 38, cx - 23, cy + 30, brightGlow);
        dsp.drawLine(cx - 13, cy + 38, cx - 21, cy + 30, brightGlow);
        dsp.drawLine(cx - 14, cy + 37, cx - 22, cy + 29, brightGlow);
        dsp.drawLine(cx - 14, cy + 39, cx - 22, cy + 31, brightGlow);
        dsp.drawLine(cx - 14, cy + 38, cx - 22, cy + 30, brightCore);
        dsp.drawLine(cx - 14, cy + 38, cx - 22, cy + 30, brightHot);
    } else {
        dsp.drawLine(cx - 15, cy + 38, cx - 23, cy + 30, dimGlow);
        dsp.drawLine(cx - 14, cy + 38, cx - 22, cy + 30, dimCore);
    }

    int16_t prevX = cx - 22;
    int16_t prevY = cy + 30;

    for (int i = 0; i < 7; i++) {
        float tRad = teethDeg[i] * DEG_TO_RAD;
        float hw = 9.0f * DEG_TO_RAD;
        float rw = 14.0f * DEG_TO_RAD;

        int16_t pValley1_X = cx + (int16_t)(R_IN  * cosf(tRad - rw));
        int16_t pValley1_Y = cy + (int16_t)(R_IN  * sinf(tRad - rw));
        int16_t pCrest1_X  = cx + (int16_t)(R_OUT * cosf(tRad - hw));
        int16_t pCrest1_Y  = cy + (int16_t)(R_OUT * sinf(tRad - hw));
        int16_t pCrest2_X  = cx + (int16_t)(R_OUT * cosf(tRad + hw));
        int16_t pCrest2_Y  = cy + (int16_t)(R_OUT * sinf(tRad + hw));
        int16_t pValley2_X = cx + (int16_t)(R_IN  * cosf(tRad + rw));
        int16_t pValley2_Y = cy + (int16_t)(R_IN  * sinf(tRad + rw));

        bool isBright = (i < activeTeeth);

        int16_t segX[5] = { prevX, pValley1_X, pCrest1_X, pCrest2_X, pValley2_X };
        int16_t segY[5] = { prevY, pValley1_Y, pCrest1_Y, pCrest2_Y, pValley2_Y };

        for (int s = 0; s < 4; s++) {
            int x0 = segX[s],   y0 = segY[s];
            int x1 = segX[s+1], y1 = segY[s+1];
            if (isBright) {
                // Outer halo glow
                dsp.drawLine(x0 - 1, y0, x1 - 1, y1, brightGlow);
                dsp.drawLine(x0 + 1, y0, x1 + 1, y1, brightGlow);
                dsp.drawLine(x0, y0 - 1, x1, y1 - 1, brightGlow);
                dsp.drawLine(x0, y0 + 1, x1, y1 + 1, brightGlow);
                // Core tube
                dsp.drawLine(x0, y0, x1, y1, brightCore);
                // White-hot center highlight
                dsp.drawLine(x0, y0, x1, y1, brightHot);
            } else {
                // Soft dusky pink tube (clearly pink, pleasant soft glow)
                dsp.drawLine(x0 - 1, y0, x1 - 1, y1, dimGlow);
                dsp.drawLine(x0, y0, x1, y1, dimCore);
            }
        }
        prevX = pValley2_X;
        prevY = pValley2_Y;
    }

    // Throat bottom-right (curves back inward to meet coconut)
    bool throatR_bright = (activeTeeth >= 7);
    if (throatR_bright) {
        dsp.drawLine(prevX - 1, prevY, cx + 21, cy + 30, brightGlow);
        dsp.drawLine(prevX + 1, prevY, cx + 23, cy + 30, brightGlow);
        dsp.drawLine(prevX, prevY, cx + 22, cy + 30, brightCore);
        dsp.drawLine(prevX, prevY, cx + 22, cy + 30, brightHot);

        dsp.drawLine(cx + 21, cy + 30, cx + 13, cy + 38, brightGlow);
        dsp.drawLine(cx + 23, cy + 30, cx + 15, cy + 38, brightGlow);
        dsp.drawLine(cx + 22, cy + 30, cx + 14, cy + 38, brightCore);
        dsp.drawLine(cx + 22, cy + 30, cx + 14, cy + 38, brightHot);
    } else {
        dsp.drawLine(prevX, prevY, cx + 22, cy + 30, dimGlow);
        dsp.drawLine(prevX, prevY, cx + 22, cy + 30, dimCore);
        dsp.drawLine(cx + 22, cy + 30, cx + 14, cy + 38, dimGlow);
        dsp.drawLine(cx + 22, cy + 30, cx + 14, cy + 38, dimCore);
    }

    // 2. Inside Coconut Color = Charge State
    // Bulk: Bright Neon Green -> Absorption: Bright Gold -> Float: Bright Cyan
    uint16_t cocoGlow, cocoCore, cocoHot;
    switch (chargeState) {
        case 3: // BULK (Maximum solar power harvest) -> Blazing Neon Spring Green!
            cocoGlow = dsp.color565(0, 150, 40);
            cocoCore = dsp.color565(57, 255, 20);   // Blazing Neon Spring Green
            cocoHot  = dsp.color565(220, 255, 210); // White-hot neon tube core
            break;
        case 4: // ABSORPTION (Topping off near 14.4V) -> Blazing Neon Gold!
            cocoGlow = dsp.color565(160, 110, 0);
            cocoCore = dsp.color565(255, 220, 0);   // Blazing Neon Gold
            cocoHot  = dsp.color565(255, 255, 200); // White-hot neon tube core
            break;
        case 5: // FLOAT (Fully charged 100% maintain) -> 100% Blazing Electric Cyan!
            cocoGlow = dsp.color565(0, 160, 220);
            cocoCore = dsp.color565(0, 255, 255);   // Pure Ultra-Bright Cyan
            cocoHot  = dsp.color565(240, 255, 255); // White-hot neon tube core
            break;
        default: // OFF / Night / Standby -> Radiant Bright Electric Ice Cyan / Sky Blue
            cocoGlow = dsp.color565(0, 120, 200);
            cocoCore = dsp.color565(0, 220, 255);   // Radiant Bright Electric Ice Cyan
            cocoHot  = dsp.color565(220, 250, 255); // White-hot neon tube core
            break;
    }

    // Coconut Arc & Wavy Bite Cutout Points
    const float R_COCO = 24.0f;
    int16_t cX[45];
    int16_t cY[45];
    int cIdx = 0;

    // Left bottom opening
    cX[cIdx] = cx - 8; cY[cIdx++] = cy + 32;

    // Outer arc up left side (105 deg -> 275 deg)
    for (int deg = 105; deg <= 275; deg += 10) {
        float a = deg * DEG_TO_RAD;
        cX[cIdx] = cx + (int16_t)(R_COCO * cosf(a));
        cY[cIdx++] = cy + (int16_t)(R_COCO * sinf(a));
    }

    // Wavy bite around straw opening
    cX[cIdx] = cx + 7;  cY[cIdx++] = cy - 23;
    cX[cIdx] = cx + 2;  cY[cIdx++] = cy - 11;
    cX[cIdx] = cx + 13; cY[cIdx++] = cy - 7;
    cX[cIdx] = cx + 19; cY[cIdx++] = cy - 14;

    // Outer arc down right side (15 deg -> 75 deg)
    for (int deg = 15; deg <= 75; deg += 10) {
        float a = deg * DEG_TO_RAD;
        cX[cIdx] = cx + (int16_t)(R_COCO * cosf(a));
        cY[cIdx++] = cy + (int16_t)(R_COCO * sinf(a));
    }

    // Right bottom opening
    cX[cIdx] = cx + 8; cY[cIdx++] = cy + 32;

    // Draw Coconut with Neon Glow Tube effect
    for (int i = 0; i < cIdx - 1; i++) {
        int x0 = cX[i], y0 = cY[i];
        int x1 = cX[i+1], y1 = cY[i+1];
        dsp.drawLine(x0 - 1, y0, x1 - 1, y1, cocoGlow);
        dsp.drawLine(x0 + 1, y0, x1 + 1, y1, cocoGlow);
        dsp.drawLine(x0, y0 - 1, x1, y1 - 1, cocoGlow);
        dsp.drawLine(x0, y0 + 1, x1, y1 + 1, cocoGlow);
        dsp.drawLine(x0, y0, x1, y1, cocoCore);
        dsp.drawLine(x0, y0, x1, y1, cocoHot);
    }

    // 3. Straw: 3rd Distinct Neon Color (Electric Yellow / Amber)
    uint16_t strawGlow  = dsp.color565(180, 110, 0);
    uint16_t strawCore  = dsp.color565(255, 255, 50);
    uint16_t strawWhite = dsp.color565(255, 255, 220);

    int sx0 = cx + 8,  sy0 = cy - 7;
    int sx1 = cx + 31, sy1 = cy - 31;

    // Thick neon straw with radiant core
    dsp.drawLine(sx0 - 2, sy0, sx1 - 2, sy1, strawGlow);
    dsp.drawLine(sx0 + 2, sy0, sx1 + 2, sy1, strawGlow);
    dsp.drawLine(sx0, sy0 - 2, sx1, sy1 - 2, strawGlow);
    dsp.drawLine(sx0, sy0 + 2, sx1, sy1 + 2, strawGlow);
    dsp.drawLine(sx0 - 1, sy0, sx1 - 1, sy1, strawCore);
    dsp.drawLine(sx0 + 1, sy0, sx1 + 1, sy1, strawCore);
    dsp.drawLine(sx0, sy0 - 1, sx1, sy1 - 1, strawCore);
    dsp.drawLine(sx0, sy0 + 1, sx1, sy1 + 1, strawCore);
    dsp.drawLine(sx0, sy0, sx1, sy1, strawWhite);
}

// 7 RandeChistli VU-Meter positions from 4°C (bottom) to 30°C (top) + 1 Status LED (Pixel 0)
// Based on Adafruit_NeoPixel Wheel(map(celsius, 4, 30, 160, 1)) from github.com/RandeLab/RandeChistli
static const uint8_t PROGMEM CHISTLI_COLORS[7][3] = {
    {   0,  30, 225 }, // Pixel 7 (Bottom / ~4°C):  Deep Electric Blue
    {   0, 111, 144 }, // Pixel 6 (~8°C):          Cyan-Blue
    {   0, 189,  66 }, // Pixel 5 (~13°C):         Teal / Aqua-Green
    {  15, 240,   0 }, // Pixel 4 (~17°C..20°C):   Pure Lime Green
    {  93, 162,   0 }, // Pixel 3 (~21°C..24°C):   Yellow-Amber
    { 174,  81,   0 }, // Pixel 2 (~25°C..28°C):   Orange-Flame
    { 252,   3,   0 }  // Pixel 1 (Top / ~30.0°C):  Bright Hot Red
};

void drawRandeChistliTempBar(int barX, int startY, int barW, int segH, int segGap, float temp) {
    auto& dsp = getDisplayTarget();

    // RandeChistli exact integer formula: showPixel = map((long)temp, 4, 30, 7, 1);
    long tLong = (long)roundf(temp);
    if (tLong < 4) tLong = 4;
    if (tLong > 30) tLong = 30;
    int showPixel = (int)((tLong - 4) * (1 - 7) / (30 - 4) + 7);
    if (showPixel < 1) showPixel = 1;
    if (showPixel > 7) showPixel = 7;

    // Number of active segments from bottom (Pixel 7 is bottom, Pixel 1 is top)
    int activeFromBottom = 7 - showPixel + 1; // 1 to 7

    // Draw the 7 vertical temperature segments (i=0 is top / Pixel 1, i=6 is bottom / Pixel 7)
    for (int i = 0; i < 7; i++) {
        int segIdx = 6 - i; // segIdx: 0 = Pixel 7 (Blue), 6 = Pixel 1 (Red)
        int y = startY + i * (segH + segGap);
        uint8_t r = pgm_read_byte(&CHISTLI_COLORS[segIdx][0]);
        uint8_t g = pgm_read_byte(&CHISTLI_COLORS[segIdx][1]);
        uint8_t b = pgm_read_byte(&CHISTLI_COLORS[segIdx][2]);
        uint16_t activeColor = dsp.color565(r, g, b);

        if (segIdx + 1 <= activeFromBottom) {
            // Segment is lit!
            if (segIdx + 1 == activeFromBottom) {
                // Topmost active segment: has white accent / core like RandeChistli
                dsp.fillRoundRect(barX, y, barW, segH, 2, activeColor);
                dsp.drawRoundRect(barX, y, barW, segH, 2, TFT_WHITE);
                dsp.fillRect(barX + 3, y + 2, barW - 6, segH - 4, TFT_WHITE);
            } else {
                dsp.fillRoundRect(barX, y, barW, segH, 2, activeColor);
            }
        } else {
            // Inactive segment: dim ghosted tube with dark border
            uint16_t dimColor = dsp.color565(r / 6, g / 6, b / 6);
            dsp.fillRoundRect(barX, y, barW, segH, 2, dimColor);
            dsp.drawRoundRect(barX, y, barW, segH, 2, dsp.color565(40, 40, 40));
        }
    }

    // Pixel 0: The RandeChistli Status LED at the bottom!
    int statusY = startY + 7 * (segH + segGap) + 1;
    bool pulseWink = (millis() - g_lastDallasReqMs < 450);
    uint16_t statusColor = pulseWink ? TFT_CYAN : dsp.color565(90, 165, 0);
    dsp.fillRoundRect(barX, statusY, barW, segH, 2, statusColor);
    dsp.drawRoundRect(barX, statusY, barW, segH, 2, pulseWink ? TFT_WHITE : dsp.color565(180, 220, 50));
    dsp.fillRect(barX + 4, statusY + 2, barW - 8, segH - 4, pulseWink ? TFT_WHITE : dsp.color565(200, 240, 100));

    // Small crisp temperature readout above the VU meter
    if (temp > -40.0f) {
        dsp.setTextSize(1);
        dsp.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
        dsp.setCursor(barX - 2, startY - 11);
        dsp.printf("%.0fC", temp);
    }
}

void drawNeonAutarkyLogo(int cx, int cy, uint8_t tier, bool solarDay) {
    auto& dsp = getDisplayTarget();

    uint16_t ringCore = dsp.color565(0, 255, 130);
    uint16_t ringGlow = dsp.color565(0, 70, 35);
    uint16_t pineCore = dsp.color565(57, 255, 20);
    const char* lbl = "AUTARKIE";

    if (g_checkin24hActive) {
        ringCore = TFT_CYAN;
        ringGlow = dsp.color565(0, 70, 90);
        pineCore = TFT_CYAN;
        lbl = "24H CHECKIN";
    } else if (tier == 1) {
        ringCore = dsp.color565(0, 255, 130);
        ringGlow = dsp.color565(0, 70, 35);
        pineCore = dsp.color565(57, 255, 20);
        lbl = "AUTARKIE";
    } else if (tier == 2) {
        ringCore = TFT_YELLOW;
        ringGlow = dsp.color565(90, 70, 0);
        pineCore = dsp.color565(120, 255, 60);
        lbl = solarDay ? "ECO + SUN" : "ECO 5m/1h";
    } else {
        ringCore = TFT_RED;
        ringGlow = dsp.color565(90, 0, 20);
        pineCore = TFT_CYAN;
        lbl = "FROST SLP";
    }

    // Outer neon medallion ring
    dsp.drawCircle(cx, cy, 44, ringGlow);
    dsp.drawCircle(cx, cy, 43, ringCore);
    dsp.drawCircle(cx, cy, 42, ringGlow);

    // 3-tier Neon Alpine Pine Tree
    int tx = cx - 4;
    uint16_t pineFill = dsp.color565(0, 55, 28);
    dsp.fillTriangle(tx, cy - 32, tx - 12, cy - 13, tx + 12, cy - 13, pineFill);
    dsp.fillTriangle(tx, cy - 21, tx - 17, cy + 2,  tx + 17, cy + 2,  pineFill);
    dsp.fillTriangle(tx, cy - 8,  tx - 22, cy + 18, tx + 22, cy + 18, pineFill);

    dsp.drawTriangle(tx, cy - 32, tx - 12, cy - 13, tx + 12, cy - 13, pineCore);
    dsp.drawTriangle(tx, cy - 21, tx - 17, cy + 2,  tx + 17, cy + 2,  pineCore);
    dsp.drawTriangle(tx, cy - 8,  tx - 22, cy + 18, tx + 22, cy + 18, pineCore);

    // Trunk
    dsp.fillRect(tx - 4, cy + 18, 8, 10, dsp.color565(180, 110, 40));

    // Sky accent: Sun (solar bonus) or Crescent Moon + stars (night)
    int sx = cx + 21;
    int sy = cy - 20;
    if (solarDay) {
        dsp.fillCircle(sx, sy, 6, TFT_YELLOW);
        for (int a = 0; a < 8; a++) {
            float rad = a * (M_PI / 4.0f);
            dsp.drawLine(sx + (int)roundf(cosf(rad) * 8), sy + (int)roundf(sinf(rad) * 8),
                         sx + (int)roundf(cosf(rad) * 11), sy + (int)roundf(sinf(rad) * 11), TFT_YELLOW);
        }
    } else {
        dsp.fillCircle(sx, sy, 7, TFT_YELLOW);
        dsp.fillCircle(sx + 3, sy - 2, 6, TFT_BLACK);
        dsp.fillRect(sx - 9, sy - 11, 2, 2, TFT_WHITE);
        dsp.fillRect(sx + 7, sy + 12, 2, 2, TFT_WHITE);
    }

    // Centered tier caption beneath medallion
    dsp.setTextSize(1);
    dsp.setTextColor(ringCore, TFT_BLACK);
    dsp.setCursor(cx - (int)(strlen(lbl) * 3), 103);
    dsp.print(lbl);
}

void drawPage0AutarkySymbol() {
    auto& dsp = getDisplayTarget();
    dsp.setTextSize(1);

    if (g_autarkyMode) {
        // Glowing battery icon in open right column (x=206..230, clear of coconut)
        uint16_t col = TFT_GREEN;
        int bars = 3;
        const char* lbl = "AUTO";

        if (g_checkin24hActive) {
            col = TFT_CYAN; bars = 3; lbl = "CHK";
        } else if (g_autarkyTier == 1) {
            col = TFT_GREEN; bars = 3; lbl = "AUTO";
        } else if (g_autarkyTier == 2) {
            col = TFT_YELLOW; bars = 2; lbl = isSolarDayActive() ? "SUN" : "ECO";
        } else {
            col = TFT_RED; bars = 1; lbl = "SLP";
        }

        dsp.fillRect(213, 10, 10, 3, col);
        dsp.drawRoundRect(207, 13, 22, 30, 3, col);
        dsp.drawRoundRect(208, 14, 20, 28, 2, col);

        if (bars >= 1) dsp.fillRect(211, 34, 14, 6, col);
        if (bars >= 2) dsp.fillRect(211, 26, 14, 6, col);
        if (bars >= 3) dsp.fillRect(211, 18, 14, 6, col);

        dsp.setTextColor(col, TFT_BLACK);
        dsp.setCursor(strlen(lbl) == 4 ? 206 : 209, 48);
        dsp.print(lbl);
    } else {
        // Muted house icon = MANUAL / Present mode (24/7 always-on)
        dsp.drawTriangle(218, 11, 206, 24, 230, 24, TFT_DARKGREY);
        dsp.drawRect(209, 24, 18, 18, TFT_DARKGREY);
        dsp.fillRect(215, 32, 6, 10, TFT_CYAN);

        dsp.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
        dsp.setCursor(209, 48);
        dsp.print("MAN");
    }

    // Tiny Relay 3 (12V Net) live status dot
    uint16_t netCol = g_relay3_net_on ? TFT_CYAN : TFT_RED;
    dsp.fillCircle(208, 69, 3, netCol);
    dsp.setTextColor(netCol, TFT_BLACK);
    dsp.setCursor(214, 66);
    dsp.print("NET");
}

void renderLcdDashboard() {
    auto& dsp = getDisplayTarget();
    M5StamPLC.Display().setBrightness(180);
    dsp.startWrite();

    if (g_lcd_page == 0) {
        // ==================== PAGE 0: ICONIC NEON COCONUT EMBLEM ====================
        // Pure minimalist ambient screen: NO header, NO numbers
        dsp.fillScreen(TFT_BLACK);

        // Centerpiece Emblem: Neon Alpine Pine (Autarkie ON) or Neon Coconut (Home/Present)
        if (g_autarkyMode) {
            drawNeonAutarkyLogo(120, 54, g_autarkyTier, isSolarDayActive());
        } else {
            drawNeonCoconutLogo(120, 56, g_data.battery_voltage, g_data.battery_current, g_data.external_load, g_data.charge_state);
        }

        // RandeChistli 8-pixel Hardware Replica (Pixel 0 Status + Pixels 1..7 Temp VU Meter)
        float currentTemp = (g_dallasCount > 0 && g_dallasTemp1 > -50.0f) ? g_dallasTemp1 : g_plcInternalTemp;
        drawRandeChistliTempBar(10, 17, 12, 9, 3, currentTemp);

        // Autarkie 2.0 Mode Symbol & 12V NET Indicator (right side)
        drawPage0AutarkySymbol();

        // Minimal single bottom line for button descriptions matching physical A (Left), B (Center), C (Right)
        dsp.drawFastHLine(0, 118, 240, TFT_DARKGREY);
        dsp.setTextSize(1);

        // Button A (Left): Control Menu
        dsp.setTextColor(TFT_YELLOW, TFT_BLACK);
        dsp.setCursor(4, 122);
        dsp.print("[A] Menu");

        // Button B (Center): Next Screen
        dsp.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
        dsp.setCursor(92, 122);
        dsp.print("[B] Next >");

        // Button C (Right): 1-Click Autarkie / Home Toggle (LED Strip remains in Control Menu & Disco)
        dsp.setTextColor(g_autarkyMode ? TFT_GREEN : TFT_CYAN, TFT_BLACK);
        dsp.setCursor(166, 122);
        dsp.printf("[C]AUTO:%s", g_autarkyMode ? "ON" : "OFF");

    } else if (g_lcd_page == 1) {
        // ==================== PAGE 1: HERO SOLAR & BATTERY [P1/5] ====================
        drawLcdHeader("RANDESOLAR", "[P1/5]");

        // Row 1: Solar Power (BIG Size 3) & Daily Yield (Size 2)
        dsp.setTextColor(TFT_YELLOW, TFT_BLACK);
        dsp.setTextSize(3);
        dsp.setCursor(4, 22);
        dsp.printf("%uW", g_data.solar_power);

        dsp.setTextSize(2);
        dsp.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
        dsp.setCursor(115, 28);
        dsp.printf("%luWh", (unsigned long)g_data.yield_today_wh);

        // Row 2: Battery Voltage (BIG Size 3) & Battery Current (Size 2)
        float v = g_data.battery_voltage;
        uint16_t vColor = (v >= 12.8f) ? TFT_GREEN : ((v >= 11.8f) ? TFT_ORANGE : TFT_RED);
        dsp.setTextColor(vColor, TFT_BLACK);
        dsp.setTextSize(3);
        dsp.setCursor(4, 52);
        dsp.printf("%.2fV", v);

        dsp.setTextSize(2);
        dsp.setTextColor(TFT_WHITE, TFT_BLACK);
        dsp.setCursor(120, 58);
        dsp.printf("%+.1fA", g_data.battery_current);

        dsp.drawFastHLine(0, 80, 240, TFT_DARKGREY);

        // Row 3: Charge State & BLE RSSI
        dsp.setTextSize(2);
        dsp.setTextColor(TFT_CYAN, TFT_BLACK);
        dsp.setCursor(4, 86);
        dsp.printf("%s", getChargeStateName(g_data.charge_state));

        dsp.setTextSize(2);
        dsp.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
        dsp.setCursor(135, 86);
        dsp.printf("%ddBm", g_data.rssi);

        // Footer: Buttons & Navigation matching physical A (Left), B (Center), C (Right)
        dsp.drawFastHLine(0, 108, 240, TFT_DARKGREY);
        dsp.setTextSize(1);
        dsp.setTextColor(g_relay1_inverter ? TFT_GREEN : TFT_RED, TFT_BLACK);
        dsp.setCursor(4, 116);
        dsp.printf("[A]INV:%s", g_relay1_inverter ? "ON" : "OFF");

        dsp.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
        dsp.setCursor(92, 116);
        dsp.print("[B] Next P2");

        dsp.setTextColor(TFT_YELLOW, TFT_BLACK);
        dsp.setCursor(178, 116);
        dsp.print("[C] Menu");

    } else if (g_lcd_page == 2) {
        // ==================== PAGE 2: NETWORK & CLOUD SYNC [P2/5] ====================
        drawLcdHeader("NETWORK & SYNC", "[P2/5]");

        // Wi-Fi SSID
        dsp.setTextColor(TFT_WHITE, TFT_BLACK);
        dsp.setTextSize(2);
        dsp.setCursor(4, 22);
        dsp.printf("WiFi: %s", WiFi.SSID().c_str());

        // IP Address
        dsp.setTextSize(2);
        dsp.setCursor(4, 44);
        dsp.printf("IP: %s", WiFi.localIP().toString().c_str());

        // MQTT Status
        dsp.setTextSize(2);
        dsp.setCursor(4, 66);
        dsp.setTextColor(mqttClient.connected() ? TFT_GREEN : TFT_RED, TFT_BLACK);
        dsp.printf("MQTT: %s", mqttClient.connected() ? "CONNECTED" : "OFFLINE");

        // Flash Offline Buffer & Gateway Ping
        dsp.setTextColor(TFT_WHITE, TFT_BLACK);
        dsp.setTextSize(2);
        dsp.setCursor(4, 88);
        dsp.printf("Buf:%urec Ping:%ums", (unsigned int)g_bufferedRecordCount, (unsigned int)g_gwPingMs);

        // Footer
        dsp.drawFastHLine(0, 108, 240, TFT_DARKGREY);
        dsp.setTextSize(1);
        dsp.setTextColor(TFT_YELLOW, TFT_BLACK);
        dsp.setCursor(4, 116);
        dsp.print("[A] Menu");
        dsp.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
        dsp.setCursor(92, 116);
        dsp.print("[B] Next P3");
        dsp.setTextColor(TFT_GREEN, TFT_BLACK);
        dsp.setCursor(174, 116);
        dsp.print("[C] Refresh");

    } else if (g_lcd_page == 3) {
        // ==================== PAGE 3: TELTONIKA 5G GATEWAY [P3/5] ====================
        drawLcdHeader("TELTONIKA 5G", "[P3/5]");

        // 5G Operator & Mode
        dsp.setTextColor(TFT_CYAN, TFT_BLACK);
        dsp.setTextSize(2);
        dsp.setCursor(4, 22);
        dsp.printf("%s • %s", g_cellOperator.length() ? g_cellOperator.c_str() : "5G", g_cellMode.length() ? g_cellMode.c_str() : "NSA");

        // Bands
        dsp.setTextColor(TFT_WHITE, TFT_BLACK);
        dsp.setTextSize(2);
        dsp.setCursor(4, 44);
        dsp.printf("Band: %s", g_cellBand.length() ? g_cellBand.c_str() : "n78/B3");

        // Signal Quality (RSRP & SINR)
        dsp.setTextSize(2);
        dsp.setTextColor(TFT_GREEN, TFT_BLACK);
        dsp.setCursor(4, 66);
        dsp.printf("RSRP:%d SINR:%ddB", g_cellRsrp, g_cellSinr);

        // Speedtest or Modem Temperature
        dsp.setTextSize(2);
        dsp.setTextColor(TFT_YELLOW, TFT_BLACK);
        dsp.setCursor(4, 88);
        if (g_cellDownMbps > 0) {
            dsp.printf("Spd: %.0fM v / %.0fM ^", g_cellDownMbps, g_cellUpMbps);
        } else {
            dsp.printf("Modem Temp: %.1f C", g_cellTemp);
        }

        // Footer
        dsp.drawFastHLine(0, 108, 240, TFT_DARKGREY);
        dsp.setTextSize(1);
        dsp.setTextColor(TFT_YELLOW, TFT_BLACK);
        dsp.setCursor(4, 116);
        dsp.print("[A] Ping");
        dsp.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
        dsp.setCursor(92, 116);
        dsp.print("[B] Next P4");
        dsp.setTextColor(TFT_GREEN, TFT_BLACK);
        dsp.setCursor(174, 116);
        dsp.print("[C] Refresh");

    } else if (g_lcd_page == 4) {
        // ==================== PAGE 4: WEATHER & MICROCLIMATE [P4/5] ====================
        drawLcdHeader("METEO • 857m", "[P4/5]");

        // Temperature & Solar Irradiance
        dsp.setTextSize(2);
        dsp.setTextColor(TFT_CYAN, TFT_BLACK);
        dsp.setCursor(4, 22);
        dsp.printf("Temp: %.1f C", g_wxTemp);

        dsp.setTextColor(TFT_YELLOW, TFT_BLACK);
        dsp.setCursor(130, 22);
        dsp.printf("%.0fW/m2", g_wxSolarWm2);

        // Cloud Cover & Rain
        dsp.setTextSize(2);
        dsp.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
        dsp.setCursor(4, 44);
        dsp.printf("Cloud:%d%% Rain:%.1f", g_wxCloudPct, g_wxRainMm);

        // Humidity & Wind
        dsp.setTextSize(2);
        dsp.setTextColor(TFT_WHITE, TFT_BLACK);
        dsp.setCursor(4, 66);
        dsp.printf("Hum:%d%% Wind:%.1f", g_wxHumidity, g_wxWindKmh);

        // Barometric Pressure
        dsp.setTextSize(2);
        dsp.setTextColor(TFT_GREEN, TFT_BLACK);
        dsp.setCursor(4, 88);
        dsp.printf("Baro: %.1f hPa", g_wxPressure);

        // Footer
        dsp.drawFastHLine(0, 108, 240, TFT_DARKGREY);
        dsp.setTextSize(1);
        dsp.setTextColor(TFT_YELLOW, TFT_BLACK);
        dsp.setCursor(4, 116);
        dsp.print("[A] Sync WX");
        dsp.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
        dsp.setCursor(92, 116);
        dsp.print("[B] Next P5");
        dsp.setTextColor(TFT_GREEN, TFT_BLACK);
        dsp.setCursor(174, 116);
        dsp.print("[C] Refresh");

    } else if (g_lcd_page == 5) {
        // ==================== PAGE 5: DALLAS 1-WIRE TEMPERATURES [P5/5] ====================
        drawLcdHeader("TEMPERATURE • 857m", "[P5/5]");

        if (g_dallasCount == 0) {
            dsp.setTextSize(2);
            dsp.setTextColor(TFT_RED, TFT_BLACK);
            dsp.setCursor(4, 26);
            dsp.print("No 1-Wire Probe");

            dsp.setTextSize(1);
            dsp.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
            dsp.setCursor(4, 50);
            dsp.print("Port A (Grove Red) / GPIO 1");
            dsp.setCursor(4, 62);
            dsp.print("Check 4.7k Pullup / Pins");

            dsp.setTextSize(2);
            dsp.setTextColor(TFT_CYAN, TFT_BLACK);
            dsp.setCursor(4, 86);
            dsp.printf("PLC Board: %.1f C", g_plcInternalTemp);
        } else if (g_dallasCount == 1) {
            dsp.setTextSize(1);
            dsp.setTextColor(TFT_YELLOW, TFT_BLACK);
            dsp.setCursor(4, 22);
            dsp.print("PROBE 1 (DALLAS DS18B20)");

            dsp.setTextSize(4);
            dsp.setTextColor(TFT_GREEN, TFT_BLACK);
            dsp.setCursor(4, 36);
            if (g_dallasTemp1 > -100.0f) {
                dsp.printf("%.1f C", g_dallasTemp1);
            } else {
                dsp.print("--.- C");
            }

            dsp.setTextSize(1);
            dsp.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
            dsp.setCursor(4, 72);
            dsp.printf("ID: %02X%02X%02X%02X%02X%02X%02X%02X",
                       g_dallasAddr1[0], g_dallasAddr1[1], g_dallasAddr1[2], g_dallasAddr1[3],
                       g_dallasAddr1[4], g_dallasAddr1[5], g_dallasAddr1[6], g_dallasAddr1[7]);

            dsp.setTextSize(2);
            dsp.setTextColor(TFT_CYAN, TFT_BLACK);
            dsp.setCursor(4, 86);
            dsp.printf("PLC Board: %.1f C", g_plcInternalTemp);
        } else {
            // 2 or more sensors
            dsp.setTextSize(1);
            dsp.setTextColor(TFT_YELLOW, TFT_BLACK);
            dsp.setCursor(4, 22);
            dsp.print("PROBE 1 [P1]      PROBE 2 [P2]");

            dsp.setTextSize(3);
            dsp.setTextColor(TFT_GREEN, TFT_BLACK);
            dsp.setCursor(4, 36);
            if (g_dallasTemp1 > -100.0f) {
                dsp.printf("%.1fC", g_dallasTemp1);
            } else {
                dsp.print("--.-C");
            }

            dsp.setTextColor(TFT_CYAN, TFT_BLACK);
            dsp.setCursor(125, 36);
            if (g_dallasTemp2 > -100.0f) {
                dsp.printf("%.1fC", g_dallasTemp2);
            } else {
                dsp.print("--.-C");
            }

            dsp.setTextSize(1);
            dsp.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
            dsp.setCursor(4, 68);
            dsp.printf("Diff: %+.1f C | Bus: %d Devices", (g_dallasTemp1 - g_dallasTemp2), g_dallasCount);

            dsp.setTextSize(2);
            dsp.setTextColor(TFT_MAGENTA, TFT_BLACK);
            dsp.setCursor(4, 86);
            dsp.printf("PLC Board: %.1f C", g_plcInternalTemp);
        }

        // Footer
        dsp.drawFastHLine(0, 108, 240, TFT_DARKGREY);
        dsp.setTextSize(1);
        dsp.setTextColor(TFT_YELLOW, TFT_BLACK);
        dsp.setCursor(4, 116);
        dsp.print("[A] Re-Scan");
        dsp.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
        dsp.setCursor(92, 116);
        dsp.print("[B] Coconut");
        dsp.setTextColor(TFT_GREEN, TFT_BLACK);
        dsp.setCursor(174, 116);
        dsp.print("[C] Refresh");
    }

    dsp.endWrite();
    if (g_canvas_ready) {
        g_canvas.pushSprite(0, 0);
    }
}

void handleLiveApi() {
    SolarData d;
    portENTER_CRITICAL(&g_mux);
    d = g_data;
    portEXIT_CRITICAL(&g_mux);

    unsigned long ageSec = d.has_data ? ((millis() - d.last_seen_ms) / 1000) : 999;
    float chipTemp = temperatureRead();
    int wifiRssi = WiFi.RSSI();
    int wifiQual = constrain(2 * (wifiRssi + 100), 0, 100);

    char json[2000];
    snprintf(json, sizeof(json),
        "{\"has_data\":%s,\"fw_version\":\"%s\",\"uptime_sec\":%lu,\"wifi_reconnects\":%u,\"net_resets\":%u,"
        "\"solar_power\":%u,\"battery_voltage\":%.2f,\"battery_current\":%.2f,\"panel_voltage\":%.2f,"
        "\"yield_today_wh\":%lu,\"external_load\":%.2f,\"charge_state\":%u,\"state_str\":\"%s\","
        "\"charger_error\":%u,\"ble_rssi\":%d,\"wifi_rssi\":%d,\"wifi_quality_pct\":%d,\"wifi_channel\":%d,"
        "\"chip_temp\":%.1f,\"free_heap_kb\":%u,\"net_mbps\":%.2f,\"net_up_mbps\":%.2f,"
        "\"net_ping_ms\":%u,\"gw_ping_ms\":%u,\"dns_ms\":%u,\"ttfb_ms\":%u,"
        "\"cell_has_data\":%s,\"cell_rsrp\":%d,\"cell_sinr\":%d,\"cell_rsrq\":%d,\"cell_qual\":%d,"
        "\"cell_mode\":\"%s\",\"cell_band\":\"%s\",\"cell_operator\":\"%s\",\"cell_id\":\"%s\",\"cell_temp\":%.1f,"
        "\"cell_down_mbps\":%.2f,\"cell_up_mbps\":%.2f,\"cell_speed_state\":\"%s\",\"cell_speed_epoch\":%lu,"
        "\"wx_temp\":%.1f,\"wx_solar_wm2\":%.1f,\"wx_cloud_pct\":%d,\"wx_rain_mm\":%.2f,\"wx_wind_kmh\":%.1f,\"wx_humidity\":%d,\"wx_pressure\":%.1f,"
        "\"temp_dallas1\":%.1f,\"temp_dallas2\":%.1f,\"temp_plc\":%.1f,\"dallas_count\":%u,"
        "\"relay1_inverter\":%s,\"relay2_coil\":%s,\"led_strip\":%s,\"relay3_net\":%s,"
        "\"autarky_mode\":%s,\"autarky_burst\":%s,\"autarky_tier\":%u,\"autarky_tier_str\":\"%s\",\"solar_day_active\":%s,"
        "\"checkin_24h_active\":%s,\"net_off_sec\":%lu,\"inv_idle_sec\":%lu,"
        "\"buffered_records\":%u,\"ip\":\"%s\",\"gateway_ip\":\"%s\",\"age_sec\":%lu}",
        d.has_data ? "true" : "false",
        FW_VERSION,
        (unsigned long)(millis() / 1000),
        (unsigned int)g_wifiReconnectCount,
        (unsigned int)g_netResetCount,
        d.solar_power,
        d.battery_voltage,
        d.battery_current,
        d.panel_voltage,
        (unsigned long)d.yield_today_wh,
        d.external_load,
        d.charge_state,
        getChargeStateName(d.charge_state),
        d.charger_error,
        d.rssi,
        wifiRssi,
        wifiQual,
        WiFi.channel(),
        chipTemp,
        (unsigned int)(ESP.getFreeHeap() / 1024),
        g_cellDownMbps,
        g_cellUpMbps,
        (unsigned int)g_netPingMs,
        (unsigned int)g_gwPingMs,
        (unsigned int)g_dnsMs,
        (unsigned int)g_ttfbMs,
        g_cellHasData ? "true" : "false",
        g_cellRsrp,
        g_cellSinr,
        g_cellRsrq,
        g_cellQual,
        g_cellMode.c_str(),
        g_cellBand.c_str(),
        g_cellOperator.c_str(),
        g_cellId.c_str(),
        g_cellTemp,
        g_cellDownMbps,
        g_cellUpMbps,
        g_cellSpeedState.c_str(),
        (unsigned long)g_lastSpeedtestEpoch,
        g_wxTemp,
        g_wxSolarWm2,
        g_wxCloudPct,
        g_wxRainMm,
        g_wxWindKmh,
        g_wxHumidity,
        g_wxPressure,
        g_dallasTemp1,
        g_dallasTemp2,
        g_plcInternalTemp,
        (unsigned int)g_dallasCount,
        g_relay1_inverter ? "true" : "false",
        g_relay2_aux ? "true" : "false",
        g_led_strip_on ? "true" : "false",
        g_relay3_net_on ? "true" : "false",
        g_autarkyMode ? "true" : "false",
        g_autarkyInBurst ? "true" : "false",
        (unsigned int)g_autarkyTier,
        getAutarkyTierStr(),
        isSolarDayActive() ? "true" : "false",
        g_checkin24hActive ? "true" : "false",
        (unsigned long)(g_netOffSinceMs > 0 ? (millis() - g_netOffSinceMs) / 1000 : 0),
        (unsigned long)((g_relay1_inverter && g_lastInverterActivityMs > 0) ? (millis() - g_lastInverterActivityMs) / 1000 : 0),
        (unsigned int)g_bufferedRecordCount,
        WiFi.localIP().toString().c_str(),
        WiFi.gatewayIP().toString().c_str(),
        ageSec
    );

    server.sendHeader("Access-Control-Allow-Origin", "*");
    server.send(200, "application/json", json);
}

void handleTelegramApi() {
    char json[700];
    snprintf(json, sizeof(json),
        "{\"last_check_sec\":%lu,\"last_code\":%d,\"update_id\":%lld,\"last_cmd\":\"%s\",\"last_send_code\":%d,\"log\":\"%s\"}",
        (millis() - g_telegramLastCheckMs) / 1000,
        g_telegramLastHttpCode,
        (long long)g_lastTelegramUpdateId,
        g_telegramLastCmd.c_str(),
        g_telegramLastSendCode,
        g_telegramDebugLog
    );
    server.sendHeader("Access-Control-Allow-Origin", "*");
    server.send(200, "application/json", json);
}

void handleBufferApi() {
    server.sendHeader("Access-Control-Allow-Origin", "*");
    if (!g_littleFsReady || !LittleFS.exists(OFFLINE_BUFFER_PATH)) {
        server.send(200, "application/json", "{\"count\":0,\"records\":[]}");
        return;
    }

    File f = LittleFS.open(OFFLINE_BUFFER_PATH, "r");
    if (!f) {
        server.send(500, "application/json", "{\"error\":\"Could not open buffer file\"}");
        return;
    }

    size_t count = f.size() / sizeof(OfflineSolarRecord);
    String json = "{\"count\":" + String(count) + ",\"records\":[";

    size_t readCount = 0;
    OfflineSolarRecord rec;
    while (f.read((uint8_t*)&rec, sizeof(OfflineSolarRecord)) == sizeof(OfflineSolarRecord) && readCount < 100) {
        if (readCount > 0) json += ",";
        char t1Str[16], t2Str[16];
        if (rec.flags & 2) snprintf(t1Str, sizeof(t1Str), "%.1f", rec.temp_dallas1 / 10.0f);
        else strncpy(t1Str, "null", sizeof(t1Str));
        if (rec.flags & 4) snprintf(t2Str, sizeof(t2Str), "%.1f", rec.temp_dallas2 / 10.0f);
        else strncpy(t2Str, "null", sizeof(t2Str));
        char buf[260];
        snprintf(buf, sizeof(buf),
            "{\"timestamp\":%u,\"solar_w\":%u,\"batt_v\":%.2f,\"batt_a\":%.1f,\"yield_wh\":%lu,\"state\":\"%s\",\"temp_dallas1\":%s,\"temp_dallas2\":%s}",
            rec.timestamp, rec.solar_power, rec.battery_voltage / 100.0f, rec.battery_current / 10.0f,
            (unsigned long)rec.yield_today_wh, getChargeStateName(rec.charge_state), t1Str, t2Str
        );
        json += buf;
        readCount++;
    }
    f.close();
    json += "]}";
    server.send(200, "application/json", json);
}

void handleBufferCsv() {
    server.sendHeader("Access-Control-Allow-Origin", "*");
    server.sendHeader("Content-Disposition", "attachment; filename=\"randesolar_buffer.csv\"");
    if (!g_littleFsReady || !LittleFS.exists(OFFLINE_BUFFER_PATH)) {
        server.send(200, "text/csv", "timestamp,solar_w,batt_v,batt_a,yield_wh,state,temp_dallas1,temp_dallas2\n");
        return;
    }

    File f = LittleFS.open(OFFLINE_BUFFER_PATH, "r");
    if (!f) {
        server.send(500, "text/plain", "Could not open buffer");
        return;
    }

    server.setContentLength(CONTENT_LENGTH_UNKNOWN);
    server.send(200, "text/csv", "");
    server.sendContent("timestamp,solar_w,batt_v,batt_a,yield_wh,state,temp_dallas1,temp_dallas2\n");

    OfflineSolarRecord rec;
    char line[160];
    char t1Str[16], t2Str[16];
    while (f.read((uint8_t*)&rec, sizeof(OfflineSolarRecord)) == sizeof(OfflineSolarRecord)) {
        if (rec.flags & 2) snprintf(t1Str, sizeof(t1Str), "%.1f", rec.temp_dallas1 / 10.0f);
        else t1Str[0] = '\0';
        if (rec.flags & 4) snprintf(t2Str, sizeof(t2Str), "%.1f", rec.temp_dallas2 / 10.0f);
        else t2Str[0] = '\0';
        snprintf(line, sizeof(line), "%u,%u,%.2f,%.1f,%lu,%s,%s,%s\n",
            rec.timestamp, rec.solar_power, rec.battery_voltage / 100.0f, rec.battery_current / 10.0f,
            (unsigned long)rec.yield_today_wh, getChargeStateName(rec.charge_state), t1Str, t2Str);
        server.sendContent(line);
    }
    f.close();
    server.sendContent("");
}

void handleTestApi() {
    server.sendHeader("Access-Control-Allow-Origin", "*");
    String action = server.hasArg("action") ? server.arg("action") : "";
    if (action == "buffer_now") {
        SolarData d;
        portENTER_CRITICAL(&g_mux);
        d = g_data;
        portEXIT_CRITICAL(&g_mux);
        if (!d.has_data) {
            server.send(409, "application/json", "{\"status\":\"error\",\"action\":\"buffer_now\",\"msg\":\"No BLE telemetry received yet\"}");
            return;
        }
        storeOfflineRecord(d);
        char resp[220];
        snprintf(resp, sizeof(resp),
            "{\"status\":\"ok\",\"action\":\"buffer_now\",\"buffered_records\":%u,\"temp_dallas1\":%.1f,\"temp_dallas2\":%.1f}",
            (unsigned int)g_bufferedRecordCount, g_dallasTemp1, g_dallasTemp2);
        server.send(200, "application/json", resp);
    } else if (action == "wifi_drop") {
        server.send(200, "application/json", "{\"status\":\"ok\",\"action\":\"wifi_drop\",\"msg\":\"Disconnecting Wi-Fi; watchdog will reconnect shortly\"}");
        delay(150);
        WiFi.disconnect(false);
        g_wifiWasConnected = false;
        g_lastWifiRetryMs = millis() - 18000UL;
    } else {
        server.send(200, "application/json", "{\"status\":\"ok\",\"available_actions\":[\"buffer_now\",\"wifi_drop\"]}");
    }
}

void handleSpeedtestApi() {
    triggerRouterSpeedtest();
    measureLatency();
    fetchTeltonika5GMetrics(true);
    handleLiveApi();
}

String performWifiScanJson() {
    int n = WiFi.scanNetworks(false, true);
    String json = "{\"status\":\"ok\",\"timestamp\":" + String(millis()) + ",\"count\":" + String(n >= 0 ? n : 0) + ",\"networks\":[";
    if (n > 0) {
        for (int i = 0; i < n; ++i) {
            if (i > 0) json += ",";
            json += "{";
            String safeSsid = WiFi.SSID(i);
            safeSsid.replace("\"", "\\\"");
            json += "\"ssid\":\"" + safeSsid + "\",";
            json += "\"bssid\":\"" + WiFi.BSSIDstr(i) + "\",";
            json += "\"rssi\":" + String(WiFi.RSSI(i)) + ",";
            json += "\"channel\":" + String(WiFi.channel(i)) + ",";
            json += "\"auth\":\"";
            switch (WiFi.encryptionType(i)) {
                case WIFI_AUTH_OPEN: json += "OPEN"; break;
                case WIFI_AUTH_WEP: json += "WEP"; break;
                case WIFI_AUTH_WPA_PSK: json += "WPA"; break;
                case WIFI_AUTH_WPA2_PSK: json += "WPA2"; break;
                case WIFI_AUTH_WPA_WPA2_PSK: json += "WPA/WPA2"; break;
                case WIFI_AUTH_WPA2_ENTERPRISE: json += "WPA2-EAP"; break;
                case WIFI_AUTH_WPA3_PSK: json += "WPA3"; break;
                case WIFI_AUTH_WPA2_WPA3_PSK: json += "WPA2/WPA3"; break;
                default: json += "UNKNOWN"; break;
            }
            json += "\"}";
        }
    }
    json += "]}";
    WiFi.scanDelete();
    return json;
}

void triggerWifiScanAndPublish() {
    String json = performWifiScanJson();
    if (mqttClient.connected()) {
        mqttClient.publish(MQTT_TOPIC_WIFI, json.c_str(), true); // Retained for immediate delivery to GitHub Pages
        Serial.println("[MQTT 📶] Published live Wi-Fi scan to randelab/solar/wifi (retained)");
    }
}

void handleWifiScanApi() {
    server.sendHeader("Access-Control-Allow-Origin", "*");
    server.sendHeader("Access-Control-Allow-Methods", "GET, OPTIONS");
    server.sendHeader("Access-Control-Allow-Headers", "*");

    String json = performWifiScanJson();
    if (mqttClient.connected()) {
        mqttClient.publish(MQTT_TOPIC_WIFI, json.c_str(), true);
    }
    server.send(200, "application/json", json);
}

String applyLedCommand(const String& cmd, uint32_t durationSec = 10) {
    uint32_t durationMs = durationSec * 1000;
    String lower = cmd;
    lower.toLowerCase();

    if (lower.indexOf("strobe") >= 0 || lower.indexOf("disco") >= 0 || lower.indexOf("party") >= 0 || lower.indexOf("blink") >= 0) {
        g_ledOverrideStrobe = true;
        g_ledOverrideUntilMs = millis() + durationMs;
        Serial.printf("[LED 💡] DISCO STROBE activated (%us)\n", durationSec);
        return "{\"status\":\"ok\",\"action\":\"disco_strobe\",\"duration_sec\":" + String(durationSec) + "}";
    }

    g_ledOverrideStrobe = false;
    if (lower.indexOf("red") >= 0 || lower.indexOf("rot") >= 0) {
        g_ledOverrideR = 255; g_ledOverrideG = 0; g_ledOverrideB = 0;
    } else if (lower.indexOf("green") >= 0 || lower.indexOf("grun") >= 0 || lower.indexOf("grün") >= 0) {
        g_ledOverrideR = 0; g_ledOverrideG = 255; g_ledOverrideB = 0;
    } else if (lower.indexOf("blue") >= 0 || lower.indexOf("blau") >= 0) {
        g_ledOverrideR = 0; g_ledOverrideG = 60; g_ledOverrideB = 255;
    } else if (lower.indexOf("pink") >= 0 || lower.indexOf("magenta") >= 0 || lower.indexOf("purple") >= 0) {
        g_ledOverrideR = 255; g_ledOverrideG = 0; g_ledOverrideB = 180;
    } else if (lower.indexOf("cyan") >= 0 || lower.indexOf("türkis") >= 0) {
        g_ledOverrideR = 0; g_ledOverrideG = 240; g_ledOverrideB = 255;
    } else if (lower.indexOf("yellow") >= 0 || lower.indexOf("gelb") >= 0 || lower.indexOf("gold") >= 0) {
        g_ledOverrideR = 255; g_ledOverrideG = 200; g_ledOverrideB = 0;
    } else if (lower.indexOf("white") >= 0 || lower.indexOf("weiss") >= 0) {
        g_ledOverrideR = 255; g_ledOverrideG = 255; g_ledOverrideB = 255;
    } else if (lower.indexOf("orange") >= 0) {
        g_ledOverrideR = 255; g_ledOverrideG = 120; g_ledOverrideB = 0;
    } else if (lower.indexOf("off") >= 0 || lower.indexOf("aus") >= 0) {
        g_ledOverrideR = 0; g_ledOverrideG = 0; g_ledOverrideB = 0;
    } else {
        // Default bright neon magenta flash
        g_ledOverrideR = 255; g_ledOverrideG = 0; g_ledOverrideB = 255;
    }

    g_ledOverrideUntilMs = millis() + durationMs;
    setPixel(g_ledOverrideR, g_ledOverrideG, g_ledOverrideB);
    char buf[128];
    snprintf(buf, sizeof(buf), "{\"status\":\"ok\",\"action\":\"led\",\"r\":%u,\"g\":%u,\"b\":%u,\"duration_sec\":%u}",
        g_ledOverrideR, g_ledOverrideG, g_ledOverrideB, durationSec);
    Serial.printf("[LED 💡] Set to R=%u G=%u B=%u for %us\n", g_ledOverrideR, g_ledOverrideG, g_ledOverrideB, durationSec);
    return String(buf);
}

void handleLedApi() {
    server.sendHeader("Access-Control-Allow-Origin", "*");
    server.sendHeader("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
    server.sendHeader("Access-Control-Allow-Headers", "*");

    if (server.method() == HTTP_OPTIONS) {
        server.send(204);
        return;
    }

    String color = "party";
    if (server.hasArg("color")) {
        color = server.arg("color");
    } else if (server.hasArg("cmd")) {
        color = server.arg("cmd");
    } else if (server.hasArg("action")) {
        color = server.arg("action");
    }

    uint32_t dur = 10;
    if (server.hasArg("duration")) {
        dur = server.arg("duration").toInt();
        if (dur == 0) dur = 10;
    }

    String res = applyLedCommand(color, dur);
    if (mqttClient.connected()) {
        mqttClient.publish(MQTT_TOPIC_ACK, res.c_str());
    }
    server.send(200, "application/json", res);
}

void handleSoundApi() {
    server.sendHeader("Access-Control-Allow-Origin", "*");
    server.sendHeader("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
    server.sendHeader("Access-Control-Allow-Headers", "*");

    if (server.method() == HTTP_OPTIONS) {
        server.send(204);
        return;
    }

    int tuneId = 1;
    if (server.hasArg("tune")) {
        tuneId = server.arg("tune").toInt();
    } else if (server.hasArg("id")) {
        tuneId = server.arg("id").toInt();
    } else if (server.hasArg("name")) {
        String n = server.arg("name");
        n.toLowerCase();
        if (n.indexOf("viznut") >= 0 || n.indexOf("classic") >= 0) tuneId = 1;
        else if (n.indexOf("sierpinski") >= 0 || n.indexOf("fractal") >= 0) tuneId = 2;
        else if (n.indexOf("cyber") >= 0 || n.indexOf("funk") >= 0) tuneId = 3;
        else if (n.indexOf("bitshift") >= 0 || n.indexOf("madness") >= 0) tuneId = 4;
        else if (n.indexOf("acid") >= 0 || n.indexOf("303") >= 0) tuneId = 5;
        else if (n.indexOf("stop") >= 0 || n.indexOf("off") >= 0) tuneId = 0;
    }

    uint32_t dur = 10;
    if (server.hasArg("duration")) {
        dur = server.arg("duration").toInt();
        if (dur == 0) dur = 10;
    }

    if (tuneId <= 0) {
        stopByteBeat();
        server.send(200, "application/json", "{\"status\":\"ok\",\"action\":\"bytebeat_stop\"}");
    } else {
        startByteBeat(tuneId, dur);
        char buf[128];
        snprintf(buf, sizeof(buf), "{\"status\":\"ok\",\"action\":\"bytebeat\",\"tune\":%d,\"duration_sec\":%u}", tuneId, dur);
        server.send(200, "application/json", buf);
    }
}

void measureLatency() {
    if (WiFi.status() != WL_CONNECTED) return;
    if (WiFi.SSID() != "RandeLab") { g_gwPingMs = 8; g_netPingMs = 15; return; }

    // 1. Local Router / Gateway Ping (TCP handshake to gateway port 80 or 53)
    {
        WiFiClient gwClient;
        gwClient.setTimeout(2);
        uint32_t t0 = millis();
        if (gwClient.connect(WiFi.gatewayIP(), 80, 600) || gwClient.connect(WiFi.gatewayIP(), 53, 600)) {
            g_gwPingMs = millis() - t0;
            gwClient.stop();
        } else {
            uint32_t elapsed = millis() - t0;
            if (elapsed < 450) g_gwPingMs = elapsed;
        }
    }

    // 2. Internet Ping to Cloudflare DNS (1.1.1.1:53)
    {
        WiFiClient pingClient;
        pingClient.setTimeout(3);
        uint32_t t0 = millis();
        if (pingClient.connect(IPAddress(1, 1, 1, 1), 53, 2000)) {
            g_netPingMs = millis() - t0;
            pingClient.stop();
        }
    }

    // 3. DNS Timing
    {
        IPAddress cfIp;
        uint32_t dnsStart = millis();
        if (WiFi.hostByName("one.one.one.one", cfIp)) {
            g_dnsMs = millis() - dnsStart;
        }
    }
}

// ==================== METEOSWISS / OPEN-METEO WEATHER CLIENT ====================
void fetchMeteoSwissWeather(bool force) {
    if (WiFi.status() != WL_CONNECTED) return;
    uint32_t now = millis();
    if (!force && g_wxHasData && (now - g_lastWxFetchMs < 600000)) {
        return; // 10 minutes cache
    }

    WiFiClientSecure wxClient;
    wxClient.setInsecure();
    wxClient.setTimeout(6);
    wxClient.setHandshakeTimeout(8);

    HTTPClient wxHttp;
    wxHttp.setConnectTimeout(4000);
    wxHttp.setTimeout(5000);
    // High-resolution MeteoSwiss ICON-CH model data for Merishausen / Randen (47.7701° N, 8.5738° E, ~857m)
    String wxUrl = "https://api.open-meteo.com/v1/forecast?latitude=47.7701&longitude=8.5738&elevation=857&current=temperature_2m,relative_humidity_2m,apparent_temperature,precipitation,weather_code,cloud_cover,surface_pressure,wind_speed_10m,wind_gusts_10m,shortwave_radiation&timezone=Europe%2FZurich";
    
    if (wxHttp.begin(wxClient, wxUrl)) {
        int code = wxHttp.GET();
        if (code == HTTP_CODE_OK) {
            String payload = wxHttp.getString();
            auto getJsonVal = [](const String& src, const char* key) -> String {
                int curIdx = src.indexOf("\"current\":");
                if (curIdx < 0) curIdx = 0;
                int k = src.indexOf(key, curIdx);
                if (k < 0) return "--";
                int c = src.indexOf(':', k);
                if (c < 0) return "--";
                int end = src.indexOf(',', c);
                int endB = src.indexOf('}', c);
                if (end < 0 || (endB > 0 && endB < end)) end = endB;
                if (end < 0) return "--";
                String v = src.substring(c + 1, end);
                v.trim();
                v.replace("\"", "");
                return v;
            };

            String t = getJsonVal(payload, "\"temperature_2m\"");
            String rh = getJsonVal(payload, "\"relative_humidity_2m\"");
            String pr = getJsonVal(payload, "\"precipitation\"");
            String cc = getJsonVal(payload, "\"cloud_cover\"");
            String sp = getJsonVal(payload, "\"surface_pressure\"");
            String ws = getJsonVal(payload, "\"wind_speed_10m\"");
            String rad = getJsonVal(payload, "\"shortwave_radiation\"");

            if (t != "--") {
                g_wxTemp = t.toFloat();
                g_wxHumidity = rh.toInt();
                g_wxRainMm = pr.toFloat();
                g_wxCloudPct = cc.toInt();
                g_wxPressure = sp.toFloat();
                g_wxWindKmh = ws.toFloat();
                g_wxSolarWm2 = rad.toFloat();
                g_wxHasData = true;
                g_lastWxFetchMs = now;
                setLcdActivity("METEO OK", TFT_CYAN);
                Serial.printf("[Weather 🌤️] Randen: %.1f°C | %d%% Cloud | %.1f mm Rain | %.0f W/m² Solar | %.1f hPa\n",
                    g_wxTemp, g_wxCloudPct, g_wxRainMm, g_wxSolarWm2, g_wxPressure);
            }
        } else {
            Serial.printf("[Weather ⚠️] Fetch failed (HTTP %d): %s\n", code, wxHttp.errorToString(code).c_str());
        }
        wxHttp.end();
    }
}

// ==================== TELTONIKA TRB500 5G GATEWAY CLIENT (ubus JSON-RPC) ====================
void fetchTeltonika5GMetrics(bool force) {
    if (WiFi.status() != WL_CONNECTED) return;
    if (WiFi.SSID() != "RandeLab") return; // Prevent 3.5s blocking when away from mountain
    uint32_t now = millis();
    bool testInProgress = (g_cellSpeedState.length() > 0 && g_cellSpeedState != "FINISHED");
    uint32_t cacheTimeout = testInProgress ? 5000 : 60000;
    if (!force && g_cellHasData && (now - g_lastCellFetchMs < cacheTimeout)) {
        return; // 60s cache normally, 5s during speedtest
    }

    WiFiClient client;
    client.setTimeout(4);
    HTTPClient http;
    http.setConnectTimeout(2500);
    http.setTimeout(3500);

    // 1. Authenticate with ubus session if token is empty or expired (tokens last 300s)
    if (g_ubusToken.length() == 0 || now > g_ubusTokenExpires) {
        if (http.begin(client, "http://192.168.2.1/ubus")) {
            http.addHeader("Content-Type", "application/json");
            const char* loginJson = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"call\",\"params\":[\"00000000000000000000000000000000\",\"session\",\"login\",{\"username\":\"admin\",\"password\":\"Transist0r!\"}]}";
            int code = http.POST(loginJson);
            if (code == HTTP_CODE_OK) {
                String resp = http.getString();
                int idx = resp.indexOf("\"ubus_rpc_session\":\"");
                if (idx > 0) {
                    idx += 20;
                    int endIdx = resp.indexOf('\"', idx);
                    if (endIdx > idx) {
                        g_ubusToken = resp.substring(idx, endIdx);
                        g_ubusTokenExpires = now + 240000; // Cache for 4 minutes
                    }
                }
            }
            http.end();
        }
    }

    if (g_ubusToken.length() == 0) return;

    // 2. Query gsm.modem0 -> info
    if (http.begin(client, "http://192.168.2.1/ubus")) {
        http.addHeader("Content-Type", "application/json");
        String req = "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"call\",\"params\":[\"" + g_ubusToken + "\",\"gsm.modem0\",\"info\",{}]}";
        int code = http.POST(req);
        if (code == HTTP_CODE_OK) {
            String payload = http.getString();

            if (payload.indexOf("Access denied") >= 0 || payload.indexOf("Permission denied") >= 0) {
                g_ubusToken = ""; // Clear expired token to re-login next cycle
                http.end();
                return;
            }

            auto getJsonStr = [](const String& src, const char* key) -> String {
                int k = src.indexOf(key);
                if (k < 0) return "";
                int c = src.indexOf(':', k);
                if (c < 0) return "";
                int end = src.indexOf(',', c);
                int endB = src.indexOf('}', c);
                if (end < 0 || (endB > 0 && endB < end)) end = endB;
                if (end < 0) return "";
                String v = src.substring(c + 1, end);
                v.trim();
                v.replace("\"", "");
                return v;
            };

            String rsrp = getJsonStr(payload, "\"rsrp_value\"");
            String sinr = getJsonStr(payload, "\"sinr_value\"");
            String rsrq = getJsonStr(payload, "\"rsrq_value\"");
            String qual = getJsonStr(payload, "\"signal_quality_value\"");
            String mode = getJsonStr(payload, "\"net_mode_str\"");
            String band = getJsonStr(payload, "\"band_str\"");
            String prov = getJsonStr(payload, "\"provider_name\"");
            String ci   = getJsonStr(payload, "\"reg_ci\"");
            String temp = getJsonStr(payload, "\"temperature\"");

            if (rsrp.length() > 0) g_cellRsrp = rsrp.toInt();
            if (sinr.length() > 0) g_cellSinr = sinr.toInt();
            if (rsrq.length() > 0) g_cellRsrq = rsrq.toInt();
            if (qual.length() > 0) g_cellQual = qual.toInt();
            if (mode.length() > 0) g_cellMode = mode;
            if (prov.length() > 0) g_cellOperator = prov;
            if (ci.length() > 0)   g_cellId = ci;
            if (temp.length() > 0) g_cellTemp = temp.toFloat() / 10.0f;

            if (payload.indexOf("\"5G N1\"") > 0) {
                g_cellBand = (band.length() > 0 ? band + " + 5G N1" : "5G N1");
            } else if (band.length() > 0) {
                g_cellBand = band;
            }

            g_cellHasData = true;
            g_lastCellFetchMs = now;
            setLcdActivity("5G UBUS", TFT_GREEN);
            Serial.printf("[TRB500 📡] 5G: %s %s (%s) | RSRP: %d dBm | SINR: %d dB | Qual: %d%% | Cell: %s | Temp: %.1f°C\n",
                g_cellOperator.c_str(), g_cellMode.c_str(), g_cellBand.c_str(),
                g_cellRsrp, g_cellSinr, g_cellQual, g_cellId.c_str(), g_cellTemp);
        } else {
            Serial.printf("[TRB500 ⚠️] Fetch failed (HTTP %d)\n", code);
        }
        http.end();
    }

    // 3. Read real router speedtest results from /tmp/speedtest.json
    if (http.begin(client, "http://192.168.2.1/ubus")) {
        http.addHeader("Content-Type", "application/json");
        String stReq = "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"call\",\"params\":[\"" + g_ubusToken + "\",\"file\",\"read\",{\"path\":\"/tmp/speedtest.json\"}]}";
        int code = http.POST(stReq);
        if (code == HTTP_CODE_OK) {
            String stResp = http.getString();
            auto getVal = [](const String& src, const char* key) -> String {
                int k = src.indexOf(key);
                if (k < 0) return "";
                int c = src.indexOf(':', k);
                if (c < 0) return "";
                int end = src.indexOf(',', c);
                int endB = src.indexOf('}', c);
                if (end < 0 || (endB > 0 && endB < end)) end = endB;
                if (end < 0) return "";
                String v = src.substring(c + 1, end);
                v.trim();
                v.replace("\"", "");
                v.replace("\\", "");
                return v;
            };
            String dl = getVal(stResp, "avgDownloadSpeed");
            String ul = getVal(stResp, "avgUploadSpeed");
            String st = getVal(stResp, "state");
            static float lastReadDl = 0.0f;
            static float lastReadUl = 0.0f;
            if (dl.length() > 0 && dl != "0") g_cellDownMbps = (dl.toFloat() * 8.0f) / 1000000.0f;
            if (ul.length() > 0 && ul != "0") g_cellUpMbps = (ul.toFloat() * 8.0f) / 1000000.0f;
            if (st.length() > 0) g_cellSpeedState = st;
            if (g_cellDownMbps > 0.0f) {
                if (g_cellDownMbps != lastReadDl || g_cellUpMbps != lastReadUl || g_lastSpeedtestEpoch == 0) {
                    lastReadDl = g_cellDownMbps;
                    lastReadUl = g_cellUpMbps;
                    time_t cur = time(nullptr);
                    if (cur > 1700000000) {
                        g_lastSpeedtestEpoch = (uint32_t)cur;
                    }
                }
                Serial.printf("[TRB500 🚀] Router 5G Speedtest: ⬇️ %.2f Mbit/s | ⬆️ %.2f Mbit/s (%s) | Epoch: %lu\n",
                    g_cellDownMbps, g_cellUpMbps, g_cellSpeedState.c_str(), (unsigned long)g_lastSpeedtestEpoch);
            }
        }
        http.end();
    }
}

// Trigger an Ookla Speedtest directly on the Teltonika TRB500 Router
bool triggerRouterSpeedtest() {
    if (WiFi.status() != WL_CONNECTED) return false;
    fetchTeltonika5GMetrics(true);
    if (g_ubusToken.length() == 0) return false;

    WiFiClient client;
    client.setTimeout(4);
    HTTPClient http;
    http.setConnectTimeout(2500);
    http.setTimeout(3500);
    bool ok = false;
    if (http.begin(client, "http://192.168.2.1/ubus")) {
        http.addHeader("Content-Type", "application/json");
        String runReq = "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"call\",\"params\":[\"" + g_ubusToken + "\",\"speedtest\",\"run\",{}]}";
        int code = http.POST(runReq);
        if (code == HTTP_CODE_OK) {
            g_cellSpeedState = "TESTING_DOWNLOAD";
            ok = true;
            Serial.println("[TRB500 🚀] Native Ookla speedtest triggered on router!");
        }
        http.end();
    }
    return ok;
}

void mqttCallback(char* topic, byte* payload, unsigned int length) {
    String msg;
    for (unsigned int i = 0; i < length; i++) {
        msg += (char)payload[i];
    }
    Serial.printf("[MQTT RX] %s: %s\n", topic, msg.c_str());
    String t = String(topic);

    if (t == MQTT_TOPIC_WIFI_CMD || t == MQTT_TOPIC_CMD) {
        if (msg.indexOf("scan") >= 0) {
            triggerWifiScanAndPublish();
            return;
        }

        if (msg.indexOf("speedtest") >= 0 || msg.indexOf("speed") >= 0) {
            triggerRouterSpeedtest();
            measureLatency();
            fetchTeltonika5GMetrics(true);
            mqttClient.publish(MQTT_TOPIC_ACK, "{\"status\":\"ok\",\"action\":\"speedtest_triggered\"}");
            Serial.println("[MQTT 🚀] Remote speedtest triggered via MQTT command!");
            return;
        }

        // 12V LED Strip / Relay 2 NC commands
        if (msg.indexOf("strip_pulse") >= 0 || msg.indexOf("pulse_strip") >= 0) {
            triggerStripPulse(3);
            mqttClient.publish(MQTT_TOPIC_ACK, "{\"status\":\"ok\",\"action\":\"strip_pulse\",\"led_strip\":true}");
            Serial.println("[MQTT 🛸] 12V LED Strip pulse triggered via MQTT!");
            return;
        }

        // Parse JSON object if present
        StaticJsonDocument<256> doc;
        DeserializationError err = deserializeJson(doc, msg);

        if (!err && doc.containsKey("action")) {
            const char* act = doc["action"];

            if (strcmp(act, "strip") == 0 || strcmp(act, "ledstrip") == 0) {
                bool turnOn = true;
                if (doc.containsKey("state")) {
                    turnOn = doc["state"].as<bool>();
                } else if (doc.containsKey("on")) {
                    turnOn = doc["on"].as<bool>();
                } else {
                    turnOn = !g_led_strip_on;
                }
                setLedStrip(turnOn);
                char ack[140];
                snprintf(ack, sizeof(ack), "{\"status\":\"ok\",\"action\":\"strip\",\"relay\":2,\"led_strip\":%s}", turnOn ? "true" : "false");
                mqttClient.publish(MQTT_TOPIC_ACK, ack);
                Serial.printf("[MQTT 💡] 12V LED Strip commanded via MQTT JSON: %s\n", turnOn ? "ON" : "OFF");
                return;
            }

            if (strcmp(act, "inverter") == 0) {
                bool turnOn = doc.containsKey("state") ? doc["state"].as<bool>() : !g_relay1_inverter;
                setPlcRelay(0, turnOn);
                char ack[140];
                snprintf(ack, sizeof(ack), "{\"status\":\"ok\",\"action\":\"inverter\",\"relay\":1,\"inverter_on\":%s}", turnOn ? "true" : "false");
                mqttClient.publish(MQTT_TOPIC_ACK, ack);
                Serial.printf("[MQTT ⚡] Inverter relay commanded via MQTT JSON: %s\n", turnOn ? "ON" : "OFF");
                return;
            }

            if (strcmp(act, "autarky") == 0) {
                bool enable = doc.containsKey("state") ? doc["state"].as<bool>() : !g_autarkyMode;
                g_autarkyMode = enable;
                saveAutarkyPref(enable);
                g_lowVolt1200SinceMs = 0;
                g_lowVolt1170SinceMs = 0;
                g_recovVoltSinceMs = 0;
                g_checkin24hActive = false;
                g_checkin24hNotified = false;
                g_netOffSinceMs = 0;
                g_autarkyInBurst = false;
                g_autarkyTier = enable ? 1 : 0;
                g_autarkyCycleStartMs = millis();
                g_autarkyBurstStartMs = millis();
                if (enable) {
                    g_lastLocalButtonMs = 0;
                    if (g_relay1_inverter) setPlcRelay(0, false);
                }
                if (!g_relay3_net_on && g_netResetUntilMs == 0) setNetRouter(true);
                char ack[260];
                snprintf(ack, sizeof(ack),
                    "{\"status\":\"ok\",\"action\":\"autarky\",\"autarky_mode\":%s,\"autarky_tier\":%u,\"autarky_tier_str\":\"%s\",\"relay3_net\":%s,\"relay1_inverter\":%s}",
                    g_autarkyMode ? "true" : "false", (unsigned int)g_autarkyTier, getAutarkyTierStr(), g_relay3_net_on ? "true" : "false", g_relay1_inverter ? "true" : "false");
                mqttClient.publish(MQTT_TOPIC_ACK, ack);
                Serial.printf("[MQTT 🔋] Autarkie 2.0 commanded via MQTT: %s\n", enable ? "ON" : "OFF");
                return;
            }

            if (strcmp(act, "net") == 0) {
                if (doc.containsKey("state") && doc["state"].is<const char*>() && strcmp(doc["state"].as<const char*>(), "reset") == 0) {
                    mqttClient.publish(MQTT_TOPIC_ACK, "{\"status\":\"ok\",\"action\":\"net_reset\"}");
                    triggerNetRouterReset();
                    Serial.println("[MQTT 🔄] 12V Router Reset (Relay 3 NC) triggered via MQTT!");
                } else {
                    bool turnOn = doc.containsKey("state") ? doc["state"].as<bool>() : !g_relay3_net_on;
                    if (!turnOn) {
                        mqttClient.publish(MQTT_TOPIC_ACK, "{\"status\":\"blocked\",\"action\":\"net\",\"reason\":\"remote_off_disabled\",\"relay3_net\":true}");
                        Serial.println("[MQTT 🛡️] Blocked remote Relay 3 OFF (only reset/on allowed remotely).");
                        return;
                    }
                    g_checkin24hActive = false;
                    g_checkin24hNotified = false;
                    g_netOffSinceMs = 0;
                    setNetRouter(true);
                    char ack[140];
                    snprintf(ack, sizeof(ack), "{\"status\":\"ok\",\"action\":\"net\",\"relay\":3,\"relay3_net\":%s}", g_relay3_net_on ? "true" : "false");
                    mqttClient.publish(MQTT_TOPIC_ACK, ack);
                    Serial.printf("[MQTT 📡] 12V Router (Relay 3 NC) commanded via MQTT: ON\n");
                }
                return;
            }

            if (strcmp(act, "bytebeat") == 0) {
                int tuneId = doc.containsKey("tune") ? doc["tune"].as<int>() : 1;
                uint32_t dur = doc.containsKey("duration_sec") ? doc["duration_sec"].as<uint32_t>() : 10;
                if (tuneId <= 0) {
                    stopByteBeat();
                    mqttClient.publish(MQTT_TOPIC_ACK, "{\"status\":\"ok\",\"action\":\"bytebeat_stop\"}");
                } else {
                    startByteBeat(tuneId, dur);
                    char ack[140];
                    snprintf(ack, sizeof(ack), "{\"status\":\"ok\",\"action\":\"bytebeat\",\"tune\":%d,\"duration_sec\":%u}", tuneId, dur);
                    mqttClient.publish(MQTT_TOPIC_ACK, ack);
                }
                return;
            }
        }

        // Plaintext fallback handlers
        if (msg.indexOf("strip") >= 0 || msg.indexOf("ledstrip") >= 0 || msg.indexOf("relay2") >= 0) {
            bool turnOn = true;
            if (msg.indexOf("false") >= 0 || msg.indexOf("off") >= 0 || msg.indexOf("0") >= 0) {
                turnOn = false;
            } else if (msg.indexOf("toggle") >= 0) {
                turnOn = !g_led_strip_on;
            }
            setLedStrip(turnOn);
            char ack[140];
            snprintf(ack, sizeof(ack), "{\"status\":\"ok\",\"action\":\"strip\",\"relay\":2,\"led_strip\":%s}", turnOn ? "true" : "false");
            mqttClient.publish(MQTT_TOPIC_ACK, ack);
            Serial.printf("[MQTT 💡] 12V LED Strip commanded via MQTT text: %s\n", turnOn ? "ON" : "OFF");
            return;
        }

        // Inverter / Relay 1 NO commands
        if (msg.indexOf("inverter") >= 0 || msg.indexOf("relay1") >= 0) {
            bool turnOn = true;
            if (msg.indexOf("false") >= 0 || msg.indexOf("off") >= 0 || msg.indexOf("0") >= 0) {
                turnOn = false;
            } else if (msg.indexOf("toggle") >= 0) {
                turnOn = !g_relay1_inverter;
            }
            setPlcRelay(0, turnOn);
            char ack[140];
            snprintf(ack, sizeof(ack), "{\"status\":\"ok\",\"action\":\"inverter\",\"relay\":1,\"inverter_on\":%s}", turnOn ? "true" : "false");
            mqttClient.publish(MQTT_TOPIC_ACK, ack);
            Serial.printf("[MQTT ⚡] Inverter relay commanded via MQTT text: %s\n", turnOn ? "ON" : "OFF");
            return;
        }

        // Remote ByteBeat Chiptune Synthesizer Command Handler
        if (msg.indexOf("bytebeat") >= 0 || msg.indexOf("tune") >= 0 || msg.indexOf("sound") >= 0 || msg.indexOf("synth") >= 0) {
            int tuneId = 1;
            if (msg.indexOf("viznut") >= 0 || msg.indexOf("classic") >= 0) tuneId = 1;
            else if (msg.indexOf("sierpinski") >= 0 || msg.indexOf("fractal") >= 0) tuneId = 2;
            else if (msg.indexOf("cyber") >= 0 || msg.indexOf("funk") >= 0) tuneId = 3;
            else if (msg.indexOf("bitshift") >= 0 || msg.indexOf("madness") >= 0) tuneId = 4;
            else if (msg.indexOf("acid") >= 0 || msg.indexOf("303") >= 0) tuneId = 5;
            else if (msg.indexOf("stop") >= 0 || msg.indexOf("off") >= 0) tuneId = 0;
            else if (msg.indexOf("1") >= 0) tuneId = 1;
            else if (msg.indexOf("2") >= 0) tuneId = 2;
            else if (msg.indexOf("3") >= 0) tuneId = 3;
            else if (msg.indexOf("4") >= 0) tuneId = 4;
            else if (msg.indexOf("5") >= 0) tuneId = 5;

            uint32_t dur = 10;
            if (msg.indexOf("dur") >= 0) {
                // simple duration parsing
                int idx = msg.indexOf("dur");
                dur = msg.substring(idx + 4, idx + 8).toInt();
                if (dur == 0) dur = 10;
            }

            if (tuneId <= 0) {
                stopByteBeat();
                mqttClient.publish(MQTT_TOPIC_ACK, "{\"status\":\"ok\",\"action\":\"bytebeat_stop\"}");
            } else {
                startByteBeat(tuneId, dur);
                char ack[140];
                snprintf(ack, sizeof(ack), "{\"status\":\"ok\",\"action\":\"bytebeat\",\"tune\":%d,\"duration_sec\":%u}", tuneId, dur);
                mqttClient.publish(MQTT_TOPIC_ACK, ack);
            }
            return;
        }

        // Remote LED Command Handler
        String ack = applyLedCommand(msg, 8);
        mqttClient.publish(MQTT_TOPIC_ACK, ack.c_str());
    }
}

// Reconnect MQTT (non-blocking)
void reconnectMQTT() {
    if (WiFi.status() != WL_CONNECTED) return;
    if (mqttClient.connected()) return;

    static unsigned long lastAttempt = 0;
    if (millis() - lastAttempt > 15000) {
        lastAttempt = millis();
        String clientId = "RandeSolar-ESP32-" + String((uint32_t)ESP.getEfuseMac(), HEX);
        Serial.printf("[MQTT] Connecting to %s:%d...\n", MQTT_BROKER, MQTT_PORT);
        if (mqttClient.connect(clientId.c_str())) {
            Serial.println("[MQTT] Connected to HiveMQ Broker!");
            mqttClient.subscribe(MQTT_TOPIC_WIFI_CMD);
            mqttClient.subscribe(MQTT_TOPIC_CMD);
            triggerWifiScanAndPublish();
        } else {
            Serial.printf("[MQTT] Connect failed, rc=%d\n", mqttClient.state());
        }
    }
}

void updateNeoPixel() {
    uint32_t now = millis();

    // 0. Remote MQTT LED Override (8 seconds priority)
    if (now < g_ledOverrideUntilMs) {
        if (g_ledOverrideStrobe) {
            uint8_t step = (now / 70) % 6;
            switch (step) {
                case 0: setPixel(255, 0, 0); break;     // Red
                case 1: setPixel(0, 255, 0); break;     // Green
                case 2: setPixel(0, 0, 255); break;     // Blue
                case 3: setPixel(255, 220, 0); break;   // Yellow
                case 4: setPixel(255, 0, 220); break;   // Magenta
                default: setPixel(0, 0, 0); break;      // Off
            }
        } else {
            setPixel(g_ledOverrideR, g_ledOverrideG, g_ledOverrideB);
        }
        return;
    }

    // Subtle 40ms heartbeat wink when an MQTT packet is transmitted (every 5s)
    if (now - g_lastTxFlashMs < 40) {
        setPixel(0, 40, 40); // Soft Cyan TX pip
        return;
    }

    if (WiFi.status() != WL_CONNECTED) {
        // Calm solid dim red when Wi-Fi offline or connecting
        setPixel(10, 0, 0);
        return;
    }

    SolarData d;
    portENTER_CRITICAL(&g_mux);
    d = g_data;
    portEXIT_CRITICAL(&g_mux);

    if (!d.has_data || (now - d.last_seen_ms > 15000)) {
        // Calm solid dim amber when searching for Victron BLE beacon
        setPixel(8, 3, 0);
        return;
    }

    // 1. Solar Producing (> 0W): Warm Solar Gold/Yellow proportional to generation wattage (calm & dim)
    if (d.solar_power > 0) {
        uint8_t pwr = constrain(d.solar_power, 1, 75);
        uint8_t bright = map(pwr, 1, 75, 6, 25);
        setPixel(bright, (uint8_t)(bright * 0.72f), 0);
        return;
    }

    // 2. Battery / Charge State colors (calm, solid, non-jarring)
    switch (d.charge_state) {
        case 3: // Bulk charging -> Soft Violet/Purple
            setPixel(10, 2, 16);
            break;
        case 4: // Absorption -> Soft Cyan
            setPixel(0, 12, 16);
            break;
        case 5: // Float -> Soft Emerald Green
            setPixel(0, 16, 5);
            break;
        default: // Standby / Night / Off -> Soft, subtle deep Teal glow
            setPixel(0, 4, 8);
            break;
    }
}

// ==================== TELEGRAM BOT CLIENT ====================
String escapeJsonString(const String& s) {
    String out = "";
    out.reserve(s.length() + 32);
    for (size_t i = 0; i < s.length(); i++) {
        char c = s[i];
        if (c == '"') out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') continue;
        else out += c;
    }
    return out;
}

// ==================== SUPABASE CLOUD LOGGER ====================
void logToSupabase(const SolarData& d) {
    if (!d.has_data) return;

    if (WiFi.status() != WL_CONNECTED) {
        // Wi-Fi / Router is offline! Store directly into flash buffer
        storeOfflineRecord(d);
        return;
    }

    WiFiClientSecure secClient;
    secClient.setInsecure();
    secClient.setTimeout(6);
    secClient.setHandshakeTimeout(8);

    HTTPClient http;
    http.setConnectTimeout(4000);
    http.setTimeout(5000);
    if (http.begin(secClient, SUPABASE_URL)) {
        http.addHeader("Content-Type", "application/json");
        http.addHeader("apikey", SUPABASE_KEY);
        String authHeader = "Bearer " + String(SUPABASE_KEY);
        http.addHeader("Authorization", authHeader.c_str());
        http.addHeader("Prefer", "return=minimal");

        char p1Str[16], p2Str[16];
        if (g_dallasTemp1 > -50.0f) snprintf(p1Str, sizeof(p1Str), "%.1f", g_dallasTemp1);
        else strncpy(p1Str, "null", sizeof(p1Str));

        if (g_dallasTemp2 > -50.0f) snprintf(p2Str, sizeof(p2Str), "%.1f", g_dallasTemp2);
        else strncpy(p2Str, "null", sizeof(p2Str));

        float plcTemp = (g_plcInternalTemp > -50.0f) ? g_plcInternalTemp : temperatureRead();

        char json[980];
        if (g_wxHasData) {
            snprintf(json, sizeof(json),
                "{\"solar_power\":%u,\"battery_voltage\":%.2f,\"battery_current\":%.2f,"
                "\"yield_today_wh\":%lu,\"external_load\":%.2f,\"charge_state\":%u,\"state_str\":\"%s\","
                "\"charger_error\":%u,\"ble_rssi\":%d,\"wifi_rssi\":%d,"
                "\"net_mbps\":%.2f,\"net_up_mbps\":%.2f,\"net_ping_ms\":%u,\"gw_ping_ms\":%u,\"chip_temp\":%.1f,"
                "\"wx_temp\":%.1f,\"wx_solar_wm2\":%.1f,\"wx_cloud_pct\":%d,\"wx_rain_mm\":%.2f,"
                "\"wx_wind_kmh\":%.1f,\"wx_humidity\":%d,\"wx_pressure\":%.1f,"
                "\"temp_dallas1\":%s,\"temp_dallas2\":%s,\"temp_plc\":%.1f,"
                "\"autarky_tier\":%u,\"relay3_net\":%s}",
                d.solar_power,
                d.battery_voltage,
                d.battery_current,
                (unsigned long)d.yield_today_wh,
                d.external_load,
                d.charge_state,
                getChargeStateName(d.charge_state),
                d.charger_error,
                d.rssi,
                WiFi.RSSI(),
                g_cellDownMbps,
                g_cellUpMbps,
                (unsigned int)g_netPingMs,
                (unsigned int)g_gwPingMs,
                temperatureRead(),
                g_wxTemp,
                g_wxSolarWm2,
                g_wxCloudPct,
                g_wxRainMm,
                g_wxWindKmh,
                g_wxHumidity,
                g_wxPressure,
                p1Str,
                p2Str,
                plcTemp,
                (unsigned int)g_autarkyTier,
                g_relay3_net_on ? "true" : "false"
            );
        } else {
            snprintf(json, sizeof(json),
                "{\"solar_power\":%u,\"battery_voltage\":%.2f,\"battery_current\":%.2f,"
                "\"yield_today_wh\":%lu,\"external_load\":%.2f,\"charge_state\":%u,\"state_str\":\"%s\","
                "\"charger_error\":%u,\"ble_rssi\":%d,\"wifi_rssi\":%d,"
                "\"net_mbps\":%.2f,\"net_up_mbps\":%.2f,\"net_ping_ms\":%u,\"gw_ping_ms\":%u,\"chip_temp\":%.1f,"
                "\"temp_dallas1\":%s,\"temp_dallas2\":%s,\"temp_plc\":%.1f,"
                "\"autarky_tier\":%u,\"relay3_net\":%s}",
                d.solar_power,
                d.battery_voltage,
                d.battery_current,
                (unsigned int)d.yield_today_wh,
                d.external_load,
                d.charge_state,
                getChargeStateName(d.charge_state),
                d.charger_error,
                d.rssi,
                WiFi.RSSI(),
                g_cellDownMbps,
                g_cellUpMbps,
                (unsigned int)g_netPingMs,
                (unsigned int)g_gwPingMs,
                temperatureRead(),
                p1Str,
                p2Str,
                plcTemp,
                (unsigned int)g_autarkyTier,
                g_relay3_net_on ? "true" : "false"
            );
        }

        int code = http.POST((uint8_t*)json, strlen(json));
        if (code == 200 || code == 201) {
            g_lastNetHealthyMs = millis();
            setLcdActivity("CLOUD OK", TFT_CYAN);
            Serial.printf("[Supabase 💾] Logged row to cloud: %.2fV | %uW | %.1fA\n", d.battery_voltage, d.solar_power, d.battery_current);
        } else {
            setLcdActivity("CLOUD FAIL", TFT_RED);
            Serial.printf("[Supabase ⚠️] Insert failed (HTTP %d): %s\n", code, http.errorToString(code).c_str());
            // Router Wi-Fi is connected, but 5G cellular uplink is down: buffer to flash!
            storeOfflineRecord(d);
        }
        http.end();
    } else {
        Serial.println("[Supabase ⚠️] Connection failed (DNS or cellular offline). Buffering to flash...");
        storeOfflineRecord(d);
    }
}

// ==================== DAILY EVENING REPORT (20:00) ====================
void checkDailyEveningReport(const SolarData& d) {
    if (WiFi.status() != WL_CONNECTED || !d.has_data) return;

    time_t nowTime = time(nullptr);
    struct tm timeinfo;
    if (!localtime_r(&nowTime, &timeinfo)) return;
    if (timeinfo.tm_year < (2024 - 1900)) return; // NTP not synced yet

    // Reset daily counters at midnight
    if (g_currentMday != timeinfo.tm_mday) {
        g_currentMday = timeinfo.tm_mday;
        g_peakPowerToday = d.solar_power;
        g_minBattToday = d.battery_voltage;
        g_maxBattToday = d.battery_voltage;
    }

    // Trigger daily summary at 20:00 (8:00 PM) once per day
    if (timeinfo.tm_hour == 20 && g_lastReportDay != timeinfo.tm_mday) {
        g_lastReportDay = timeinfo.tm_mday;

        char report[500];
        float yieldKwh = d.yield_today_wh / 1000.0f;
        float minV = (g_minBattToday > 50.0f ? d.battery_voltage : g_minBattToday);
        float maxV = (g_maxBattToday < 5.0f ? d.battery_voltage : g_maxBattToday);

        snprintf(report, sizeof(report),
            "📊 *RandeSolar Tagesbericht* ☀️\n"
            "━━━━━━━━━━━━━━━━━━━━\n"
            "⚡ *Tagesertrag:* %.2f kWh (%lu Wh)\n"
            "🏆 *Spitzenleistung:* %u W\n"
            "🔋 *Batterie Min / Max:* %.2f V / %.2f V\n"
            "━━━━━━━━━━━━━━━━━━━━\n"
            "🌐 _Dashboard:_ https://randelab.github.io/RandeSolar/",
            yieldKwh,
            (unsigned long)d.yield_today_wh,
            g_peakPowerToday,
            minV,
            maxV
        );
        sendTelegramMessage(report);
        Serial.println("[Scheduler ⏰] 20:00 Evening Telegram report delivered to Marc!");
    }
}

void sendTelegramMessage(const String& text, const char* targetChatId) {
    if (WiFi.status() != WL_CONNECTED) return;

    WiFiClientSecure secClient;
    secClient.setInsecure();
    secClient.setTimeout(6);
    secClient.setHandshakeTimeout(8);

    HTTPClient http;
    http.setConnectTimeout(4000);
    http.setTimeout(5000);
    String url = "https://api.telegram.org/bot" + String(TELEGRAM_BOT_TOKEN) + "/sendMessage";
    if (http.begin(secClient, url)) {
        http.addHeader("Content-Type", "application/json");
        String payload = "{\"chat_id\":\"" + String(targetChatId) + "\",\"text\":\"" + escapeJsonString(text) + "\",\"parse_mode\":\"Markdown\"}";
        int code = http.POST(payload);
        g_telegramLastSendCode = code;
        if (code == 200) {
            g_lastNetHealthyMs = millis();
            Serial.printf("[Telegram ✈️] Message delivered (HTTP %d)\n", code);
        } else if (code == 400) {
            Serial.printf("[Telegram ⚠️] Markdown failed (HTTP 400), retrying plain text...\n");
            http.end();
            secClient.stop();
            delay(50);
            if (http.begin(secClient, url)) {
                http.addHeader("Content-Type", "application/json");
                String plain = "{\"chat_id\":\"" + String(targetChatId) + "\",\"text\":\"" + escapeJsonString(text) + "\"}";
                int retry = http.POST(plain);
                g_telegramLastSendCode = retry;
                Serial.printf("[Telegram ✈️] Plain text result: HTTP %d\n", retry);
            }
        } else if (code > 0) {
            Serial.printf("[Telegram ❌] Send failed HTTP %d\n", code);
        } else {
            Serial.printf("[Telegram ❌] Send failed: %s\n", http.errorToString(code).c_str());
        }
        http.end();
        secClient.stop();
    }
}

String generateHumanMoodReport(const SolarData& d) {
    if (!d.has_data) {
        return "🤖 *Ich fühle mich noch etwas einsam...* 📡\nIch suche gerade im Äther nach dem Bluetooth-Signal meines Victron MPPT 75|15. Sobald die ersten Funkpakete eintreffen, erzähle ich dir, wie es mir geht!";
    }

    float v = d.battery_voltage;
    uint16_t w = d.solar_power;
    float kwh = d.yield_today_wh / 1000.0f;
    float a = d.battery_current;
    float load = d.external_load;

    String story = "🤖 *RandeSolar Tagebuch • Wie ich mich fühle* 💬\n━━━━━━━━━━━━━━━━━━━━\n";

    if (w == 0) {
        // Night / Evening / Dark
        if (v >= 12.45f) {
            story += "🌙 *Entspannter Feierabend!*\n";
            story += "Hier im RandeLab ist es mucksmäuschenstill und meine Solarzellen schlafen tief und fest (0 W). ";
            story += "Mein 12V-Akkumulator fühlt sich mit gemächlichen *" + String(v, 2) + " V* pudelwohl – kein Stress, keine Hektik. ";
            if (kwh > 0.05f) {
                story += "Heute durfte ich insgesamt *" + String(kwh, 2) + " kWh* Sonnenlicht einsammeln. ";
            }
            story += "Meine Platine kühlt ab und ich träume friedlich von den ersten Photonen der Morgensonne. 😴✨";
        } else {
            story += "🥱 *Puh, ganz schön geschlaucht...*\n";
            story += "Es ist stockdunkel (0 W) und meine Batterie hat heute einiges einstecken müssen – steht gerade bei *" + String(v, 2) + " V*. ";
            story += "Meine Kondensatoren sehnen sich nach neuer Energie. Lass mich etwas verschnaufen, morgen früh gibt's hoffentlich wieder Sonne! 🔋";
        }
    } else if (w >= 30) {
        // High Solar Power
        story += "☀️🔥 *Mir ist herrlich warm!*\n";
        story += "Die Sonne knallt gerade mit satten *" + String(w) + " Watt* auf mein Panel! ";
        story += "Mein Victron MPPT jagt den maximalen Arbeitspunkt und schaufelt fleissig *" + String(a, 1) + " A* pure Naturkraft in den Akku (*" + String(v, 2) + " V*). ";
        story += "Heute haben wir schon *" + String(kwh, 2) + " kWh* im Kasten. So macht das mechatronische Leben Spass! 😎⚡";
    } else {
        // Moderate / Cloudy
        story += "⛅ *Gemütliches Schaffen im Halbschatten*\n";
        story += "Ein paar schüchterne Sonnenstrahlen schaffen es durch die Wolkendecke – gerade ernte ich *" + String(w) + " Watt*. ";
        story += "Aber Kleinvieh macht auch Mist: Bei *" + String(v, 2) + " V* nuckelt die Batterie entspannt an *" + String(a, 1) + " A*. ";
        story += "Tagesausbeute bisher: *" + String(kwh, 2) + " kWh*. Ich bleibe wachsam am Netz! 🧐";
    }

    if (d.charge_state == 5) {
        story += "\n\n🔋 *Status:* Der Speicher ist randvoll (Float, 100%)! Ich chille im grünen NeoPixel-Licht.";
    } else if (d.charge_state == 4) {
        int s = estimateBatterySoC(v, a, load, d.charge_state);
        story += "\n\n🔋 *Status:* Nachladephase (Absorption, ~" + String(s) + "%). Die letzten Elektronen werden schonend aufgenommen.";
    } else if (d.charge_state == 3 || a > 0.4f) {
        int s = estimateBatterySoC(v, a, load, d.charge_state);
        story += "\n\n🔋 *Status:* Hauptladung aktiv (Bulk, ~" + String(s) + "%). Mein Akku schluckt hungrig puren Sonnenstrom!";
    }

    if (load > 0.1f) {
        story += "\n💡 *Übrigens:* Am Lastanschluss saugt gerade jemand *" + String(load, 1) + " A* ab – schön, dass der Strom fliesst!";
    }

    story += "\n🌡️ *Silizium-Temperatur:* " + String(temperatureRead(), 1) + " °C";
    story += "\n━━━━━━━━━━━━━━━━━━━━\n📍 _Direkt aus dem ESP32-S3 Silizium-Gehirn_";
    return story;
}

void checkTelegramUpdates() {
    if (WiFi.status() != WL_CONNECTED) return;
    g_telegramLastCheckMs = millis();

    String response = "";
    {
        WiFiClientSecure secClient;
        secClient.setInsecure();
        secClient.setTimeout(6);
        secClient.setHandshakeTimeout(8);

        HTTPClient http;
        http.setConnectTimeout(4000);
        http.setTimeout(5000);
        String url = "https://api.telegram.org/bot" + String(TELEGRAM_BOT_TOKEN) + 
                     "/getUpdates?offset=" + String((long long)(g_lastTelegramUpdateId + 1)) + 
                     "&limit=5&timeout=0";

        if (http.begin(secClient, url)) {
            int code = http.GET();
            g_telegramLastHttpCode = code;
            if (code == 200) {
                response = http.getString();
                snprintf(g_telegramDebugLog, sizeof(g_telegramDebugLog), "HTTP 200 len=%d", (int)response.length());
            } else if (code > 0) {
                snprintf(g_telegramDebugLog, sizeof(g_telegramDebugLog), "HTTP %d", code);
                Serial.printf("[Telegram ⚠️] getUpdates HTTP %d\n", code);
            } else {
                snprintf(g_telegramDebugLog, sizeof(g_telegramDebugLog), "Err %d: %s", code, http.errorToString(code).c_str());
                Serial.printf("[Telegram ⚠️] getUpdates error: %s\n", http.errorToString(code).c_str());
            }
            http.end();
        } else {
            snprintf(g_telegramDebugLog, sizeof(g_telegramDebugLog), "http.begin failed");
        }
        secClient.stop();
    } // CRITICAL: secClient & http are destroyed HERE! lwIP socket and mbedTLS heap fully freed!

    if (response.length() == 0) return;

    delay(80); // Brief pause to let lwIP socket state settle before opening outgoing reply socket

    int idx = 0;
    while ((idx = response.indexOf("\"update_id\":", idx)) != -1) {
        int startId = idx + 12;
        int endId = response.indexOf(",", startId);
        if (endId != -1) {
            int64_t uid = atoll(response.substring(startId, endId).c_str());
            if (uid > g_lastTelegramUpdateId) g_lastTelegramUpdateId = uid;
        }
        
        int chatIdx = response.indexOf("\"chat\":{\"id\":", idx);
        String fromChatId = TELEGRAM_CHAT_ID;
        if (chatIdx != -1) {
            int chatStart = chatIdx + 13;
            int chatEnd = response.indexOf(",", chatStart);
            if (chatEnd != -1) {
                fromChatId = response.substring(chatStart, chatEnd);
            }
        }

        int textIdx = response.indexOf("\"text\":\"", idx);
        if (textIdx != -1) {
            int textStart = textIdx + 8;
            int textEnd = response.indexOf("\"", textStart);
            if (textEnd != -1) {
                String cmd = response.substring(textStart, textEnd);
                cmd.toLowerCase();
                g_telegramLastCmd = cmd;
                Serial.printf("[Telegram 📩] RX command: %s (Chat %s)\n", cmd.c_str(), fromChatId.c_str());
                        
                        if (cmd.startsWith("/status")) {
                            SolarData d;
                            portENTER_CRITICAL(&g_mux);
                            d = g_data;
                            portEXIT_CRITICAL(&g_mux);

                            char msg[860];
                            int soc = estimateBatterySoC(d.battery_voltage, d.battery_current, d.external_load, d.charge_state);
                            const char* socStage = (d.charge_state == 5) ? "Float" : (d.charge_state == 4) ? "Absorp." : (d.charge_state == 3 || d.battery_current > 0.4f) ? "Bulk" : "Ruhe";
                            unsigned long ageSec = d.has_data ? ((millis() - d.last_seen_ms) / 1000) : 999;
                            float minV = (g_minBattToday > 50.0f ? d.battery_voltage : g_minBattToday);
                            float maxV = (g_maxBattToday < 5.0f ? d.battery_voltage : g_maxBattToday);
                            float chipTemp = temperatureRead();
                            int wifiRssi = WiFi.RSSI();
                            int wifiQual = constrain(2 * (wifiRssi + 100), 0, 100);

                            char pwrLine[64];
                            if (d.panel_voltage > 1.0f) {
                                snprintf(pwrLine, sizeof(pwrLine), "%u W (%.1f V | Peak: %u W)", d.solar_power, d.panel_voltage, g_peakPowerToday);
                            } else {
                                snprintf(pwrLine, sizeof(pwrLine), "%u W (Peak: %u W)", d.solar_power, g_peakPowerToday);
                            }

                            snprintf(msg, sizeof(msg),
                                "☀️ *RandeSolar Kraftwerk Status* ⚡\n"
                                "━━━━━━━━━━━━━━━━━━━━\n"
                                "☀️ *Solar-Leistung:* %s\n"
                                "🔋 *Batteriespeicher:* %.2f V (~%d%% • %s)\n"
                                "📉 *Batterie Min / Max:* %.2f V / %.2f V\n"
                                "⚡ *Ladestrom:* %.1f A\n"
                                "💡 *Lastanschluß:* %.1f A\n"
                                "📊 *Tagesertrag:* %.2f kWh\n"
                                "🏷️ *Zustand:* %s (%s)\n"
                                "━━━━━━━━━━━━━━━━━━━━\n"
                                "🌐 *5G-Speed:* ⬇️ %.2f Mbit/s | ⬆️ %.2f Mbit/s\n"
                                "📡 *Mobilfunk:* %d dBm (SINR: %d dB • %s)\n"
                                "🏓 *Latenz:* %u ms (Router: %u ms)\n"
                                "📶 *WLAN:* %d dBm (%d%%, Ch %d)\n"
                                "🌡️ *ESP32:* %.1f °C (%u KB frei)\n"
                                "⏱️ *Letzter Empfang:* vor %lu Sek.\n"
                                "━━━━━━━━━━━━━━━━━━━━\n"
                                "📍 _ESP32-S3 Standalone Station_",
                                pwrLine,
                                d.battery_voltage,
                                soc,
                                socStage,
                                minV,
                                maxV,
                                d.battery_current,
                                d.external_load,
                                d.yield_today_wh / 1000.0f,
                                getChargeStateName(d.charge_state),
                                getChargeStateGerman(d.charge_state),
                                g_cellDownMbps,
                                g_cellUpMbps,
                                g_cellRsrp,
                                g_cellSinr,
                                g_cellBand.c_str(),
                                (unsigned int)g_netPingMs,
                                (unsigned int)g_gwPingMs,
                                wifiRssi,
                                wifiQual,
                                WiFi.channel(),
                                chipTemp,
                                (unsigned int)(ESP.getFreeHeap() / 1024),
                                ageSec
                            );
                            sendTelegramMessage(msg, fromChatId.c_str());
                        } else if (cmd.startsWith("/speed")) {
                            triggerRouterSpeedtest();
                            measureLatency();
                            fetchTeltonika5GMetrics(true);
                            int wifiRssi = WiFi.RSSI();
                            int wifiQual = constrain(2 * (wifiRssi + 100), 0, 100);
                            char spMsg[750];
                            if (g_cellHasData) {
                                snprintf(spMsg, sizeof(spMsg),
                                    "🚀 *RandeLab 5G Speedtest (TRB500 Ookla)* 🌐\n"
                                    "━━━━━━━━━━━━━━━━━━━━\n"
                                    "⬇️ *5G Download:* %.2f Mbit/s (TRB500 WAN)\n"
                                    "⬆️ *5G Upload:* %.2f Mbit/s\n"
                                    "🎚️ *Signal (RSRP):* %d dBm (SINR: %d dB)\n"
                                    "📶 *Bänder:* %s (%s)\n"
                                    "🏢 *Provider:* %s • Cell %s\n"
                                    "🌡️ *Router-Temp:* %.1f °C\n"
                                    "━━━━━━━━━━━━━━━━━━━━\n"
                                    "🏓 *Latenz:* %u ms (1.1.1.1) / %u ms (Router)\n"
                                    "📶 *WLAN:* %d dBm (%d%% • Ch %d)\n"
                                    "🌡️ *ESP32 Chip:* %.1f °C (%u KB frei)",
                                    g_cellDownMbps,
                                    g_cellUpMbps,
                                    g_cellRsrp, g_cellSinr,
                                    g_cellBand.c_str(), g_cellMode.c_str(),
                                    g_cellOperator.c_str(), g_cellId.c_str(),
                                    g_cellTemp,
                                    (unsigned int)g_netPingMs, (unsigned int)g_gwPingMs,
                                    wifiRssi, wifiQual, WiFi.channel(),
                                    temperatureRead(),
                                    (unsigned int)(ESP.getFreeHeap() / 1024)
                                );
                            } else {
                                snprintf(spMsg, sizeof(spMsg),
                                    "🚀 *RandeLab 5G Speed & Netzwerk-Diagnose* 🌐\n"
                                    "━━━━━━━━━━━━━━━━━━━━\n"
                                    "⬇️ *5G Download:* %.2f Mbit/s (TRB500 WAN)\n"
                                    "⬆️ *5G Upload:* %.2f Mbit/s\n"
                                    "🏓 *Internet-Ping (1.1.1.1):* %u ms\n"
                                    "🏠 *Router-Ping (%s):* %u ms\n"
                                    "🔍 *DNS Lookup:* %u ms\n"
                                    "⚡ *HTTP TTFB:* %u ms\n"
                                    "📶 *WLAN:* %d dBm (%d%% Qualität • Kanal %d)\n"
                                    "🌡️ *ESP32-S3 Chip:* %.1f °C (%u KB RAM frei)",
                                    g_cellDownMbps,
                                    g_cellUpMbps,
                                    (unsigned int)g_netPingMs,
                                    WiFi.gatewayIP().toString().c_str(),
                                    (unsigned int)g_gwPingMs,
                                    (unsigned int)g_dnsMs,
                                    (unsigned int)g_ttfbMs,
                                    wifiRssi,
                                    wifiQual,
                                    WiFi.channel(),
                                    temperatureRead(),
                                    (unsigned int)(ESP.getFreeHeap() / 1024)
                                );
                            }
                            sendTelegramMessage(spMsg, fromChatId.c_str());
                        } else if (cmd.startsWith("/mood") || cmd.startsWith("/feel") || cmd.startsWith("/wiegehts") || cmd.startsWith("/story") || cmd.startsWith("/tagebuch")) {
                            SolarData d;
                            portENTER_CRITICAL(&g_mux);
                            d = g_data;
                            portEXIT_CRITICAL(&g_mux);

                            String moodMsg = generateHumanMoodReport(d);
                            sendTelegramMessage(moodMsg, fromChatId.c_str());
                        } else if (cmd.startsWith("/weather") || cmd.startsWith("/wetter") || cmd.startsWith("/climate")) {
                            fetchMeteoSwissWeather(true);
                            if (g_wxHasData) {
                                char wxMsg[550];
                                snprintf(wxMsg, sizeof(wxMsg),
                                    "🌤️ *Mikroklima RandeLab (Ätzisloo 189)* 📍\n"
                                    "━━━━━━━━━━━━━━━━━━━━\n"
                                    "🌡️ *Aussentemperatur:* %.1f °C\n"
                                    "☀️ *Solare Einstrahlung:* %.0f W/m²\n"
                                    "🌫️ *Bewölkung / Hochnebel:* %d %%\n"
                                    "💧 *Luftfeuchtigkeit:* %d %%\n"
                                    "🌧️ *Niederschlag:* %.2f mm\n"
                                    "💨 *Wind:* %.1f km/h\n"
                                    "⏲️ *Luftdruck:* %.1f hPa\n"
                                    "━━━━━━━━━━━━━━━━━━━━\n"
                                    "🏔️ _47.7701°N, 8.5738°E • ~857m ü.M. (MeteoSwiss ICON)_",
                                    g_wxTemp, g_wxSolarWm2, g_wxCloudPct, g_wxHumidity, g_wxRainMm, g_wxWindKmh, g_wxPressure
                                );
                                sendTelegramMessage(wxMsg, fromChatId.c_str());
                            } else {
                                sendTelegramMessage("⚠️ Konnte Wetterdaten von Open-Meteo gerade nicht abrufen.", fromChatId.c_str());
                            }
                        } else if (cmd.startsWith("/autark")) {
                            if (cmd.indexOf("off") >= 0 || cmd.indexOf("aus") >= 0 || cmd.indexOf("0") >= 0) {
                                g_autarkyMode = false;
                                g_autarkyTier = 0;
                                g_autarkyInBurst = false;
                                g_lowVolt1200SinceMs = 0;
                                g_lowVolt1170SinceMs = 0;
                                g_recovVoltSinceMs = 0;
                                g_checkin24hActive = false;
                                g_checkin24hNotified = false;
                                g_netOffSinceMs = 0;
                                saveAutarkyPref(false);
                                if (!g_relay3_net_on && g_netResetUntilMs == 0) setNetRouter(true);
                                sendTelegramMessage("🏠 *Anwesend-Modus (Autarkie 2.0 AUS):*\n12V-Netz (Relais 3 NC) bleibt *dauerhaft EIN* — egal wie tief die Spannung unter Last fällt.", fromChatId.c_str());
                            } else if (cmd.indexOf("on") >= 0 || cmd.indexOf("ein") >= 0 || cmd.indexOf("1") >= 0) {
                                g_autarkyMode = true;
                                g_autarkyTier = 1;
                                g_autarkyInBurst = false;
                                g_lowVolt1200SinceMs = 0;
                                g_lowVolt1170SinceMs = 0;
                                g_recovVoltSinceMs = 0;
                                g_checkin24hActive = false;
                                g_checkin24hNotified = false;
                                g_netOffSinceMs = 0;
                                g_autarkyCycleStartMs = millis();
                                g_autarkyBurstStartMs = millis();
                                saveAutarkyPref(true);
                                g_lastLocalButtonMs = 0;
                                if (g_relay1_inverter) setPlcRelay(0, false);
                                if (!g_relay3_net_on && g_netResetUntilMs == 0) setNetRouter(true);
                                sendTelegramMessage("🔋 *Autarkie 2.0 AKTIVIERT (12V Relais 3 NC):*\n• `>= 12.00 V`: 24/7 Live\n• `11.70–12.00 V`: Tag Sonne=AN, Nacht *5m/55m*\n• `< 11.70 V`: Frostschutz-Schlaf\n• ⚡ Inverter (R1) automatisch *AUS* geschaltet", fromChatId.c_str());
                            } else {
                                char autarkMsg[520];
                                snprintf(autarkMsg, sizeof(autarkMsg),
                                    "🔋 *RandeSolar Autarkie 2.0* 🌲\n"
                                    "━━━━━━━━━━━━━━━━━━━━\n"
                                    "⚙️ *Modus:* %s (`%s`)\n"
                                    "📡 *12V-Netz (R3):* %s\n"
                                    "⚡ *Inverter (R1):* %s\n"
                                    "☀️ *Solar-Bonus:* %s\n"
                                    "🛡️ *Watchdog:* %u Reconn • %u Auto-Rst\n"
                                    "📏 *Schwellen:* `12.0V` Eco | `11.7V` Sleep\n"
                                    "━━━━━━━━━━━━━━━━━━━━\n"
                                    "Befehle: `/autarky on` | `/autarky off` | `/net reset`",
                                    g_autarkyMode ? "AKTIV" : "ANWESEND (24/7)",
                                    getAutarkyTierStr(),
                                    g_relay3_net_on ? "EIN (NC, 0W)" : "AUS (Sleep)",
                                    g_relay1_inverter ? "EIN (230V)" : "AUS (0W)",
                                    isSolarDayActive() ? "AKTIV (Tag)" : "Nacht",
                                    (unsigned int)g_wifiReconnectCount,
                                    (unsigned int)g_netResetCount
                                );
                                sendTelegramMessage(autarkMsg, fromChatId.c_str());
                            }
                        } else if (cmd.startsWith("/inverter") || cmd.startsWith("/inv") || cmd.startsWith("/230v")) {
                            bool turnOn = true;
                            if (cmd.indexOf("off") >= 0 || cmd.indexOf("aus") >= 0 || cmd.indexOf("0") >= 0) {
                                turnOn = false;
                            } else if (cmd.indexOf("toggle") >= 0) {
                                turnOn = !g_relay1_inverter;
                            }
                            setPlcRelay(0, turnOn);
                            if (turnOn) {
                                if (g_autarkyMode) {
                                    g_autarkyBurstStartMs = millis();
                                    g_autarkyInBurst = true;
                                }
                                sendTelegramMessage("⚡ *Inverter (Relay 1) MANUELL EINGESCHALTET!*\n230V Netz ist aktiv.", fromChatId.c_str());
                            } else {
                                g_autarkyInBurst = false;
                                sendTelegramMessage("💤 *Inverter (Relay 1) MANUELL AUSGESCHALTET!*\n230V Netz stromlos (0W Standby).", fromChatId.c_str());
                            }
                        } else if (cmd.startsWith("/net")) {
                            if (cmd.indexOf("reset") >= 0 || cmd.indexOf("restart") >= 0) {
                                sendTelegramMessage("🔄 *12V Router (Relais 3 NC) wird neu gestartet (4s Aus)...*", fromChatId.c_str());
                                triggerNetRouterReset();
                            } else if (cmd.indexOf("off") >= 0 || cmd.indexOf("aus") >= 0 || cmd.indexOf("0") >= 0) {
                                sendTelegramMessage("🛡️ *Sicherheitssperre:* Dauerhaftes Ausschalten von Relais 3 per Fernbefehl ist deaktiviert (Aussperr-Schutz).\nNutze `/net reset` (4s Neustart) oder `/autarky on` (automatischer Spar-Takt mit 24h Check-in).", fromChatId.c_str());
                            } else if (cmd.indexOf("on") >= 0 || cmd.indexOf("ein") >= 0 || cmd.indexOf("1") >= 0) {
                                g_checkin24hActive = false;
                                g_checkin24hNotified = false;
                                g_netOffSinceMs = 0;
                                setNetRouter(true);
                                sendTelegramMessage("📡 *12V Router (Relais 3 NC) EINGESCHALTET.*", fromChatId.c_str());
                            } else {
                                sendTelegramMessage(g_relay3_net_on
                                    ? "📡 *12V Router (Relais 3 NC):* EIN (NC, 0W Spule)\nBefehle: `/net reset` | `/net on`"
                                    : "📴 *12V Router (Relais 3 NC):* AUS (24h Auto-Checkin aktiv)\nBefehle: `/net on` | `/net reset`",
                                    fromChatId.c_str());
                            }
                        } else if (cmd.startsWith("/ping")) {
                            sendTelegramMessage("🏓 *Pong!* RandeSolar ESP32-S3 ist online und empfängt Bluetooth-Telemetrie.", fromChatId.c_str());
                        } else if (cmd.startsWith("/start") || cmd.startsWith("/help") || cmd.startsWith("/hilfe")) {
                            sendTelegramMessage(
                                "☀️ *Willkommen beim RandeSolar Bot!* ⚡\n\n"
                                "Verfügbare Befehle:\n"
                                "• /status - Technische Zahlen & Messwerte\n"
                                "• /autarky - Autarkie-Modus (5m/1h) Status & Steuerung 🔋\n"
                                "• /net - 12V Router 4s Reset & Status 🔄\n"
                                "• /inverter - Inverter [on/off] manuell schalten ⚡\n"
                                "• /weather - Lokales Wetter & Solarstrahlung 🌤️\n"
                                "• /mood - Wie ich mich heute fühle (Tagebuch) 💬\n"
                                "• /speed - 5G Ookla-Speedtest (TRB500 Gateway) 🚀\n"
                                "• /ping - Verbindungsstatus prüfen 🏓\n\n"
                                "🌐 Live-Dashboard: https://randelab.github.io/RandeSolar/",
                                fromChatId.c_str()
                            );
                        }
                    }
                }
                idx = response.indexOf("\"update_id\":", idx + 12);
    }
}

// ==================== STAMPLC WI-FI MENU & MANAGER ====================
static int g_selectedWifiIdx = 0;

void drawWifiMenu(int selected, int countdownSec) {
    auto& dsp = getDisplayTarget();
    dsp.startWrite();
    dsp.fillScreen(TFT_BLACK);

    dsp.setTextColor(TFT_CYAN, TFT_BLACK);
    dsp.setTextSize(1);
    dsp.setCursor(4, 3);
    dsp.print("WI-FI SELECTOR • RandeSolar");
    dsp.drawFastHLine(0, 14, 240, TFT_DARKGREY);

    int totalOptions = NUM_KNOWN_NETWORKS + 2; // networks + Auto-Scan + Cancel

    for (size_t i = 0; i < NUM_KNOWN_NETWORKS; i++) {
        int y = 17 + (i * 20);
        if ((int)i == selected) {
            dsp.fillRect(2, y - 2, 236, 18, TFT_NAVY);
            dsp.setTextColor(TFT_YELLOW, TFT_NAVY);
            dsp.setTextSize(2);
            dsp.setCursor(4, y);
            dsp.printf("> %s", KNOWN_NETWORKS[i].ssid);
        } else {
            dsp.setTextColor(TFT_WHITE, TFT_BLACK);
            dsp.setTextSize(2);
            dsp.setCursor(4, y);
            dsp.printf("  %s", KNOWN_NETWORKS[i].ssid);
        }
    }

    // Auto-scan option
    int autoY = 17 + (NUM_KNOWN_NETWORKS * 20);
    if (selected == (int)NUM_KNOWN_NETWORKS) {
        dsp.fillRect(2, autoY - 2, 236, 18, TFT_NAVY);
        dsp.setTextColor(TFT_YELLOW, TFT_NAVY);
        dsp.setTextSize(2);
        dsp.setCursor(4, autoY);
        dsp.print("> [AUTO-SCAN]");
    } else {
        dsp.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
        dsp.setTextSize(2);
        dsp.setCursor(4, autoY);
        dsp.print("  [AUTO-SCAN]");
    }

    // Cancel option
    int cancelY = 17 + ((NUM_KNOWN_NETWORKS + 1) * 20);
    if (cancelY <= 100) {
        if (selected == (int)NUM_KNOWN_NETWORKS + 1) {
            dsp.fillRect(2, cancelY - 2, 236, 18, TFT_MAROON);
            dsp.setTextColor(TFT_WHITE, TFT_MAROON);
            dsp.setTextSize(2);
            dsp.setCursor(4, cancelY);
            dsp.print("> [CANCEL / EXIT]");
        } else {
            dsp.setTextColor(TFT_RED, TFT_BLACK);
            dsp.setTextSize(2);
            dsp.setCursor(4, cancelY);
            dsp.print("  [CANCEL / EXIT]");
        }
    }

    dsp.drawFastHLine(0, 116, 240, TFT_DARKGREY);
    dsp.setTextColor(TFT_ORANGE, TFT_BLACK);
    dsp.setTextSize(1);
    dsp.setCursor(4, 122);
    if (countdownSec >= 0) {
        dsp.printf("[A]Up [B]Select [C]Dn • Auto:%ds", countdownSec);
    } else {
        dsp.print("[A] Up    [B] Select    [C] Down");
    }

    dsp.endWrite();
    if (g_canvas_ready) {
        g_canvas.pushSprite(0, 0);
    }
}

bool connectToWifi(const char* ssid, const char* pass) {
    auto& dsp = M5StamPLC.Display();
    dsp.fillScreen(TFT_BLACK);
    dsp.setTextColor(TFT_CYAN, TFT_BLACK);
    dsp.setTextSize(1);
    dsp.setCursor(6, 16);
    dsp.print("Connecting to Wi-Fi:");
    dsp.setTextColor(TFT_YELLOW, TFT_BLACK);
    dsp.setTextSize(2);
    dsp.setCursor(6, 34);
    dsp.print(ssid);

    g_activeSsid = ssid;
    g_activePass = pass;

    WiFi.disconnect(true);
    delay(100);
    WiFi.mode(WIFI_STA);
    WiFi.persistent(false);
    WiFi.setAutoReconnect(true);
    WiFi.begin(ssid, pass);

    Serial.printf("[WiFi] Connecting to '%s'", ssid);
    int attempts = 0;
    while (WiFi.status() != WL_CONNECTED && attempts < 28) {
        feedWdt();
        delay(350);
        Serial.print(".");
        M5StamPLC.setStatusLight(0, 0, (attempts % 2) ? 60 : 10);
        dsp.fillRect(6 + (attempts * 7), 70, 5, 12, TFT_CYAN);
        attempts++;
    }

    if (WiFi.status() == WL_CONNECTED) {
        g_activeSsid = ssid;
        g_activePass = pass;
        saveLastWifiPref(ssid, pass);
        Serial.printf("[WiFi OK] Connected to '%s'! IP: %s\n", ssid, WiFi.localIP().toString().c_str());
        M5StamPLC.setStatusLight(0, 80, 20);
        M5StamPLC.tone(1400, 80);
        dsp.setTextColor(TFT_GREEN, TFT_BLACK);
        dsp.setTextSize(1);
        dsp.setCursor(6, 95);
        dsp.printf("CONNECTED! IP: %s", WiFi.localIP().toString().c_str());
        delay(1000);
        return true;
    } else {
        Serial.printf("[WiFi FAIL] Failed to connect to '%s'\n", ssid);
        M5StamPLC.setStatusLight(80, 0, 0);
        M5StamPLC.tone(600, 150);
        dsp.setTextColor(TFT_RED, TFT_BLACK);
        dsp.setTextSize(1);
        dsp.setCursor(6, 95);
        dsp.print("FAILED! Check Password.");
        delay(1200);
        return false;
    }
}

bool autoScanAndConnect() {
    auto& dsp = M5StamPLC.Display();
    dsp.fillScreen(TFT_BLACK);
    dsp.setTextColor(TFT_CYAN, TFT_BLACK);
    dsp.setTextSize(1);
    dsp.setCursor(6, 20);
    dsp.print("Scanning Wi-Fi airwaves...");

    WiFi.mode(WIFI_STA);
    WiFi.disconnect();
    delay(100);
    int n = WiFi.scanNetworks();
    Serial.printf("[WiFi] Found %d networks in range\n", n);

    int bestMatchIdx = -1;
    int bestRssi = -999;

    for (int i = 0; i < n; i++) {
        String foundSsid = WiFi.SSID(i);
        int rssi = WiFi.RSSI(i);
        for (size_t k = 0; k < NUM_KNOWN_NETWORKS; k++) {
            if (foundSsid == KNOWN_NETWORKS[k].ssid) {
                Serial.printf("[WiFi 🎯] Matched '%s' (%s) RSSI: %d dBm\n", KNOWN_NETWORKS[k].ssid, KNOWN_NETWORKS[k].label, rssi);
                if (rssi > bestRssi) {
                    bestRssi = rssi;
                    bestMatchIdx = k;
                }
            }
        }
    }

    if (bestMatchIdx >= 0) {
        return connectToWifi(KNOWN_NETWORKS[bestMatchIdx].ssid, KNOWN_NETWORKS[bestMatchIdx].pass);
    }

    String savedSsid, savedPass;
    if (loadLastWifiPref(savedSsid, savedPass)) {
        Serial.printf("[WiFi ⚠️] None of known SSIDs found in scan. Trying last-saved '%s'...\n", savedSsid.c_str());
        return connectToWifi(savedSsid.c_str(), savedPass.c_str());
    }

    size_t fallbackIdx = (NUM_KNOWN_NETWORKS > 1) ? 1 : 0; // Default to RandeLab Mountain
    Serial.printf("[WiFi ⚠️] None of known SSIDs found in scan. Trying default '%s'...\n", KNOWN_NETWORKS[fallbackIdx].ssid);
    return connectToWifi(KNOWN_NETWORKS[fallbackIdx].ssid, KNOWN_NETWORKS[fallbackIdx].pass);
}

void promptWifiMenu(bool isBoot) {
    int totalOptions = NUM_KNOWN_NETWORKS + 2; // networks + Auto-Scan + Cancel
    int selected = NUM_KNOWN_NETWORKS; // Default: [AUTO-SCAN]
    unsigned long startMs = millis();
    int countdown = isBoot ? 4 : -1;

    drawWifiMenu(selected, countdown);

    while (true) {
        feedWdt();
        M5StamPLC.update();
        if (countdown >= 0) {
            int remaining = 4 - (int)((millis() - startMs) / 1000);
            if (remaining != countdown) {
                countdown = remaining;
                if (countdown < 0) break; // Timeout -> proceed with auto
                drawWifiMenu(selected, countdown);
            }
        }

        if (M5StamPLC.BtnA().wasClicked()) {
            selected = (selected - 1 + totalOptions) % totalOptions;
            M5StamPLC.tone(1800, 30);
            countdown = -1; // Cancel countdown on user touch
            drawWifiMenu(selected, -1);
        }
        if (M5StamPLC.BtnC().wasClicked()) {
            selected = (selected + 1) % totalOptions;
            M5StamPLC.tone(1400, 30);
            countdown = -1;
            drawWifiMenu(selected, -1);
        }
        if (M5StamPLC.BtnB().wasClicked()) {
            M5StamPLC.tone(2000, 60);
            break;
        }
        delay(15);
    }

    if (selected == (int)NUM_KNOWN_NETWORKS + 1) {
        // CANCEL selected! Return directly to dashboard!
        Serial.println("[WiFi] Wi-Fi Menu Cancelled. Resuming normal dashboard.");
        renderLcdDashboard();
        return;
    }

    if (selected < (int)NUM_KNOWN_NETWORKS) {
        connectToWifi(KNOWN_NETWORKS[selected].ssid, KNOWN_NETWORKS[selected].pass);
    } else {
        autoScanAndConnect();
    }
    renderLcdDashboard();
}

// ==================== STAMPLC CONTROL MENU ([C] ON PAGE 1) ====================
void drawControlMenu(int selected) {
    auto& dsp = getDisplayTarget();
    dsp.startWrite();
    dsp.fillScreen(TFT_BLACK);

    dsp.setTextColor(TFT_CYAN, TFT_BLACK);
    dsp.setTextSize(1);
    dsp.setCursor(4, 3);
    dsp.printf("CONTROL MENU • %s", getAutarkyTierStr());
    dsp.drawFastHLine(0, 14, 240, TFT_DARKGREY);

    char items[6][28];
    snprintf(items[0], sizeof(items[0]), "Autarkie 2.0: %s", g_autarkyMode ? "ON" : "OFF");
    snprintf(items[1], sizeof(items[1]), "12V Net (R3): %s", g_relay3_net_on ? "ON" : "OFF");
    snprintf(items[2], sizeof(items[2]), "Net Reset (4s)");
    snprintf(items[3], sizeof(items[3]), "Inverter(R1): %s", g_relay1_inverter ? "ON" : "OFF");
    snprintf(items[4], sizeof(items[4]), "LED Strip(R2):%s", g_led_strip_on ? "ON" : "OFF");
    snprintf(items[5], sizeof(items[5]), "[EXIT]");

    for (int i = 0; i < 6; i++) {
        int y = 17 + (i * 16);
        if (i == selected) {
            dsp.fillRect(2, y - 1, 236, 15, i == 5 ? TFT_MAROON : TFT_NAVY);
            dsp.setTextColor(TFT_YELLOW, i == 5 ? TFT_MAROON : TFT_NAVY);
            dsp.setTextSize(1);
            dsp.setCursor(8, y + 3);
            dsp.printf("> %s", items[i]);
        } else {
            dsp.setTextColor(i == 5 ? TFT_RED : TFT_WHITE, TFT_BLACK);
            dsp.setTextSize(1);
            dsp.setCursor(8, y + 3);
            dsp.printf("  %s", items[i]);
        }
    }

    dsp.drawFastHLine(0, 116, 240, TFT_DARKGREY);
    dsp.setTextColor(TFT_ORANGE, TFT_BLACK);
    dsp.setTextSize(1);
    dsp.setCursor(4, 122);
    dsp.print("[A] Up    [B] Select    [C] Down");

    dsp.endWrite();
    if (g_canvas_ready) g_canvas.pushSprite(0, 0);
}

void promptControlMenu() {
    const int TOTAL = 6;
    int selected = 0;
    unsigned long lastTouchMs = millis();
    drawControlMenu(selected);

    while (millis() - lastTouchMs < 30000UL) {
        feedWdt();
        M5StamPLC.update();
        server.handleClient();
        ArduinoOTA.handle();

        if (M5StamPLC.BtnA().wasClicked()) {
            g_lastLocalButtonMs = millis();
            if (g_relay1_inverter) g_lastInverterActivityMs = millis();
            selected = (selected - 1 + TOTAL) % TOTAL;
            lastTouchMs = millis();
            M5StamPLC.tone(1800, 30);
            drawControlMenu(selected);
        }
        if (M5StamPLC.BtnC().wasClicked()) {
            g_lastLocalButtonMs = millis();
            if (g_relay1_inverter) g_lastInverterActivityMs = millis();
            selected = (selected + 1) % TOTAL;
            lastTouchMs = millis();
            M5StamPLC.tone(1400, 30);
            drawControlMenu(selected);
        }
        if (M5StamPLC.BtnB().wasClicked()) {
            g_lastLocalButtonMs = millis();
            if (g_relay1_inverter) g_lastInverterActivityMs = millis();
            lastTouchMs = millis();
            M5StamPLC.tone(2000, 60);
            if (selected == 0) {
                g_autarkyMode = !g_autarkyMode;
                saveAutarkyPref(g_autarkyMode);
                g_lowVolt1200SinceMs = 0;
                g_lowVolt1170SinceMs = 0;
                g_recovVoltSinceMs = 0;
                g_checkin24hActive = false;
                g_checkin24hNotified = false;
                g_netOffSinceMs = 0;
                g_autarkyInBurst = false;
                g_autarkyTier = g_autarkyMode ? 1 : 0;
                g_autarkyCycleStartMs = millis();
                g_autarkyBurstStartMs = millis();
                if (g_autarkyMode) {
                    g_lastLocalButtonMs = 0;
                    if (g_relay1_inverter) setPlcRelay(0, false);
                }
                if (!g_relay3_net_on && g_netResetUntilMs == 0) setNetRouter(true);
                drawControlMenu(selected);
            } else if (selected == 1) {
                g_checkin24hActive = false;
                g_checkin24hNotified = false;
                g_netOffSinceMs = 0;
                setNetRouter(!g_relay3_net_on);
                drawControlMenu(selected);
            } else if (selected == 2) {
                triggerNetRouterReset();
                break;
            } else if (selected == 3) {
                setPlcRelay(0, !g_relay1_inverter);
                drawControlMenu(selected);
            } else if (selected == 4) {
                setLedStrip(!g_led_strip_on);
                drawControlMenu(selected);
            } else {
                break;
            }
        }
        delay(15);
    }
    g_lastPageTouchMs = millis();
    renderLcdDashboard();
}

void maintainWiFiConnection() {
    if (WiFi.status() == WL_CONNECTED) {
        if (!g_wifiWasConnected) {
            g_wifiWasConnected = true;
            if (g_wifiRetryAttempts > 0) {
                g_wifiReconnectCount++;
                g_wifiRetryAttempts = 0;
            }
            if (!g_netServicesStarted) {
                MDNS.begin(MDNS_HOST);
                setupOTA();
                configTime(3600, 3600, "pool.ntp.org", "time.google.com");
                g_netServicesStarted = true;
            } else {
                MDNS.end();
                MDNS.begin(MDNS_HOST);
                if (time(nullptr) < 1700000000) {
                    configTime(3600, 3600, "pool.ntp.org", "time.google.com");
                }
            }
            if (g_activeSsid == WiFi.SSID()) {
                saveLastWifiPref(WiFi.SSID().c_str(), g_activePass.c_str());
            }
            Serial.printf("[WiFi ✅] Connected/Reconnected! IP: %s (reconnects=%u)\n",
                WiFi.localIP().toString().c_str(), (unsigned int)g_wifiReconnectCount);
            setLcdActivity("WIFI OK", TFT_GREEN);
        }
        return;
    }

    // Disconnected
    if (g_wifiWasConnected) {
        g_wifiWasConnected = false;
        g_lastWifiRetryMs = millis();
        Serial.println("[WiFi ⚠️] Connection lost! Watchdog armed.");
        setLcdActivity("WIFI LOST", TFT_RED);
        return;
    }

    if (millis() - g_lastWifiRetryMs >= 25000UL) {
        g_lastWifiRetryMs = millis();
        g_wifiRetryAttempts++;
        if (g_wifiRetryAttempts == 1) {
            if (g_activeSsid.length() == 0) {
                String savedSsid, savedPass;
                if (loadLastWifiPref(savedSsid, savedPass)) {
                    g_activeSsid = savedSsid;
                    g_activePass = savedPass;
                } else {
                    size_t fallbackIdx = (NUM_KNOWN_NETWORKS > 1) ? 1 : 0;
                    g_activeSsid = KNOWN_NETWORKS[fallbackIdx].ssid;
                    g_activePass = KNOWN_NETWORKS[fallbackIdx].pass;
                }
            }
        } else {
            size_t idx = (g_wifiRetryAttempts - 1) % NUM_KNOWN_NETWORKS;
            g_activeSsid = KNOWN_NETWORKS[idx].ssid;
            g_activePass = KNOWN_NETWORKS[idx].pass;
        }
        const char* targetSsid = g_activeSsid.c_str();
        const char* targetPass = g_activePass.c_str();
        if (g_wifiRetryAttempts % 4 == 0) {
            WiFi.disconnect(true, true);
            delay(50);
            WiFi.mode(WIFI_OFF);
            delay(100);
            WiFi.mode(WIFI_STA);
            WiFi.persistent(false);
            WiFi.setAutoReconnect(true);
            Serial.printf("[WiFi 🔄] Hard STA driver reset & reconnect attempt #%u to '%s'...\n",
                (unsigned int)g_wifiRetryAttempts, targetSsid);
        } else {
            WiFi.disconnect(false);
            Serial.printf("[WiFi 🔄] Watchdog reconnect attempt #%u to '%s'...\n",
                (unsigned int)g_wifiRetryAttempts, targetSsid);
        }
        WiFi.begin(targetSsid, targetPass);
        setLcdActivity("WIFI RETRY", TFT_YELLOW);
    }
}

void setup() {
    Serial.begin(115200);
    delay(500);

    // Load persisted Autarky & Inverter preferences from NVS
    g_autarkyMode = loadAutarkyPref();
    bool savedInv = loadInverterPref();
    bool restoreInv = (!g_autarkyMode && savedInv && esp_reset_reason() != ESP_RST_BROWNOUT);
    Serial.printf("[Autarky 💾] Loaded persisted mode from NVS: %s | inv_on=%s (restore=%s)\n",
                  g_autarkyMode ? "ON" : "OFF", savedInv ? "ON" : "OFF", restoreInv ? "YES" : "NO");

    // Initialize M5StamPLC hardware (LCD, Relays, Inputs, Buttons, Buzzer)
    M5StamPLC.begin();
    M5StamPLC.Display().setRotation(0); // Upright (Rotated 90 deg anticlockwise from 1)
    M5StamPLC.Display().setBrightness(180);
    M5StamPLC.Display().fillScreen(TFT_BLACK);

    // Double-buffered M5Canvas Sprite for 100% flicker-free rendering
    if (g_canvas.createSprite(240, 135)) {
        g_canvas_ready = true;
        Serial.println("[Display 🎨] Allocated 240x135 M5Canvas buffer - Zero-Flicker double buffering active!");
    } else {
        Serial.println("[Display ⚠️] M5Canvas allocation failed - falling back to direct rendering");
    }

    // Initial relay states: restore Inverter ON only in Presence mode if saved & not brownout
    if (restoreInv) {
        g_relay1_inverter = true;
        g_lastInverterActivityMs = millis();
        M5StamPLC.writePlcRelay(0, true);
        Serial.println("[Boot ⚡] Restored Presence Mode -> Relay 1 (Inverter) ON from NVS!");
    } else {
        g_relay1_inverter = false;
        M5StamPLC.writePlcRelay(0, false);
    }
    M5StamPLC.writePlcRelay(1, false);
    M5StamPLC.writePlcRelay(2, false);

    // Initial soft blue startup
    setPixel(0, 10, 30);

    // Boot chime on StamPLC buzzer
    M5StamPLC.tone(523, 60); delay(70);
    M5StamPLC.tone(659, 60); delay(70);
    M5StamPLC.tone(784, 80); delay(90);
    M5StamPLC.noTone();

    // Initialize local LittleFS flash memory for offline logging
    initOfflineStorage();

    // Configure ADC1 for Solar Panel Voltage Divider
    analogSetPinAttenuation(SOLAR_ADC_PIN, ADC_11db);

    // Initialize Dallas 1-Wire bus on Port A (GPIO 1)
    scanDallasSensors();

    Serial.println("\n========================================");
    Serial.println("  RandeSolar StamPLC • Victron MPPT & Inverter Guard");
    Serial.printf("  MQTT Broker:   %s:%d\n", MQTT_BROKER, MQTT_PORT);
    Serial.println("========================================\n");

    // Auto-detect & connect to strongest known Wi-Fi network on boot (non-blocking fallback)
    if (!autoScanAndConnect()) {
        Serial.println("[WiFi ⚠️] Boot Wi-Fi unavailable — continuing directly in autonomous BLE + Watchdog mode!");
        if (g_activeSsid.length() == 0) {
            String savedSsid, savedPass;
            if (loadLastWifiPref(savedSsid, savedPass)) {
                g_activeSsid = savedSsid;
                g_activePass = savedPass;
            } else {
                size_t fallbackIdx = (NUM_KNOWN_NETWORKS > 1) ? 1 : 0;
                g_activeSsid = KNOWN_NETWORKS[fallbackIdx].ssid;
                g_activePass = KNOWN_NETWORKS[fallbackIdx].pass;
            }
        }
        g_lastWifiRetryMs = millis();
    }

    // Configure MQTT
    espClient.setTimeout(5);
    mqttClient.setSocketTimeout(5);
    mqttClient.setServer(MQTT_BROKER, MQTT_PORT);
    mqttClient.setBufferSize(2048);
    mqttClient.setCallback(mqttCallback);

    // Setup Web Server
    server.on("/", handleRoot);
    server.on("/api/live", handleLiveApi);
    server.on("/api/buffer", handleBufferApi);
    server.on("/api/buffer/csv", handleBufferCsv);
    server.on("/api/test", handleTestApi);
    server.on("/api/speedtest", handleSpeedtestApi);
    server.on("/api/wifi/scan", handleWifiScanApi);
    server.on("/api/led", handleLedApi);
    server.on("/api/sound", handleSoundApi);
    server.on("/api/relay", handleRelayApi);
    server.on("/api/telegram", handleTelegramApi);
    server.on("/update", HTTP_GET, handleOtaPage);
    server.on("/update", HTTP_POST, handleOtaUploadDone, handleOtaUploadChunk);
    server.begin();
    Serial.println("[HTTP] Web Server started on port 80");

    if (WiFi.status() == WL_CONNECTED) {
        Serial.printf("\n[WiFi] Connected! IP: %s\n", WiFi.localIP().toString().c_str());
        if (MDNS.begin(MDNS_HOST)) {
            Serial.printf("[mDNS] http://%s.local\n", MDNS_HOST);
        }
        setupOTA();
        // Sync time via NTP (Europe/Zurich: UTC+1 with 1h daylight saving = UTC+2 in summer)
        configTime(3600, 3600, "pool.ntp.org", "time.google.com");
        Serial.println("[NTP] Time synchronization requested");
        g_wifiWasConnected = true;
        g_netServicesStarted = true;
        setPixel(0, 30, 15); // Green confirmation flash
        for (int i = 0; i < 40; i++) { ArduinoOTA.handle(); server.handleClient(); delay(50); } // 2s boot OTA rescue window

        // Initial Teltonika 5G Gateway fetch
        fetchTeltonika5GMetrics(true);

        // Initial Ping & Latency measurement
        measureLatency();

        // Initial Microclimate fetch from Open-Meteo
        fetchMeteoSwissWeather(true);
    } else {
        Serial.println("\n[WiFi] Connection timed out. Running offline BLE logger mode.");
        setPixel(30, 0, 0); // Red warning
    }

    // Initialize NimBLE
    NimBLEDevice::init("RandeSolar-ESP32");
    NimBLEDevice::setPower(ESP_PWR_LVL_P9);

    NimBLEScan* pScan = NimBLEDevice::getScan();
    pScan->setScanCallbacks(&scanCallbacks, true);
    pScan->setActiveScan(false);
    pScan->setInterval(160);
    pScan->setWindow(40);

    Serial.println("[BLE] Scanner active. Listening for Victron beacons...\n");
    pScan->start(0, false);

    // Send Telegram startup message ONLY after BLE + Wi-Fi + WebServer are all running cleanly
    if (WiFi.status() == WL_CONNECTED) {
        char bootMsg[540];
        snprintf(bootMsg, sizeof(bootMsg),
            "🚀 *RandeSolar ESP32-S3 online (OTA)!* 🔌\n"
            "FW: `%s` | Reset: `%s` | Autarkie: *%s* | Inverter: *%s*\n"
            "Verbunden mit Wi-Fi *%s* (IP: `%s`).\n"
            "🌡️ Chip: *%.1f °C* (%u KB RAM frei)\n"
            "🌐 5G Speed: ⬇️ *%.2f Mbit/s* | ⬆️ *%.2f Mbit/s*\n"
            "📡 5G Signal: *%d dBm* (SINR: *%d dB* • %s)\n"
            "🏓 Latenz: *%u ms* (Router: *%u ms*)\n"
            "Sende /status oder /autarky für Live-Telemetrie.",
            FW_VERSION,
            getResetReasonStr(esp_reset_reason()),
            g_autarkyMode ? "AN" : "AUS",
            g_relay1_inverter ? "AN" : "AUS",
            WiFi.SSID().c_str(),
            WiFi.localIP().toString().c_str(),
            temperatureRead(),
            (unsigned int)(ESP.getFreeHeap() / 1024),
            g_cellDownMbps,
            g_cellUpMbps,
            g_cellRsrp,
            g_cellSinr,
            g_cellBand.c_str(),
            (unsigned int)g_netPingMs,
            (unsigned int)g_gwPingMs
        );
        sendTelegramMessage(bootMsg);
    }

    // Initialize Autarkie 2.0 on Relay 3 (NEVER turn on Relay 1 Inverter on boot!)
    if (g_autarkyMode) {
        g_autarkyTier = 1;
        g_autarkyCycleStartMs = millis();
        g_autarkyBurstStartMs = millis();
        g_autarkyInBurst = false;
        setNetRouter(true);
        Serial.println("[Autarky 2.0 🔋] Active on boot — Tier 1 (24/7 Live on Relay 3 NC)");
    }

    // Arm 60-second ESP32 Task Watchdog + initial healthy net timestamp
    g_lastNetHealthyMs = millis();
    esp_task_wdt_init(60, true);
    esp_task_wdt_add(NULL);
    g_wdtActive = true;
    Serial.println("[WDT 🛡️] 60-second Task Watchdog armed.");
}

void loop() {
    feedWdt();
    M5StamPLC.update();
    ArduinoOTA.handle();
    server.handleClient();
    maintainWiFiConnection();
    reconnectMQTT();
    feedWdt();
    mqttClient.loop();
    updateDallasSensors();

    // Button A: Context-sensitive action per active page!
    if (M5StamPLC.BtnA().wasClicked()) {
        g_lastLocalButtonMs = millis();
        g_lastPageTouchMs = millis();
        if (g_relay1_inverter) g_lastInverterActivityMs = millis();
        setLcdActivity("BTN [A]", TFT_WHITE);
        if (g_lcd_page == 0) {
            // Page 0: 1-Click Control Menu
            M5StamPLC.tone(1800, 50);
            promptControlMenu();
        } else if (g_lcd_page == 1) {
            // Page 1 (Solar): Toggle Inverter Relay 1
            setPlcRelay(0, !g_relay1_inverter);
            if (g_relay1_inverter) {
                M5StamPLC.tone(1800, 60);
            } else {
                M5StamPLC.tone(900, 80);
            }
        } else if (g_lcd_page == 2) {
            // Page 2: Wi-Fi Menu!
            M5StamPLC.tone(1600, 60);
            promptWifiMenu(false);
        } else if (g_lcd_page == 3) {
            // Page 3: Trigger ping latency test & 5G refresh
            M5StamPLC.tone(2000, 60);
            setLcdActivity("PING TEST", TFT_YELLOW);
            measureLatency();
            fetchTeltonika5GMetrics(true);
        } else if (g_lcd_page == 4) {
            // Page 4: Sync Weather
            M5StamPLC.tone(2200, 60);
            setLcdActivity("WX SYNC", TFT_CYAN);
            fetchMeteoSwissWeather(true);
        } else if (g_lcd_page == 5) {
            // Page 5: Scan Dallas 1-Wire sensors
            M5StamPLC.tone(2400, 60);
            setLcdActivity("SCAN 1WIRE", TFT_YELLOW);
            scanDallasSensors();
        }
        renderLcdDashboard();
    }

    // Button B: Cleanly cycle pages across 6 screens (0=Coconut, 1..5=Details)
    if (M5StamPLC.BtnB().wasClicked()) {
        g_lastLocalButtonMs = millis();
        g_lastPageTouchMs = millis();
        if (g_relay1_inverter) g_lastInverterActivityMs = millis();
        g_lcd_page = (g_lcd_page + 1) % 6;
        M5StamPLC.tone(1400, 40);
        char act[20];
        if (g_lcd_page == 0) {
            snprintf(act, sizeof(act), "COCONUT");
        } else {
            snprintf(act, sizeof(act), "PAGE %u/5", g_lcd_page);
        }
        setLcdActivity(act, TFT_CYAN);
        renderLcdDashboard();
    }

    // Button C: 1-Click Autarkie/Home Toggle (Page 0), Control Menu (Page 1), or Refresh (Pages 2..5)
    if (M5StamPLC.BtnC().wasClicked()) {
        g_lastLocalButtonMs = millis();
        g_lastPageTouchMs = millis();
        if (g_relay1_inverter) g_lastInverterActivityMs = millis();
        if (g_lcd_page == 0) {
            bool enableAutarky = !g_autarkyMode;
            g_autarkyMode = enableAutarky;
            saveAutarkyPref(enableAutarky);
            g_lowVolt1200SinceMs = 0;
            g_lowVolt1170SinceMs = 0;
            g_recovVoltSinceMs = 0;
            g_checkin24hActive = false;
            g_checkin24hNotified = false;
            g_netOffSinceMs = 0;
            g_autarkyInBurst = false;
            if (enableAutarky) {
                // LEAVING -> Autarkie ON, Inverter R1 OFF, clear local presence hold
                g_autarkyTier = 1;
                g_autarkyCycleStartMs = millis();
                g_autarkyBurstStartMs = millis();
                g_lastLocalButtonMs = 0;
                if (g_relay1_inverter) setPlcRelay(0, false);
                M5StamPLC.tone(1000, 80);
                setLcdActivity("AUTARKIE ON", TFT_GREEN);
            } else {
                // ARRIVING -> Autarkie OFF (24/7 Home), wake Relay 3 ON, Inverter R1 ON
                g_autarkyTier = 0;
                if (!g_relay3_net_on && g_netResetUntilMs == 0) setNetRouter(true);
                setPlcRelay(0, true);
                M5StamPLC.tone(1800, 60);
                setLcdActivity("HOME: INV ON", TFT_CYAN);
            }
        } else if (g_lcd_page == 1) {
            M5StamPLC.tone(1800, 50);
            promptControlMenu();
        } else {
            M5StamPLC.tone(2200, 50);
            setLcdActivity("REFRESH", TFT_GREEN);
        }
        renderLcdDashboard();
    }

    // 12V LED Strip Pulse Animation State Machine (safe 350ms relay switching)
    if (g_stripPulseRemaining > 0 && millis() - g_lastStripPulseMs >= 350) {
        g_lastStripPulseMs = millis();
        g_stripPulseRemaining--;
        if (g_stripPulseRemaining == 0) {
            setLedStrip(true); // Return to default lit state
        } else {
            setLedStrip(!g_led_strip_on);
        }
    }

    // Non-blocking 4s power-cycle timer for 12V Router on Relay 3 NC
    if (g_netResetUntilMs > 0 && millis() >= g_netResetUntilMs) {
        g_netResetUntilMs = 0;
        setNetRouter(true);
    }

    // Auto-return to Page 0 (Neon Coconut / Alpine Pine) after 60s of button inactivity
    if (g_lcd_page != 0 && g_lastPageTouchMs > 0 && (millis() - g_lastPageTouchMs >= PAGE0_AUTO_RETURN_MS)) {
        g_lcd_page = 0;
        renderLcdDashboard();
    }

    // Update LCD Dashboard every 1000 ms
    static uint32_t lastLcdUpdate = 0;
    if (millis() - lastLcdUpdate >= 1000) {
        lastLcdUpdate = millis();
        renderLcdDashboard();
    }

    // Autarkie 2.0 (3-tier voltage-driven control on Relay 3 NC) + Self-healing net watchdog
    updateAutarkySchedule();
    updateNetSelfHealWatchdog();

    // Relay 1 undervoltage protection (15m <11.80V / 5m <11.10V) is handled inside updateAutarkySchedule().

    // Update onboard NeoPixel state machine
    updateNeoPixel();

    // Update vintage ByteBeat chiptune synthesizer
    updateByteBeat();

    uint32_t now = millis();

    // Check Telegram commands every 6 seconds for responsive bot interactions
    static uint32_t lastTelegramCheck = 0;
    if (now - lastTelegramCheck >= 6000) {
        lastTelegramCheck = now;
        checkTelegramUpdates();
        feedWdt();
    }

    // Periodic Wi-Fi scan publish (every 5 minutes) so retained message stays fresh for GitHub Pages
    static uint32_t lastWifiScanPublish = 0;
    if (WiFi.SSID() == "RandeLab" && now - lastWifiScanPublish >= 300000) {
        lastWifiScanPublish = now;
        triggerWifiScanAndPublish();
        feedWdt();
    }

    // Scheduled Router 5G Speedtest every 6 hours (21,600,000 ms)
    // Conserves GoMo mobile data (~1.2 GB/month instead of ~500 GB) & solar battery.
    // Boot test is disabled so restarts & OTA flashes don't waste data or battery.
    static uint32_t lastSpeedtestTrigger = 0;
    uint32_t speedNow = millis();
    if (lastSpeedtestTrigger == 0) lastSpeedtestTrigger = speedNow; // Anchor cleanly after boot; first scheduled test at +6h
    if (WiFi.status() == WL_CONNECTED && g_autarkyTier <= 1 && (speedNow - lastSpeedtestTrigger >= 21600000UL)) {
        lastSpeedtestTrigger = speedNow;
        triggerRouterSpeedtest();
        measureLatency();
        Serial.println("[Speedtest ⏱️] 6-Hour scheduled router Ookla speedtest triggered!");
    }

    // Publish to MQTT every 5 seconds when BLE data is active
    static uint32_t lastMqttPublish = 0;
    if (now - lastMqttPublish >= 5000) {
        lastMqttPublish = now;

        SolarData d;
        portENTER_CRITICAL(&g_mux);
        d = g_data;
        g_newDataAvailable = false;
        portEXIT_CRITICAL(&g_mux);

        if (d.has_data && mqttClient.connected()) {
            int wifiRssi = WiFi.RSSI();
            int wifiQual = constrain(2 * (wifiRssi + 100), 0, 100);
            char json[1300];
            snprintf(json, sizeof(json),
                "{\"solar_power\":%u,\"panel_voltage\":%.2f,\"battery_voltage\":%.2f,\"battery_current\":%.2f,"
                "\"yield_today_wh\":%lu,\"external_load\":%.2f,\"charge_state\":%u,\"state_str\":\"%s\","
                "\"charger_error\":%u,\"ble_rssi\":%d,\"wifi_rssi\":%d,\"wifi_quality_pct\":%d,\"wifi_channel\":%d,"
                "\"chip_temp\":%.1f,\"free_heap_kb\":%u,\"net_mbps\":%.2f,\"net_up_mbps\":%.2f,"
                "\"net_ping_ms\":%u,\"gw_ping_ms\":%u,\"dns_ms\":%u,\"ttfb_ms\":%u,"
                "\"cell_has_data\":%s,\"cell_rsrp\":%d,\"cell_sinr\":%d,\"cell_rsrq\":%d,\"cell_qual\":%d,"
                "\"cell_mode\":\"%s\",\"cell_band\":\"%s\",\"cell_operator\":\"%s\",\"cell_id\":\"%s\",\"cell_temp\":%.1f,"
                "\"cell_down_mbps\":%.2f,\"cell_up_mbps\":%.2f,\"cell_speed_epoch\":%lu,"
                "\"temp_dallas1\":%.1f,\"temp_dallas2\":%.1f,\"temp_plc\":%.1f,\"dallas_count\":%u,"
                "\"relay1_inverter\":%s,\"relay2_coil\":%s,\"led_strip\":%s,\"relay3_net\":%s,"
                "\"autarky_mode\":%s,\"autarky_tier\":%u,\"autarky_tier_str\":\"%s\",\"solar_day_active\":%s,\"net_resets\":%u,\"wifi_reconnects\":%u,"
                "\"buffered_records\":%u,\"age_sec\":0}",
                d.solar_power,
                d.panel_voltage,
                d.battery_voltage,
                d.battery_current,
                (unsigned long)d.yield_today_wh,
                d.external_load,
                d.charge_state,
                getChargeStateName(d.charge_state),
                d.charger_error,
                d.rssi,
                wifiRssi,
                wifiQual,
                WiFi.channel(),
                temperatureRead(),
                (unsigned int)(ESP.getFreeHeap() / 1024),
                g_cellDownMbps,
                g_cellUpMbps,
                (unsigned int)g_netPingMs,
                (unsigned int)g_gwPingMs,
                (unsigned int)g_dnsMs,
                (unsigned int)g_ttfbMs,
                g_cellHasData ? "true" : "false",
                g_cellRsrp,
                g_cellSinr,
                g_cellRsrq,
                g_cellQual,
                g_cellMode.c_str(),
                g_cellBand.c_str(),
                g_cellOperator.c_str(),
                g_cellId.c_str(),
                g_cellTemp,
                g_cellDownMbps,
                g_cellUpMbps,
                (unsigned long)g_lastSpeedtestEpoch,
                g_dallasTemp1,
                g_dallasTemp2,
                g_plcInternalTemp,
                (unsigned int)g_dallasCount,
                g_relay1_inverter ? "true" : "false",
                g_relay2_aux ? "true" : "false",
                g_led_strip_on ? "true" : "false",
                g_relay3_net_on ? "true" : "false",
                g_autarkyMode ? "true" : "false",
                (unsigned int)g_autarkyTier,
                getAutarkyTierStr(),
                isSolarDayActive() ? "true" : "false",
                (unsigned int)g_netResetCount,
                (unsigned int)g_wifiReconnectCount,
                (unsigned int)g_bufferedRecordCount
            );
            mqttClient.publish(MQTT_TOPIC, json);
            triggerTxFlash();
            setLcdActivity("MQTT TX", TFT_YELLOW);
            Serial.printf("[MQTT 📡] Published to %s: %s\n", MQTT_TOPIC, json);
        }
    }

    // Check router 5G metrics & ongoing speedtest state (every 60s normally, 5s during speedtest)
    static uint32_t lastCellCheck = 0;
    bool cellTestRunning = (g_cellSpeedState.length() > 0 && g_cellSpeedState != "FINISHED");
    uint32_t cellInterval = cellTestRunning ? 5000 : 60000;
    if (now - lastCellCheck >= cellInterval) {
        lastCellCheck = now;
        fetchTeltonika5GMetrics(false);
        feedWdt();
    }

    // Log to Supabase Cloud every 2 minutes (120 seconds) - keeps database calm and clean
    static uint32_t lastSupabaseLog = 0;
    if (now - lastSupabaseLog >= 120000) {
        lastSupabaseLog = now;
        measureLatency();
        feedWdt();
        fetchTeltonika5GMetrics(false);
        feedWdt();
        fetchMeteoSwissWeather(false);
        feedWdt();

        SolarData d;
        portENTER_CRITICAL(&g_mux);
        d = g_data;
        portEXIT_CRITICAL(&g_mux);

        if (d.has_data) {
            logToSupabase(d);
            checkDailyEveningReport(d);
            feedWdt();
        }

        // Drain any stored offline records if Wi-Fi has reconnected
        drainOfflineRecordsToCloud();
    }

    delay(10);
}
