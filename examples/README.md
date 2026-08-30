# HTTPS TLS-mode examples

Standalone sketches that exercise **[QuectelHttpsClient](../lib/QuectelHttpsClient/)**
against the `thingsnode-https-test` endpoints. They do not touch `src/main.cpp`
(the OTA example) or the OTA / MQTT TLS material on the modem — each per-mode
env uses SSL contexts 3/4/5 and `htls_`-prefixed Quectel UFS file names.

| Sketch | Env | Endpoint | Mode |
|---|---|---|---|
| `https_no_verification.cpp` | `https_no_verification` | `https://185.2.101.222:3006/test` | no server verification (seclevel 0) |
| `https_ca_verification.cpp` | `https_ca_verification` | `https://185.2.101.222:3007/test` | CA / server verification (seclevel 1) |
| `https_mtls.cpp` | `https_mtls` | `https://185.2.101.222:3008/test` | mutual TLS (seclevel 2) |
| `https_tls_test/main.cpp` | `https_tls_test` | 3006 + 3007 + 3008 | all three + negative tests, one run |

The three per-mode sketches run **continuously**: after a one-time modem
bring-up + `https.configure()` they issue one GET every **5 s**, forever,
and reconnect on their own if the link drops. The `https_tls_test` sketch is
the older one-shot "run every mode once and stop" harness.

Each per-mode sketch is self-contained (its own modem bring-up, cert /
SSL-context config, non-blocking scheduler and `setup()`/`loop()`); it only
reuses the `QuectelHttpsClient` / `QuectelOTA` libraries.

## Continuous behaviour (per-mode sketches)

* **Periodic GET** — `millis()`-scheduled, one request every 5 s measured
  from the previous request's *start*. The library `get()` is blocking, so
  only one request is ever in flight; ticks that fall due while a request
  runs are **skipped, not queued**. Each request prints its number, the
  connection state, HTTP status, body and any error.
* **One-time setup** — certificates are uploaded and the SSL context is
  configured **once**. Steady-state requests only issue
  `AT+QHTTPGET` / `AT+QHTTPREAD` / `AT+QHTTPSTOP`.
* **Automatic reconnection** — after 2 consecutive failed GETs the sketch
  probes the link layers (`AT` → `AT+CREG?`/`AT+CGATT?` → `AT+QIACT?`) and
  restores **only** the one that is down:
  * modem unresponsive → `ensureReady()` (pulses PWRKEY only if needed) + SIM;
  * registration lost → `waitNetworkRegistered()`;
  * PDP context lost → `bouncePdp()` (`AT+QIDEACT` / `AT+QIACT`).
  A restored layer triggers one `https.configure()` (re-asserts
  `AT+QHTTPCFG` / `AT+QSSLCFG`; certs are **not** re-uploaded — modem UFS is
  non-volatile). Retry backoff is non-blocking **5 → 10 → 20 → 30 s** (capped).
* **Fail-closed** — if every link layer is healthy but requests still fail,
  it is reported as a likely server-side / certificate / authentication
  problem: the modem is **not** reset, the TLS mode is **not** weakened, and
  it retries slowly (30 s). The loop never stops permanently.

## Select / build / upload / monitor

Device: **COM3**, **115200 baud, 8N1, no parity** (8N1 is the serial default —
nothing to configure).

Pick a mode one of two ways:

* **Edit `platformio.ini`** → change `default_envs` (top `[platformio]` section)
  to `https_no_verification` / `https_ca_verification` / `https_mtls`, then:

  ```bash
  pio run -t upload
  pio device monitor
  ```

* **Or name the env explicitly** (no file edits), e.g. CA verification:

  ```bash
  pio run -e https_ca_verification -t upload
  pio device monitor -e https_ca_verification
  ```

  In the PlatformIO IDE sidebar, expand the env and use *Upload* / *Monitor*.

`upload_port` / `monitor_port` are pinned to `COM3` in the shared
`[httpstest_common]` section; override with `--upload-port` / `-p` if needed.

Each run prints, per request:

```
======== request #7 ========
  mode  : ServerVerification
  url   : https://185.2.101.222:3007/test
  state : ONLINE
  result: OK   HTTP 200   560 bytes   2460ms
  body  : { "success": true, "listener": "ca-verify", ... }
```

