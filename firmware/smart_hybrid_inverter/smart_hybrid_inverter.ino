/*
  Smart Hybrid Solar Inverter -- FINAL Firmware v9
  EEE 299, North South University

  v9 changes vs v8:
  - RELAY moved to GPIO25 (GPIO26 is faulty on this board).
  - RELAY WIRING: NC = inverter, NO = grid. So the relay is ENERGISED for
    grid and RELEASED for inverter. If the ESP32 is off, resetting, or the
    relay IN wire comes loose, the load stays on the inverter.
    If your relay module switches on with a LOW input (most blue "low level
    trigger" boards with a jumper), set RELAY_ACTIVE_LOW = true below.
  - At boot the firmware reads the grid once before touching the relay:
    grid present -> grid, otherwise it stays on the inverter. (v8 always
    clicked to grid at boot, which cut the load for ~20 s in a blackout.)
  - WIFI SETTINGS in the app (System tab): scan for networks or type a
    name, enter the password, Save & connect. Saved to flash and used
    instead of the default WIFI_SSID / WIFI_PASSWORD below. "Forget" goes
    back to the defaults. The hotspot fallback is unchanged, so you can
    always reach the app at 192.168.4.1 to fix the WiFi.
  - The OLED network page shows the WiFi name actually in use and the IP;
    the app's System tab shows the IP (also while on the hotspot, once the
    ESP32 has joined your WiFi, so you know where to go next).

  HOW TO OPEN THE APP
  - On your WiFi: http://inverter.local (Android Chrome may not support
    .local -- then use the IP shown on the OLED NETWORK page, page 6, e.g.
    http://192.168.0.105). The IP is also printed on Serial at boot.
  - No WiFi / first setup: join hotspot "SmartInverter", password
    "changeme299", open http://192.168.4.1 (it usually pops up by itself).

  v8 changes vs v7:
  - OLED page button moved to GPIO19, button to GND. Buttons now use
    an interrupt + debounce, so quick taps are not missed while the ESP is
    busy sampling (v7 could only see a press that lasted ~0.4 s).
  - INA226: searches every address 0x40-0x4F and scans the I2C bus; the
    devices found are shown in the app (System tab) and on the OLED solar
    page, to help find a wiring fault.
  - App redesign: calmer, less crowded Overview (source + one Auto/Grid/
    Inverter control, three tiles, power-flow diagram). Solar details and
    trends moved to a Solar tab; network info + calibration on a System
    tab. Warnings are static notices instead of a pulsing/scaling text
    that overflowed the card. Background toned down.

  v7 changes vs v6:
  - PIN REMAP: I2C bus (OLED 0x3C, INA226 0x40, ADS1115 0x48) now on
    SDA = GPIO18, SCL = GPIO15. OLED page button moved to GPIO22.
  - SOLAR MONITORING: INA226 (HW-893, 0.1 ohm shunt) on the small solar
    panel feeding the XL6009 boost -> 1N4007 -> 12 V 3S Li-ion pack.
    Reads panel V, A, W and accumulates Wh (saved to flash). Talks to the
    INA226 directly over I2C (no extra library). If the INA226 is missing
    the rest of the system keeps running and it is re-probed every 5 s.
  - New OLED pages: SOLAR (V, A, W, Wh, charging yes/no) and NETWORK
    (IP address on WiFi, or hotspot name + password + 192.168.4.1).
  - WIFI FALLBACK: if your WiFi doesn't connect, the ESP32 starts its own
    hotspot (AP_SSID / AP_PASSWORD below) with a captive portal so the app
    pops up on the phone. It keeps retrying your WiFi in the background
    (only while nobody is connected to the hotspot) and switches over by
    itself. If home WiFi drops later, the hotspot comes back.
    On home WiFi the app is also at http://inverter.local
  - App: solar card, solar/battery in the power-flow diagram, live trend
    chart (solar W / solar V / AC volts, 5 or 30 min, touch to read
    values), header chips (WiFi/hotspot + signal, uptime), system card
    (IP, RSSI, clients, memory, relay transfers). Monitor, Scope, Billing
    and Calibrate all kept.
  - Fixes from review:
      * RMS window now samples at a fixed 10 kHz over exactly 40 ms
        (2 full 50 Hz cycles). v6 filled its buffer in < 1 cycle, so
        readings depended on where in the wave it started.
        -> Re-run the guided voltage/current calibration once.
      * Auto mode only switches to the inverter if its output looks
        healthy (see AUTO_REQUIRE_INV_HEALTHY), and has hysteresis:
        drop to inverter below GRID_VOLT_MIN, return to grid only at
        GRID_VOLT_MIN + GRID_HYST_V.
      * /setcal rejects zero / negative / non-numeric values (a 0 used to
        cause a divide by zero).
      * V x A is apparent power, so it is now labelled VA.
      * "Saved" bill = bill(grid + inverter units) - bill(grid units),
        i.e. what the inverter units would have cost on top of your grid
        units (v6 priced inverter units from the cheapest slab).
*/

#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <ESPmDNS.h>
#include <ArduinoJson.h>
#include <Preferences.h>

// ---------------------------------------------------------------------
// USER CONFIG
// ---------------------------------------------------------------------
// Default WiFi. The app's System tab can save a different network to
// flash; that one is used instead (Forget in the app returns to these).
const char* WIFI_SSID     = "YOUR_WIFI_NAME";
const char* WIFI_PASSWORD = "YOUR_WIFI_PASSWORD";
const bool SWAP_SOURCES = false;   // flip if Inverter/Grid show swapped

// Hotspot used when the WiFi above is not available (password >= 8 chars)
const char* AP_SSID       = "SmartInverter";
const char* AP_PASSWORD   = "changeme299";
const char* MDNS_NAME     = "inverter";       // -> http://inverter.local
const unsigned long WIFI_CONNECT_TIMEOUT_MS = 15000;  // at boot
const unsigned long STA_RETRY_MS            = 30000;  // retry home WiFi while in hotspot mode
const unsigned long STA_LOST_FALLBACK_MS    = 20000;  // WiFi lost this long -> start hotspot

// Solar (INA226)
const uint8_t INA226_ADDR          = 0x40;    // default; v8 also searches 0x40-0x4F
const float   SOLAR_SHUNT_OHMS     = 0.100f;  // HW-893 "R100" shunt. Change here only.
const float   SOLAR_PANEL_RATED_W  = 5.0f;    // your panel's rating, used for the % bar
const float   SOLAR_CHARGE_MIN_A   = 0.015f;  // above this the panel is feeding the boost
const float   SOLAR_CHARGE_MIN_V   = 2.0f;

// Auto mode: only switch to the inverter if its output reads healthy.
// Set false if your inverter only produces output AFTER the relay selects it.
const bool AUTO_REQUIRE_INV_HEALTHY = true;

// ---------------------------------------------------------------------
// Pin assignments
// ---------------------------------------------------------------------
#define PIN_I2C_SDA      18   // OLED + INA226 + ADS1115 (was 21)
#define PIN_I2C_SCL      15   // (was 22)
#define PIN_RELAY        25   // v9: was 26 (faulty pin)
#define PIN_BUTTON       19   // cycles OLED display pages (button between GPIO19 and GND)
#define PIN_BTN_MODE     13   // single button: Auto -> Force Grid -> Force Inverter
#define PIN_ZMPT_A       32
#define PIN_ACS_A        33
#define PIN_ZMPT_B       34
#define PIN_ACS_B        35

int PIN_ZMPT_INV, PIN_ACS_INV, PIN_ZMPT_GRID, PIN_ACS_GRID;

// Relay contacts: NC = inverter, NO = grid -> energise the coil for grid.
// RELAY_ACTIVE_LOW: false = module turns ON with a HIGH input (default),
//                   true  = module turns ON with a LOW input.
const bool RELAY_ACTIVE_LOW = false;
#define RELAY_ON       (RELAY_ACTIVE_LOW ? LOW : HIGH)
#define RELAY_OFF      (RELAY_ACTIVE_LOW ? HIGH : LOW)
#define RELAY_GRID     RELAY_ON    // coil energised -> NO closes -> grid
#define RELAY_INVERTER RELAY_OFF   // coil released  -> NC closed -> inverter

#define FW_VERSION "v9"

// ---------------------------------------------------------------------
// Calibration (loaded from flash at boot; these are first-boot defaults)
// ---------------------------------------------------------------------
const int ADC_RESOLUTION = 4095;
const float ADC_VREF     = 3.3f;

float ZMPT_CAL_INV  = 1120.0f;
float ZMPT_CAL_GRID = 1120.0f;
float ACS_SENSITIVITY_MVPA = 66.0f;   // 185=5A, 100=20A, 66=30A module
float ACS_DIVIDER_RATIO    = 0.6f;    // 10k/15k divider
float ACS_CAL_ADJUST_INV   = 1.0f;
float ACS_CAL_ADJUST_GRID  = 1.0f;
float ACS_ZERO_INV  = 0.0f;           // no-load noise RMS (counts)
float ACS_ZERO_GRID = 0.0f;

const float VOLT_FLOOR_INV    = 8.0f;
const float VOLT_FLOOR_GRID   = 50.0f;
const float CURRENT_FLOOR     = 0.010f;

// ---------------------------------------------------------------------
// Control thresholds
// ---------------------------------------------------------------------
const float GRID_VOLT_MIN   = 180.0f;  // below this -> go to inverter
const float GRID_HYST_V     = 10.0f;   // back to grid only at >= 190 V
const float INV_VOLT_MIN    = 20.0f;
const float INV_VOLT_MAX    = 250.0f;
const float INV_JITTER_WARN = 15.0f;

const unsigned long MIN_DWELL_MS       = 3000;
const unsigned long SENSOR_INTERVAL_MS = 500;
const float SMOOTH_ALPHA = 0.25f;
const int CURRENT_AVG_WINDOWS = 3;

// RMS window: 400 samples every 100 us = 40 ms = exactly 2 cycles at 50 Hz
const int RMS_SAMPLES   = 400;
const int RMS_PERIOD_US = 100;

enum SystemMode { MODE_AUTO = 0, MODE_MANUAL = 1 };
enum Source     { SRC_GRID = 0, SRC_INVERTER = 1 };
enum CycleState { CYC_AUTO = 0, CYC_GRID = 1, CYC_INV = 2 };
enum NetMode    { NET_STA = 0, NET_AP = 1 };

SystemMode currentMode   = MODE_AUTO;
Source     activeSource  = SRC_INVERTER;   // matches a released relay (NC)
Source     manualRequest = SRC_GRID;
int        modeCycle     = CYC_AUTO;

float invVoltage = 0, invCurrent = 0, gridVoltage = 0, gridCurrent = 0;
float invVoltagePrev = 0;
bool  invUnstable = false;

float rawInvVCounts = 0, rawInvICounts = 0, rawGridVCounts = 0, rawGridICounts = 0;

unsigned long lastSensorRead = 0;
unsigned long lastSourceChange = 0;
unsigned long bootMillis = 0;
unsigned long transferCount = 0;

// Solar
bool  solarOk = false;
float solarV = 0, solarI = 0, solarW = 0, solarShuntMv = 0, solarBusV = 0;
float solarPeakW = 0;
double solarWh = 0.0;        // lifetime (flash)
double solarWhBoot = 0.0;    // since boot
bool  solarCharging = false;
unsigned long lastSolarRead = 0, lastSolarProbe = 0;

Preferences prefs;
double kwhInverter = 0.0;
double kwhGrid = 0.0;
unsigned long lastEnergyUpdate = 0;
unsigned long lastSaveMillis = 0;

// Network
String wifiSsid, wifiPass;     // in use: saved in flash, else the defaults
bool   wifiCustom = false;     // true = came from the app
bool   wifiReconnectPending = false;
unsigned long wifiReconnectAt = 0;
NetMode netMode = NET_STA;
bool dnsRunning = false, mdnsStarted = false;
unsigned long lastStaRetry = 0, staLostSince = 0;

// Trend history for the app chart: one point every 10 s, 30 minutes
const int HIST_N = 180;
const unsigned long HIST_STEP_MS = 10000;
float histSolW[HIST_N], histSolV[HIST_N], histGridV[HIST_N], histInvV[HIST_N];
int histHead = 0, histCount = 0;
unsigned long lastHist = 0;

int displayPage = 0;
const int NUM_PAGES = 6;   // status, inverter, grid, solar, energy, network
// Buttons: an interrupt catches even a quick tap while the ESP is busy
// sampling, and the button must read released for 40 ms before the next
// press counts (kills contact bounce).
struct Button { int pin; volatile bool fell; bool armed; unsigned long highSince; unsigned long lastPress; };
Button btnPage = {PIN_BUTTON, false, true, 0, 0};
Button btnMode = {PIN_BTN_MODE, false, true, 0, 0};
void IRAM_ATTR isrPageBtn() { btnPage.fell = true; }
void IRAM_ATTR isrModeBtn() { btnMode.fell = true; }
int animFrame = 0;

Adafruit_SSD1306 display(128, 64, &Wire, -1);
WebServer server(80);
DNSServer dnsServer;

void updateDisplay();
void handleButtons();
const char* staStatusText();

void pumpWeb() {   // keep the app and buttons responsive during long reads
  server.handleClient();
  handleButtons();
  if (dnsRunning) dnsServer.processNextRequest();
}

// =====================================================================
// Sensing (AC)
// =====================================================================
void sampleWindow(int pin, float &rmsCounts, float &meanCounts) {
  static uint16_t buf[RMS_SAMPLES];
  unsigned long next = micros();
  for (int i = 0; i < RMS_SAMPLES; i++) {
    while ((long)(micros() - next) < 0) { }
    buf[i] = analogRead(pin);
    next += RMS_PERIOD_US;
  }
  double sum = 0;
  for (int i = 0; i < RMS_SAMPLES; i++) sum += buf[i];
  double mean = sum / RMS_SAMPLES;
  double sumSq = 0;
  for (int i = 0; i < RMS_SAMPLES; i++) {
    double d = buf[i] - mean;
    sumSq += d * d;
  }
  rmsCounts = sqrt(sumSq / RMS_SAMPLES);
  meanCounts = mean;
}

float sampleWindowAveraged(int pin, int times) {
  float total = 0, rms, mean;
  for (int i = 0; i < times; i++) {
    sampleWindow(pin, rms, mean);
    total += rms;
    pumpWeb();
  }
  return total / times;
}

float countsToVolts(float rmsCounts, float calFactor) {
  return rmsCounts / calFactor * 1000.0f;
}

// Raw sensor-side amps (adjust = 1), after removing the no-load noise.
// Noise and signal are uncorrelated, so they add in quadrature:
//   measured^2 = signal^2 + noise^2  ->  signal = sqrt(measured^2 - noise^2)
float baseAmps(float rmsCounts, float zeroCounts) {
  float net2 = rmsCounts * rmsCounts - zeroCounts * zeroCounts;
  float net = (net2 > 0) ? sqrt(net2) : 0;
  float vrms_at_pin = net * (ADC_VREF / ADC_RESOLUTION);
  float vrms_at_sensor_mV = (vrms_at_pin / ACS_DIVIDER_RATIO) * 1000.0f;
  return vrms_at_sensor_mV / ACS_SENSITIVITY_MVPA;
}

