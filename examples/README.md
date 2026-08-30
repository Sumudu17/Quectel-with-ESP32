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

Each per-mode sketch is self-contained (its own modem bring-up, cert /
SSL-context config and `setup()`/`loop()`); it only reuses the
`QuectelHttpsClient` / `QuectelOTA` libraries.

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

Each run prints, for its one mode:

```
MODE: ServerVerification
URL : https://185.2.101.222:3007/test
[RESULT] PASS - HTTP 200, 560 bytes
---- response body ----
{ "success": true, "listener": "ca-verify", ... }
-----------------------
```

or `[RESULT] FAIL - HTTP <code>, error: <message>` on a TLS / HTTP failure.

## Other environments (unchanged)

* `ThingsNode_PCB_V1` — the production OTA firmware (`src/main.cpp`).
* `https_tls_test` — all three modes plus the negative tests in a single run.
