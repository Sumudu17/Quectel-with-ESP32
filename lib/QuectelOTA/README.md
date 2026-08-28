# QuectelOTA

Arduino/PlatformIO library for updating ESP32 firmware over-the-air through a
**Quectel EG800Z-CN** 4G modem, using `AT+QHTTPGETEX` / `AT+QHTTPREAD` ranged
downloads instead of a normal HTTP client. Firmware is streamed straight into
the ESP32's OTA partition — the full image is never held in RAM — and is
verified by MD5 at both the per-chunk and whole-image level before the new
partition is ever activated.

Built and validated against real hardware (ThingsNode PCB V1 + EG800Z-CN) on
a live cellular connection, including three real bugs found and fixed along
the way (see [Lessons learned](#lessons-learned-while-building-this) below).

---

## 1. Hardware requirements

| | |
|---|---|
| MCU | ESP32 (any board with a spare hardware UART) |
| Modem | Quectel EG800Z-CN |
| Modem UART | ESP32 hardware UART2 (`Serial2`) |
| Pin map (ThingsNode PCB V1) | RX = GPIO26, TX = GPIO27, PWRKEY = GPIO5, 115200 8N1 |
| PWRKEY sense | Active-high from the ESP32 side (GPIO HIGH → transistor ON → modem PWRKEY pulled LOW) |

All of these are `#define`s in [`QuectelPins.h`](QuectelPins.h) — override any
of them with a `-D` build flag if you're on different hardware:

```ini
build_flags =
    -D QUECTEL_MODEM_RX_PIN=16
    -D QUECTEL_MODEM_TX_PIN=17
    -D QUECTEL_MODEM_PWRKEY_PIN=4
```

---

## 2. Files in this library

| File | Responsibility |
|---|---|
| `QuectelPins.h` | GPIO/UART pin configuration (override via build flags) |
| `QuectelModem.h/.cpp` | Low-level AT-command driver: power-on, SIM/network/PDP, HTTPS config, ranged binary downloads |
| `QuectelOTA.h/.cpp` | High-level orchestrator: metadata fetch/parse/validate, chunked download loop, MD5 verification, ESP32 `Update` integration |

You normally only talk to `QuectelOTA`. `QuectelModem` is exposed via
`ota.getModem()` for advanced use (diagnostics, custom requests).

---

## 3. Step-by-step: what happens when you call `update()`

1. **Modem bring-up** (`ota.begin()`)
   1. Opens the UART (`QuectelModem::begin()`).
   2. Probes `AT` up to 4 times. **Only pulses PWRKEY if the modem doesn't
      answer** — it never blindly toggles power on a modem that's already on.
   3. If a pulse was needed: asserts PWRKEY (GPIO HIGH) for 800ms, releases,
      waits for the `RDY` URC, then confirms with `AT` again.
   4. Waits for `AT+CPIN: READY` (SIM ready).
   5. Attaches the PS domain (`AT+CGATT=1`) and waits for `AT+CREG?` to report
      registered (home or roaming) and `AT+CGATT?` to report attached.
   6. Activates PDP context 1 (`AT+QIACT=1`) if not already active.
   7. Configures HTTPS transport via **[QuectelHttpsClient](../QuectelHttpsClient/)**
      in `ServerVerification` mode (SSL context 1, TLS 1.2, `seclevel=1`,
      SNI on, CA-pinned against the PEM passed to `setCaCert()` — required
      before `begin()`). This replaced the old no-verification
      `configureHttps()` call; see QuectelHttpsClient's own README for the
      certificate-upload and per-mode SSL-context details.
2. **Metadata fetch** (`ota.update(metadataUrl)`)
   1. `AT+QHTTPURL` + `AT+QHTTPGET` + `AT+QHTTPREAD` against your
      `firmware_info.php`-style endpoint (full-body GET — this is for small
      JSON, not firmware-sized payloads).
   2. Parses the JSON (see [§5](#5-metadata-json-format)) and validates it:
      correct MD5 lengths, chunk offsets contiguous and summing to
      `firmware_size`, etc. Anything malformed aborts before any flash write.
   3. `AT+QHTTPSTOP` to cleanly close that HTTP(S) session.
3. **Firmware download loop**, up to `maxChunkRetries` full-image attempts:
   1. `Update.begin(firmwareSize)` + `Update.setMD5(firmware_md5)`.
   2. For each metadata chunk (typically 256 KiB): the chunk is itself split
      into small sub-chunk requests (`AT+QHTTPGETEX=<timeout>,<offset>,<size>`
      then `AT+QHTTPREAD`), sized by `setSubChunkSize()` (default 8192 bytes,
      the test app uses 4096). Each sub-chunk is:
      - fully received into a small buffer (see [§7](#7-why-a-full-sub-chunk-buffer)),
      - hashed into both the per-chunk and running full-image MD5,
      - written to flash via `Update.write()`,
      - reported as a percentage via `[OTA] Progress: NN.N%  (bytes/total)`.
   3. Once every sub-chunk in a metadata chunk is received, its MD5 is
      compared against the expected value. Mismatch → the whole in-progress
      `Update` session is aborted and the *entire image* restarts from
      chunk 0 (see [§8](#8-retry-strategy) for why).
4. **Final verification**: once every chunk has verified, the running
   full-image MD5 is compared against `firmware_md5` one more time as a
   safety net.
5. **Finalize**: `Update.end(true)` — this only activates the new boot
   partition if the image passed its own internal checks too. Then
   `ESP.restart()`.

At every point where something can fail, the function returns an `OtaResult`
and **the currently running firmware is left untouched** — the new partition
is never marked bootable until every check has passed.

---

## 4. Quick start

```cpp
#include <Arduino.h>
#include <HardwareSerial.h>
#include "QuectelOTA.h"
#include "QuectelCerts.generated.h" // build-generated; see QuectelHttpsClient's README

using namespace QuectelOTANS;

static HardwareSerial ModemSerial(2);   // ESP32 UART2
static QuectelOTA ota(ModemSerial);     // pins come from QuectelPins.h

void statusCallback(OtaStage stage, const String& message, int progressPct, void*) {
  Serial.printf("[OTA] %s: %s\n", toString(stage), message.c_str());
}

void setup() {
  Serial.begin(115200);

  ota.onStatus(statusCallback);
  ota.setCaCert(kCaPemCert); // required: verifies the OTA server's TLS cert
  ota.setMaxChunkRetries(3);
  ota.setSubChunkSize(4096);

  if (!ota.begin()) {
    Serial.println("Modem bring-up failed.");
    return;
  }

  OtaResult result = ota.update("https://your-server/bin/firmware_info.php");
  // Only reached on failure -- success restarts the device internally.
  Serial.printf("OTA result: %s\n", toString(result));
}

void loop() {}
```

---

## 5. Metadata JSON format

`ota.update()` expects a GET to your metadata URL to return JSON shaped like
this (a working PHP example is in the project notes — it just `filesize()` +
`md5_file()`s the firmware and slices it into `chunk_size` pieces):

```json
{
  "success": true,
  "version": "1.3.0",
  "firmware_url": "https://your-server/bin/firmware.bin",
  "firmware_size": 310256,
  "chunk_size": 262144,
  "total_chunks": 2,
  "firmware_md5": "9fae8fc25dc5c783187aa87e10267768",
  "chunks": [
    { "index": 0, "offset": 0,      "size": 262144, "md5": "eaae6b88207d1dc5df16aceb2827ae68" },
    { "index": 1, "offset": 262144, "size": 48112,  "md5": "49be85758e6190495615a528dbc7e453" }
  ]
}
```

Validated fields: `version` non-empty, `firmware_url` starts with `http(s)://`,
`firmware_size > 0`, `firmware_md5` is 32 hex chars, `chunks[]` non-empty with
each `md5` valid hex, offsets contiguous starting at 0, and sizes summing
exactly to `firmware_size`. `total_chunks`, if present, must match the actual
`chunks[]` length.

---

## 6. API reference

### `QuectelOTA`

```cpp
QuectelOTA(HardwareSerial& modemSerial,
           uint8_t pwrKeyPin = QUECTEL_MODEM_PWRKEY_PIN,
           int8_t rxPin      = QUECTEL_MODEM_RX_PIN,
           int8_t txPin      = QUECTEL_MODEM_TX_PIN,
           uint32_t baud     = QUECTEL_MODEM_BAUD);

bool begin();                                   // modem bring-up
OtaResult update(const String& metadataUrl);    // full OTA flow

void onStatus(OtaStatusCallback cb, void* userData = nullptr);
void setCaCert(const char* pem);                // required before begin(): CA to verify the OTA server
void setMaxChunkRetries(uint8_t retries);       // default 3
void setSubChunkSize(uint32_t bytes);           // default 8192
void setStreamBufferSize(uint32_t bytes);       // default 2048 (currently unused headroom)
void setPreferPlainHttpForFirmware(bool enable);// default true, see §9

QuectelModem& getModem();                       // escape hatch for advanced use
```

`OtaStatusCallback`:
```cpp
typedef void (*OtaStatusCallback)(OtaStage stage, const String& message,
                                   int progressPct, void* userData);
```
`progressPct` is only meaningful (0–100) on chunk-boundary reports; -1
otherwise. The finer-grained `NN.N%` progress lines are printed directly to
`Serial` from inside the chunk-streaming callback, independent of this
status callback.

`OtaStage`: `Idle`, `ModemInit`, `CheckingMetadata`, `DownloadingMetadata`,
`MetadataInvalid`, `StartingOta`, `DownloadingChunk`, `VerifyingChunk`,
`RetryingChunk`, `VerifyingFirmware`, `Success`, `Failed`, `Restarting`.

`OtaResult`: `Success`, `ErrModemNotReady`, `ErrSimNotReady`,
`ErrNetworkNotRegistered`, `ErrPdpActivation`, `ErrHttpsConfig`,
`ErrMetadataDownload`, `ErrMetadataInvalid`, `ErrOtaBegin`,
`ErrChunkDownload`, `ErrChunkMd5Mismatch`, `ErrFirmwareMd5Mismatch`,
`ErrOtaWrite`, `ErrOtaEnd`.

### `QuectelModem` (advanced / diagnostic use)

```cpp
void begin();
bool ensureReady(uint32_t overallTimeoutMs = 30000);
bool waitSimReady(uint32_t timeoutMs = 10000);
bool waitNetworkRegistered(uint32_t timeoutMs = 60000);
bool activatePdp(uint8_t contextId = 1, uint32_t timeoutMs = 30000);
bool bouncePdp(uint8_t contextId = 1, uint32_t timeoutMs = 30000);
bool softReset(uint32_t rdyTimeoutMs = 15000, uint32_t atTimeoutMs = 10000);
bool configureHttps(uint8_t sslCtxId = 2, uint8_t pdpContextId = 1);

bool httpsGet(const String& url, String& body, int& httpCode, uint32_t timeoutMs = 30000);
bool httpsGetRange(const String& url, uint32_t offset, uint32_t length,
                    ChunkDataCallback onData, void* userData, uint32_t timeoutMs = 60000);

void stop();                             // AT+QHTTPSTOP
void setSubChunkSize(uint32_t bytes);
void setInterRequestDelayMs(uint32_t ms); // default 1000
void setLogEnabled(bool en);              // default true
```

`ChunkDataCallback`:
```cpp
typedef bool (*ChunkDataCallback)(const uint8_t* data, size_t len, void* userData);
```
Called once per physical sub-chunk transaction, with the full transaction's
bytes. Return `false` to abort the transfer.

---

## 7. Why a full sub-chunk buffer?

An early version fed the OTA writer directly from the UART read loop, a few
hundred bytes at a time. That was wrong: `Update.write()` performs real SPI
flash erase/program operations that can briefly stall interrupts on ESP32,
and doing that *while UART bytes for the same transaction were still
arriving* caused silent data loss — confirmed by isolation testing, where
adding real flash writes to an otherwise 100%-reliable transfer reproduced
the exact same corruption every time.

The fix: each physical sub-chunk (bounded by `setSubChunkSize()`, a few KB —
never the whole firmware) is fully received into a small heap buffer first,
the modem's own success trailer is verified, and *only then* is the buffer
handed to the consumer (MD5 + `Update.write()`). Flash I/O never overlaps
UART reception.

---

## 8. Retry strategy

`Update.write()` appends to flash sequentially and cannot rewind. To honor
"never let bad data past a failed chunk" without buffering an entire 256 KiB
chunk in RAM, a chunk MD5 mismatch or transport failure aborts the whole
`Update` session (`Update.abort()`) and restarts the *entire image* download
from chunk 0, up to `setMaxChunkRetries()` times (default 3). The currently
running firmware is never touched by any of this — `Update.end()` only
activates the new partition after every chunk **and** the full-image MD5
have verified successfully.

---

## 9. `setPreferPlainHttpForFirmware`

Defaults to `true`: if `firmware_url` in the metadata is `https://`, it's
rewritten to `http://` before downloading the firmware binary (the metadata
fetch itself still uses whatever scheme you pass to `update()`). This exists
because one real-world server/modem combination reproducibly stalled ~6 KB
into every HTTPS ranged transfer while the identical byte range over plain
HTTP succeeded every time. Firmware integrity does not depend on transport
security here — every chunk and the full image are MD5-verified before the
OTA partition is ever activated — so this trades transport confidentiality
(not integrity) for reliability. Set to `false` if your server only serves
firmware over HTTPS and doesn't exhibit this issue.

---

## 10. Lessons learned while building this

Three real, reproducible bugs were found and fixed during hardware bring-up
— worth knowing about if you fork or extend this code:

1. **UART RX buffer too small** (`QuectelPins.h`): the ESP32 UART ring buffer
   must stay comfortably larger than `subChunkSize`, or the modem can burst
   data faster than the drain loop keeps up and the driver silently drops
   bytes. Fixed at 16384 bytes by default.
2. **Flash-write/UART race** (§7 above): calling `Update.write()` while still
   receiving UART bytes for the same transaction caused data loss under real
   flash-erase timing. Fixed by fully buffering each sub-chunk before any
   flash I/O.
3. **False-positive "early trailer" detection**: an earlier version scanned
   every incoming byte for the literal text `+QHTTPREAD:` to detect the modem
   giving up mid-transfer. This reproducibly false-triggered when the
   firmware image itself happened to contain that exact 11-byte ASCII
   sequence (unsurprising for a compiled ESP32/Arduino binary carrying its
   own AT-command string literals) — aborting a transfer that was actually
   fine, at the same byte offset every time. Removed; genuine stalls are now
   caught by a plain "no data for 15 seconds" timeout instead, which doesn't
   need to interpret payload bytes as anything but opaque data.

All three were diagnosed by isolating variables on real hardware (comparing
HTTP vs HTTPS, with vs. without real flash writes, before vs. after a prior
AT+QHTTPGET) rather than guessed at — see the project's AT command reference
material for the documented behavior this library relies on
(`AT+QHTTPCFG`, `AT+QHTTPURL`, `AT+QHTTPGETEX`, `AT+QHTTPREAD`, `AT+QIACT`,
`AT+CPIN`, `AT+CREG`, `AT+CGATT`).

---

## 11. Troubleshooting

| Symptom | Likely cause |
|---|---|
| Stuck on `Modem appears OFF, pulsing PWRKEY...` repeatedly | Check wiring to `QUECTEL_MODEM_PWRKEY_PIN`, and that `QUECTEL_PWRKEY_ACTIVE_LOW` matches your board's transistor polarity |
| `SIM not ready` | Check `AT+CPIN?` manually; SIM may need a PIN or isn't seated |
| `Network registration timed out` | Check antenna/signal, APN, and that the SIM has an active data plan |
| `+CME ERROR: 714` (DNS) anywhere | Check `AT+QIDNSCFG` isn't `0.0.0.0`; reactivate the PDP context |
| Chunk downloads stall around the same byte every time | Try `setPreferPlainHttpForFirmware(true)` (§9), or reduce `setSubChunkSize()` |
| `ErrChunkMd5Mismatch` after every retry | The server-side file may be genuinely corrupt, or the connection is unreliable enough that even full-image restarts don't get a clean run — check signal quality |
| Existing firmware always survives a failed OTA | This is by design — `Update.end()` only runs after full verification |
