# QuectelMqttClient

A reusable MQTT / MQTTS layer for the Quectel EG800Z-CN, sitting on top of
[`QuectelModem`](../QuectelOTA/QuectelModem.h) — the mirror image of
[`QuectelHttpsClient`](../QuectelHttpsClient/README.md), for MQTT instead of
HTTP(S). It adds four selectable connection modes, per-mode Quectel SSL
context configuration, certificate lifecycle management (UFS
upload / skip-if-unchanged), and a named state-machine flow, without
duplicating any of `QuectelModem`'s AT-command / UART plumbing.

## Connection modes

| Mode | `AT+QMTCFG="ssl"` | `AT+QSSLCFG="seclevel"` | Verifies broker cert | Sends client cert | Needs |
|---|---|---|---|---|---|
| `PlainTcp` | `0` | — | — | — | MQTT username / password |
| `TlsNoVerify` | `1,<ctx>` | `0` (+ `ignorelocaltime 1`) | no | no | — |
| `TlsServerVerify` | `1,<ctx>` | `1` | yes (pinned CA) | no | `ca` PEM |
| `TlsMutual` | `1,<ctx>` | `2` | yes | yes | `ca` + `clientCert` + `clientKey` PEM |

### EG800Z-CN hardware note — `seclevel` and client certificates

On this modem, **only `seclevel 2` presents a client certificate** during the
TLS handshake. `seclevel 0` and `seclevel 1` send none, *even when*
`AT+QSSLCFG="clientcert"/"clientkey"` are set on the context (confirmed on
hardware). Consequence: `TlsNoVerify` / `TlsServerVerify` cannot connect to a
Mosquitto listener configured with `require_certificate true` — use
`TlsMutual` (or drop `require_certificate` on that listener). The
ThingsNode test broker keeps 8883 at `require_certificate false` (so all
three TLS modes work there) and 8884 at `require_certificate true` (enforced
mutual TLS).

Other EG800Z-CN TLS specifics reused verbatim from `QuectelHttpsClient`
(proven on this hardware): `sslversion 3` (TLS 1.2 — the modem's TLS 1.3
verify path is unreliable), `ciphersuite 0XFFFF` ("all"), and **`sni 1`** —
SNI must stay enabled for any verification-enabled handshake, even to a
bare-IP host, or the modem fails it.

## Quick start

```cpp
#include "QuectelModem.h"
#include "QuectelMqttClient.h"
using namespace QuectelMqttNS;

HardwareSerial ModemSerial(2);
QuectelModem   modem(ModemSerial);
QuectelMqttClient mqtt(modem, /*clientIdx=*/0, /*pdpContextId=*/1);

void onMsg(const char* topic, const uint8_t* payload, size_t len, void*) {
  Serial.printf("RX %s: ", topic);
  Serial.write(payload, len);
  Serial.println();
}

// modem.begin(); modem.ensureReady(); modem.waitSimReady();
// modem.waitNetworkRegistered(); modem.activatePdp(1);

mqtt.setSecurityMode(MqttSecurityMode::TlsServerVerify);
mqtt.setBroker("185.2.101.222", 8883);
mqtt.setClientId("eg800z-demo");
mqtt.setCaCert(kHttpsTestCaCert);    // build-embedded PEM (QuectelCerts.generated.h)
mqtt.onMessage(onMsg);

if (!mqtt.configure()) Serial.println(mqtt.lastError());
if (!mqtt.connect())   Serial.println(mqtt.lastError());
mqtt.subscribe("thingsnode/eg800z/cmd", 1);

void loop() {
  mqtt.loop();                       // pump URCs -- call often
  if (due) mqtt.publish("thingsnode/eg800z/telemetry", payload, 1);
}
```

## Public API

- `setSecurityMode(MqttSecurityMode)` / `getSecurityMode()`
- `setCaCert(pem)` / `setClientCert(pem)` / `setClientKey(pem)` — exact file
  bytes (e.g. from a build-generated header).
- `setCertFilenames(ca, clientCert, clientKey)` — Quectel UFS names
  (default `mqtt_ca.pem` / `mqtt_client.crt` / `mqtt_client.key`).
- `setSslContextId(ctx)` — default `2` (OTA uses `1`, the HTTPS test uses
  `3`–`5`).
- `setBroker(host, port)`, `setClientId(id)`, `setCredentials(user, pass)`
  (only sent in `PlainTcp` mode), `setKeepAlive(sec)` (default 60),
  `setCleanSession(bool)` (default true).
- `onMessage(cb, user)` — `void(const char* topic, const uint8_t* payload,
  size_t len, void* user)`. `payload` is not NUL-terminated; use `len`. The
  pointers are valid only for the duration of the callback.
