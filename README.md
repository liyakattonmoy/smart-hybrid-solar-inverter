# Smart Hybrid Solar Inverter

An ESP32-monitored solar inverter that keeps a load running when the grid fails. A small solar panel charges a 12 V battery, an EGS002-driven H-bridge turns that into 50 Hz AC, and an ESP32 decides whether the load runs from the grid or the inverter. You can watch and control all of it from a phone.

Designed, built and programmed by Liyakat Tonmoy for the EEE 299 group project at North South University, Dhaka, Fall 2026.

![Breadboard prototype](images/prototype.jpg)

> **Status:** working breadboard prototype. The power stage is designed for 220 V, but on the breadboard the output stays under about 50 V. Reaching full voltage needs a soldered PCB.

## Why I built it

Load shedding cuts the power with no warning. A basic backup inverter takes over, but it doesn't show you what it is doing. I wanted one unit that:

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

A battery gives steady DC, but a bulb or fan expects AC that swings positive and negative 50 times a second. The inverter gets there by switching the battery on and off very quickly, in a pattern that averages out to a sine wave.

![Animation of the EGS002 chopping 12 V DC into a sine wave](images/spwm-chopping.svg)

**The MOSFET as a switch.** A MOSFET has three pins: gate, drain and source. With no voltage on the gate, no current flows from drain to source. Put about 10 to 12 V between gate and source and a conducting channel forms, so it acts like a closed switch with very little resistance. No part moves, so it can switch thousands of times a second. It stays fully on or fully off as much as possible, because a half-on MOSFET wastes power as heat.

**Four switches make AC.** The H-bridge puts the transformer between two pairs of MOSFETs:

| MOSFETs on | What the transformer sees |
|---|---|
| Q1 and Q4 | +12 V, current flows left to right |
| Q2 and Q3 | -12 V, current flows right to left |
| Q3 and Q4, or Q1 and Q2 | 0 V, current coasts around the loop |

Swapping between the diagonal pairs is what turns DC into AC.

**The chopping (SPWM).** The EG8010 chip on the EGS002 compares a 50 Hz sine with a 23.4 kHz triangle. While the sine is taller, the battery is connected. While it is shorter, the bridge gives 0 V. So the pulses are wide at the peak of the sine and narrow near zero. One side of the bridge does the fast chopping and the other side changes over at 50 Hz.

**Dead time.** Q1 and Q3 must never be on together, and neither must Q2 and Q4, because that would short the battery. The EGS002 leaves a brief gap where both are off before it swaps them.

**Driving the top MOSFETs.** When Q1 turns on, its source rises to 12 V, so its gate has to go about 12 V higher than that. The driver chips on the EGS002 do this with a small bootstrap capacitor that recharges each time the lower MOSFET is on.

**Smoothing.** The transformer steps the voltage up. Its inductance and the film capacitor can't follow 23.4 kHz pulses, so only the slow 50 Hz average gets through, and that average is the sine wave.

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

### 6. The phone oscilloscope

The Scope tab turns a phone into a simple oscilloscope for the grid or inverter voltage. I wrote both halves: the ESP32 code that samples the wave, and the page that draws it. There is no app to install.

![Animation of the ESP32 sampling a wave and the phone drawing it](images/scope-sampling.svg)

**What sampling means.** The voltage changes smoothly, but a microcontroller can only measure it at separate moments. Each measurement is a sample. The ESP32's converter (ADC) turns it into a number from 0 to 4095. Take samples quickly and at an even spacing, join the dots, and you get the wave back.

**How fast.** To follow a wave at all, you must sample at more than twice its frequency (the Nyquist rule). For 50 Hz that means more than 100 samples a second. This scope takes 5,000 a second, or 100 points per cycle, so the shape is clear as well as the frequency.

| Setting | Value |
|---|---|
| Sample rate | 5,000 samples per second, one every 200 µs |
| Each capture | 400 samples = 80 ms = 4 cycles at 50 Hz |
| Noise reduction | Each sample is the average of 4 ADC readings |
| Refresh | A new capture about every 250 ms |

**From samples to screen**

1. The phone asks the ESP32 for a waveform.
2. The ESP32 takes 400 samples, using its microsecond clock to keep the spacing even.
3. It sends them over Wi-Fi with the time the capture really took, so the phone shows the measured sample rate.
4. The phone removes the DC offset and scales the numbers to volts. An optional filter (median of 3, then a 5-point average) cleans up spikes.
5. It starts drawing where the wave rises through zero. This is the trigger, and it keeps the picture still instead of sliding sideways.
6. It works out the frequency from the time between those crossings, and the RMS voltage over whole cycles.

**What it can't show.** The view is live, but it is a series of short captures, not a continuous recording. At 5,000 samples a second it can only show detail below 2,500 Hz, so the 23.4 kHz chopping is too fast for it. That needs a bench oscilloscope.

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
