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

The SSL context IDs and the Quectel UFS file names are both overridable
(`setSslContextIds()`, `setCertFilenames()`). Defaults are contexts 0/1/2 and
`ca.pem` / `client.crt` / `client.key` (what OTA uses). The standalone TLS
test (`examples/https_tls_test/`) moves to contexts 3/4/5 and `htls_`-prefixed
file names so it never reads or overwrites the SSL context config or the
`client.crt` / `client.key` that the production MQTT client owns on the same
modem.

### Hardware notes -- EG800Z-CN

- **SNI must stay enabled** for any verification-enabled handshake
  (`seclevel` 1 or 2). `AT+QSSLCFG="sni",<ctx>,0` makes the modem fail every
  verified handshake with a bare `+QHTTPGET: 701` -- confirmed on hardware,
  including to a bare-IP host where RFC 6066 would normally say "no SNI".
  `seclevel` 0 is the only mode that tolerates `sni=0`. So this library
  always sends `sni=1`.
- **TLS 1.2 is pinned** (`sslversion` 3). The modem's TLS 1.3 verify /
  client-auth path is unreliable; the test endpoints all accept 1.2.
- **A re-uploaded cert file needs its `AT+QSSLCFG="cacert"/"clientcert"/
  "clientkey"` re-issued** for the new bytes to take effect -- the parsed
  cert is cached in the SSL context. `configure()` handles this: whenever it
  actually re-uploads a file it also clears the "context configured this
  boot" flags so the paths get re-applied.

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
- `setCertFilenames(ca, clientCert, clientKey)` -- Quectel UFS names (default
  `ca.pem` / `client.crt` / `client.key`).
- `setSslContextIds(noVerifyCtx, serverVerifyCtx, mutualTlsCtx)` -- default
  0 / 1 / 2 (range 0-5).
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
for both `[env:ThingsNode_PCB_V1]` and `[env:https_tls_test]`) writes
`lib/QuectelHttpsClient/QuectelCerts.generated.h`, embedding two independent
sets as `static const char kXxx[] = R"QCERT(...)QCERT";` raw string literals:

| Source | Constants | Used by |
|---|---|---|
| `certs/ca.pem`, `certs/client.crt`, `certs/client.key` | `kCaPemCert` / `kClientCrtCert` / `kClientKeyCert` | OTA transport (`src/main.cpp`, `[env:ThingsNode_PCB_V1]`) |
| `certs/https_test/ca.crt`, `client1.crt`, `client1.key` | `kHttpsTestCaCert` / `kHttpsTestClientCrt` / `kHttpsTestClientKey` | `examples/https_tls_test/main.cpp`, `[env:https_tls_test]` |

The generator strips a BOM, normalises CRLF/CR to LF and enforces exactly
one trailing LF, then embeds the bytes with **no leading newline** -- so the
runtime `strlen()` is the true PEM length, which is what goes out as the
`AT+QFUPL <length>`. Both `certs/` trees and the generated header are
gitignored: **the client private keys must never be committed.**

If a file is missing the script emits an empty string for that constant so
the build still compiles; `configure()` then fails at runtime with a clear
"no CA certificate configured" / "requires a client certificate" message
until the real files are in place.

## Certificate lifecycle on Quectel UFS

- `CheckCertificates` logs `AT+QFLST="UFS:*"` for visibility only. It does
  **not** trust an on-device file just because a same-named file exists with
  a plausible size -- the retired MQTT `client.key` and the current client
  key are both 1704 bytes, so size matching would have silently kept a stale
  key. Instead:
- `UploadCertificates` deletes (`AT+QFDEL`) and re-uploads each required
  file the first time it is needed in a boot, and again whenever the PEM
  content actually changes (tracked by an in-RAM FNV-1a of the bytes we
  uploaded). Re-running `configure()` in the same mode with unchanged certs
  does not re-upload.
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
`SynchronizeTime` queries `AT+CCLK?`; the plausibility floor is the build
year (`__DATE__`), since a clock earlier than that cannot validate the
embedded certs. If the clock is not yet valid it enables `AT+CTZU=1` and
tries to pull network time via `AT+QLTS` into `AT+CCLK` before giving up
with a clear message.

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
