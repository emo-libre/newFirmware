# EMO Hardware — ESP32 GPIO Map

Pins found by Ghidra RE of the original firmware (`alexa.bin.c` + `ghidraExtracted-elfPartition1.c`),
cross-checked on hardware (UART scan 2026-03-22, I2C scan 2026-04-03), and matching what
`EMO-fullFW-ver0.1.2-esp32` drives today. Every pin below is a menuconfig option
(`EMO-Bridge configuration`); the values here are the defaults.

Module: **ESP32 WROVER-class** (PSRAM fitted; the firmware needs it).

---

## Quick Reference Table

| GPIO | Direction | Function | Bus | Used by firmware |
|------|-----------|----------|-----|------------------|
| **12** | OUT | ESP32 TX → K210 RX | UART1, 1 Mbaud 8N1 | ✅ `k210_uart.c` |
| **4**  | IN  | K210 TX → ESP32 RX | UART1, 1 Mbaud 8N1 | ✅ `k210_uart.c` |
| **14** | OUT | K210 SPI SCLK | SPI2 (HSPI), 8 MHz, mode 1 | ✅ `k210_spi.c` |
| **15** | OUT | K210 SPI MOSI (ESP32 → K210) | SPI2 | ✅ `k210_spi.c` |
| **2**  | IN  | K210 SPI MISO (K210 → ESP32) | SPI2 | ✅ `k210_spi.c` |
| **13** | OUT | K210 SPI CS (driven by hand, not by the SPI peripheral) | GPIO | ✅ `k210_spi.c` |
| **22** | OUT | K210 RESETN | GPIO, active LOW | ✅ `k210_link.c` |
| **23** | OUT | Power enable (battery / power circuit) | GPIO, HIGH = on | ✅ `k210_link.c` |
| **21** | OUT | Left legs servo  | 50 Hz PWM (LEDC ch 0) | ✅ `servo.c` |
| **25** | OUT | Right legs servo | 50 Hz PWM (LEDC ch 1) | ✅ `servo.c` |
| **5**  | OUT | Left foot servo  | 50 Hz PWM (LEDC ch 2) | ✅ `servo.c` |
| **26** | OUT | Right foot servo | 50 Hz PWM (LEDC ch 3) | ✅ `servo.c` |
| **39** | IN  | Battery voltage | ADC1_CH3 | ✅ `battery.c` |
| **36** | IN  | Battery sense (selects the calibration offset) | GPIO input | ✅ `battery.c` |
| **0**  | I/O | IMU SDA | I2C | ❌ not used yet |
| **19** | I/O | IMU SCL | I2C | ❌ not used yet |

Not available: GPIO 6–11 (SPI flash) and GPIO 16/17 (PSRAM on WROVER modules).
`k210_link.c` refuses to start if a K210 pin is set to one of the PSRAM pins.

---

## Block Diagram

```
                        ┌─────────────────────────────────────┐
                        │         ESP32 (WROVER, PSRAM)        │
                        │                                     │
   ┌──────────────┐     │  GPIO21 ──────────────────────────► │ Left legs servo
   │   SERVOS     │ ◄───│  GPIO25 ──────────────────────────► │ Right legs servo
   │ 50 Hz PWM    │     │  GPIO5  ──────────────────────────► │ Left foot servo
   │ VCC/GND/Sig  │     │  GPIO26 ──────────────────────────► │ Right foot servo
   └──────────────┘     │                                     │
                        │                                     │
   ┌──────────────┐     │  GPIO12 ──── UART1 TX ────────────► │
   │              │     │  GPIO4  ◄─── UART1 RX ───────────── │
   │    K210      │     │  GPIO14 ──── SPI SCLK ────────────► │
   │ (screen,     │     │  GPIO15 ──── SPI MOSI ────────────► │
   │  camera,     │     │  GPIO2  ◄─── SPI MISO ───────────── │
   │  mic, audio, │     │  GPIO13 ──── SPI CS (manual) ─────► │
   │  SD card)    │     │                                     │
   │   RESETN ◄───┼─────│  GPIO22 ──── active-LOW pulse ────► │
   └──────────────┘     │                                     │
                        │  GPIO23 ──── HIGH = on ───────────► │──► Battery / power circuit
                        │  GPIO39 ◄─── ADC1_CH3 ───────────── │◄── Battery voltage divider
                        │  GPIO36 ◄─── sense input ────────── │◄── Battery sense
                        │                                     │
                        │  GPIO0  ◄──► I2C SDA  (unused)      │──┐
                        │  GPIO19 ◄──► I2C SCL  (unused)      │  │
                        └─────────────────────────────────────┘  │
                                                         ┌───────┴────────┐
                                                         │  IMU (0x28)    │
                                                         │  BNO055 /      │
                                                         │  QMA6100P ?    │
                                                         └────────────────┘
```

