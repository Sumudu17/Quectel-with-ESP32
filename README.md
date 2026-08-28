# ESP32 + Quectel EG800Z-CN HTTP OTA

A PlatformIO project demonstrating **[QuectelOTA](lib/QuectelOTA/)** — a
reusable Arduino library for updating ESP32 firmware over-the-air through a
Quectel EG800Z-CN 4G modem, using `AT+QHTTPGETEX` / `AT+QHTTPREAD` ranged
downloads instead of a normal HTTP client. Firmware is streamed straight
into the ESP32's OTA partition (never buffered whole in RAM) and verified by
MD5 — per chunk and for the whole image — before the new partition is ever
activated.

OTA's HTTPS transport (metadata fetch + firmware download) is CA-verified
via **[QuectelHttpsClient](lib/QuectelHttpsClient/)** — a separate, reusable
library offering three selectable TLS modes (no verification / CA server
verification / mutual TLS) against independent Quectel SSL contexts. See its
own README for the full design, and `platformio.ini`'s `https_tls_test`
environment for a standalone example exercising all three modes.

Built and validated end-to-end against real hardware (ThingsNode PCB V1 +
EG800Z-CN) over a live cellular connection.

## Project layout

```
lib/QuectelOTA/            The OTA library -- see its own README for full docs:
                           architecture, step-by-step OTA flow, full API reference,
                           metadata JSON format, and lessons learned while building it.
lib/QuectelHttpsClient/    Reusable HTTPS/TLS layer (NoVerification / ServerVerification /
                           MutualTLS) that QuectelOTA's transport is built on.
src/main.cpp               Example application: how to use QuectelOTA end-to-end.
examples/https_tls_test/   Standalone example exercising all three QuectelHttpsClient modes.
certs/                     Local-only (gitignored) ca.pem/client.crt/client.key for TLS testing.
tools/generate_certs_header.py  Build step embedding certs/ as a C++ header (gitignored output).
platformio.ini              ThingsNode_PCB_V1 (OTA) and https_tls_test (TLS modes) build configs.
```

`src/main.cpp` is intentionally kept as a minimal, readable example of the
library's public API — modem bring-up, a status callback, debug-mode
toggle, and a single `ota.update(metadataUrl)` call. It is not meant to be
extended into an application; copy the pattern into your own project instead.

## Quick start

```cpp
#include <Arduino.h>
#include <HardwareSerial.h>
#include "QuectelOTA.h"

using namespace QuectelOTANS;

static HardwareSerial ModemSerial(2);
static QuectelOTA ota(ModemSerial);

void setup() {
  Serial.begin(115200);
  if (!ota.begin()) return;
  ota.update("https://your-server/bin/firmware_info.php");
}

void loop() {}
```

See [`lib/QuectelOTA/README.md`](lib/QuectelOTA/README.md) for:
- the exact hardware pin map and how to override it for other boards,
- a step-by-step breakdown of what happens during `update()`,
- the full API reference for `QuectelOTA` and `QuectelModem`,
- the metadata JSON format your server needs to serve,
- and three real bugs found and fixed while bringing this up on real
  hardware (worth reading before extending this code).

## Build & upload

```bash
pio run -e ThingsNode_PCB_V1
pio run -e ThingsNode_PCB_V1 --target upload --upload-port COM3
```

Adjust `--upload-port` for your platform (e.g. `/dev/ttyUSB0` on Linux).

## Hardware

| | |
|---|---|
| MCU | ESP32 |
| Modem | Quectel EG800Z-CN |
| Modem UART | ESP32 hardware UART2, RX=GPIO26, TX=GPIO27, 115200 8N1 |
| PWRKEY | GPIO5, active-high from the ESP32 side |

Pin values come from the `ThingsNode_PCB_V1` reference design and can be
overridden via `-D` build flags — see `lib/QuectelOTA/QuectelPins.h`.

## License

Add a license of your choice before distributing this code publicly.