float smooth(float prev, float fresh) {
  return prev + SMOOTH_ALPHA * (fresh - prev);
}

void readAllSensors() {
  invVoltagePrev = invVoltage;
  float rms, mean;

  sampleWindow(PIN_ZMPT_INV, rms, mean);
  rawInvVCounts = rms;
  invVoltage = smooth(invVoltage, countsToVolts(rms, ZMPT_CAL_INV));
  pumpWeb();

  rawInvICounts = sampleWindowAveraged(PIN_ACS_INV, CURRENT_AVG_WINDOWS);
  invCurrent = smooth(invCurrent, baseAmps(rawInvICounts, ACS_ZERO_INV) * ACS_CAL_ADJUST_INV);

  sampleWindow(PIN_ZMPT_GRID, rms, mean);
  rawGridVCounts = rms;
  gridVoltage = smooth(gridVoltage, countsToVolts(rms, ZMPT_CAL_GRID));
  pumpWeb();

  rawGridICounts = sampleWindowAveraged(PIN_ACS_GRID, CURRENT_AVG_WINDOWS);
  gridCurrent = smooth(gridCurrent, baseAmps(rawGridICounts, ACS_ZERO_GRID) * ACS_CAL_ADJUST_GRID);

  if (invVoltage < VOLT_FLOOR_INV) invVoltage = 0;
  if (gridVoltage < VOLT_FLOOR_GRID) gridVoltage = 0;
  if (invCurrent < CURRENT_FLOOR) invCurrent = 0;
  if (gridCurrent < CURRENT_FLOOR) gridCurrent = 0;

  float jitter = fabs(invVoltage - invVoltagePrev);
  invUnstable = (jitter > INV_JITTER_WARN) ||
                (invVoltage > 0 && (invVoltage < INV_VOLT_MIN || invVoltage > INV_VOLT_MAX));
}

// =====================================================================
// Solar: INA226 over raw I2C (no library needed)
//   reg 0x00 config, 0x01 shunt voltage (2.5 uV/LSB, signed),
//   0x02 bus voltage (1.25 mV/LSB), 0xFE manufacturer ID (0x5449 "TI")
// Wiring: panel+ -> IN+, IN- -> XL6009 IN+, VBS tied to IN-, so
//   panel voltage = bus voltage + shunt drop.
// =====================================================================
uint8_t inaAddr = INA226_ADDR;
String i2cDevices = "";     // result of the last bus scan, e.g. "0x3C 0x48"

void i2cScan() {
  i2cDevices = "";
  for (uint8_t a = 1; a < 127; a++) {
    Wire.beginTransmission(a);
    if (Wire.endTransmission() == 0) {
      char b[6]; snprintf(b, sizeof(b), "0x%02X", a);
      if (i2cDevices.length()) i2cDevices += " ";
      i2cDevices += b;
    }
  }
  if (!i2cDevices.length()) i2cDevices = "none";
}

bool inaWrite(uint8_t reg, uint16_t val) {
  Wire.beginTransmission(inaAddr);
  Wire.write(reg);
  Wire.write((uint8_t)(val >> 8));
  Wire.write((uint8_t)(val & 0xFF));
  return Wire.endTransmission() == 0;
}

bool inaRead(uint8_t reg, uint16_t &val) {
  Wire.beginTransmission(inaAddr);
  Wire.write(reg);
  if (Wire.endTransmission() != 0) return false;
  if (Wire.requestFrom((uint8_t)inaAddr, (uint8_t)2) != 2) return false;
  uint8_t hi = Wire.read();
  uint8_t lo = Wire.read();
  val = ((uint16_t)hi << 8) | lo;
  return true;
}

bool inaCheckId(uint8_t a) {
  inaAddr = a;
  uint16_t id = 0;
  return inaRead(0xFE, id) && id == 0x5449;
}

// INA226 can sit at 0x40-0x4F depending on its A0/A1 pads -- try them all.
bool inaProbe() {
  bool found = inaCheckId(INA226_ADDR);
  for (uint8_t a = 0x40; !found && a <= 0x4F; a++) found = inaCheckId(a);
  if (!found) { inaAddr = INA226_ADDR; i2cScan(); return false; }
  // AVG=16 (010), VBUSCT=1.1ms (100), VSHCT=1.1ms (100), MODE=shunt+bus continuous (111)
  const uint16_t cfg = 0x4000 | (0b010 << 9) | (0b100 << 6) | (0b100 << 3) | 0b111;
  return inaWrite(0x00, cfg);
}

void zeroSolarReadings() {
  solarV = solarI = solarW = solarShuntMv = solarBusV = 0;
  solarCharging = false;
}

void readSolar() {
  unsigned long now = millis();
  if (!solarOk) {
    if (now - lastSolarProbe >= 5000 || lastSolarProbe == 0) {
      lastSolarProbe = now;
      solarOk = inaProbe();
      if (solarOk) Serial.printf("INA226 found at 0x%02X\n", inaAddr);
    }
    lastSolarRead = now;
    zeroSolarReadings();
    return;
  }
  uint16_t rs, rb;
  if (!inaRead(0x01, rs) || !inaRead(0x02, rb)) {
    Serial.println("INA226 read failed -- will re-probe");
    solarOk = false;
    zeroSolarReadings();
    return;
  }
  solarShuntMv = (int16_t)rs * 0.0025f;          // mV
  solarBusV    = rb * 0.00125f;                  // V
  solarI       = (solarShuntMv / 1000.0f) / SOLAR_SHUNT_OHMS;
  if (fabs(solarI) < 0.002f) solarI = 0;         // below the noise floor
  solarV       = solarBusV + solarShuntMv / 1000.0f;
  solarW       = solarV * solarI;
  if (solarW < 0) solarW = 0;                    // reversed wiring would read negative
  if (solarW > solarPeakW) solarPeakW = solarW;
  solarCharging = (solarI >= SOLAR_CHARGE_MIN_A && solarV >= SOLAR_CHARGE_MIN_V);

  if (lastSolarRead != 0) {
    double hours = (now - lastSolarRead) / 3600000.0;
    solarWh     += solarW * hours;
    solarWhBoot += solarW * hours;
  }
  lastSolarRead = now;
}

// =====================================================================
// Waveform capture for the Scope tab
// Fixed 5 kHz sample rate (200 us per point = 100 points per 50 Hz cycle),
// 400 points = 80 ms = 4 full mains cycles. Each point averages 4 ADC
// reads (~160 us total, fits inside the 200 us slot) to cut noise.
// =====================================================================
const int WAVE_SAMPLES    = 400;
const int WAVE_PERIOD_US  = 200;
const int WAVE_OVERSAMPLE = 4;
uint16_t waveBuf[WAVE_SAMPLES];
unsigned long waveElapsedUs = 0;

void captureWaveform(int pin) {
  unsigned long t0 = micros();
  unsigned long next = t0;
  for (int i = 0; i < WAVE_SAMPLES; i++) {
    while ((long)(micros() - next) < 0) { }
    uint32_t acc = 0;
    for (int k = 0; k < WAVE_OVERSAMPLE; k++) acc += analogRead(pin);
    waveBuf[i] = acc / WAVE_OVERSAMPLE;
    next += WAVE_PERIOD_US;
  }
  waveElapsedUs = micros() - t0;
}

// =====================================================================
// Energy accounting + billing
// (V x A from the AC sensors is apparent power, so "kWh" here is really
//  kVAh -- a slight over-estimate for motors / LED drivers.)
// =====================================================================
void saveEnergy() {
  prefs.putDouble("kwhInv", kwhInverter);
  prefs.putDouble("kwhGrid", kwhGrid);
  prefs.putDouble("solarWh", solarWh);
}

void updateEnergy() {
  unsigned long now = millis();
  if (lastEnergyUpdate == 0) { lastEnergyUpdate = now; return; }
  double hours = (now - lastEnergyUpdate) / 3600000.0;
  lastEnergyUpdate = now;
  if (activeSource == SRC_INVERTER) {
    kwhInverter += (invVoltage * invCurrent / 1000.0) * hours;
  } else {
    kwhGrid += (gridVoltage * gridCurrent / 1000.0) * hours;
  }
  if (now - lastSaveMillis > 60000) {
    saveEnergy();
    lastSaveMillis = now;
  }
}

float estimateBillBDT(double units) {
  double remaining = units, cost = 0;
  float slabs[][2] = {{75, 5.26f}, {125, 8.50f}, {100, 9.10f}, {100, 9.62f}, {200, 15.01f}, {1e9, 17.35f}};
  for (int i = 0; i < 6 && remaining > 0; i++) {
    double take = min(remaining, (double)slabs[i][0]);
    cost += take * slabs[i][1];
    remaining -= take;
  }
  return cost;
}

// What the inverter units would have cost if they had come from the grid
// on top of the grid units already used (they fall in the higher slabs).
float estimateSavedBDT() {
  return estimateBillBDT(kwhGrid + kwhInverter) - estimateBillBDT(kwhGrid);
}

void recordHistory() {
  histSolW[histHead]  = solarW;
  histSolV[histHead]  = solarV;
  histGridV[histHead] = gridVoltage;
  histInvV[histHead]  = invVoltage;
  histHead = (histHead + 1) % HIST_N;
  if (histCount < HIST_N) histCount++;
}

// =====================================================================
// Relay / source control
// =====================================================================
void applySource(Source src) {
  if (src == activeSource) return;
  digitalWrite(PIN_RELAY, (src == SRC_INVERTER) ? RELAY_INVERTER : RELAY_GRID);
  activeSource = src;
  lastSourceChange = millis();
  transferCount++;
}

bool inverterHealthy() {
  return invVoltage >= INV_VOLT_MIN && invVoltage <= INV_VOLT_MAX && !invUnstable;
}

Source decideAutoSource() {
  // Hysteresis: leave the grid below GRID_VOLT_MIN, come back only above
  // GRID_VOLT_MIN + GRID_HYST_V, so a grid hovering near 180 V can't chatter.
  float needed = (activeSource == SRC_GRID) ? GRID_VOLT_MIN : GRID_VOLT_MIN + GRID_HYST_V;
  if (gridVoltage >= needed) return SRC_GRID;

  bool invOk = !AUTO_REQUIRE_INV_HEALTHY || inverterHealthy();
  if (invOk) return SRC_INVERTER;

  // Inverter isn't healthy: a weak grid is still better than a bad inverter.
  if (gridVoltage >= GRID_VOLT_MIN) return SRC_GRID;
  return activeSource;   // neither is good -- don't flap the relay
}

void updateControlLogic() {
  Source desired = (currentMode == MODE_MANUAL) ? manualRequest : decideAutoSource();
  bool dwellElapsed = (millis() - lastSourceChange) >= MIN_DWELL_MS;
  if (desired != activeSource && dwellElapsed) {
    applySource(desired);
  }
}

void setModeCycle(int c) {
  modeCycle = c;
  if (c == CYC_AUTO) {
    currentMode = MODE_AUTO;
  } else {
    currentMode = MODE_MANUAL;
    manualRequest = (c == CYC_GRID) ? SRC_GRID : SRC_INVERTER;
  }
}

const char* modeCycleLabel() {
  if (modeCycle == CYC_AUTO) return "AUTO";
  if (modeCycle == CYC_GRID) return "FORCE GRID";
  return "FORCE INV";
}

// =====================================================================
// WiFi: home network first, own hotspot as fallback
// =====================================================================
void startMDNS() {
  if (mdnsStarted) return;
  if (MDNS.begin(MDNS_NAME)) {
    MDNS.addService("http", "tcp", 80);
    mdnsStarted = true;
  }
}

void startHotspot() {
  WiFi.setAutoReconnect(false);   // background scans would knock phones off the hotspot
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAPConfig(IPAddress(192, 168, 4, 1), IPAddress(192, 168, 4, 1), IPAddress(255, 255, 255, 0));
  WiFi.softAP(AP_SSID, AP_PASSWORD);
  dnsServer.start(53, "*", WiFi.softAPIP());   // captive portal: any name -> the app
  dnsRunning = true;
  netMode = NET_AP;
  lastStaRetry = millis();
  Serial.printf("Hotspot up: %s / %s  ->  http://192.168.4.1\n", AP_SSID, AP_PASSWORD);
}

void stopHotspot() {
  dnsServer.stop();
  dnsRunning = false;
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  netMode = NET_STA;
  staLostSince = 0;
  Serial.println("Joined home WiFi: " + WiFi.localIP().toString() + " (hotspot off)");
}

// Called a moment after the app saves new WiFi details (so the HTTP reply
// gets out first). The hotspot is brought up first, so the phone that sent
// the details is never stranded: it can stay on SmartInverter and watch the
// result in the app, or reach 192.168.4.1 if the new password was wrong.
void applyNewWiFi() {
  wifiReconnectPending = false;
  Serial.printf("[WiFi] Connecting to \"%s\" (saved from app)\n", wifiSsid.c_str());
  if (netMode != NET_AP) startHotspot();
  WiFi.disconnect();
  delay(50);
  WiFi.begin(wifiSsid.c_str(), wifiPass.c_str());
  lastStaRetry = millis();
}

void serviceWiFi() {
  unsigned long now = millis();
  if (wifiReconnectPending && (long)(now - wifiReconnectAt) >= 0) applyNewWiFi();
  if (netMode == NET_AP) {
    if (WiFi.status() == WL_CONNECTED) {
      startMDNS();
      // Keep the hotspot while a phone is still on it; drop it once it's empty.
      if (WiFi.softAPgetStationNum() == 0) stopHotspot();
    } else if (now - lastStaRetry >= STA_RETRY_MS && WiFi.softAPgetStationNum() == 0) {
      lastStaRetry = now;
      WiFi.disconnect();
      WiFi.begin(wifiSsid.c_str(), wifiPass.c_str());   // non-blocking, checked next time round
    }
  } else {
    if (WiFi.status() == WL_CONNECTED) {
      staLostSince = 0;
      startMDNS();
    } else {
      if (staLostSince == 0) staLostSince = now;
      else if (now - staLostSince >= STA_LOST_FALLBACK_MS) startHotspot();
    }
  }
}

bool staConnected() { return WiFi.status() == WL_CONNECTED; }

// =====================================================================
// Buttons
// =====================================================================
bool buttonPressed(Button &b) {
  unsigned long now = millis();
  bool low = digitalRead(b.pin) == LOW;
  if (!low) {
    if (b.highSince == 0) b.highSince = now;
    if (now - b.highSince >= 40) b.armed = true;
  } else {
    b.highSince = 0;
  }
  bool hit = false;
  if (b.armed && (b.fell || low) && now - b.lastPress > 150) {
    hit = true; b.armed = false; b.lastPress = now; b.highSince = 0;
  }
  b.fell = false;
  return hit;
}

void handleButtons() {
  if (buttonPressed(btnPage)) {
    displayPage = (displayPage + 1) % NUM_PAGES;
    Serial.printf("[BTN] Page button (GPIO%d) pressed -> page %d/%d\n", PIN_BUTTON, displayPage + 1, NUM_PAGES);
    updateDisplay();   // instant feedback
  }
  if (buttonPressed(btnMode)) {
    setModeCycle((modeCycle + 1) % 3);
    Serial.printf("[BTN] Mode button (GPIO%d) pressed -> %s\n", PIN_BTN_MODE, modeCycleLabel());
  }
}

