# QuectelHttpsClient

A reusable HTTPS/TLS layer for the Quectel EG800Z-CN, sitting on top of
[`QuectelModem`](../QuectelOTA/QuectelModem.h) (from the `QuectelOTA`
library). It adds three selectable security modes, each pinned to its own
Quectel SSL context, plus certificate lifecycle management (Quectel UFS
upload/skip-if-unchanged) and a named state-machine flow -- without
duplicating any of `QuectelModem`'s existing AT-command/UART plumbing.

## Security modes

| Mode | SSL context | Verifies | Needs |
|---|---|---|---|
| `NoVerification` | 0 | nothing (compatibility/testing only) | -- |
| `ServerVerification` | 1 | server certificate against a pinned CA | `ca.pem` |
| `MutualTLS` | 2 | server cert + presents a client cert | `ca.pem`, `client.crt`, `client.key` |

`QuectelOTA` uses `ServerVerification` (SSL context 1) for both the JSON
metadata fetch and the firmware range-download -- see
[`lib/QuectelOTA/README.md`](../QuectelOTA/README.md).

## Quick start

```cpp
#include "QuectelModem.h"
#include "QuectelHttpsClient.h"
using namespace QuectelHttpsNS;

HardwareSerial ModemSerial(2);
QuectelModem modem(ModemSerial);
QuectelHttpsClient https(modem, /*pdpContextId=*/1);

// modem.begin(); modem.ensureReady(); modem.waitSimReady();
// modem.waitNetworkRegistered(); modem.activatePdp(1);

https.setSecurityMode(HttpsSecurityMode::ServerVerification);
https.setCaCert(kCaPemCert); // see "Certificate embedding" below
if (!https.configure()) {
  Serial.println(https.lastError());
}

String body; int httpCode;
https.get("https://example.com/status", body, httpCode);

https.getRange(url, offset, length, myChunkCallback, myUserData); // OTA-style
```

## Public API

- `setSecurityMode(HttpsSecurityMode)` / `getSecurityMode()`
- `setCaCert(pem)` / `setClientCert(pem)` / `setClientKey(pem)` -- pass exact
  file bytes (e.g. from a build-generated header). `MutualTLS` needs all
  three; `ServerVerification` needs only the CA.
- `configure()` -- runs the state machine for the current mode: modem/PDP
  check, modem-time validation (verification modes only), UFS certificate
  check + upload-if-needed, per-context `AT+QSSLCFG`, and `AT+QHTTPCFG`
  basics. Idempotent and safe to call repeatedly (across boots or after
  switching modes) -- it skips re-uploading a certificate already present
  on UFS with a matching size, and skips re-issuing `AT+QSSLCFG` for a
  context it already configured this boot.
- `get(url, body, httpCode, timeoutMs)` / `post(url, payload, body,
  httpCode, contentType, timeoutMs)` -- full-body requests, delegate to
  `QuectelModem::httpsGet` / `httpsPost`.
- `getRange(url, offset, length, onData, userData, timeoutMs)` -- byte-range
  streaming (`AT+QHTTPGETEX`), delegates straight to
  `QuectelModem::httpsGetRange`. This is a pure passthrough once the SSL
  context is selected -- none of `QuectelOTA`'s chunking, MD5, or
  flash-write logic lives here or is duplicated here.
- `stop()`, `lastState()`, `lastError()`.

## State machine

`configure()`/`get()`/`post()`/`getRange()` move through named states
(`InitializeModem -> ActivatePdp -> SynchronizeTime -> CheckCertificates ->
UploadCertificates -> SelectSecurityMode -> ConfigureSslContext ->
ConfigureHttps -> SetUrl -> SendRequest -> WaitForHttpResult ->
ReadResponse -> ValidateResponse -> StopHttps -> Completed/Failed`), each
logged via `[HttpsClient] state=...`. These are implemented as sequential
blocking steps rather than a polled non-blocking loop, matching the rest of
this codebase: `QuectelModem`'s own AT primitives (`sendAtWaitOk`,
`waitForToken`) are blocking, so a non-blocking wrapper around them here
would only move the blocking further down, not remove it. Every state is
still a distinctly named, individually logged step, so the flow this
library was designed around is visible end-to-end in the serial log.

## Certificate embedding (build-time)

`tools/generate_certs_header.py` (a PlatformIO `pre:` build step, wired up
for both `[env:ThingsNode_PCB_V1]` and `[env:https_tls_test]`) reads
`certs/ca.pem`, `certs/client.crt`, `certs/client.key` and writes
`lib/QuectelHttpsClient/QuectelCerts.generated.h`, embedding each file as a
`static const char kXxxCert[] = R"QCERT(...)QCERT";` raw string literal --
byte-exact, including newlines. Both `certs/` and the generated header are
gitignored: **the client private key must never be committed.**

To use it: drop `ca.pem` / `client.crt` / `client.key` into `certs/` before
building. If a file is missing, the script still generates the header (with
an empty string for that constant) so the build doesn't break -- but
`configure()` will fail at runtime with a clear "no CA certificate
configured" / "requires a client certificate" error until the real files
are in place.

## Certificate lifecycle on Quectel UFS

- `CheckCertificates` lists existing files with `AT+QFLST="UFS:*"` and
  compares byte size against the configured PEM's length. A file present
  with a matching size is treated as already correct and left alone.
- `UploadCertificates` only runs for files that are missing or whose size
  differs -- `AT+QFDEL` is only issued immediately before replacing that
  specific file, never unconditionally.
- Upload is `AT+QFUPL="UFS:<name>",<len>,100` -> wait `CONNECT` -> write the
  exact PEM bytes -> parse `+QFUPL: <uploaded_size>,<checksum>` -> wait
  `OK`. The uploaded byte count is checked against the expected length
  (catches incomplete uploads / insufficient UFS storage); the modem's own
  checksum is logged for cross-reference but isn't treated as authoritative,
  since its exact algorithm isn't consistently documented across Quectel
  firmware revisions.
- **Private-key handling:** the key's own PEM content is never printed to
  the log, in the upload command, or anywhere else -- only its byte length
  and (post-upload) size/checksum are logged.

## Time validation

`ServerVerification` and `MutualTLS` run with `ignorelocaltime=0`, so a
correct modem clock is required for certificate expiry/validity checks.
`SynchronizeTime` queries `AT+CCLK?` and fails fast with a clear message if
the year looks unset/implausible, rather than letting an obscure TLS error
surface later.

## Security notes

- The client private key in this test setup is compiled into firmware
  (`certs/client.key` -> `QuectelCerts.generated.h`). That is acceptable
  for a single shared test/bring-up environment but **not for production
  fleets**: every real device should get its own per-device client
  certificate/key pair (e.g. provisioned at manufacturing time and written
  directly to Quectel UFS, never compiled into a shared firmware image), so
  that compromising one device's key doesn't let it impersonate every other
  device to the broker.
- `NoVerification` (SSL context 0) exists for compatibility/testing only --
  do not use it for anything carrying real credentials or OTA firmware.