- `onStateChange(cb, user)` — fired whenever the tracked `MqttState` changes.
- `configure()` — `InitializeModem → ActivatePdp → SynchronizeTime
  (verification modes only) → CheckCertificates → UploadCertificates →
  ConfigureSslContext → ConfigureMqtt`. Does **not** open or connect.
  Idempotent — skips re-uploading a certificate whose bytes it already put on
  UFS this boot (FNV-1a), and skips re-issuing `AT+QSSLCFG` for a context it
  already configured this boot.
- `connect()` — `AT+QMTOPEN` then `AT+QMTCONN`. Retries `QMTOPEN` once after
  a "client id occupied" (`result 2`). Returns true on `+QMTCONN … ,0,0`
  ("Connection Accepted"). `lastConnAckCode()` exposes the CONNACK return
  code (4 = bad username/password, 5 = not authorised).
- `subscribe(topic, qos=1)` / `unsubscribe(topic)` /
  `publish(topic, payload, qos=0, retain=false)` — blocking, each waits for
  its `+QMTSUB` / `+QMTUNS` / `+QMTPUBEX` URC.
- `loop()` — **non-blocking** URC pump. Call frequently. Parses `+QMTRECV`
  (dispatch to `onMessage`), `+QMTSTAT` / `+QMTPING` failure (→
  `isConnected()` goes false, state → `Disconnected`). Returns the count of
  messages dispatched this call.
- `disconnect()` — `AT+QMTDISC` + `AT+QMTCLOSE` (best effort).
- `isConnected()`, `lastState()`, `lastError()`, `lastConnAckCode()`,
  `getModem()`.

## Message receive mode

`configure()` sets `AT+QMTCFG="recv/mode",<i>,0,1` — the payload is delivered
**inside** the `+QMTRECV` URC (with its length), so `loop()` parses it
directly with no follow-up `AT+QMTRECV`. `loop()` reads exactly
`<payload_len>` bytes of payload, so a payload containing `"` or `,` is
handled; a payload containing a bare newline would be split by the
line-oriented scan (fine for the text test messages here — switch to
`recv/mode … ,1,1` + an explicit `AT+QMTRECV` read if you need binary-safe
large payloads).

## Certificate lifecycle on Quectel UFS

Identical mechanism to `QuectelHttpsClient`:

- `CheckCertificates` logs `AT+QFLST="UFS:*"` for visibility only — an
  on-device file is **not** trusted just because a same-named file exists
  with a plausible size.
- `UploadCertificates` deletes (`AT+QFDEL`) and re-uploads each required file
  the first time it is needed in a boot, and again whenever the PEM content
  changes (tracked by an in-RAM FNV-1a of the bytes uploaded). Re-running
  `configure()` with unchanged certs does not re-upload.
- Upload is `AT+QFUPL="UFS:<name>",<len>,100` → `CONNECT` → exact PEM bytes →
  parse `+QFUPL: <uploaded_size>,<checksum>` → `OK`. The uploaded byte count
  is checked against the expected length; the modem checksum is logged for
  cross-reference only.
- **Private-key material is never printed** — only its byte length and the
  post-upload size / checksum.
- A re-uploaded file forces its `AT+QSSLCFG="cacert"/"clientcert"/
  "clientkey"` to be re-issued (the parsed cert is cached in the SSL
  context).

## Time validation

`TlsServerVerify` and `TlsMutual` run with `ignorelocaltime 0`, so a correct
modem clock is required for broker-certificate validity checks.
`SynchronizeTime` queries `AT+CCLK?` (plausibility floor = the build year
from `__DATE__`); if the clock is not yet valid it enables `AT+CTZU=1` and
pulls network time via `AT+QLTS` into `AT+CCLK` before giving up.
`TlsNoVerify` / `PlainTcp` skip this step.

## Isolation from OTA / HTTPS on the same modem

- SSL context **2** (OTA = 1, HTTPS test = 3/4/5).
- UFS file names `mqtt_ca.pem` / `mqtt_client.crt` / `mqtt_client.key`
  (OTA = `ca.pem` / `client.crt` / `client.key`, HTTPS test = `htls_*`).
- `QuectelModem` gained exactly one line — a `friend` declaration for
  `QuectelMqttNS::QuectelMqttClient`, mirroring the existing one for
  `QuectelHttpsNS::QuectelHttpsClient`. No behaviour change.

## Security notes

- The client private key in this test setup is compiled into firmware
  (`certs/https_test/client1.key` → `QuectelCerts.generated.h`). Acceptable
  for a shared bring-up environment, **not for production fleets** — each
  device should get its own client cert/key, provisioned to UFS, never
  compiled into a shared image.
- `TlsNoVerify` exists for compatibility / testing only — it does not
  authenticate the broker.
