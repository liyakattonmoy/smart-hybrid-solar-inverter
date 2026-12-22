# Smart Hybrid Solar Inverter

An ESP32-monitored solar inverter that keeps a load running when the grid fails. A small solar panel charges a 12 V battery, an EGS002-driven H-bridge turns that into 50 Hz AC, and an ESP32 decides whether the load runs from the grid or the inverter. You can watch and control all of it from a phone.

Built as a four-person group project for EEE 299 at North South University, Dhaka, Fall 2026.

![Breadboard prototype](images/prototype.jpg)

> **Status:** working breadboard prototype. The power stage is designed for 220 V, but on the breadboard the output stays under about 50 V. Reaching full voltage needs a soldered PCB.

## Why we built it

Load shedding cuts the power with no warning. A basic backup inverter takes over, but it doesn't show you what it is doing. We wanted one unit that:

- switches the load by itself when the grid drops or sags
- charges from the sun
- shows live voltage, current, power and an estimated bill on a phone, with no cloud account

## Schematic

![System schematic](schematic/schematic.png)

A scalable version is in [schematic/schematic.svg](schematic/schematic.svg). It shows how the modules connect. It leaves out the small parts around the EGS002, such as gate resistors, bootstrap and feedback, so follow the EGS002 datasheet for those.

## How it works

### 1. Sun to battery

The panel gives about 4 to 6 V, too low to charge a 12 V pack. An XL6009 boost converter raises it, and a 1N4007 diode stops the battery draining back at night. An INA226 measures the panel's voltage and current through a 0.1 Ω shunt.

### 2. Battery to AC

The EGS002 board compares a 50 Hz sine with a 23.4 kHz carrier. This makes pulses that are wide at the peaks of the sine and narrow near zero (SPWM).

Those pulses drive four MOSFETs in an H-bridge. Q1 and Q4 conduct for the positive half-cycle, Q2 and Q3 for the negative half. The transformer steps the voltage up, and its inductance and the film capacitor smooth the pulses into a sine wave.

The EGS002 does this on its own. The ESP32 monitors the inverter but does not generate the PWM.

### 3. Measuring AC

The grid and the inverter each have a ZMPT101B voltage sensor and an ACS712-30A current sensor. For each RMS reading, the ESP32 takes 400 samples, 100 µs apart. That is 40 ms, exactly two 50 Hz cycles, so the result doesn't depend on where in the wave it starts.

Sensor noise is removed in quadrature: `signal = sqrt(measured² - noise²)`.

### 4. Choosing the source

| Condition | Load runs from |
|---|---|
| Grid at 180 V or more | Grid |
| Grid below 180 V, inverter healthy | Inverter |
| Grid back to 190 V or more | Grid |
| Neither is good | Stays where it is |

The 10 V gap and a 3-second minimum between switches stop the relay chattering when the grid hovers near 180 V.

The relay's normally closed contact goes to the inverter, so the load stays on the inverter if the ESP32 loses power or resets.

### 5. The phone app

The ESP32 serves the app itself, with five tabs: Overview, Solar, Scope, Billing and System. If it can't join your Wi-Fi, it starts its own hotspot.

| Overview | Scope |
|---|---|
| <img src="images/app-overview.png" width="300" alt="App overview tab"> | <img src="images/app-scope.png" width="300" alt="App oscilloscope tab"> |

These screenshots use simulated data.

## ESP32 pins

| GPIO | Connected to |
|---|---|
| 32 | ZMPT101B, inverter voltage |
| 33 | ACS712, inverter current (through a 10k/15k divider) |
| 34 | ZMPT101B, grid voltage |
| 35 | ACS712, grid current (through a 10k/15k divider) |
| 25 | Relay module |
| 18 / 15 | I²C SDA / SCL for the OLED and INA226 |
| 13 | Mode button: Auto, Grid, Inverter |
| 19 | OLED page button |

## Running the firmware

1. Open `firmware/smart_hybrid_inverter/smart_hybrid_inverter.ino` in the Arduino IDE with the ESP32 board package installed.
2. Install Adafruit GFX, Adafruit SSD1306 and ArduinoJson from the Library Manager.
3. Set `WIFI_SSID`, `WIFI_PASSWORD` and `AP_PASSWORD` near the top. The hotspot password also appears in the app's help text.
4. Upload to an ESP32 DevKit V1.
5. Open `http://inverter.local`, or use the IP address shown on the OLED.
6. Calibrate voltage and current against a multimeter in the System tab.

`simulation/inverter_sim.m` models the H-bridge, transformer and filter in plain MATLAB, with no toolboxes. It plots the output wave and prints RMS voltage, efficiency and distortion.

## Limits and next steps

- The ESP32 can't shut the EGS002 down on a fault yet. That needs an enable line.
- Battery voltage isn't measured, so there is no charge level or low-battery cut-off.
- The panel charges through a plain boost converter. A proper Li-ion charger or MPPT stage should replace it.
- The app has no login, so keep it on a network you trust.
- Energy is voltage times current (apparent power), so the billing figures are estimates.

## Safety

This circuit connects to mains voltage, which can kill. The breadboard version is a supervised lab prototype, not something to copy for home use. A real build needs fuses, isolation, an enclosure and a properly rated PCB.