// =====================================================================
// OLED
// =====================================================================
String formatUptime() {
  unsigned long s = (millis() - bootMillis) / 1000;
  unsigned long dd = s / 86400;
  int hh = (s % 86400) / 3600, mm = (s % 3600) / 60, ss = s % 60;
  char buf[20];
  if (dd > 0) snprintf(buf, sizeof(buf), "%lud %02d:%02d:%02d", dd, hh, mm, ss);
  else        snprintf(buf, sizeof(buf), "%02d:%02d:%02d", hh, mm, ss);
  return String(buf);
}

void drawBootFrame(const char* msg, int frame) {
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  display.setTextSize(1);
  display.setCursor(0, 10);
  display.println("Smart Hybrid Inverter");
  display.setCursor(0, 24);
  display.print(msg);
  for (int i = 0; i <= (frame % 4); i++) display.print(".");
  int barW = 110, barX = 8, barY = 44;
  display.drawRect(barX, barY, barW, 8, SSD1306_WHITE);
  int fillW = (frame * 14) % (barW - 4);
  display.fillRect(barX + 2, barY + 2, fillW + 4, 4, SSD1306_WHITE);
  display.display();
}

void drawFlowAnimation(int x, int y) {
  const char frames[6][8] = {">     ", " >    ", "  >   ", "   >  ", "    > ", "     >"};
  display.setTextSize(1);
  display.setCursor(x, y);
  display.print(frames[animFrame % 6]);
}

void drawLiveDot(int x, int y) {
  if (animFrame % 2 == 0) display.fillCircle(x, y, 2, SSD1306_WHITE);
  else                    display.drawCircle(x, y, 2, SSD1306_WHITE);
}

// small "n/6" page indicator, bottom right
void drawPageNum() {
  display.setTextSize(1);
  display.setCursor(110, 56);
  display.print(displayPage + 1); display.print("/"); display.print(NUM_PAGES);
}

void drawSolarPage() {
  display.setTextSize(1); display.setCursor(0, 0); display.print("SOLAR PANEL");
  if (!solarOk) {
    display.setCursor(0, 14); display.println("INA226 not found");
    display.setCursor(0, 24); display.println("Check SDA18 SCL15,");
    display.setCursor(0, 34); display.println("VCC 3.3V, GND");
    display.setCursor(0, 46); display.print("I2C: "); display.print(i2cDevices);
    drawPageNum();
    return;
  }
  // sun icon top-right, rays blink while charging
  display.drawCircle(118, 5, 3, SSD1306_WHITE);
  if (solarCharging) {
    display.fillCircle(118, 5, 1, SSD1306_WHITE);
    if (animFrame % 2 == 0) {
      display.drawLine(111, 5, 113, 5, SSD1306_WHITE);
      display.drawLine(123, 5, 125, 5, SSD1306_WHITE);
      display.drawLine(118, 10, 118, 12, SSD1306_WHITE);
    }
  }
  display.setTextSize(2);
  display.setCursor(0, 11); display.print(solarV, 2); display.print("V");
  display.setCursor(0, 29); display.print(solarI, 3); display.print("A");
  display.setTextSize(1);
  display.setCursor(0, 47); display.print(solarW, 2); display.print("W  ");
  display.print(solarWh, solarWh < 100 ? 2 : 1); display.print("Wh");
  display.setCursor(0, 56); display.print("Charging: ");
  display.print(solarCharging ? "YES" : "NO");
  drawPageNum();
}

void drawNetworkPage() {
  display.setTextSize(1);
  display.setCursor(0, 0);
  if (netMode == NET_STA) {
    display.print(staConnected() ? "WIFI CONNECTED" : "WIFI RECONNECTING");
    display.setCursor(0, 12); display.print("SSID: "); display.print(wifiSsid.substring(0, 15));
    display.setCursor(0, 24); display.print("Open in browser:");
    display.setCursor(0, 34); display.print(staConnected() ? WiFi.localIP().toString() : String("--"));
    display.setCursor(0, 44); display.print(MDNS_NAME); display.print(".local");
    display.setCursor(0, 56); display.print("RSSI "); display.print(WiFi.RSSI()); display.print("dBm");
  } else {
    display.print("HOTSPOT MODE");
    display.setCursor(0, 12); display.print("WiFi: "); display.print(AP_SSID);
    display.setCursor(0, 22); display.print("Pass: "); display.print(AP_PASSWORD);
    display.setCursor(0, 34); display.print("Open: 192.168.4.1");
    display.setCursor(0, 46); display.print("Clients: "); display.print(WiFi.softAPgetStationNum());
    display.setCursor(0, 56);
    if (staConnected()) { display.print("WiFi IP "); display.print(WiFi.localIP().toString()); }
    else display.print("Retrying WiFi");
  }
  drawPageNum();
}

void updateDisplay() {
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);

  if (displayPage == 0) {
    display.setTextSize(1);
    display.setCursor(0, 0);
    display.println("STATUS");
    display.print("Mode: "); display.println(modeCycleLabel());
    display.setTextSize(2);
    display.setCursor(0, 20);
    display.println(activeSource == SRC_GRID ? "GRID" : "INVERTER");
    display.setTextSize(1);
    display.setCursor(0, 40);
    if (solarOk) {
      display.print("PV "); display.print(solarV, 1); display.print("V ");
      display.print(solarW, 2); display.print("W");
      if (solarCharging) display.print(" +");
    } else {
      display.print("PV: no sensor");
    }
    display.setCursor(0, 50);
    if (invUnstable) display.print("! INV UNSTABLE");
    else display.print(netMode == NET_AP ? "Hotspot ON" : (staConnected() ? "WiFi OK" : "WiFi --"));
    drawFlowAnimation(96, 0);
    drawLiveDot(122, 0);
  } else if (displayPage == 1) {
    display.setTextSize(1); display.setCursor(0, 0); display.println("INVERTER");
    display.setTextSize(2); display.setCursor(0, 14);
    display.print(invVoltage, 0); display.println("V");
    display.setCursor(0, 36); display.print(invCurrent, 2); display.println("A");
    display.setTextSize(1); display.setCursor(0, 56);
    display.print("S: "); display.print(invVoltage * invCurrent, 1); display.print(" VA");
    drawFlowAnimation(96, 0);
    drawLiveDot(122, 0);
  } else if (displayPage == 2) {
    display.setTextSize(1); display.setCursor(0, 0); display.println("GRID");
    display.setTextSize(2); display.setCursor(0, 14);
    display.print(gridVoltage, 0); display.println("V");
    display.setCursor(0, 36); display.print(gridCurrent, 2); display.println("A");
    display.setTextSize(1); display.setCursor(0, 56);
    display.print("S: "); display.print(gridVoltage * gridCurrent, 1); display.print(" VA");
    drawFlowAnimation(96, 0);
    drawLiveDot(122, 0);
  } else if (displayPage == 3) {
    drawSolarPage();
  } else if (displayPage == 4) {
    display.setTextSize(1); display.setCursor(0, 0); display.println("UPTIME / ENERGY");
    display.setCursor(0, 11); display.print("Up: "); display.println(formatUptime());
    display.setCursor(0, 22); display.print("Inv: "); display.print(kwhInverter, 3); display.println(" kWh");
    display.setCursor(0, 33); display.print("Grid: "); display.print(kwhGrid, 3); display.println(" kWh");
    display.setCursor(0, 44); display.print("Solar: "); display.print(solarWh, 1); display.println(" Wh");
    display.setCursor(0, 55); display.print("Saved: Tk "); display.print(estimateSavedBDT(), 0);
    drawLiveDot(122, 0);
  } else {
    drawNetworkPage();
  }
  display.display();
  animFrame++;
}

