/*
 
  I2C sensors on ONE bus (SDA = GPIO21, SCL = GPIO22):
    Soil moisture  : Adafruit STEMMA Soil Sensor (seesaw)  0x36
    Humidity + temp: AHT20 / AHT21                         0x38
    Light          : BH1750                                0x23
    Display        : 16x2 LCD with PCF8574 backpack        0x27 or 0x3F (auto-detected)

  Other pins:
    Buzzer  GPIO25 | Green LED GPIO26 | Red LED GPIO27 | SD card CS GPIO5 (SPI)

  Libraries (Arduino Library Manager):
    Adafruit AHTX0, BH1750 (by Christopher Laws), Adafruit seesaw Library,
    LiquidCrystal I2C (Frank de Brabander). Install the "esp32 by Espressif"
    board package (provides WiFi, HTTPClient, SD, SPI).
*/

#include <Wire.h>
#include <Adafruit_AHTX0.h>
#include <BH1750.h>
#include <Adafruit_seesaw.h>
#include <LiquidCrystal_I2C.h>
#include <SPI.h>
#include <SD.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <time.h>

// ======================= USER SETTINGS =======================
const char* WIFI_SSID = "YOUR_WIFI_SSID";
const char* WIFI_PASS = "YOUR_WIFI_PASSWORD";
const char* TS_API_KEY = "YOUR_THINGSPEAK_WRITE_API_KEY";   // leave as is to skip cloud upload
const char* TS_URL = "http://api.thingspeak.com/update";

// Safe ranges (tune for your crop)
const float TEMP_MIN = 15.0,  TEMP_MAX = 35.0;     // air temperature, deg C
const float HUM_MIN  = 30.0,  HUM_MAX  = 80.0;     // air humidity, %RH
const float LUX_MIN  = 1000.0, LUX_MAX = 50000.0;  // light, lux
const float SOIL_MIN = 30.0,  SOIL_MAX = 85.0;     // soil moisture, %

// Soil sensor calibration: read the raw value in DRY air/soil and in a glass of
// WATER (sensor tip only), then put those numbers here. Raw is shown on Serial.
const int SOIL_RAW_DRY = 320;
const int SOIL_RAW_WET = 900;

const unsigned long READ_INTERVAL_MS = 20000;   // ThingSpeak free tier needs >= 15 s
const long GMT_OFFSET_SEC = 19800;              // India (UTC+5:30)
// =============================================================

const int PIN_BUZZER = 25, PIN_LED_OK = 26, PIN_LED_WARN = 27, PIN_SD_CS = 5;
const char* LOG_FILE = "/crop_log.csv";

Adafruit_AHTX0  aht;
BH1750          lightMeter;
Adafruit_seesaw soil;
LiquidCrystal_I2C* lcd = nullptr;

bool ahtOk = false, luxOk = false, soilOk = false, sdOk = false;
unsigned long lastRead = 0;

bool i2cPresent(uint8_t addr) {
  Wire.beginTransmission(addr);
  return Wire.endTransmission() == 0;
}

void lcdRow(uint8_t row, String text) {
  if (!lcd) return;
  while (text.length() < 16) text += ' ';
  lcd->setCursor(0, row);
  lcd->print(text.substring(0, 16));
}



void scanI2C() {
  Serial.println("I2C scan:");
  for (uint8_t a = 1; a < 127; a++)
    if (i2cPresent(a)) Serial.printf("  device at 0x%02X\n", a);
}



void connectWiFi() {
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.print("WiFi");
  for (int i = 0; i < 20 && WiFi.status() != WL_CONNECTED; i++) { delay(500); Serial.print("."); }
  Serial.println(WiFi.status() == WL_CONNECTED ? " connected" : " FAILED (running offline)");
}

String timestamp() {
  struct tm t;
  if (!getLocalTime(&t, 1000)) return "t+" + String(millis() / 1000) + "s";
  char b[24];
  strftime(b, sizeof(b), "%Y-%m-%d %H:%M:%S", &t);
  return String(b);
}

