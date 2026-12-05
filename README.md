# Mood Mirror

**209AS · Fall 2026**

Mood Mirror is an interactive mirror that changes its lighting in response to facial expressions. A Freenove ESP32-S3 runs the camera, recognizes a face, classifies its expression, and drives the LEDs. The board also serves a live dashboard over Wi-Fi. This repository contains the board firmware for the **walkup-wifi-ha** demonstration.

## Try the mirror

The mirror powers on in White. Press either button once to enter Walk-up, then face the camera. A moving band shows when recognition starts. Happy turns the strip yellow, sad blue, angry red, and surprised violet. A neutral result selects white. The controller holds the current scene through brief misses and waits for sustained neutral readings before changing back to white.

**Photo** takes an illuminated picture for classification. **Reset** returns to White, and a second Reset enters Walk-up again. Use a private hotspot for the demo. Anyone who can reach the board on that network can open its dashboard and see the live camera, face crop and expression scores without signing in.

## Build

Activate an ESP-IDF **5.4.4** environment with the ESP32-S3 tools installed. From the repository root, run:

```sh
idf.py build
```

ESP-IDF resolves the components pinned in `dependencies.lock`. The build checks the bundled expression model’s SHA-256 before embedding it. Compilation does not require hardware or Wi-Fi credentials.

## Hardware and provisioning

The demo uses an OV3660 camera, 8 MiB flash, 8 MiB octal PSRAM and a NeoDriver. Its data chain is a 100-pixel RGB strip followed by two 7-pixel RGBW Jewels.

| Connection | ESP32-S3 pin |
| --- | --- |
| Photo switch / indicator | GPIO42 / GPIO41 |
| Reset switch / indicator | GPIO40 / GPIO39 |
| NeoDriver SDA / SCL | GPIO21 / GPIO47 |

Both switches use internal pull-ups and close to ground. Leave the SD socket empty because GPIO39 and GPIO40 are shared. Supply NeoDriver logic from 3.3 V and LED power from the external regulated 5 V supply, with a common ground. During USB development, keep external +5 V disconnected from the board’s 5 V pin. For standalone power, unplug USB before connecting external +5 V to the board.

For a matching board you intend to program, set `PORT` to its USB serial device. From the activated ESP-IDF shell on macOS or Linux, run:

```sh
idf.py -p "$PORT" flash
python scripts/provision_wifi.py --port "$PORT" --ssid "YOUR_2.4_GHZ_SSID"
```

The provisioning script verifies the project partition layout and prompts privately for the WPA2 passphrase. To change networks later, repeat the Python command. Find **walkup-mirror** in the router’s DHCP client list to get its dashboard address. If the board’s NVS partition is full or incompatible, local inference and lighting continue with the default trim. To recover, erase only the partition named NVS (label `nvs`) with ESP-IDF’s partition tool, then restart the board. This clears the saved yellow calibration.

## Read the implementation

- [Walk-up controller](main/walkup_controller.cc) handles button presses, confidence gating, timed scene transitions and departure.
- [Vision pipeline](main/vision.cc) detects a face and prepares a grayscale crop for the [class-balanced Trial 52 classifier](models/README.md).
- [Dashboard](main/dashboard.cc) publishes camera frames, model inputs and lighting state to the browser.
- [Home Assistant relay interface](main/ha_relay.cc) signs scene updates for a separately paired host relay. The demo used that host to drive two room lamps. Local inference, mirror lighting and the dashboard operate independently. Host services and device-specific pairing material are outside this firmware repository.
