# Gate Relay Controller Firmware

This repository contains an ESP-IDF firmware project for a gate controller based on an ESP32-C3 module. The firmware is designed to control a Came gate motor controller (including ZBX6N-compatible boards) by driving relay outputs that emulate the controller's button presses and by monitoring the gate state through input pins.

## Overview

The firmware provides a compact embedded controller for a  gate system with the following capabilities:

- Drives relay outputs to trigger open/close actions for the gate motor controller
- Monitors gate position via GPIO inputs
- Reports status and telemetry over Wi-Fi and MQTT
- Supports OTA firmware updates through the integrated OTA subsystem
- Includes optional temperature reporting from the ESP32-C3 SoC

## Hardware concept

The firmware assumes a simple relay-based interface to a gate motor controller:

- Relay output 1 and relay output 2 are used to generate short pulses that simulate the controller buttons
- Two input lines are used to detect whether the gate is currently open or closed
- An LED output is available for status indication

GPIO mapping used by the current firmware:

- LED: GPIO 10
- Relay K1: GPIO 6 (Do not use)
- Relay K2: GPIO 7
- Input IN1: GPIO 1
- Input IN2: GPIO 0

This mapping is defined in the main firmware entry point in [main/main.c](main/main.c).

## Main features

### Gate control

The firmware exposes a simple gate control interface:

- Open command: activates the configured relay pulse sequence for opening
- Close command: activates the configured relay pulse sequence for closing
- Input-change detection: updates internal state when the gate position inputs change

### MQTT integration

When MQTT support is enabled, the firmware can:

- Receive commands on topics under the configured MQTT topic prefix
- Process commands such as open/close, relay activation, and restart
- Publish state and system information using the existing MQTT service layer

The default MQTT topic prefix is controlled by the `CONFIG_MQTT_TOPIC` setting and defaults to `HaierModule` unless overridden in `menuconfig`.

### Wi-Fi and network

The device connects to a configured Wi-Fi network and can recover from disconnects automatically. The firmware includes:

- Wi-Fi initialization and station mode setup
- Event-based connection handling
- Automatic reconnect behavior
- Optional OTA initialization after a successful Wi-Fi connection

### OTA updates

The project includes an OTA component with FWTP support. Firmware images can be pushed to the device over the network once Wi-Fi and the OTA service are available.

## Project layout

- [main/main.c](main/main.c) — application entry point, GPIO setup, relay handling, and main control loop
- [main/CMakeLists.txt](main/CMakeLists.txt) — component definition for the main firmware component
- [components/wifi_service](components/wifi_service) — Wi-Fi connection and reconnection handling
- [components/mqtt_service](components/mqtt_service) — MQTT client integration and message processing
- [components/ota](components/ota) — OTA support and FWTP transport layer
- [main/Kconfig.projbuild](main/Kconfig.projbuild) — project-specific configuration options for relay timing, periodic telemetry, and temperature support
- [main/rest.http](main/rest.http) — example HTTP requests used for integration testing and device inspection

## Build instructions

This project uses ESP-IDF 6.x or newer.

1. Install and set up ESP-IDF on your machine.
2. Open the repository root in a shell with the ESP-IDF environment activated.
3. Configure the project target:

```bash
idf.py set-target esp32c3
```

4. Open the configuration menu:

```bash
idf.py menuconfig
```

5. Build the firmware:

```bash
idf.py build
```

6. Flash the device:

```bash
idf.py -p /dev/ttyUSB0 flash
```

7. Monitor serial output:

```bash
idf.py monitor
```

Replace `/dev/ttyUSB0` with the correct serial port for your environment.

## Configuration notes

Several runtime settings can be adjusted in `menuconfig`, including:

- System telemetry sending period
- Gate state update period
- Relay pulse duration
- MQTT enable/disable and topic settings
- OTA enable/disable
- Wi-Fi SSID and password settings
- Optional temperature sensor support

## Typical use case

The firmware is intended to be used in a gate automation setup where the ESP32-C3 acts as a small bridge between a relay-controlled gate controller and a network-based control system. In practice, it can be used to:

- Open or close the gate remotely
- Track whether the gate is open or closed
- Expose status through MQTT for home automation or monitoring platforms
- Update the firmware remotely over the network

## Notes

This project is currently focused on the firmware logic and embedded integration. Additional hardware-specific wiring, enclosure details, and production calibration should be verified against the target gate controller and the relay interface used in the field.