void setup() {
  Serial.begin(115200);
  delay(300);
  Wire.begin();                       // SDA 21, SCL 22
  pinMode(PIN_BUZZER, OUTPUT);
  pinMode(PIN_LED_OK, OUTPUT);
  pinMode(PIN_LED_WARN, OUTPUT);

  scanI2C();

  uint8_t lcdAddr = i2cPresent(0x27) ? 0x27 : (i2cPresent(0x3F) ? 0x3F : 0);
  if (lcdAddr) {
    lcd = new LiquidCrystal_I2C(lcdAddr, 16, 2);
    lcd->init();
    lcd->backlight();
  } else {
    Serial.println("[WARN] LCD not found, continuing without it.");
  }
  lcdRow(0, "Crop Monitor");
  lcdRow(1, "Starting...");

  ahtOk  = aht.begin();
  luxOk  = lightMeter.begin(BH1750::CONTINUOUS_HIGH_RES_MODE);
  soilOk = soil.begin(0x36);
  Serial.printf("AHT20:%s  BH1750:%s  Soil:%s\n", ahtOk ? "OK" : "MISSING",
                luxOk ? "OK" : "MISSING", soilOk ? "OK" : "MISSING");

  sdOk = SD.begin(PIN_SD_CS);
  if (sdOk && !SD.exists(LOG_FILE)) {
    File f = SD.open(LOG_FILE, FILE_WRITE);
    if (f) {
      f.println("Timestamp,AirTemp_C,Humidity_pct,Lux,SoilMoisture_pct,SoilRaw,Status");
      f.close();
    }
  }
  Serial.println(sdOk ? "SD card ready" : "[WARN] SD card not found, logging to Serial only");

  connectWiFi();
  configTime(GMT_OFFSET_SEC, 0, "pool.ntp.org", "time.nist.gov");
  lastRead = millis() - READ_INTERVAL_MS;   // first reading immediately
}



void beep(int times) {
  for (int i = 0; i < times; i++) {
    digitalWrite(PIN_BUZZER, HIGH); delay(150);
    digitalWrite(PIN_BUZZER, LOW);  delay(150);
  }
}

void cycle() {
  // ---- 1. Read sensors (NAN means the sensor failed) ----
  float temp = NAN, hum = NAN, lux = NAN, soilPct = NAN;
  int soilRaw = -1;

  if (ahtOk) {
    sensors_event_t h, t;
    if (aht.getEvent(&h, &t)) { temp = t.temperature; hum = h.relative_humidity; }
  }
  if (luxOk) {
    float l = lightMeter.readLightLevel();
    if (l >= 0) lux = l;
  }
  if (soilOk) {
    uint16_t raw = soil.touchRead(0);
    if (raw != 0xFFFF) {
      soilRaw = raw;
      soilPct = constrain((float)(raw - SOIL_RAW_DRY) * 100.0 / (SOIL_RAW_WET - SOIL_RAW_DRY), 0.0, 100.0);
    }
  }

  // ---- 2. Check each parameter on its own ----
  String bad = "";
  if (isnan(temp) || temp < TEMP_MIN || temp > TEMP_MAX)       bad += "Temp ";
  if (isnan(hum)  || hum  < HUM_MIN  || hum  > HUM_MAX)        bad += "Humidity ";
  if (isnan(lux)  || lux  < LUX_MIN  || lux  > LUX_MAX)        bad += "Light ";
  if (isnan(soilPct) || soilPct < SOIL_MIN || soilPct > SOIL_MAX) bad += "SoilMoist ";
  bad.trim();
  bool allOk = (bad.length() == 0);
  String status = allOk ? "OK" : bad;

  // ---- 3. Serial output ----
  Serial.printf("[%s] Temp=%.1fC Hum=%.1f%% Lux=%.0f Soil=%.0f%% (raw %d) -> %s%s\n",
                timestamp().c_str(), temp, hum, lux, soilPct, soilRaw,
                allOk ? "" : "WARNING: ", status.c_str());

  // ---- 4. LCD, LEDs, buzzer ----
  lcdRow(0, isnan(temp) || isnan(hum) ? "Sensor error" : "T:" + String(temp, 1) + "C H:" + String(hum, 0) + "%");
  lcdRow(1, allOk ? "Status: OK" : "WARN:" + status);
  digitalWrite(PIN_LED_OK, allOk);
  digitalWrite(PIN_LED_WARN, !allOk);
  if (!allOk) beep(3);

  // ---- 5. Log to SD ----
  if (sdOk) {
    File f = SD.open(LOG_FILE, FILE_APPEND);
    if (f) {
      f.printf("%s,%.2f,%.2f,%.0f,%.1f,%d,%s\n", timestamp().c_str(), temp, hum, lux,
               soilPct, soilRaw, status.c_str());
      f.close();
    }
  }

 
  if (WiFi.status() != WL_CONNECTED) WiFi.reconnect();
  else if (String(TS_API_KEY) != "YOUR_THINGSPEAK_WRITE_API_KEY") {
    HTTPClient http;
    http.begin(String(TS_URL) + "?api_key=" + TS_API_KEY +
               "&field1=" + String(temp, 2) + "&field2=" + String(hum, 2) +
               "&field3=" + String(lux, 0)  + "&field4=" + String(soilPct, 1) +
               "&field5=" + String(allOk ? 1 : 0));
    int code = http.GET();
    if (code != 200) Serial.printf("[WARN] ThingSpeak response: %d\n", code);
    http.end();
  }
}

void loop() {
  if (millis() - lastRead >= READ_INTERVAL_MS) {
    lastRead = millis();
    cycle();
  }
}