---

## K210 Link

### UART (commands)

| Parameter | Value |
|-----------|-------|
| Port      | UART1 |
| TX (ESP32 → K210) | GPIO 12 |
| RX (K210 → ESP32) | GPIO 4 |
| Baud rate | **1,000,000**, 8N1, no flow control |
| Driver buffers | RX 16 KB, TX 1 KB |

Command set: [UART_commands.md](UART_commands.md).

### SPI (bulk data: mic audio, speaker audio, file chunks)

| Parameter | Value |
|-----------|-------|
| Host      | SPI2 / HSPI |
| Clock     | 8 MHz, mode 1 |
| SCLK / MOSI / MISO | GPIO 14 / 15 / 2 |
| CS        | GPIO 13, driven by hand: one CS-low phase for the 6-byte header, one for the data |

The microphone and speaker are on the K210 side; the ESP32 has no I2S audio of its own.
Audio and SD-card files travel over this SPI link.

### Control pins

| Pin    | GPIO | Active | Function |
|--------|------|--------|----------|
| RESETN | 22   | LOW    | Pulse LOW to reset the K210. The firmware uses a 1 ms pulse. |
| PWR_EN | 23   | HIGH   | Battery / power circuit (not the K210 directly). Set HIGH at start-up so the robot stays on after the button is released; driven LOW by `POST /api/power {"action":"off"}` to switch the robot off. |

### Boot sequence (as the firmware runs it, from the stock firmware)

```
1. GPIO23 HIGH (power stays on), GPIO22 HIGH
2. UART1 init (GPIO12 TX, GPIO4 RX, 1 Mbaud), SPI2 init
3. RESETN LOW 1 ms, then HIGH
4. Wait 2 s
5. Send 34 00 00 00 (boot gate)
6. Send 69 01 00 00 (GET_VERSION) every 210 ms until the K210 answers (max 30 s)
7. Wait 1.2 s, then the stock staging commands: [2C] 2D 70 38 06 17 6A 6C 74
```

---

## Servos

The four servos are driven with standard hobby-servo PWM through the ESP32's LEDC peripheral
(`servo.c`, same mapping as the stock function `FUN_4025a4b8`).

| Parameter | Value |
|-----------|-------|
| Frequency | 50 Hz (20 ms period) |
| Resolution | 16-bit LEDC timer |
| Pulse width | `500 µs + angle × 2000 µs / 180` |
| 0° / 90° / 180° | 500 µs / 1500 µs / 2500 µs |
| Released | duty 0 (no pulses) after `EMO_SERVO_IDLE_MS`, default 1.5 s |

| Servo | GPIO | `.mot` byte |
|-------|------|-------------|
| Left legs  | 21 | 11 |
| Right legs | 25 | 12 |
| Left foot  | 5  | 13 |
| Right foot | 26 | 14 |

Each servo has a **PUYA PY32F002A** MCU (ARM Cortex-M0+) inside; 3 wires: VCC / GND / Signal.

> An earlier version of this file described a custom RMT pulse protocol (6-byte packets,
> 256/144/72 µs pulses). That is not what the firmware uses; the servos move with plain PWM.

---

## Battery

| Parameter | Value |
|-----------|-------|
| Voltage input | GPIO 39 = ADC1_CH3, 12 dB attenuation (formerly called 11 dB), 12-bit |
| Averaging | 64 samples, every 2 s, eFuse calibration when available |
| Sense input | GPIO 36 (stock "GPIO 0x24"), plain input, no pull |
| Battery voltage | `2 × mV + 50` when GPIO 36 is LOW, `2 × mV − 130` when HIGH |
| Low battery | below 3299 mV |

Below about 40 % charge, powering the ESP32 from USB can brown it out and make it boot loop.

---

## IMU (documented, not used by the firmware yet)

| Parameter | Value |
|-----------|-------|
| SDA | **GPIO 0** |
| SCL | **GPIO 19** |
| I2C address | **0x28** (7-bit) |
| Likely IC | BNO055 (default address 0x28/0x29) or QMA6100P |

Stock firmware strings: `IMU I2C ID = 0x%x`, task `i2c_sensor_process`, `i2c_sensor`.

---

## Notes

- **Strapping pins in use:** GPIO 0, 2, 5, 12 and 15 are ESP32 boot strapping pins. GPIO 12 is
  the most sensitive one: if it is pulled HIGH at reset, the module picks 1.8 V flash and does not boot.
  Keep this in mind before wiring anything else to these pins.
- **No I2S on the ESP32.** Older notes said GPIO 23/25/26 were shared with I2S audio. This firmware
  does not use I2S on the ESP32, so these pins only do power enable and servos.