or `result: FAIL  HTTP <code>  state=<state>  error: <message>` on a
TLS / HTTP failure, followed by `[recover] ...` / `[backoff] ...` lines if it
escalates to reconnection.

## Other environments (unchanged)

* `ThingsNode_PCB_V1` — the production OTA firmware (`src/main.cpp`).
* `https_tls_test` — all three modes plus the negative tests in a single run.

---

# MQTT examples

Standalone sketches that exercise **[QuectelMqttClient](../lib/QuectelMqttClient/)**
against the ThingsNode broker at `185.2.101.222` (Mosquitto). One sketch per
connection method; build one env at a time. They share
`mqtt_example_common.h` (the non-blocking reconnect scheduler) so each
`main.cpp` is just per-method config + `setup()`/`loop()`.

| Sketch | Env | Broker | Method |
|---|---|---|---|
| `mqtt_tcp_example/main.cpp` | `mqtt_tcp_example` | `185.2.101.222:1883` | plain TCP + username/password (`admin`) |
| `mqtt_tls_no_verify_example/main.cpp` | `mqtt_tls_no_verify_example` | `185.2.101.222:8883` | MQTTS, broker cert **not** verified (`seclevel 0`) |
| `mqtt_tls_ca_example/main.cpp` | `mqtt_tls_ca_example` | `185.2.101.222:8883` | MQTTS, broker cert verified vs CA (`seclevel 1`) |
| `mqtt_mtls_example/main.cpp` | `mqtt_mtls_example` | `185.2.101.222:8883` | MQTTS, mutual TLS (`seclevel 2`) |

```bash
pio run -e mqtt_mtls_example -t upload
pio device monitor -e mqtt_mtls_example        # COM3, 115200 8N1
```

## Behaviour (all four)

* **Bring-up once** — modem power-on / SIM / network / PDP, then
  `mqtt.configure()` (`AT+QMTCFG` + certs + `AT+QSSLCFG`), `mqtt.connect()`
  (`AT+QMTOPEN` / `AT+QMTCONN`), `mqtt.subscribe(<cmd topic>)`.
* **Steady state** — publish one message every **5 s** to
  `thingsnode/eg800z/<mode>/telemetry`; `mqtt.loop()` runs every iteration and
  prints any message received on `thingsnode/eg800z/<mode>/cmd` via
  `<<<< MQTT message …`.
* **Automatic reconnection** — on `+QMTSTAT` / `+QMTPING` failure (or repeated
  publish failure) it probes `AT` → `AT+CREG?`/`AT+CGATT?` → `AT+QIACT?`,
  restores only the layer that dropped, then re-runs `configure()` /
  `connect()` / `subscribe()`. Certs are **not** re-uploaded (modem UFS is
  non-volatile). Non-blocking 5 → 10 → 20 → 30 s backoff. Never resets the
  modem for an ordinary MQTT failure; never weakens the TLS mode.

## Certificates

`mqtt_tls_ca_example` and `mqtt_mtls_example` embed `certs/https_test/*`
(ThingsNode-CA + `client1`) via `tools/generate_certs_header.py` as
`kHttpsTestCaCert` / `kHttpsTestClientCrt` / `kHttpsTestClientKey` — the same
identity the broker was configured with. `mqtt_tcp_example` and
`mqtt_tls_no_verify_example` need no certificate material. UFS names are
`mqtt_`-prefixed and the SSL context is `2`, so nothing the OTA path (ctx 1)
or the HTTPS test (ctx 3–5) owns is touched.

## Verifying from a PC

```bash
# Method 1
mosquitto_sub -h 185.2.101.222 -p 1883 -u admin -P '<pw>' -t 'thingsnode/eg800z/tcp/telemetry' -v
mosquitto_pub -h 185.2.101.222 -p 1883 -u admin -P '<pw>' -t 'thingsnode/eg800z/tcp/cmd' -m hello

# Method 3 (CA verify)
mosquitto_sub -h 185.2.101.222 -p 8883 --cafile ca.crt -t 'thingsnode/eg800z/tls/telemetry' -v

# Method 4 (mutual TLS)
mosquitto_pub -h 185.2.101.222 -p 8883 --cafile ca.crt --cert client1.crt --key client1.key \
  -t 'thingsnode/eg800z/mtls/cmd' -m ping
```