// =====================================================================
// Web app (pure ASCII -- every symbol is an HTML entity / JS \u escape)
// =====================================================================
const char INDEX_HTML[] PROGMEM = R"HTML(
<!DOCTYPE html><html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<meta name="theme-color" content="#07101c">
<title>Smart Hybrid Inverter</title>
<style>
@keyframes fadeIn{from{opacity:0;transform:translateY(4px)}to{opacity:1;transform:none}}
@keyframes slideIn{from{opacity:0;transform:translateY(-8px)}to{opacity:1;transform:none}}
@keyframes dash{to{stroke-dashoffset:-28}}
@keyframes breathe{0%,100%{opacity:1}50%{opacity:.45}}
*{box-sizing:border-box}
html{background:#07101c}
body{font-family:-apple-system,"Segoe UI",Roboto,Arial,sans-serif;color:#e5e7eb;margin:0;min-height:100vh;-webkit-tap-highlight-color:transparent;font-size:14px}
.bg{position:fixed;left:0;top:0;width:100%;height:100%;z-index:0;pointer-events:none;opacity:.28}
.wrap{position:relative;z-index:1;padding:12px 14px 36px;max-width:480px;margin:0 auto}
.top{display:flex;align-items:center;gap:10px;padding:4px 2px 10px}
.top h1{font-size:17px;margin:0;color:#f1f5f9;font-weight:700;letter-spacing:.2px}
.top .sub{font-size:11.5px;color:#94a3b8;margin-top:1px}
.top .grow{flex:1;min-width:0}
.pill{display:inline-flex;align-items:center;gap:6px;font-size:11.5px;padding:5px 10px;border-radius:999px;background:rgba(15,23,42,.8);border:1px solid #1e293b;color:#cbd5e1;white-space:nowrap}
.dot{width:8px;height:8px;border-radius:50%;background:#34d399;box-shadow:0 0 6px #34d399}
.dot.off{background:#f87171;box-shadow:none}
.meta{display:flex;gap:6px;margin-bottom:10px;flex-wrap:wrap}
.bars{display:inline-flex;align-items:flex-end;gap:2px;height:10px}
.bars i{display:block;width:3px;background:#334155;border-radius:1px}
.bars i:nth-child(1){height:3px}.bars i:nth-child(2){height:5px}.bars i:nth-child(3){height:7px}.bars i:nth-child(4){height:10px}
.bars i.on{background:#34d399}
.tabs{display:flex;gap:2px;background:rgba(15,23,42,.85);padding:3px;border-radius:11px;border:1px solid #1e293b;position:sticky;top:6px;z-index:5;backdrop-filter:blur(8px);-webkit-backdrop-filter:blur(8px)}
.tab{flex:1;text-align:center;padding:8px 2px;cursor:pointer;color:#94a3b8;border-radius:8px;font-size:12.5px;transition:background .2s,color .2s;user-select:none}
.tab.active{background:#1e293b;color:#f1f5f9;font-weight:600}
.card{background:rgba(15,23,42,.82);backdrop-filter:blur(8px);-webkit-backdrop-filter:blur(8px);border:1px solid #1e293b;border-radius:14px;padding:14px;margin:10px 0;animation:fadeIn .3s ease}
h3{margin:0 0 10px;font-size:13px;font-weight:600;color:#94a3b8;letter-spacing:.6px;text-transform:uppercase}
.hrow{display:flex;justify-content:space-between;align-items:center;margin-bottom:10px;gap:8px}
.hrow h3{margin:0}
.lbl{font-size:11px;letter-spacing:.8px;color:#94a3b8;text-transform:uppercase}
.hero{display:flex;justify-content:space-between;align-items:flex-end;gap:10px}
.hero .srcname{font-size:30px;font-weight:800;letter-spacing:.5px;line-height:1.1;margin-top:2px}
.hero .since{font-size:12px;color:#94a3b8;text-align:right}
.segc{display:flex;background:#0b1220;border:1px solid #1e293b;border-radius:10px;padding:3px;margin-top:12px}
.segc div{flex:1;text-align:center;padding:9px 0;border-radius:8px;font-size:13px;color:#94a3b8;cursor:pointer;user-select:none;transition:background .2s,color .2s}
.segc div.on{background:#2563eb;color:#fff;font-weight:600}
.hint{font-size:11px;color:#64748b;margin-top:6px;text-align:center}
.alert{display:flex;gap:8px;align-items:flex-start;font-size:12.5px;line-height:1.45;padding:9px 11px;border-radius:10px;margin-top:10px;background:rgba(251,191,36,.08);border:1px solid rgba(251,191,36,.35);color:#fde68a}
.alert.red{background:rgba(248,113,113,.08);border-color:rgba(248,113,113,.4);color:#fecaca}
.alert b{color:inherit}
.alert a{color:inherit;text-decoration:underline;cursor:pointer}
.flow{width:100%;height:auto;display:block}
.fl{stroke:#273449;stroke-width:2.5;fill:none}
.fl.on{stroke:#34d399;stroke-dasharray:7 6;animation:dash 1.1s linear infinite}
.fl.sol.on{stroke:#38bdf8}
.nb{fill:#0b1220;stroke:#334155;stroke-width:1.3}
.nb.on{stroke:#34d399}
.nb.sol.on{stroke:#38bdf8}
.nt{font-size:10.5px;fill:#94a3b8;font-weight:600;text-anchor:middle;letter-spacing:.4px}
.nt.on{fill:#34d399}
.nt.sol.on{fill:#38bdf8}
.tiles{display:grid;grid-template-columns:repeat(3,1fr);gap:8px}
.tile{border-radius:12px;padding:11px 10px;background:rgba(15,23,42,.82);border:1px solid #1e293b;cursor:default;transition:border-color .3s}
.tile.live{border-color:rgba(52,211,153,.55)}
.tile .tl{display:flex;justify-content:space-between;align-items:center;font-size:10.5px;letter-spacing:.8px;color:#94a3b8}
.tile .tv{font-size:24px;font-weight:700;margin:6px 0 2px;color:#f1f5f9;white-space:nowrap}
.tile .tv small{font-size:12px;color:#94a3b8;margin-left:2px;font-weight:500}
.tile .ts{font-size:11.5px;color:#94a3b8;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.st{width:7px;height:7px;border-radius:50%;background:#475569;display:inline-block}
.st.ok{background:#34d399}.st.warn{background:#fbbf24}.st.bad{background:#f87171}.st.sky{background:#38bdf8}
button{padding:10px 14px;margin:4px;border:none;border-radius:10px;font-size:14px;cursor:pointer;color:#fff;transition:transform .12s,filter .2s}
button:active{transform:scale(.96);filter:brightness(1.15)}
.mode{background:#7c3aed} .src{background:#2563eb} .save{background:#059669} .ghost{background:#334155}
.selected{box-shadow:0 0 0 2px #fff inset}
.seg{display:inline-flex;background:#0b1220;border:1px solid #1e293b;border-radius:9px;padding:2px}
.seg span{padding:5px 9px;font-size:11.5px;color:#94a3b8;border-radius:7px;cursor:pointer;user-select:none}
.seg span.on{background:#1e293b;color:#f1f5f9;font-weight:600}
.row{display:flex;justify-content:space-between;align-items:center;margin:8px 0;gap:8px}
.row b{text-align:right;font-weight:600}
.hidden{display:none!important}
input.wide{width:170px;text-align:left}
.pw{display:flex;align-items:center;gap:8px}.pw a{color:#60a5fa;font-size:12px;cursor:pointer}
.wlist{margin:8px 0}.wlist div{display:flex;justify-content:space-between;padding:9px 10px;border:1px solid #1e293b;border-radius:8px;margin-bottom:6px;cursor:pointer;background:#0b1220}
.wlist div:hover{border-color:#2563eb}.wlist small{color:#94a3b8}
input{width:96px;padding:7px;border-radius:8px;border:1px solid #334155;text-align:right;background:#0b1220;color:#e5e7eb;font-size:14px}
select{padding:7px;border-radius:8px;border:1px solid #334155;background:#0b1220;color:#e5e7eb;font-size:14px}
#toastBox{position:fixed;top:10px;left:50%;transform:translateX(-50%);z-index:50;display:flex;flex-direction:column;gap:6px}
.toast{background:rgba(15,23,42,.96);border:1px solid #334155;color:#e5e7eb;padding:8px 16px;border-radius:10px;font-size:13px;animation:slideIn .25s ease;box-shadow:0 4px 14px rgba(0,0,0,.5);transition:opacity .4s}
.toast.err{border-color:#f87171}
.ok{color:#34d399} .amber{color:#fbbf24} .sky{color:#38bdf8} .red{color:#f87171}
.badge{font-size:10.5px;font-weight:700;letter-spacing:.6px;padding:4px 9px;border-radius:999px;background:#1e293b;color:#94a3b8}
.badge.on{background:rgba(56,189,248,.14);color:#7dd3fc;border:1px solid rgba(56,189,248,.45)}
.badge.on:before{content:"";display:inline-block;width:6px;height:6px;border-radius:50%;background:#38bdf8;margin-right:6px;vertical-align:1px;animation:breathe 1.8s ease-in-out infinite}
.badge.bad{background:rgba(251,191,36,.1);color:#fcd34d}
.big4{display:grid;grid-template-columns:1fr 1fr;gap:8px}
.big4 div{background:rgba(2,6,23,.55);border:1px solid #1e293b;border-radius:10px;padding:10px}
.big4 b{display:block;font-size:22px;font-weight:700;color:#f1f5f9}
.big4 b small{font-size:12px;color:#94a3b8;font-weight:500;margin-left:2px}
.meter{height:7px;border-radius:7px;background:#0b1220;border:1px solid #1e293b;overflow:hidden;margin:12px 0 6px}
.meter i{display:block;height:100%;width:0;background:linear-gradient(90deg,#0ea5e9,#38bdf8);transition:width .8s ease}
#scope,#trend{width:100%;display:block;border-radius:10px;background:#020617;border:1px solid #1e293b}
#trend{touch-action:pan-y;cursor:crosshair}
.ro{display:grid;grid-template-columns:repeat(4,1fr);gap:6px;margin-top:10px;text-align:center}
.ro div{background:rgba(2,6,23,.6);border:1px solid #1e293b;border-radius:10px;padding:7px 2px}
.ro b{display:block;font-size:15px;color:#e5e7eb}
.ro span{font-size:10px;color:#94a3b8;letter-spacing:.5px}
.note{font-size:11.5px;color:#94a3b8;line-height:1.5}
.legend{display:flex;gap:12px;justify-content:center;font-size:11px;color:#94a3b8;margin-top:6px}
.legend i{display:inline-block;width:10px;height:3px;border-radius:2px;margin-right:4px;vertical-align:middle}
.kv{display:grid;grid-template-columns:1fr 1fr;gap:8px}
.kv div{background:rgba(2,6,23,.5);border:1px solid #1e293b;border-radius:10px;padding:8px}
.kv span{display:block;font-size:10px;letter-spacing:.6px;color:#94a3b8}
.kv b{font-size:13px;color:#e5e7eb;word-break:break-all;font-weight:600}
.kv a{color:#7dd3fc;text-decoration:none}
.step{display:flex;gap:8px;align-items:flex-start;margin:10px 0}
.num{flex:none;width:22px;height:22px;border-radius:50%;background:#059669;color:#fff;font-size:12px;font-weight:700;display:flex;align-items:center;justify-content:center}
footer{font-size:11px;color:#64748b;margin-top:18px;text-align:center}
</style></head><body>

<svg class="bg" viewBox="0 0 400 800" preserveAspectRatio="xMidYMax slice" aria-hidden="true">
 <defs>
  <linearGradient id="sky" x1="0" y1="0" x2="0" y2="1">
   <stop offset="0" stop-color="#07101c"/><stop offset=".55" stop-color="#0a1a2a"/><stop offset="1" stop-color="#0c2a24"/>
  </linearGradient>
  <radialGradient id="sunG"><stop offset="0" stop-color="#fde68a" stop-opacity=".55"/><stop offset="1" stop-color="#fde68a" stop-opacity="0"/></radialGradient>
  <linearGradient id="h1" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#166534"/><stop offset="1" stop-color="#052e16"/></linearGradient>
  <linearGradient id="h2" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#0f5132"/><stop offset="1" stop-color="#06281a"/></linearGradient>
  <linearGradient id="pv" x1="0" y1="0" x2="1" y2="1"><stop offset="0" stop-color="#1d4ed8"/><stop offset="1" stop-color="#0c4a6e"/></linearGradient>
 </defs>
 <rect width="400" height="800" fill="url(#sky)"/>
 <circle cx="40" cy="90" r="1.2" fill="#fff" opacity=".5"/><circle cx="120" cy="50" r="1" fill="#fff" opacity=".4"/>
 <circle cx="200" cy="130" r="1.1" fill="#fff" opacity=".35"/><circle cx="260" cy="60" r=".9" fill="#fff" opacity=".45"/>
 <circle cx="90" cy="200" r="1" fill="#fff" opacity=".3"/><circle cx="160" cy="260" r=".8" fill="#fff" opacity=".3"/>
 <circle cx="330" cy="290" r="95" fill="url(#sunG)"></circle>
 <circle cx="330" cy="290" r="26" fill="#fbbf24" opacity=".45"/>
 <path d="M0,600 Q90,545 190,585 T400,565 V800 H0Z" fill="url(#h2)" opacity=".85"/>
 <g transform="translate(60,470)" opacity=".75">
  <path d="M-1.5,0 L1.5,0 L3.5,125 L-3.5,125Z" fill="#cbd5e1"/>
  <g><path d="M0,0 C3,-9 3,-30 0,-50 C-3,-30 -3,-9 0,0Z" fill="#e2e8f0"/><path d="M0,0 C3,-9 3,-30 0,-50 C-3,-30 -3,-9 0,0Z" fill="#e2e8f0" transform="rotate(120)"/><path d="M0,0 C3,-9 3,-30 0,-50 C-3,-30 -3,-9 0,0Z" fill="#e2e8f0" transform="rotate(240)"/>
  </g>
  <circle r="3.2" fill="#f8fafc"/>
 </g>
 <g transform="translate(140,510) scale(.7)" opacity=".6">
  <path d="M-1.5,0 L1.5,0 L3.5,125 L-3.5,125Z" fill="#cbd5e1"/>
  <g><path d="M0,0 C3,-9 3,-30 0,-50 C-3,-30 -3,-9 0,0Z" fill="#e2e8f0"/><path d="M0,0 C3,-9 3,-30 0,-50 C-3,-30 -3,-9 0,0Z" fill="#e2e8f0" transform="rotate(120)"/><path d="M0,0 C3,-9 3,-30 0,-50 C-3,-30 -3,-9 0,0Z" fill="#e2e8f0" transform="rotate(240)"/>
  </g>
  <circle r="3.2" fill="#f8fafc"/>
 </g>
 <g transform="translate(250,495) scale(.85)" opacity=".7">
  <path d="M-1.5,0 L1.5,0 L3.5,125 L-3.5,125Z" fill="#cbd5e1"/>
  <g><path d="M0,0 C3,-9 3,-30 0,-50 C-3,-30 -3,-9 0,0Z" fill="#e2e8f0"/><path d="M0,0 C3,-9 3,-30 0,-50 C-3,-30 -3,-9 0,0Z" fill="#e2e8f0" transform="rotate(120)"/><path d="M0,0 C3,-9 3,-30 0,-50 C-3,-30 -3,-9 0,0Z" fill="#e2e8f0" transform="rotate(240)"/>
  </g>
  <circle r="3.2" fill="#f8fafc"/>
 </g>
 <path d="M0,690 Q120,640 240,675 T400,650 V800 H0Z" fill="url(#h1)"/>
 <g opacity=".9">
  <g transform="translate(200,668)"><rect x="10" y="16" width="2" height="12" fill="#64748b"/><rect x="36" y="16" width="2" height="12" fill="#64748b"/>
   <polygon points="0,0 42,0 50,18 8,18" fill="url(#pv)" stroke="#60a5fa" stroke-width=".8"/>
   <path d="M14,0 L22,18 M28,0 L36,18 M4,9 L46,9" stroke="#93c5fd" stroke-width=".5" opacity=".7"/>
   <polygon points="0,0 42,0 50,18 8,18" fill="#fff"></polygon></g>
  <g transform="translate(258,660)"><rect x="10" y="16" width="2" height="12" fill="#64748b"/><rect x="36" y="16" width="2" height="12" fill="#64748b"/>
   <polygon points="0,0 42,0 50,18 8,18" fill="url(#pv)" stroke="#60a5fa" stroke-width=".8"/>
   <path d="M14,0 L22,18 M28,0 L36,18 M4,9 L46,9" stroke="#93c5fd" stroke-width=".5" opacity=".7"/>
   <polygon points="0,0 42,0 50,18 8,18" fill="#fff"></polygon></g>
  <g transform="translate(316,652)"><rect x="10" y="16" width="2" height="12" fill="#64748b"/><rect x="36" y="16" width="2" height="12" fill="#64748b"/>
   <polygon points="0,0 42,0 50,18 8,18" fill="url(#pv)" stroke="#60a5fa" stroke-width=".8"/>
   <path d="M14,0 L22,18 M28,0 L36,18 M4,9 L46,9" stroke="#93c5fd" stroke-width=".5" opacity=".7"/>
   <polygon points="0,0 42,0 50,18 8,18" fill="#fff"></polygon></g>
 </g>

</svg>

<div id="toastBox"></div>
<div class="wrap">
<div class="top">
 <svg width="32" height="32" viewBox="0 0 24 24"><defs><linearGradient id="lg" x1="0" y1="0" x2="1" y2="1"><stop offset="0" stop-color="#34d399"/><stop offset="1" stop-color="#2563eb"/></linearGradient></defs>
  <circle cx="12" cy="12" r="11" fill="url(#lg)"/><path d="M13 3 L6 13.5 h5 l-1.5 7.5 L17 10 h-5 l1.5-7z" fill="#fff"/></svg>
 <div class="grow"><h1>Smart Hybrid Inverter</h1><div class="sub">Grid &middot; Inverter &middot; Solar</div></div>
 <span class="pill"><span id="liveDot" class="dot off"></span><span id="cLive">Connecting</span></span>
</div>
<div class="meta">
 <span class="pill"><span id="cBars" class="bars"><i></i><i></i><i></i><i></i></span><span id="cNet">--</span></span>
 <span class="pill">Up <b id="cUp" style="color:#e5e7eb">--</b></span>
</div>

<div class="tabs">
 <div class="tab active" id="tab-mon" onclick="showTab('mon')">Overview</div>
 <div class="tab" id="tab-sol" onclick="showTab('sol')">Solar</div>
 <div class="tab" id="tab-scope" onclick="showTab('scope')">Scope</div>
 <div class="tab" id="tab-bill" onclick="showTab('bill')">Billing</div>
 <div class="tab" id="tab-cal" onclick="showTab('cal')">System</div>
</div>

<!-- ================= OVERVIEW ================= -->
<div id="v-mon">
 <div class="card">
  <div class="hero">
   <div><div class="lbl">Load is powered by</div><div class="srcname" id="source">--</div></div>
   <div class="since"><span id="mode">--</span><br><span id="lastSw">--</span></div>
  </div>
  <div class="segc" id="ctl">
   <div data-c="auto" onclick="ctl('auto')">Auto</div>
   <div data-c="grid" onclick="ctl('grid')">Grid</div>
   <div data-c="inverter" onclick="ctl('inverter')">Inverter</div>
  </div>
  <div class="hint">Mode button on GPIO13 cycles Auto &rarr; Grid &rarr; Inverter</div>
  <div id="alerts"></div>
 </div>

 <div class="tiles">
  <div class="tile" id="tileGrid"><div class="tl"><span>GRID</span><span id="stGrid" class="st"></span></div>
   <div class="tv"><span id="gridV">0</span><small>V</small></div><div class="ts"><span id="gridI">0.00</span> A &middot; <span id="gridP">0</span> VA</div></div>
  <div class="tile" id="tileInv"><div class="tl"><span>INVERTER</span><span id="stInv" class="st"></span></div>
   <div class="tv"><span id="invV">0</span><small>V</small></div><div class="ts"><span id="invI">0.00</span> A &middot; <span id="invP">0</span> VA</div></div>
  <div class="tile" id="tileSol" onclick="showTab('sol')" style="cursor:pointer"><div class="tl"><span>SOLAR</span><span id="stSol" class="st"></span></div>
   <div class="tv"><span id="solWt">0.00</span><small>W</small></div><div class="ts" id="solSub">--</div></div>
 </div>

 <div class="card">
  <svg class="flow" viewBox="0 0 320 132">
   <path id="fGrid" class="fl" d="M80,20 C118,20 128,46 158,46"/>
   <path id="fInv"  class="fl" d="M80,72 C118,72 128,46 158,46"/>
   <path id="fLoad" class="fl on" d="M174,46 L240,46"/>
   <path id="fSol"  class="fl sol" d="M76,114 L110,114"/>
   <path id="fBat"  class="fl sol" d="M144,100 C144,88 118,80 80,80"/>
   <rect id="bGrid" class="nb" x="8" y="7" width="72" height="26" rx="7"/><text id="tGrid" class="nt" x="44" y="24">GRID</text>
   <rect id="bInv" class="nb" x="8" y="59" width="72" height="26" rx="7"/><text id="tInv" class="nt" x="44" y="76">INVERTER</text>
   <circle cx="166" cy="46" r="8" fill="#0b1220" stroke="#60a5fa" stroke-width="1.8"/><text x="166" y="68" class="nt" style="font-size:9px">RELAY</text>
   <rect class="nb on" x="240" y="33" width="72" height="26" rx="7"/><text class="nt on" x="276" y="50">LOAD</text>
   <rect id="bSol" class="nb sol" x="8" y="101" width="68" height="26" rx="7"/><text id="tSol" class="nt sol" x="42" y="118">SOLAR</text>
   <rect id="bBat" class="nb sol" x="110" y="101" width="68" height="26" rx="7"/><text id="tBat" class="nt sol" x="144" y="118">BATTERY</text>
  </svg>
 </div>
</div>

<!-- ================= SOLAR ================= -->
<div id="v-sol" class="hidden">
 <div class="card">
  <div class="hrow"><h3>Solar panel</h3><span id="chg" class="badge">--</span></div>
  <div class="big4">
   <div><span class="lbl">Voltage</span><b><span id="solV">0.00</span><small>V</small></b></div>
   <div><span class="lbl">Current</span><b><span id="solI">0.000</span><small>A</small></b></div>
   <div><span class="lbl">Power</span><b><span id="solW">0.00</span><small>W</small></b></div>
   <div><span class="lbl">Harvested</span><b><span id="solWh">0.00</span><small>Wh</small></b></div>
  </div>
  <div class="meter"><i id="solBar"></i></div>
  <div class="row note" style="margin:0"><span><span id="solPct">0</span>% of <span id="solRated">--</span> W rated</span><span>Peak <b id="solPeak">0.00</b> W &middot; Today <b id="solBoot">0.00</b> Wh</span></div>
  <div id="solMissing" class="alert hidden"><span>&#9888;</span><span><b>Solar sensor (INA226) not detected.</b> Check its SDA&rarr;GPIO18, SCL&rarr;GPIO15, VCC&rarr;3.3&nbsp;V and GND. Devices seen on the I2C bus: <b id="i2cSeen">--</b></span></div>
 </div>
 <div class="card">
  <div class="hrow"><h3>Trends</h3>
   <span class="seg" id="segWin"><span data-w="5" class="on">5 min</span><span data-w="30">30 min</span></span></div>
  <div style="margin-bottom:8px;text-align:center"><span class="seg" id="segMode"><span data-m="sw" class="on">Solar W</span><span data-m="sv">Solar V</span><span data-m="ac">AC volts</span><span data-m="va">Load VA</span></span></div>
  <canvas id="trend"></canvas>
  <div class="legend" id="legend"></div>
 </div>
 <div class="card note">Measured at the panel, before the XL6009 boost. Roughly 80-90% of this reaches the
  12 V battery after boost and diode losses. "Today" counts from the last restart.</div>
</div>

<!-- ================= SCOPE ================= -->
<div id="v-scope" class="hidden">
 <div class="card">
  <h3>Oscilloscope &middot; <span id="scTitle">Grid</span> voltage</h3>
  <canvas id="scope"></canvas>
  <div class="ro">
   <div><b id="roF">--</b><span>FREQ (Hz)</span></div>
   <div><b id="roPk">--</b><span>V PEAK</span></div>
   <div><b id="roRms">--</b><span>V RMS</span></div>
   <div><b id="roSr">--</b><span>kS/s</span></div>
  </div>
  <div style="margin-top:8px">
   <button class="src" id="scInv" onclick="setScopeSrc('inv')">Inverter</button>
   <button class="src" id="scGrid" onclick="setScopeSrc('grid')">Grid</button>
   <button class="ghost" id="scFilt" onclick="toggleFilter()">Filter: ON</button>
   <button class="mode" id="scRun" onclick="toggleRun()">Pause</button>
  </div>
 </div>
 <div class="card note">
  5 kHz fixed-rate capture (100 points per 50 Hz cycle), each point averaged from 4 ADC reads,
  rising-edge trigger so the wave stays still. Y-axis is converted to volts using your saved
  ZMPT calibration, so Vrms here should match the Monitor tab. Turn the filter off to see the raw signal.
 </div>
</div>

<!-- ================= BILLING ================= -->
<div id="v-bill" class="hidden">
 <div class="card">
  <h3>Estimated Billing</h3>
  <div class="row"><span>Energy from grid</span><b id="kwhGrid">--</b></div>
  <div class="row"><span>Energy from inverter</span><b id="kwhInv">--</b></div>
  <div class="row"><span>Est. grid bill</span><b id="billGrid">-- Tk</b></div>
  <div class="row"><span>Est. saved (inverter use)</span><b id="billSaved" class="ok">-- Tk</b></div>
 </div>
 <div class="card solar">
  <h3>&#9728; Solar harvest</h3>
  <div class="row"><span>Total harvested (all time)</span><b id="bSolWh" class="sky">--</b></div>
  <div class="row"><span>Since last boot</span><b id="bSolBoot">--</b></div>
  <div class="row"><span>Peak power since boot</span><b id="bSolPeak">--</b></div>
  <div class="note">Measured at the panel (INA226), before the XL6009 boost. Energy reaching the battery
   is roughly 80-90% of this after boost and diode losses.</div>
 </div>
 <div class="card note">
  Based on BERC-approved residential slab rates (June 2026): 0-75 @5.26, 76-200 @8.50,
  201-300 @9.10, 301-400 @9.62, 401-600 @15.01, 600+ @17.35 Tk/unit. "Saved" is what the inverter units would
  have added to your grid bill. Units are V&times;A (apparent power), so they slightly over-count for motors and
  LED drivers. Estimate only, not an official bill.
 </div>
</div>

<div id="v-cal" class="hidden">
 <div class="card">
  <h3>Network &amp; device</h3>
  <div class="kv">
   <div><span>NETWORK</span><b id="sNet">--</b></div>
   <div><span>OPEN APP AT</span><b id="sIp">--</b></div>
   <div><span>SIGNAL</span><b id="sRssi">--</b></div>
   <div><span>HOTSPOT CLIENTS</span><b id="sCli">--</b></div>
   <div><span>UPTIME</span><b id="sUp">--</b></div>
   <div><span>RELAY TRANSFERS</span><b id="sTr">--</b></div>
   <div><span>FREE MEMORY</span><b id="sHeap">--</b></div>
   <div><span>FIRMWARE</span><b id="sFw">--</b></div>
  </div>
  <div class="row" style="margin-top:10px"><span class="note">I2C bus (OLED 0x3C, INA226 0x40, ADS1115 0x48)</span><b id="sI2c">--</b></div>
 </div>

 <div class="card">
  <h3>WiFi settings</h3>
  <div class="row"><span>Using</span><b id="wCur">--</b></div>
  <div class="row"><span>Status</span><b id="wSt">--</b></div>
  <button class="ghost" id="wScanBtn" onclick="wifiScan()" style="margin-top:8px">Scan for networks</button>
  <div id="wList" class="wlist"></div>
  <div class="row"><span>WiFi name</span><input id="wSsid" class="wide" maxlength="32" autocomplete="off" autocapitalize="off" spellcheck="false"></div>
  <div class="row"><span>Password</span><span class="pw"><input id="wPass" class="wide" type="password" maxlength="63" autocomplete="new-password"><a onclick="wShow()" id="wEye">show</a></span></div>
  <button class="save" onclick="wifiSave()">Save &amp; connect</button>
  <button class="ghost" id="wForget" onclick="wifiForget()">Forget saved WiFi</button>
  <div id="wMsg" class="note" style="margin-top:6px"></div>
  <div class="note" style="margin-top:6px">After saving, the inverter joins the new WiFi. Its new address appears above and on the
  OLED network page. If the name or password is wrong, connect your phone to hotspot <b>SmartInverter</b>
  (password <b>changeme299</b>) and open <b>192.168.4.1</b> to try again.</div>
 </div>
<!-- ================= CALIBRATE ================= -->
 <div class="card">
  <h3>Calibration &middot; live raw readings</h3>
  <div class="row"><span>Inverter V (raw counts)</span><b id="rawInvV">--</b></div>
  <div class="row"><span>Inverter I (raw counts)</span><b id="rawInvI">--</b></div>
  <div class="row"><span>Grid V (raw counts)</span><b id="rawGridV">--</b></div>
  <div class="row"><span>Grid I (raw counts)</span><b id="rawGridI">--</b></div>
  <hr style="border-color:#1e293b">
  <div class="row"><span>Computed Inverter</span><b id="calInvLive">--</b></div>
  <div class="row"><span>Computed Grid</span><b id="calGridLive">--</b></div>
  <hr style="border-color:#1e293b">
  <div class="row"><span>Solar INA226</span><b id="calSol">--</b></div>
  <div class="row"><span>Shunt drop / bus voltage</span><b id="calSolRaw">--</b></div>
 </div>

 <div class="card">
  <h3>Guided Calibration</h3>
  <div class="step"><div class="num">1</div><div style="flex:1">
   <b>Zero the current sensors</b><div class="note">Disconnect every load (sources can stay on), then tap. Removes the sensor's no-load noise.</div>
   <div class="row"><span class="note">Baseline Inv / Grid</span><b id="zeroVals">--</b></div>
   <button class="save" onclick="zeroCur()">Zero current sensors</button></div></div>
  <div class="step"><div class="num">2</div><div style="flex:1">
   <b>Match a meter reading</b><div class="note">Connect a real load (60 W+ bulb/heater is best), read V or A on a multimeter / clamp meter, enter it, tap Set.</div>
   <div class="row"><span>Channel</span><select id="kCh"><option value="grid">Grid</option><option value="inv">Inverter</option></select></div>
   <div class="row"><span>Meter voltage (V)</span><span><input id="kV" type="number" step="0.1"><button class="src" onclick="calKnown('v')">Set</button></span></div>
   <div class="row"><span>Meter current (A)</span><span><input id="kI" type="number" step="0.001"><button class="src" onclick="calKnown('i')">Set</button></span></div>
   <div class="note">No clamp meter? For a resistive load (incandescent bulb, heater): A = rated W &divide; measured V.</div>
  </div></div>
 </div>

 <div class="card">
  <h3>Calibration Factors (manual)</h3>
  <div class="row"><span>ZMPT_CAL_INV</span><input id="zi" type="number" step="0.1"></div>
  <div class="row"><span>ZMPT_CAL_GRID</span><input id="zg" type="number" step="0.1"></div>
  <div class="row"><span>ACS sensitivity (mV/A)</span><input id="asens" type="number" step="0.1"></div>
  <div class="row"><span>ACS adjust (Inverter)</span><input id="aai" type="number" step="0.001"></div>
  <div class="row"><span>ACS adjust (Grid)</span><input id="aag" type="number" step="0.001"></div>
  <button class="save" onclick="saveCal()">Save to flash</button>
  <div id="saveMsg" class="ok" style="font-size:12px;margin-top:6px"></div>
 </div>
 <div class="card note">
  A 30A ACS712 resolves roughly 20 mA per ADC step, so loads under ~20 W will always be shaky.
  Calibrate current with a bigger load for believable numbers. Firmware v7 measures RMS over exactly two
  mains cycles, so re-run step 2 once after updating.
 </div>
</div>

<footer>EEE 299 &middot; Section 2 &middot; Group 3 &middot; North South University</footer>
</div>

<script>
let curTab='mon', lastMode=null, lastSource=null, lastChg=null, lastNet=null;
const $=id=>document.getElementById(id);
function toast(msg,err){
  const t=document.createElement('div'); t.className='toast'+(err?' err':''); t.textContent=msg;
  $('toastBox').appendChild(t);
  setTimeout(()=>{t.style.opacity='0'; setTimeout(()=>t.remove(),400);},2400);
}
function showTab(t){
  curTab=t;
  ['mon','sol','scope','bill','cal'].forEach(x=>{
    $('tab-'+x).classList.toggle('active',x===t);
    $('v-'+x).classList.toggle('hidden',x!==t);
  });
  if(t==='scope'){ resizeScope(); refreshScope(); }
  if(t==='cal'){ refreshCal(); }
  if(t==='sol'){ resizeTrend(); }
  window.scrollTo({top:0});
}
function fmtDur(s){
  s=Math.max(0,Math.floor(s)); const d=Math.floor(s/86400),h=Math.floor(s%86400/3600),m=Math.floor(s%3600/60),x=s%60;
  if(d) return d+'d '+h+'h'; if(h) return h+'h '+m+'m'; if(m) return m+'m '+x+'s'; return x+'s';
}
const tgt={},cur={},dec={};
function setNum(id,v,d){ if(!isFinite(v)) v=0; tgt[id]=v; dec[id]=d; if(!(id in cur)) cur[id]=v; }
function tick(){
  for(const id in tgt){
    cur[id]+=(tgt[id]-cur[id])*0.15;
    if(Math.abs(tgt[id]-cur[id])<Math.pow(10,-dec[id])/2) cur[id]=tgt[id];
    $(id).textContent=cur[id].toFixed(dec[id]);
  }
  requestAnimationFrame(tick);
}
requestAnimationFrame(tick);
function st(id,cls){ $(id).className='st'+(cls?' '+cls:''); }

let dataBusy=false, fails=0;
async function refresh(){
  if(dataBusy) return; dataBusy=true;
  try{
    const d=await (await fetch('/data')).json();
    fails=0;
    const g=d.source==='GRID';
    $('source').textContent=g?'Grid':'Inverter';
    $('source').className='srcname '+(g?'amber':'ok');
    $('mode').textContent=d.mode==='AUTO'?'Automatic mode':'Manual mode';
    $('lastSw').textContent=d.transfers?'switched '+fmtDur(d.last_switch_s)+' ago':'no switch since start';
    const c=d.mode==='AUTO'?'auto':(g?'grid':'inverter');
    $('ctl').querySelectorAll('div').forEach(x=>x.classList.toggle('on',x.dataset.c===c));
    setNum('gridV',d.grid_v,0); setNum('gridI',d.grid_i,2); setNum('gridP',d.grid_v*d.grid_i,0);
    setNum('invV',d.inv_v,0); setNum('invI',d.inv_i,2); setNum('invP',d.inv_v*d.inv_i,0);
    st('stGrid',d.grid_v<1?'bad':(d.grid_ok?'ok':'warn'));
    st('stInv',d.inv_v<1?'':(d.inv_healthy?'ok':'warn'));
    $('tileGrid').classList.toggle('live',g); $('tileInv').classList.toggle('live',!g);
    ['fGrid','bGrid','tGrid'].forEach(id=>$(id).classList.toggle('on',g));
    ['fInv','bInv','tInv'].forEach(id=>$(id).classList.toggle('on',!g));
    $('kwhGrid').textContent=d.kwh_grid.toFixed(3)+' kWh';
    $('kwhInv').textContent=d.kwh_inv.toFixed(3)+' kWh';
    $('billGrid').textContent=d.bill_grid.toFixed(2)+' Tk';
    $('billSaved').textContent=d.bill_saved.toFixed(2)+' Tk';
    if(lastSource!==null&&lastSource!==d.source) toast('Switched to '+(g?'grid':'inverter'));
    lastSource=d.source; lastMode=d.mode;

    /* solar */
    const so=d.sol_ok, chg=so&&d.sol_chg;
    setNum('solWt',so?d.sol_w:0,2);
    $('solSub').textContent=!so?'sensor missing':(d.sol_v.toFixed(2)+' V'+(chg?' \u00b7 charging':''));
    st('stSol',!so?'warn':(chg?'sky':''));
    setNum('solV',so?d.sol_v:0,2); setNum('solI',so?d.sol_i:0,3); setNum('solW',so?d.sol_w:0,2);
    setNum('solWh',d.sol_wh,2); setNum('solPeak',d.sol_peak,2); setNum('solBoot',d.sol_wh_boot,2);
    const pct=!so?0:Math.min(100,Math.max(0,d.sol_w/d.sol_rated*100));
    $('solBar').style.width=pct+'%'; $('solPct').textContent=pct.toFixed(0); $('solRated').textContent=d.sol_rated;
    $('chg').textContent=!so?'NO SENSOR':(chg?'CHARGING':(d.sol_v>1?'IDLE':'NO SUN'));
    $('chg').className='badge'+(!so?' bad':(chg?' on':''));
    $('solMissing').classList.toggle('hidden',so);
    $('i2cSeen').textContent=d.i2c||'none';
    ['fSol','fBat','bSol','bBat','tSol','tBat'].forEach(id=>$(id).classList.toggle('on',chg));
    $('bSolWh').textContent=d.sol_wh.toFixed(2)+' Wh';
    $('bSolBoot').textContent=d.sol_wh_boot.toFixed(2)+' Wh';
    $('bSolPeak').textContent=d.sol_peak.toFixed(2)+' W';
    if(lastChg!==null&&so&&lastChg!==chg) toast(chg?'Solar charging started':'Solar charging stopped');
    lastChg=so?chg:null;

    /* alerts: static, no flashing */
    let a='';
    if(d.inv_unstable) a+='<div class="alert red"><span>&#9888;</span><span><b>Inverter output unstable.</b> Its voltage is jumping or out of range, so Auto mode will not switch to it.</span></div>';
    if(d.grid_v>=1&&!d.grid_ok) a+='<div class="alert"><span>&#9888;</span><span><b>Grid voltage low</b> ('+d.grid_v.toFixed(0)+' V).</span></div>';
    if(!so) a+='<div class="alert"><span>&#9888;</span><span><b>Solar sensor not detected.</b> <a onclick="showTab(\'sol\')">See wiring check</a></span></div>';
    if($('alerts').innerHTML!==a) $('alerts').innerHTML=a;

    /* network / system */
    const ap=d.net_mode==='HOTSPOT';
    $('cNet').textContent=ap?'Hotspot \u00b7 '+d.ap_clients+' connected':(d.net_ssid+' \u00b7 '+d.net_rssi+' dBm');
    const lv=ap?4:(d.net_rssi>-55?4:d.net_rssi>-65?3:d.net_rssi>-75?2:1);
    $('cBars').querySelectorAll('i').forEach((b,i)=>b.classList.toggle('on',i<lv));
    $('cUp').textContent=fmtDur(d.uptime_s);
    $('sNet').textContent=ap?'Hotspot "'+d.ap_ssid+'"'+(d.sta_ok?' (WiFi OK)':' (retrying WiFi)'):'WiFi "'+d.net_ssid+'"';
    const url=ap?'192.168.4.1':d.net_ip;
    $('sIp').innerHTML='<a href="http://'+url+'/">'+url+'</a>'+(ap?' (hotspot)':'<br><a href="http://'+d.mdns+'.local/">'+d.mdns+'.local</a>')
      +(ap&&d.sta_ok?'<br>On WiFi "'+esc(d.net_ssid)+'": <a href="http://'+d.net_ip+'/">'+d.net_ip+'</a>':'');
    $('wCur').textContent='"'+d.net_ssid+'"'+(d.wifi_custom?' (saved)':' (default)');
    $('wSt').textContent=d.sta_ok?'connected \u00b7 '+d.net_ip:d.sta_status;
    $('wForget').classList.toggle('hidden',!d.wifi_custom);
    $('sRssi').textContent=ap?(d.sta_ok?d.net_rssi+' dBm':'n/a'):d.net_rssi+' dBm ('+['weak','weak','fair','good','excellent'][lv]+')';
    $('sCli').textContent=ap?d.ap_clients:'hotspot off';
    $('sUp').textContent=d.uptime;
    $('sTr').textContent=d.transfers;
    $('sHeap').textContent=(d.heap/1024).toFixed(0)+' kB';
    $('sFw').textContent=d.fw;
    $('sI2c').textContent=d.i2c||'none';
    if(lastNet!==null&&lastNet!==d.net_mode) toast(ap?'Switched to hotspot mode':'Joined WiFi '+d.net_ssid);
    lastNet=d.net_mode;
    $('liveDot').classList.remove('off'); $('cLive').textContent='Live';

    pushHist({t:Date.now(),sw:d.sol_w,sv:d.sol_v,gv:d.grid_v,iv:d.inv_v,va:g?d.grid_v*d.grid_i:d.inv_v*d.inv_i});
  }catch(e){ if(++fails>1){ $('liveDot').classList.add('off'); $('cLive').textContent='Offline'; } }
  dataBusy=false;
}
function esc(t){ return String(t).replace(/[&<>"']/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c])); }
function wShow(){ const p=$('wPass'); p.type=p.type==='password'?'text':'password'; $('wEye').textContent=p.type==='password'?'show':'hide'; }
let wScanning=false;
async function wifiScan(){
  if(wScanning) return; wScanning=true; $('wScanBtn').textContent='Scanning...'; $('wList').innerHTML='';
  try{
    let r=await (await fetch('/wifiscan?new=1')).json(), tries=0;
    while(r.state!=='done'&&tries++<20){ await new Promise(z=>setTimeout(z,700)); r=await (await fetch('/wifiscan')).json(); }
    const nets=(r.nets||[]).sort((a,b)=>b.rssi-a.rssi);
    $('wList').innerHTML=nets.length?'':'<div class="note">No networks found. Type the name below.</div>';
    nets.forEach(n=>{ const el=document.createElement('div');
      el.innerHTML='<span>'+(n.lock?'&#128274; ':'')+esc(n.ssid)+'</span><small>'+n.rssi+' dBm</small>';
      el.onclick=()=>{ $('wSsid').value=n.ssid; $('wPass').value=''; $('wPass').focus(); };
      $('wList').appendChild(el); });
  }catch(e){ toast('Scan failed, try again',true); }
  wScanning=false; $('wScanBtn').textContent='Scan again';
}
async function wifiSave(){
  const ssid=$('wSsid').value.trim(), pass=$('wPass').value;
  if(!ssid){ toast('Enter or pick a WiFi name',true); return; }
  if(pass&&(pass.length<8||pass.length>63)){ toast('Password must be 8-63 characters',true); return; }
  try{ const r=await fetch('/wifisave',{method:'POST',body:new URLSearchParams({ssid,pass})}), t=await r.text();
    $('wMsg').textContent=t; toast(r.ok?'WiFi saved':t,!r.ok);
    if(r.ok){ $('wPass').value=''; $('wMsg').textContent=t+' If this page stops updating, join hotspot SmartInverter and open 192.168.4.1, or check the OLED network page for the new IP.'; }
  }catch(e){ toast('Could not reach the inverter',true); }
}
async function wifiForget(){
  try{ const t=await (await fetch('/wififorget',{method:'POST'})).text(); $('wMsg').textContent=t; toast(t); }catch(e){ toast('Could not reach the inverter',true); }
}
function ctl(c){ (c==='auto'?fetch('/mode?set=auto'):fetch('/select?src='+c)).then(refresh); }

/* ---- live trend chart ---- */
let hist=[], chartMode='sw', chartWin=5, hoverX=null;
const SER={sw:[['sw','#38bdf8','Solar power','W']],sv:[['sv','#38bdf8','Solar voltage','V']],
  ac:[['gv','#fbbf24','Grid','V'],['iv','#34d399','Inverter','V']],va:[['va','#a78bfa','Load (active source)','VA']]};
function pushHist(p){ hist.push(p); const lim=Date.now()-31*60000; while(hist.length&&hist[0].t<lim) hist.shift(); if(curTab==='sol') drawTrend(); }
async function loadHist(){
  try{ const h=await (await fetch('/history')).json(), now=Date.now(), n=h.sw.length;
    const pts=[]; for(let i=0;i<n;i++) pts.push({t:now-(n-i)*h.step*1000,sw:h.sw[i],sv:h.sv[i],gv:h.gv[i],iv:h.iv[i],va:null});
    hist=pts.concat(hist); drawTrend();
  }catch(e){}
}
const tc=$('trend'), tx=tc.getContext('2d');
function resizeTrend(){
  const dpr=window.devicePixelRatio||1, w=tc.clientWidth||360, h=Math.round(w*0.52);
  tc.style.height=h+'px'; tc.width=w*dpr; tc.height=h*dpr; tx.setTransform(dpr,0,0,dpr,0,0); drawTrend();
}
function nice(r){ const e=Math.pow(10,Math.floor(Math.log10(r/4))); for(const m of [1,2,2.5,5,10]) if(r/(m*e)<=4) return m*e; return 10*e; }
function drawTrend(){
  const W=tc.clientWidth, H=tc.clientHeight; if(!W||!H) return;
  const L=40,R=8,T=12,B=22,pw=W-L-R,ph=H-T-B, now=Date.now(), span=chartWin*60000, t0=now-span;
  const ser=SER[chartMode], pts=hist.filter(p=>p.t>=t0);
  tx.clearRect(0,0,W,H);
  let mx=0; pts.forEach(p=>ser.forEach(s=>{ const v=p[s[0]]; if(v!=null&&v>mx) mx=v; }));
  const step=nice(Math.max(mx*1.15,chartMode==='sw'?0.5:chartMode==='sv'?1:10)), ymax=Math.max(step,Math.ceil(mx*1.15/step)*step);
  const dp=step<0.1?2:step<1?1:0;
  const X=t=>L+(t-t0)/span*pw, Y=v=>T+ph-v/ymax*ph;
  tx.font='10px -apple-system,Arial'; tx.lineWidth=1;
  for(let y=0;y<=ymax+1e-9;y+=step){
    tx.strokeStyle=y===0?'rgba(148,163,184,.45)':'rgba(96,165,250,.12)';
    tx.beginPath(); tx.moveTo(L,Y(y)); tx.lineTo(L+pw,Y(y)); tx.stroke();
    tx.fillStyle='#94a3b8'; tx.textAlign='right'; tx.textBaseline='middle'; tx.fillText(y.toFixed(dp),L-5,Y(y));
  }
  const ms=chartWin===5?60000:300000;
  for(let k=0;k<=span/ms;k++){ const t=now-k*ms;
    tx.strokeStyle='rgba(96,165,250,.12)'; tx.beginPath(); tx.moveTo(X(t),T); tx.lineTo(X(t),T+ph); tx.stroke();
    tx.fillStyle='#94a3b8'; tx.textAlign=k===0?'right':'center'; tx.textBaseline='top'; tx.fillText(k?'-'+(k*ms/60000)+'m':'now',X(t),T+ph+5);
  }
  tx.fillStyle='#64748b'; tx.textAlign='left'; tx.textBaseline='top'; tx.fillText(ser[0][3],4,2);
  $('legend').innerHTML=ser.map(s=>'<span><i style="background:'+s[1]+'"></i>'+s[2]+'</span>').join('');
  if(pts.length<2){ tx.fillStyle='#94a3b8'; tx.textAlign='center'; tx.textBaseline='middle'; tx.font='13px -apple-system,Arial';
    tx.fillText('Collecting data\u2026',L+pw/2,T+ph/2); return; }
  ser.forEach((s,si)=>{
    const P=pts.filter(p=>p[s[0]]!=null); if(P.length<2) return;
    tx.beginPath(); P.forEach((p,i)=>{ const x=X(p.t),y=Y(p[s[0]]); i?tx.lineTo(x,y):tx.moveTo(x,y); });
    tx.strokeStyle=s[1]; tx.lineWidth=2; tx.lineJoin='round'; tx.shadowColor=s[1]; tx.shadowBlur=6; tx.stroke(); tx.shadowBlur=0;
    if(si===0){ tx.lineTo(X(P[P.length-1].t),T+ph); tx.lineTo(X(P[0].t),T+ph); tx.closePath();
      const gr=tx.createLinearGradient(0,T,0,T+ph); gr.addColorStop(0,s[1]+'55'); gr.addColorStop(1,s[1]+'00'); tx.fillStyle=gr; tx.fill(); }
  });
  if(hoverX!==null&&hoverX>=L&&hoverX<=L+pw){
    const tt=t0+(hoverX-L)/pw*span; let best=pts[0];
    pts.forEach(p=>{ if(Math.abs(p.t-tt)<Math.abs(best.t-tt)) best=p; });
    const x=X(best.t);
    tx.strokeStyle='rgba(226,232,240,.5)'; tx.setLineDash([4,4]); tx.beginPath(); tx.moveTo(x,T); tx.lineTo(x,T+ph); tx.stroke(); tx.setLineDash([]);
    const lines=[]; ser.forEach(s=>{ const v=best[s[0]]; if(v==null) return;
      tx.fillStyle=s[1]; tx.beginPath(); tx.arc(x,Y(v),4,0,7); tx.fill();
      lines.push([s[1],s[2]+': '+v.toFixed(s[3]==='V'&&chartMode!=='ac'?2:s[3]==='W'?2:0)+' '+s[3]]); });
    lines.push(['#94a3b8',fmtDur((now-best.t)/1000)+' ago']);
    tx.font='11px -apple-system,Arial'; const bw=Math.max(...lines.map(l=>tx.measureText(l[1]).width))+14, bh=lines.length*15+8;
    const bx=Math.min(Math.max(x+8,L),L+pw-bw), by=T+4;
    tx.fillStyle='rgba(15,23,42,.92)'; tx.strokeStyle='#334155'; tx.beginPath(); tx.rect(bx,by,bw,bh); tx.fill(); tx.stroke();
    lines.forEach((l,i)=>{ tx.fillStyle=l[0]; tx.textAlign='left'; tx.textBaseline='top'; tx.fillText(l[1],bx+7,by+5+i*15); });
  }
}
tc.addEventListener('pointermove',e=>{ hoverX=e.clientX-tc.getBoundingClientRect().left; drawTrend(); });
tc.addEventListener('pointerdown',e=>{ hoverX=e.clientX-tc.getBoundingClientRect().left; drawTrend(); });
tc.addEventListener('pointerleave',()=>{ hoverX=null; drawTrend(); });
function segInit(id,attr,fn){ $(id).querySelectorAll('span').forEach(s=>s.onclick=()=>{
  $(id).querySelectorAll('span').forEach(o=>o.classList.toggle('on',o===s)); fn(s.dataset[attr]); drawTrend(); }); }
segInit('segWin','w',v=>chartWin=+v);
segInit('segMode','m',v=>chartMode=v);
window.addEventListener('resize',()=>{ resizeTrend(); resizeScope(); });

/* ---- calibrate ---- */
async function refreshCal(){
  try{
    const d=await (await fetch('/getcal')).json();
    $('rawInvV').textContent=d.raw_inv_v.toFixed(1);
    $('rawInvI').textContent=d.raw_inv_i.toFixed(1);
    $('rawGridV').textContent=d.raw_grid_v.toFixed(1);
    $('rawGridI').textContent=d.raw_grid_i.toFixed(1);
    $('calInvLive').textContent=d.inv_v.toFixed(1)+' V, '+d.inv_i.toFixed(3)+' A';
    $('calGridLive').textContent=d.grid_v.toFixed(1)+' V, '+d.grid_i.toFixed(3)+' A';
    $('zeroVals').textContent=d.acs_zero_inv.toFixed(1)+' / '+d.acs_zero_grid.toFixed(1);
    $('calSol').innerHTML=d.sol_ok?'<span class="ok">found at 0x'+d.ina_addr.toString(16).toUpperCase()+'</span> &middot; '+d.shunt_ohm.toFixed(3)+' &Omega;':'<span class="red">not found</span>';
    $('calSolRaw').textContent=d.sol_ok?d.sol_shunt_mv.toFixed(2)+' mV / '+d.sol_bus_v.toFixed(3)+' V':'--';
    if(!window.calLoaded){
      $('zi').value=d.zmpt_inv; $('zg').value=d.zmpt_grid; $('asens').value=d.acs_sens;
      $('aai').value=d.acs_adj_inv.toFixed(4); $('aag').value=d.acs_adj_grid.toFixed(4);
      window.calLoaded=true;
    }
  }catch(e){}
}
async function saveCal(){
  const f={zi:$('zi').value,zg:$('zg').value,asens:$('asens').value,aai:$('aai').value,aag:$('aag').value};
  for(const k in f){ if(!(parseFloat(f[k])>0)){ toast('Every factor must be a number above 0',true); return; } }
  try{ const r=await fetch('/setcal?'+new URLSearchParams(f)), t=await r.text();
    if(!r.ok){ toast(t,true); return; }
    $('saveMsg').textContent='Saved!'; toast('Calibration saved to flash');
    setTimeout(()=>$('saveMsg').textContent='',1500);
  }catch(e){ toast('Save failed',true); }
}
async function zeroCur(){
  toast('Measuring no-load noise...');
  try{ const d=await (await fetch('/zerocur')).json();
    toast('Zeroed: Inv '+d.zero_inv.toFixed(1)+' / Grid '+d.zero_grid.toFixed(1)+' counts'); refreshCal();
  }catch(e){ toast('Zeroing failed',true); }
}
async function calKnown(type){
  const val=$(type==='v'?'kV':'kI').value;
  if(!(parseFloat(val)>0)){ toast('Enter a meter reading first',true); return; }
  toast('Measuring...');
  try{ const d=await (await fetch('/calknown?ch='+$('kCh').value+'&type='+type+'&val='+val)).json();
    toast(d.msg,!d.ok); if(d.ok){ window.calLoaded=false; refreshCal(); }
  }catch(e){ toast('Calibration failed',true); }
}

/* ---- oscilloscope ---- */
let scopeSrc='grid', scopeRun=true, scopeFilt=true, scopeBusy=false, lastWave=null;
const sc=$('scope'), sx=sc.getContext('2d');
function resizeScope(){
  const dpr=window.devicePixelRatio||1, w=sc.clientWidth||360, h=Math.round(w*0.62);
  sc.style.height=h+'px'; sc.width=w*dpr; sc.height=h*dpr; sx.setTransform(dpr,0,0,dpr,0,0);
  if(lastWave) drawScope(lastWave);
}
function setScopeSrc(s){
  scopeSrc=s; $('scInv').classList.toggle('selected',s==='inv'); $('scGrid').classList.toggle('selected',s==='grid');
  $('scTitle').textContent=s==='inv'?'Inverter':'Grid';
}
function toggleFilter(){ scopeFilt=!scopeFilt; $('scFilt').textContent='Filter: '+(scopeFilt?'ON':'OFF'); if(lastWave) drawScope(lastWave); }
function toggleRun(){ scopeRun=!scopeRun; $('scRun').textContent=scopeRun?'Pause':'Resume'; }
async function refreshScope(){
  if(curTab!=='scope'||!scopeRun||scopeBusy) return;
  scopeBusy=true;
  try{ lastWave=await (await fetch('/waveform?src='+scopeSrc)).json(); drawScope(lastWave); }catch(e){}
  scopeBusy=false;
}
function median3(a){ const o=a.slice(); for(let i=1;i<a.length-1;i++){ const x=a[i-1],y=a[i],z=a[i+1];
  o[i]=Math.max(Math.min(x,y),Math.min(Math.max(x,y),z)); } return o; }
function movAvg(a,k){ const h=k>>1,o=new Array(a.length);
  for(let i=0;i<a.length;i++){ let s=0,c=0; for(let j=i-h;j<=i+h;j++){ if(j>=0&&j<a.length){s+=a[j];c++;} } o[i]=s/c; } return o; }
function niceStep(r){ const c=[1,2,5,10,20,25,50,100,200,500]; for(const s of c) if(r/s<=4) return s; return 1000; }

function drawScope(d){
  const W=sc.clientWidth, H=sc.clientHeight, L=44, R=10, T=12, B=30, pw=W-L-R, ph=H-T-B;
  const n=d.samples.length, dt=d.elapsed_us/n/1000;           // ms per sample
  let s=d.samples.slice(); if(scopeFilt) s=movAvg(median3(s),5);
  const mean=s.reduce((a,b)=>a+b,0)/n, k=1000/d.cal;
  const v=s.map(x=>(x-mean)*k);
  let vmax=0; v.forEach(x=>{ if(Math.abs(x)>vmax) vmax=Math.abs(x); });
  const hyst=vmax*0.1, cross=[]; let armed=false;
  for(let i=1;i<n;i++){ if(v[i]<-hyst) armed=true; if(armed&&v[i-1]<0&&v[i]>=0){ cross.push(i); armed=false; } }
  const hasSig=vmax>5;
  const trig=(hasSig&&cross.length&&cross[0]<n/3)?cross[0]:0;
  const showN=Math.min(n-trig,Math.round(60/dt));              // 60 ms window = 3 cycles @ 50 Hz
  const win=v.slice(trig,trig+showN);

  let freq=null; if(hasSig&&cross.length>=2) freq=1000/(((cross[cross.length-1]-cross[0])/(cross.length-1))*dt);
  let ss=0; const rmsN=(cross.length>=2)?(cross[cross.length-1]-cross[0]):n, rmsS=(cross.length>=2)?cross[0]:0;
  for(let i=rmsS;i<rmsS+rmsN;i++) ss+=v[i]*v[i];
  const vrms=Math.sqrt(ss/rmsN);
  $('roF').textContent=freq?freq.toFixed(1):'--';
  $('roPk').textContent=hasSig?vmax.toFixed(0):'0';
  $('roRms').textContent=hasSig?vrms.toFixed(0):'0';
  $('roSr').textContent=(n/(d.elapsed_us/1e6)/1000).toFixed(1);

  sx.clearRect(0,0,W,H);
  const step=niceStep((hasSig?vmax*1.15:10)), ymax=Math.max(step,Math.ceil((hasSig?vmax*1.15:10)/step)*step);
  const X=t=>L+t/(showN*dt)*pw, Y=val=>T+ph/2-val/ymax*(ph/2);
  sx.font='10px -apple-system,Arial'; sx.lineWidth=1;
  for(let y=-ymax;y<=ymax+1e-6;y+=step){
    sx.strokeStyle=y===0?'rgba(148,163,184,.55)':'rgba(96,165,250,.13)';
    sx.beginPath(); sx.moveTo(L,Y(y)); sx.lineTo(L+pw,Y(y)); sx.stroke();
    sx.fillStyle='#94a3b8'; sx.textAlign='right'; sx.textBaseline='middle'; sx.fillText(y.toFixed(0),L-5,Y(y));
  }
  const tTot=showN*dt, tStep=tTot>40?10:5;
  for(let t=0;t<=tTot+1e-6;t+=tStep){
    sx.strokeStyle='rgba(96,165,250,.13)'; sx.beginPath(); sx.moveTo(X(t),T); sx.lineTo(X(t),T+ph); sx.stroke();
    sx.fillStyle='#94a3b8'; sx.textAlign='center'; sx.textBaseline='top'; sx.fillText(t.toFixed(0),X(t),T+ph+4);
  }
  sx.strokeStyle='rgba(148,163,184,.6)'; sx.strokeRect(L,T,pw,ph);
  sx.fillStyle='#cbd5e1'; sx.textAlign='center'; sx.textBaseline='bottom'; sx.fillText('Time (ms)',L+pw/2,H-1);
  sx.save(); sx.translate(11,T+ph/2); sx.rotate(-Math.PI/2); sx.textBaseline='middle'; sx.fillText('Voltage (V)',0,0); sx.restore();

  if(!hasSig){ sx.fillStyle='#f87171'; sx.textAlign='center'; sx.textBaseline='middle'; sx.font='14px -apple-system,Arial';
    sx.fillText('No signal on this channel',L+pw/2,T+ph/4); }

  const col=scopeSrc==='grid'?'#fbbf24':'#34d399';
  sx.save(); sx.beginPath(); sx.rect(L,T,pw,ph); sx.clip();
  sx.strokeStyle=col; sx.lineWidth=2.2; sx.shadowColor=col; sx.shadowBlur=8; sx.lineJoin='round';
  sx.beginPath(); win.forEach((val,i)=>{ const x=X(i*dt),y=Y(val); i?sx.lineTo(x,y):sx.moveTo(x,y); }); sx.stroke();
  sx.restore();
  if(hasSig){ sx.fillStyle=col; sx.beginPath(); sx.moveTo(L-1,Y(0)-5); sx.lineTo(L+6,Y(0)); sx.lineTo(L-1,Y(0)+5); sx.fill(); }
}

setScopeSrc('grid');
resizeScope();
resizeTrend();
loadHist();
setInterval(refresh,1500);
setInterval(()=>{ if(curTab==='cal') refreshCal(); },1000);
setInterval(refreshScope,250);
refresh();
</script></body></html>
)HTML";

void handleRoot() { server.send_P(200, "text/html; charset=utf-8", INDEX_HTML); }

void handleData() {
  StaticJsonDocument<2048> doc;
  bool ap = (netMode == NET_AP);
  doc["mode"]         = (currentMode == MODE_AUTO) ? "AUTO" : "MANUAL";
  doc["source"]       = (activeSource == SRC_GRID) ? "GRID" : "INVERTER";
  doc["uptime"]       = formatUptime();
  doc["uptime_s"]     = (millis() - bootMillis) / 1000;
  doc["inv_v"]        = invVoltage;
  doc["inv_i"]        = invCurrent;
  doc["grid_v"]       = gridVoltage;
  doc["grid_i"]       = gridCurrent;
  doc["inv_unstable"] = invUnstable;
  doc["inv_healthy"]  = inverterHealthy();
  doc["grid_ok"]      = gridVoltage >= GRID_VOLT_MIN;
  doc["kwh_inv"]      = kwhInverter;
  doc["kwh_grid"]     = kwhGrid;
  doc["bill_grid"]    = estimateBillBDT(kwhGrid);
  doc["bill_saved"]   = estimateSavedBDT();
  doc["transfers"]    = transferCount;
  doc["last_switch_s"] = (millis() - lastSourceChange) / 1000;
  // solar
  doc["sol_ok"]       = solarOk;
  doc["sol_v"]        = solarV;
  doc["sol_i"]        = solarI;
  doc["sol_w"]        = solarW;
  doc["sol_wh"]       = solarWh;
  doc["sol_wh_boot"]  = solarWhBoot;
  doc["sol_peak"]     = solarPeakW;
  doc["sol_chg"]      = solarCharging;
  doc["sol_rated"]    = SOLAR_PANEL_RATED_W;
  // network / system
  doc["net_mode"]     = ap ? "HOTSPOT" : "WIFI";
  doc["sta_ok"]       = staConnected();
  doc["net_ssid"]     = wifiSsid;
  doc["wifi_custom"]  = wifiCustom;
  doc["sta_status"]   = staStatusText();
  doc["net_ip"]       = staConnected() ? WiFi.localIP().toString() : String("");
  doc["net_rssi"]     = staConnected() ? WiFi.RSSI() : 0;
  doc["ap_ssid"]      = AP_SSID;
  doc["ap_clients"]   = ap ? WiFi.softAPgetStationNum() : 0;
  doc["mdns"]         = MDNS_NAME;
  doc["heap"]         = ESP.getFreeHeap();
  doc["fw"]           = FW_VERSION;
  doc["i2c"]          = i2cDevices;
  String out;
  serializeJson(doc, out);
  server.send(200, "application/json", out);
}

// {"step":10,"sw":[..],"sv":[..],"gv":[..],"iv":[..]}  oldest first
void handleHistory() {
  String out;
  out.reserve(histCount * 4 * 7 + 64);
  out += "{\"step\":"; out += (HIST_STEP_MS / 1000);
  const float* arrs[4] = {histSolW, histSolV, histGridV, histInvV};
  const char* names[4] = {"sw", "sv", "gv", "iv"};
  const int decimals[4] = {2, 2, 0, 0};
  int start = (histHead - histCount + HIST_N) % HIST_N;
  for (int a = 0; a < 4; a++) {
    out += ",\""; out += names[a]; out += "\":[";
    for (int i = 0; i < histCount; i++) {
      if (i) out += ",";
      out += String(arrs[a][(start + i) % HIST_N], decimals[a]);
    }
    out += "]";
  }
  out += "}";
  server.send(200, "application/json", out);
}

void handleGetCal() {
  StaticJsonDocument<1024> doc;
  doc["raw_inv_v"] = rawInvVCounts;
  doc["raw_inv_i"] = rawInvICounts;
  doc["raw_grid_v"] = rawGridVCounts;
  doc["raw_grid_i"] = rawGridICounts;
  doc["inv_v"] = invVoltage;
  doc["inv_i"] = invCurrent;
  doc["grid_v"] = gridVoltage;
  doc["grid_i"] = gridCurrent;
  doc["zmpt_inv"] = ZMPT_CAL_INV;
  doc["zmpt_grid"] = ZMPT_CAL_GRID;
  doc["acs_sens"] = ACS_SENSITIVITY_MVPA;
  doc["acs_adj_inv"] = ACS_CAL_ADJUST_INV;
  doc["acs_adj_grid"] = ACS_CAL_ADJUST_GRID;
  doc["acs_zero_inv"] = ACS_ZERO_INV;
  doc["acs_zero_grid"] = ACS_ZERO_GRID;
  doc["sol_ok"] = solarOk;
  doc["sol_shunt_mv"] = solarShuntMv;
  doc["sol_bus_v"] = solarBusV;
  doc["shunt_ohm"] = SOLAR_SHUNT_OHMS;
  doc["ina_addr"] = inaAddr;
  doc["i2c"] = i2cDevices;
  String out;
  serializeJson(doc, out);
  server.send(200, "application/json", out);
}

// Reads one factor; false (and an error reply) if present but not a sane positive number.
bool readCalArg(const char* key, float lo, float hi, float &dst) {
  if (!server.hasArg(key)) return true;
  float v = server.arg(key).toFloat();
  if (isnan(v) || v < lo || v > hi) {
    server.send(400, "text/plain", String("Invalid value for ") + key + " (allowed " + String(lo, 3) + " to " + String(hi, 0) + ")");
    return false;
  }
  dst = v;
  return true;
}

void handleSetCal() {
  // validate everything first, apply only if all are good
  float zi = ZMPT_CAL_INV, zg = ZMPT_CAL_GRID, as = ACS_SENSITIVITY_MVPA,
        ai = ACS_CAL_ADJUST_INV, ag = ACS_CAL_ADJUST_GRID;
  if (!readCalArg("zi", 1.0f, 100000.0f, zi)) return;
  if (!readCalArg("zg", 1.0f, 100000.0f, zg)) return;
  if (!readCalArg("asens", 1.0f, 1000.0f, as)) return;
  if (!readCalArg("aai", 0.01f, 100.0f, ai)) return;
  if (!readCalArg("aag", 0.01f, 100.0f, ag)) return;

  ZMPT_CAL_INV = zi; ZMPT_CAL_GRID = zg; ACS_SENSITIVITY_MVPA = as;
  ACS_CAL_ADJUST_INV = ai; ACS_CAL_ADJUST_GRID = ag;

  prefs.putFloat("zcalInv", ZMPT_CAL_INV);
  prefs.putFloat("zcalGrid", ZMPT_CAL_GRID);
  prefs.putFloat("acsSens", ACS_SENSITIVITY_MVPA);
  prefs.putFloat("acsAdjInv", ACS_CAL_ADJUST_INV);
  prefs.putFloat("acsAdjGrid", ACS_CAL_ADJUST_GRID);

  server.send(200, "text/plain", "OK");
}

// Step 1 of guided calibration: record no-load noise of both ACS712s
void handleZeroCur() {
  ACS_ZERO_INV  = sampleWindowAveraged(PIN_ACS_INV, 8);
  ACS_ZERO_GRID = sampleWindowAveraged(PIN_ACS_GRID, 8);
  prefs.putFloat("acsZeroInv", ACS_ZERO_INV);
  prefs.putFloat("acsZeroGrid", ACS_ZERO_GRID);
  invCurrent = 0; gridCurrent = 0;
  String out = "{\"zero_inv\":" + String(ACS_ZERO_INV, 2) + ",\"zero_grid\":" + String(ACS_ZERO_GRID, 2) + "}";
  server.send(200, "application/json", out);
}

// Step 2: user types the meter's reading, ESP32 computes the factor
void handleCalKnown() {
  bool isInv = (server.arg("ch") == "inv");
  bool isV   = (server.arg("type") == "v");
  float val  = server.arg("val").toFloat();
  String msg; bool ok = false;

  if (!(val > 0)) {
    msg = "Invalid value";
  } else if (isV) {
    float raw = sampleWindowAveraged(isInv ? PIN_ZMPT_INV : PIN_ZMPT_GRID, 4);
    if (raw < 2) {
      msg = "No voltage signal on that channel";
    } else {
      float cal = raw * 1000.0f / val;
      if (isInv) { ZMPT_CAL_INV = cal;  prefs.putFloat("zcalInv", cal);  invVoltage = val; }
      else       { ZMPT_CAL_GRID = cal; prefs.putFloat("zcalGrid", cal); gridVoltage = val; }
      msg = "Voltage factor set to " + String(cal, 1); ok = true;
    }
  } else {
    float raw = sampleWindowAveraged(isInv ? PIN_ACS_INV : PIN_ACS_GRID, 8);
    float base = baseAmps(raw, isInv ? ACS_ZERO_INV : ACS_ZERO_GRID);
    if (base < 0.002f) {
      msg = "Signal too small -- use a bigger load";
    } else {
      float adj = val / base;
      if (isInv) { ACS_CAL_ADJUST_INV = adj;  prefs.putFloat("acsAdjInv", adj);  invCurrent = val; }
      else       { ACS_CAL_ADJUST_GRID = adj; prefs.putFloat("acsAdjGrid", adj); gridCurrent = val; }
      msg = "Current adjust set to " + String(adj, 4); ok = true;
    }
  }
  String out = String("{\"ok\":") + (ok ? "true" : "false") + ",\"msg\":\"" + msg + "\"}";
  server.send(200, "application/json", out);
}

void handleModeSet() {
  if (server.arg("set") == "manual") setModeCycle((manualRequest == SRC_GRID) ? CYC_GRID : CYC_INV);
  else                               setModeCycle(CYC_AUTO);
  server.send(200, "text/plain", "OK");
}

void handleSelect() {
  setModeCycle((server.arg("src") == "inverter") ? CYC_INV : CYC_GRID);
  server.send(200, "text/plain", "OK");
}

// {"elapsed_us":..,"cal":..,"samples":[...]}  (built by hand -- cheap)
void handleWaveform() {
  bool grid = (server.arg("src") == "grid");
  captureWaveform(grid ? PIN_ZMPT_GRID : PIN_ZMPT_INV);
  String out;
  out.reserve(WAVE_SAMPLES * 5 + 64);
  out += "{\"elapsed_us\":"; out += waveElapsedUs;
  out += ",\"cal\":"; out += String(grid ? ZMPT_CAL_GRID : ZMPT_CAL_INV, 2);
  out += ",\"samples\":[";
  for (int i = 0; i < WAVE_SAMPLES; i++) {
    out += waveBuf[i];
    if (i < WAVE_SAMPLES - 1) out += ",";
  }
  out += "]}";
  server.send(200, "application/json", out);
}

// Captive portal: in hotspot mode, any unknown URL (phone connectivity
// checks etc.) is redirected to the app so it pops up automatically.
// ---------------- WiFi settings (System tab) ----------------
const char* staStatusText() {
  switch (WiFi.status()) {
    case WL_CONNECTED:      return "connected";
    case WL_NO_SSID_AVAIL:  return "network not found";
    case WL_CONNECT_FAILED: return "wrong password?";
    case WL_CONNECTION_LOST:return "connection lost";
    case WL_DISCONNECTED:   return "connecting";
    case WL_IDLE_STATUS:    return "connecting";
    default:                return "not connected";
  }
}

// GET /wifiscan -> {"state":"busy"} while scanning, then
// {"state":"done","nets":[{"ssid":..,"rssi":..,"lock":true},..]}
// Scanning is asynchronous so the app and relay control keep running.
void handleWifiScan() {
  int n = WiFi.scanComplete();
  if (n == WIFI_SCAN_FAILED || server.hasArg("new")) {
    if (n != WIFI_SCAN_RUNNING) {
      WiFi.scanDelete();
      WiFi.scanNetworks(true, false);   // async, no hidden networks
    }
    server.send(200, "application/json", "{\"state\":\"busy\"}");
    return;
  }
  if (n == WIFI_SCAN_RUNNING) { server.send(200, "application/json", "{\"state\":\"busy\"}"); return; }
  DynamicJsonDocument doc(3072);
  doc["state"] = "done";
  JsonArray arr = doc.createNestedArray("nets");
  for (int i = 0; i < n && i < 20; i++) {
    String s = WiFi.SSID(i);
    if (s.length() == 0) continue;
    bool dup = false;                         // same name from several routers
    for (JsonObject o : arr) if (s == o["ssid"].as<const char*>()) { dup = true; break; }
    if (dup) continue;
    JsonObject o = arr.createNestedObject();
    o["ssid"] = s;
    o["rssi"] = WiFi.RSSI(i);
    o["lock"] = WiFi.encryptionType(i) != WIFI_AUTH_OPEN;
  }
  String out; serializeJson(doc, out);
  server.send(200, "application/json", out);
}

// POST /wifisave  ssid=..&pass=..   (pass empty = open network)
void handleWifiSave() {
  String ssid = server.arg("ssid"), pass = server.arg("pass");
  ssid.trim();
  if (ssid.length() == 0 || ssid.length() > 32) { server.send(400, "text/plain", "WiFi name must be 1-32 characters"); return; }
  if (pass.length() > 0 && (pass.length() < 8 || pass.length() > 63)) {
    server.send(400, "text/plain", "Password must be 8-63 characters (or empty for an open network)"); return;
  }
  prefs.putString("wSsid", ssid);
  prefs.putString("wPass", pass);
  wifiSsid = ssid; wifiPass = pass; wifiCustom = true;
  server.send(200, "text/plain", "Saved. Connecting to " + ssid + " ...");
  wifiReconnectPending = true;
  wifiReconnectAt = millis() + 1000;
}

// POST /wififorget -> back to the default WIFI_SSID / WIFI_PASSWORD
void handleWifiForget() {
  prefs.remove("wSsid");
  prefs.remove("wPass");
  wifiSsid = WIFI_SSID; wifiPass = WIFI_PASSWORD; wifiCustom = false;
  server.send(200, "text/plain", String("Back to default WiFi ") + WIFI_SSID);
  wifiReconnectPending = true;
  wifiReconnectAt = millis() + 1000;
}

void handleNotFound() {
  if (netMode == NET_AP) {
    server.sendHeader("Location", "http://192.168.4.1/", true);
    server.send(302, "text/plain", "");
  } else {
    server.send(404, "text/plain", "Not found");
  }
}

// =====================================================================
// Setup / loop
// =====================================================================
void setup() {
  Serial.begin(115200);
  bootMillis = millis();

  if (SWAP_SOURCES) {
    PIN_ZMPT_INV = PIN_ZMPT_B; PIN_ACS_INV = PIN_ACS_B;
    PIN_ZMPT_GRID = PIN_ZMPT_A; PIN_ACS_GRID = PIN_ACS_A;
  } else {
    PIN_ZMPT_INV = PIN_ZMPT_A; PIN_ACS_INV = PIN_ACS_A;
    PIN_ZMPT_GRID = PIN_ZMPT_B; PIN_ACS_GRID = PIN_ACS_B;
  }

  // Relay: start released (= inverter, same as when the ESP32 is off).
  // The real choice is made below, once the calibration is loaded.
  digitalWrite(PIN_RELAY, RELAY_INVERTER);
  pinMode(PIN_RELAY, OUTPUT);
  pinMode(PIN_BUTTON, INPUT_PULLUP);
  pinMode(PIN_BTN_MODE, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(PIN_BUTTON), isrPageBtn, FALLING);
  attachInterrupt(digitalPinToInterrupt(PIN_BTN_MODE), isrModeBtn, FALLING);
  // Should print 1 (released). 0 here means the pin is stuck at GND / wired wrong.
  Serial.printf("[BTN] Page button GPIO%d idle level = %d, mode button GPIO%d idle level = %d\n",
                PIN_BUTTON, digitalRead(PIN_BUTTON), PIN_BTN_MODE, digitalRead(PIN_BTN_MODE));

  prefs.begin("hybridinv", false);
  kwhInverter = prefs.getDouble("kwhInv", 0.0);
  kwhGrid = prefs.getDouble("kwhGrid", 0.0);
  solarWh = prefs.getDouble("solarWh", 0.0);
  ZMPT_CAL_INV = prefs.getFloat("zcalInv", ZMPT_CAL_INV);
  ZMPT_CAL_GRID = prefs.getFloat("zcalGrid", ZMPT_CAL_GRID);
  ACS_SENSITIVITY_MVPA = prefs.getFloat("acsSens", ACS_SENSITIVITY_MVPA);
  ACS_CAL_ADJUST_INV = prefs.getFloat("acsAdjInv", ACS_CAL_ADJUST_INV);
  ACS_CAL_ADJUST_GRID = prefs.getFloat("acsAdjGrid", ACS_CAL_ADJUST_GRID);
  ACS_ZERO_INV = prefs.getFloat("acsZeroInv", 0.0f);
  ACS_ZERO_GRID = prefs.getFloat("acsZeroGrid", 0.0f);
  // guard against a bad factor saved by an older firmware (would divide by zero)
  if (!(ZMPT_CAL_INV > 0))  ZMPT_CAL_INV = 1120.0f;
  if (!(ZMPT_CAL_GRID > 0)) ZMPT_CAL_GRID = 1120.0f;
  if (!(ACS_SENSITIVITY_MVPA > 0)) ACS_SENSITIVITY_MVPA = 66.0f;

  // WiFi details saved from the app win over the defaults
  wifiSsid = prefs.getString("wSsid", "");
  wifiPass = prefs.getString("wPass", "");
  wifiCustom = wifiSsid.length() > 0;
  if (!wifiCustom) { wifiSsid = WIFI_SSID; wifiPass = WIFI_PASSWORD; }

  // Boot source: one unsmoothed reading of both channels, then pick.
  {
    float rms, mean;
    sampleWindow(PIN_ZMPT_GRID, rms, mean);
    gridVoltage = countsToVolts(rms, ZMPT_CAL_GRID);
    if (gridVoltage < VOLT_FLOOR_GRID) gridVoltage = 0;
    sampleWindow(PIN_ZMPT_INV, rms, mean);
    invVoltage = countsToVolts(rms, ZMPT_CAL_INV);
    if (invVoltage < VOLT_FLOOR_INV) invVoltage = 0;
    activeSource = (gridVoltage >= GRID_VOLT_MIN) ? SRC_GRID : SRC_INVERTER;
    digitalWrite(PIN_RELAY, activeSource == SRC_GRID ? RELAY_GRID : RELAY_INVERTER);
    Serial.printf("[RELAY] GPIO%d boot: grid %.0f V, inverter %.0f V -> %s\n", PIN_RELAY,
                  gridVoltage, invVoltage, activeSource == SRC_GRID ? "GRID (relay ON)" : "INVERTER (relay OFF)");
  }

  // One shared I2C bus: OLED 0x3C, INA226 0x40, ADS1115 0x48
  Wire.begin(PIN_I2C_SDA, PIN_I2C_SCL);
  Wire.setClock(400000);
  if (!display.begin(SSD1306_SWITCHCAPVCC, 0x3C, true, false)) {   // false: keep our Wire pins
    Serial.println("OLED init failed");
  }
  drawBootFrame("Booting", 0);

  i2cScan();
  Serial.println("I2C devices: " + i2cDevices);
  solarOk = inaProbe();
  lastSolarProbe = millis();
  if (solarOk) Serial.printf("INA226 found at 0x%02X\n", inaAddr);
  else Serial.println("INA226 not found -- solar readings disabled, will retry");

  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(MDNS_NAME);
  Serial.printf("WiFi: joining \"%s\" (%s)\n", wifiSsid.c_str(), wifiCustom ? "saved from app" : "default");
  WiFi.begin(wifiSsid.c_str(), wifiPass.c_str());
  unsigned long wifiStart = millis();
  int bootFrame = 0;
  while (WiFi.status() != WL_CONNECTED && millis() - wifiStart < WIFI_CONNECT_TIMEOUT_MS) {
    delay(150);
    Serial.print(".");
    drawBootFrame("Connecting WiFi", bootFrame++);
  }
  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("\nWiFi connected: " + WiFi.localIP().toString());
    Serial.println("Open the app at  http://" + WiFi.localIP().toString() + "  or  http://inverter.local");
    netMode = NET_STA;
    startMDNS();
  } else {
    Serial.println("\nWiFi not available -- starting hotspot");
    startHotspot();
  }

  server.on("/", handleRoot);
  server.on("/data", handleData);
  server.on("/history", handleHistory);
  server.on("/getcal", handleGetCal);
  server.on("/setcal", handleSetCal);
  server.on("/zerocur", handleZeroCur);
  server.on("/calknown", handleCalKnown);
  server.on("/mode", handleModeSet);
  server.on("/select", handleSelect);
  server.on("/waveform", handleWaveform);
  server.on("/wifiscan", handleWifiScan);
  server.on("/wifisave", HTTP_POST, handleWifiSave);
  server.on("/wififorget", HTTP_POST, handleWifiForget);
  server.onNotFound(handleNotFound);
  server.begin();

  // Show how to reach the app for a few seconds, then go to the status page
  displayPage = NUM_PAGES - 1;
  updateDisplay();
  unsigned long showStart = millis();
  while (millis() - showStart < 4000) { pumpWeb(); delay(10); }
  displayPage = 0;

  lastSourceChange = millis();
  lastHist = millis();
}

void loop() {
  pumpWeb();          // also services the buttons
  serviceWiFi();

  if (millis() - lastSensorRead >= SENSOR_INTERVAL_MS) {
    lastSensorRead = millis();
    readAllSensors();
    readSolar();
    updateControlLogic();
    updateEnergy();
    updateDisplay();
  }

  if (millis() - lastHist >= HIST_STEP_MS) {
    lastHist += HIST_STEP_MS;
    recordHistory();
  }
}
