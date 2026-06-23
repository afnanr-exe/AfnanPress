# AfnanPress Brew Coach

AfnanPress is an Arduino Nano 33 BLE Sense plus ESP32/OLED dashboard project for tracking a coffee brewing workflow with IMU motion.

The Nano runs the brew state machine and Edge Impulse IMU model. The ESP32 connects over BLE, shows the current stage on OLED, and hosts a local web dashboard.

## Folder Layout

```text
afnanpress-github/
├─ README.md
├─ .gitignore
├─ nano/
│  └─ afnanpress_nano/
│     └─ afnanpress_nano.ino
├─ esp32_dashboard/
│  └─ afnanpress_dashboard/
│     └─ afnanpress_dashboard.ino
└─ libraries/
   └─ ei-brew-coach-arduino-1.0.3-impulse-#1.zip
```

## Brew Flow

- Activation requires 6 gyro edge hits.
- Bloom starts after activation and counts stir hits.
- Bloom forces Stir immediately at 20 stir hits.
- Stir shows a live hit counter and is marked good at 7 or more hits.
- Stir ends by flip detection, using gyro physics or Edge Impulse flip confidence over 0.80.
- Flip is instant and immediately enters Press.
- Press ignores cap-removal flips for 2 seconds.
- Hidden cap-removal flip uses gyro spike plus flat period to end the brew.

Timers are for dashboard tracking and scoring only. They do not drive transitions.

## Hardware

- Arduino Nano 33 BLE Sense or Nano 33 BLE Sense Rev2
- ESP32
- SSD1306 128x64 OLED display

## Arduino Libraries

Nano:

- ArduinoBLE
- Arduino_BMI270_BMM150
- Edge Impulse exported Arduino library from the ZIP in `libraries/`

ESP32:

- NimBLE-Arduino
- Adafruit GFX Library
- Adafruit SSD1306
- WiFi
- WebServer
- Preferences

## Edge Impulse Model Library

The Nano sketch includes:

```cpp
#include <Brew_Coach_inferencing.h>
```

The model library ZIP is included in this repo at:

```text
libraries/ei-brew-coach-arduino-1.0.3-impulse-#1.zip
```

Install it in Arduino IDE before compiling the Nano sketch:

1. Open Arduino IDE.
2. Go to **Sketch > Include Library > Add .ZIP Library**.
3. Select `libraries/ei-brew-coach-arduino-1.0.3-impulse-#1.zip`.
4. Restart Arduino IDE if the include is not detected immediately.

You do not need to extract the ZIP inside the GitHub repo. Arduino IDE handles the install from ZIP.

## Setup

1. Install the model ZIP from `libraries/` using **Sketch > Include Library > Add .ZIP Library**.
2. Open `nano/afnanpress_nano/afnanpress_nano.ino` and upload it to the Nano.
3. Open `esp32_dashboard/afnanpress_dashboard/afnanpress_dashboard.ino`.
4. Replace:

```cpp
const char* WIFI_SSID = "YOUR_WIFI_NAME";
const char* WIFI_PASS = "YOUR_WIFI_PASSWORD";
```

5. Upload to the ESP32.
6. The OLED will show the local dashboard IP. Open that IP on the same WiFi network.

## BLE Details

The Nano advertises as:

```text
BrewCoach
```

UUIDs:

```text
Service: 12345678-1234-1234-1234-123456789abc
Stage:   12345678-1234-1234-1234-123456789abd
Data:    12345678-1234-1234-1234-123456789abe
Command: 12345678-1234-1234-1234-123456789abf
```

## Notes

- Microphone is not used for transitions.
- Edge Impulse is used only for flip detection assistance.
- Bloom and Stir cannot be skipped by ML.
- Dashboard sync uses both BLE stage notifications and Nano state inside the data packet.
