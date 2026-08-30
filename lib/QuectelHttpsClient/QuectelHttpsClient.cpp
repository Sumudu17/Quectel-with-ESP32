#include "QuectelHttpsClient.h"

namespace QuectelHttpsNS {

namespace {
constexpr uint32_t kAtTimeoutMs = 10000;
constexpr uint32_t kUploadTimeoutMs = 20000;

// Simple 16-bit sum-of-bytes checksum, logged alongside the modem's own
// +QFUPL checksum for cross-reference. Quectel firmware revisions are not
// fully consistent about the exact +QFUPL checksum algorithm, so this is
// used as a diagnostic, not a hard pass/fail gate -- the authoritative
// "did the upload land intact" check is the uploaded byte count matching
// the file length we sent, which IS enforced.
uint16_t sumChecksum(const char* data, size_t len) {
  uint32_t sum = 0;
  for (size_t i = 0; i < len; i++) sum += (uint8_t)data[i];
  return (uint16_t)(sum & 0xFFFF);
}
} // namespace

const char* toString(HttpsSecurityMode mode) {
  switch (mode) {
    case HttpsSecurityMode::NoVerification: return "NoVerification";
    case HttpsSecurityMode::ServerVerification: return "ServerVerification";
    case HttpsSecurityMode::MutualTLS: return "MutualTLS";
  }
  return "Unknown";
}

const char* toString(HttpsState state) {
  switch (state) {
    case HttpsState::InitializeModem: return "InitializeModem";
    case HttpsState::ActivatePdp: return "ActivatePdp";
    case HttpsState::SynchronizeTime: return "SynchronizeTime";
    case HttpsState::CheckCertificates: return "CheckCertificates";
    case HttpsState::UploadCertificates: return "UploadCertificates";
    case HttpsState::SelectSecurityMode: return "SelectSecurityMode";
    case HttpsState::ConfigureSslContext: return "ConfigureSslContext";
    case HttpsState::ConfigureHttps: return "ConfigureHttps";
    case HttpsState::SetUrl: return "SetUrl";
    case HttpsState::SendRequest: return "SendRequest";
    case HttpsState::WaitForHttpResult: return "WaitForHttpResult";
    case HttpsState::ReadResponse: return "ReadResponse";
    case HttpsState::ValidateResponse: return "ValidateResponse";
    case HttpsState::StopHttps: return "StopHttps";
    case HttpsState::Completed: return "Completed";
    case HttpsState::Retry: return "Retry";
    case HttpsState::Failed: return "Failed";
  }
  return "Unknown";
}

QuectelHttpsClient::QuectelHttpsClient(QuectelModem& modemRef, uint8_t pdpContextIdArg)
  : modem(modemRef), pdpContextId(pdpContextIdArg) {}

void QuectelHttpsClient::setState(HttpsState s) {
  state = s;
  logInfo(String("[HttpsClient] state=") + toString(s));
}

void QuectelHttpsClient::logInfo(const String& s) {
  if (modem.isLogEnabled()) Serial.println(s);
}

void QuectelHttpsClient::fail(HttpsState atState, const String& message) {
  lastErrorMsg = message;
  setState(HttpsState::Failed);
  Serial.println("[HttpsClient][ERROR] (" + String(toString(atState)) + ") " + message);
}

void QuectelHttpsClient::setSecurityMode(HttpsSecurityMode m) {
  if (mode != m) certsDirty = true; // switching mode may need a different cert set checked
  mode = m;
}

// FNV-1a over a NUL-terminated string. Used only to tell "same PEM we
// already uploaded this boot" from "different PEM" -- not a security check.
uint32_t QuectelHttpsClient::fnv1a(const char* s) {
  uint32_t h = 2166136261u;
  if (s) {
    for (; *s; ++s) {
      h ^= (uint8_t)*s;
      h *= 16777619u;
    }
  }
  return h;
}

// ---- UFS certificate management -------------------------------------

void QuectelHttpsClient::ufsLogListing() {
  String buffer;
  if (modem.sendAtWaitOk("AT+QFLST=\"UFS:*\"", buffer, kAtTimeoutMs)) {
    logInfo("[HttpsClient] UFS listing (diagnostic; size alone does not prove a cert is current):");
    if (modem.isLogEnabled()) Serial.println(buffer);
  } else {
    logInfo("[HttpsClient] AT+QFLST failed (non-fatal; will (re)upload anyway).");
  }
}

bool QuectelHttpsClient::ufsDeleteFile(const String& filename) {
  String buffer;
  // Always called immediately before re-uploading `filename`, so a stale
  // copy from a previous session can never survive under a name we reuse.
  logInfo("[HttpsClient] Deleting any existing UFS:" + filename);
  modem.sendAtWaitOk("AT+QFDEL=\"UFS:" + filename + "\"", buffer, kAtTimeoutMs);
  // Non-fatal if it didn't exist to begin with (ERROR is fine here).
  return true;
}

bool QuectelHttpsClient::ufsUploadFile(const String& filename, const char* content) {
  const size_t len = content ? strlen(content) : 0;
  if (len == 0) {
    fail(HttpsState::UploadCertificates, filename + " has no content configured (empty PEM) -- call setCaCert()/setClientCert()/setClientKey() first.");
    return false;
  }

  const String cmd = "AT+QFUPL=\"UFS:" + filename + "\"," + String((unsigned)len) + ",100";
  logInfo("[HttpsClient] >> " + cmd + "  (uploading " + String((unsigned)len) + " bytes; content not logged)");
  modem.drainSerial();
  modem.serial.println(cmd);

  String buffer;
  if (!modem.waitForToken(buffer, "CONNECT", kUploadTimeoutMs)) {
    fail(HttpsState::UploadCertificates, "Timeout waiting for CONNECT (QFUPL " + filename + ").");
    return false;
  }

  // Send the exact file bytes -- no added newline, no re-logging of content
  // (private key material must never be printed).
  modem.serial.print(content);

  buffer = "";
  if (!modem.waitForToken(buffer, "+QFUPL:", kUploadTimeoutMs)) {
    fail(HttpsState::UploadCertificates, "Timeout / no +QFUPL response for " + filename +
                                          " (possible insufficient UFS storage or incomplete upload).");
    return false;
  }
  // "+QFUPL: <uploaded_size>,<checksum>"
  String rest;
  unsigned long ls = millis();
  while (millis() - ls < 2000) {
    if (modem.serial.available()) {
      char c = (char)modem.serial.read();
      if (modem.isLogEnabled()) Serial.print(c);
      if (c == '\r' || c == '\n') { if (rest.length()) break; else continue; }
      rest += c;
    } else {
      delay(2);
    }
  }
  rest.trim();
  int comma = rest.indexOf(',');
  long uploadedSize = (comma >= 0) ? rest.substring(0, comma).toInt() : rest.toInt();
  long reportedChecksum = (comma >= 0) ? rest.substring(comma + 1).toInt() : -1;
  uint16_t ourChecksum = sumChecksum(content, len);
  logInfo("[HttpsClient] " + filename + " uploaded_size=" + String(uploadedSize) +
          " modem_checksum=" + String(reportedChecksum) +
          " local_checksum=" + String(ourChecksum) +
          " (checksum is diagnostic only; size is the authoritative check)");

  String okBuf;
  if (!modem.waitForToken(okBuf, "OK", kAtTimeoutMs)) {
    fail(HttpsState::UploadCertificates, "No OK after +QFUPL for " + filename + ".");
    return false;
  }

  if (uploadedSize != (long)len) {
    fail(HttpsState::UploadCertificates, filename + " upload incomplete: uploaded=" +
                                          String(uploadedSize) + " expected=" + String((unsigned)len));
    return false;
  }

  logInfo("[HttpsClient] UFS:" + filename + " uploaded OK (" + String((unsigned)len) + " bytes).");
  return true;
}

namespace {
// Two-digit build year from __DATE__ ("Mmm dd yyyy"). The embedded test
// certs are "Not Before" mid-2026, so a modem clock earlier than the build
// year genuinely cannot pass an ignorelocaltime=0 validity check -- the old
// "year >= 24" floor was too loose and let a stale-clock modem sail past
// this gate straight into an opaque TLS handshake failure.
int buildYearTwoDigit() {
  const char* d = __DATE__;              // e.g. "Aug 30 2026"
  int y = atoi(d + 7);                   // 2026
  return y % 100;                        // 26
}
}

bool QuectelHttpsClient::readCclkValid() {
  String buffer;
  if (!modem.sendAtWaitOk("AT+CCLK?", buffer, 5000)) return false;
  // +CCLK: "yy/MM/dd,hh:mm:ss+zz"  (AT Commands Manual 11.2)
  int idx = buffer.indexOf("+CCLK: \"");
  if (idx < 0) return false;
  int yy = buffer.substring(idx + 8, idx + 10).toInt();
  const int floorYy = buildYearTwoDigit();
  const bool valid = (yy >= floorYy && yy < 90);
  logInfo(String("[HttpsClient] AT+CCLK? -> ") + (valid ? "time looks valid" : "time looks INVALID/unset") +
          " (need year >= " + String(floorYy) + "; raw: " + buffer.substring(idx, idx + 30) + ")");
  return valid;
}

// Best-effort: pull network time (NITZ, delivered during registration) via
// AT+QLTS and push it into the RTC with AT+CCLK. Enables CTZU for future
// syncs too. Returns true only once AT+CCLK? reads back plausible.
bool QuectelHttpsClient::syncModemTimeFromNetwork() {
  String buffer;
  modem.sendAtWaitOk("AT+CTZU=1", buffer, 5000); // enable NITZ auto-update (best-effort)

  for (uint8_t attempt = 0; attempt < 8; attempt++) {
    // AT+QLTS=2 -> +QLTS: "yyyy/MM/dd,hh:mm:ss+zz,<dst>"  (AT Commands Manual 6.8)
    if (modem.sendAtWaitOk("AT+QLTS=2", buffer, 5000)) {
      int q = buffer.indexOf("+QLTS: \"");
      if (q >= 0) {
        int close = buffer.indexOf('"', q + 8);
        String ts = (close > q) ? buffer.substring(q + 8, close) : String("");
        // "yyyy/MM/dd,hh:mm:ss+zz" (drop century + trailing ",<dst>")
        if (ts.length() >= 21 && ts.charAt(4) == '/') {
          String cclk = ts.substring(2);            // "yy/MM/dd,hh:mm:ss+zz"
          int comma = cclk.indexOf(',', 9);         // strip ",<dst>" if present
          if (comma >= 0) cclk = cclk.substring(0, comma);
          logInfo("[HttpsClient] Network time from AT+QLTS: " + ts + " -> AT+CCLK=\"" + cclk + "\"");
          modem.sendAtWaitOk("AT+CCLK=\"" + cclk + "\"", buffer, 5000);
          if (readCclkValid()) return true;
        }
      }
    }
    delay(2000);
  }
  return readCclkValid();
}

// ---- state-machine steps ----------------------------------------------

bool QuectelHttpsClient::stepInitializeModem() {
  setState(HttpsState::InitializeModem);
  String buffer;
  if (!modem.sendAtWaitOk("AT", buffer, 2000)) {
    fail(HttpsState::InitializeModem, "Modem not responding to AT.");
    return false;
  }
  return true;
}

bool QuectelHttpsClient::stepActivatePdp() {
  setState(HttpsState::ActivatePdp);
  if (!modem.activatePdp(pdpContextId, 30000)) {
    fail(HttpsState::ActivatePdp, "PDP context " + String(pdpContextId) + " activation failed.");
    return false;
  }
  return true;
}

bool QuectelHttpsClient::stepSynchronizeTime() {
  setState(HttpsState::SynchronizeTime);
  if (!requiresVerification(mode)) {
    logInfo("[HttpsClient] NoVerification mode -- skipping modem-time validation.");
    return true;
  }
  if (readCclkValid()) return true;

  logInfo("[HttpsClient] Modem clock not valid yet -- attempting network time sync (CTZU + AT+QLTS).");
  if (syncModemTimeFromNetwork()) return true;

  fail(HttpsState::SynchronizeTime,
       "Modem clock (AT+CCLK?) is not set/plausible and network time sync (AT+QLTS) returned "
       "nothing. Certificate expiry/validity checks (ignorelocaltime=0) require a valid modem "
       "time; the network is not providing NITZ. Set AT+CCLK manually or use a SIM/network that "
       "delivers time before ServerVerification/MutualTLS.");
  return false;
}

// (Re)uploads one cert file to UFS unless this exact PEM content was already
// uploaded to `filename` earlier in this same boot. A file left on UFS by a
// previous session (uploadedPemHash[slot] == 0) is always deleted and
// rewritten -- its byte size matching is NOT accepted as proof it is current
// (the retired MQTT client.key and the current client key are both 1704
// bytes).
bool QuectelHttpsClient::ensureCertOnUfs(int slot, const String& filename, const char* pem) {
  const uint32_t h = fnv1a(pem);
  if (uploadedPemHash[slot] == h && h != 0) {
    logInfo("[HttpsClient] UFS:" + filename + " already holds this exact content (uploaded this boot) -- skipping.");
    return true;
  }
  setState(HttpsState::UploadCertificates);
  ufsDeleteFile(filename);
  if (!ufsUploadFile(filename, pem)) return false;
  uploadedPemHash[slot] = h;
  // The file behind this SSL context's cacert/clientcert/clientkey path just
  // changed. Re-uploading to the same UFS name does NOT make the modem
  // re-read it -- the parsed cert is cached in the SSL context from the last
  // AT+QSSLCFG="cacert"/"clientcert"/"clientkey". Force stepConfigureSslContext
  // to re-issue those so the new bytes actually take effect (CA rotation, or
  // the negative "corrupted CA" path -- otherwise a stale good CA silently
  // stays in force).
  for (int i = 0; i < 3; i++) sslContextConfigured[i] = false;
  return true;
}

bool QuectelHttpsClient::stepCheckAndUploadCertificates() {
  setState(HttpsState::CheckCertificates);
  if (!requiresVerification(mode)) {
    logInfo("[HttpsClient] NoVerification mode -- no certificates needed.");
    return true;
  }
  if (!certsDirty && certsUploadedOk) {
    logInfo("[HttpsClient] Certificates already uploaded this boot for the active set -- skipping.");
    return true;
  }

  if (!caCertPem || strlen(caCertPem) == 0) {
    fail(HttpsState::CheckCertificates, "No CA certificate configured (call setCaCert()).");
    return false;
  }
  if (requiresClientCert(mode)) {
    if (!clientCertPem || strlen(clientCertPem) == 0) {
      fail(HttpsState::CheckCertificates, "MutualTLS requires a client certificate (call setClientCert()).");
      return false;
    }
    if (!clientKeyPem || strlen(clientKeyPem) == 0) {
      fail(HttpsState::CheckCertificates, "MutualTLS requires a client private key (call setClientKey()).");
      return false;
    }
  }

  ufsLogListing();

  if (!ensureCertOnUfs(0, caCertFile, caCertPem)) return false;
  if (requiresClientCert(mode)) {
    if (!ensureCertOnUfs(1, clientCertFile, clientCertPem)) return false;
    if (!ensureCertOnUfs(2, clientKeyFile, clientKeyPem)) return false;
  }

  certsUploadedOk = true;
  certsDirty = false;
  return true;
}

bool QuectelHttpsClient::stepConfigureSslContext() {
  setState(HttpsState::ConfigureSslContext);
  const uint8_t ctx = sslCtxForMode(mode);
  const int ord = modeOrdinal(mode);
  if (sslContextConfigured[ord]) {
    logInfo("[HttpsClient] SSL context " + String(ctx) + " (" + toString(mode) + ") already configured this boot.");
    return true;
  }

  String buffer;
  auto run = [&](const String& cmd) -> bool {
    if (!modem.sendAtWaitOk(cmd, buffer, kAtTimeoutMs)) {
      fail(HttpsState::ConfigureSslContext, "Command failed: " + cmd);
      return false;
    }
    delay(30);
    return true;
  };

  // sslversion 3 = TLS 1.2 (SSL Application Note value table). Pinned rather
  // than 4/"All": this is an LTE Cat-1 module whose TLS 1.3 verify/client-
  // auth path is unreliable, and all three test endpoints accept TLS 1.2
  // (confirmed from a workstation with curl). ciphersuite 0XFFFF = "support
  // all", so the server still picks a modern AEAD suite
  // (ECDHE-RSA-AES128-GCM-SHA256 was negotiated on the no-verify port).
  if (!run("AT+QSSLCFG=\"sslversion\"," + String(ctx) + ",3")) return false;
  if (!run("AT+QSSLCFG=\"ciphersuite\"," + String(ctx) + ",0XFFFF")) return false;
  // SNI MUST stay enabled. On this EG800Z-CN firmware, disabling SNI
  // (AT+QSSLCFG="sni",<ctx>,0) makes every verification-enabled handshake
  // fail with a bare "+QHTTPGET: 701" -- even to a bare-IP host, and even
  // though RFC 6066 says SNI should not carry an IP literal. Proven on
  // hardware: identical request to 185.2.101.222:3007 fails with sni=0 and
  // returns HTTP 200 with sni=1. seclevel-0 (no verification) is the only
  // mode that tolerates sni=0. So: always 1.
  if (!run("AT+QSSLCFG=\"sni\"," + String(ctx) + ",1")) return false;

  switch (mode) {
    case HttpsSecurityMode::NoVerification:
      if (!run("AT+QSSLCFG=\"seclevel\"," + String(ctx) + ",0")) return false;
      if (!run("AT+QSSLCFG=\"ignorelocaltime\"," + String(ctx) + ",1")) return false;
      break;
    case HttpsSecurityMode::ServerVerification:
      if (!run("AT+QSSLCFG=\"cacert\"," + String(ctx) + ",\"UFS:" + caCertFile + "\"")) return false;
      if (!run("AT+QSSLCFG=\"seclevel\"," + String(ctx) + ",1")) return false;
      if (!run("AT+QSSLCFG=\"ignorelocaltime\"," + String(ctx) + ",0")) return false;
      break;
    case HttpsSecurityMode::MutualTLS:
      if (!run("AT+QSSLCFG=\"cacert\"," + String(ctx) + ",\"UFS:" + caCertFile + "\"")) return false;
      if (!run("AT+QSSLCFG=\"clientcert\"," + String(ctx) + ",\"UFS:" + clientCertFile + "\"")) return false;
      if (!run("AT+QSSLCFG=\"clientkey\"," + String(ctx) + ",\"UFS:" + clientKeyFile + "\"")) return false;
      if (!run("AT+QSSLCFG=\"seclevel\"," + String(ctx) + ",2")) return false;
      if (!run("AT+QSSLCFG=\"ignorelocaltime\"," + String(ctx) + ",0")) return false;
      break;
  }

  sslContextConfigured[ord] = true;
  logInfo("[HttpsClient] SSL context " + String(ctx) + " configured for " + toString(mode) + ".");

  // Read the context back so the log shows exactly what the modem stored
  // (paths, seclevel, version) -- invaluable when a verify-enabled handshake
  // returns only a generic "+QHTTPGET: 701".
  if (modem.isLogEnabled()) {
    for (const char* k : {"sslversion", "ciphersuite", "seclevel", "ignorelocaltime",
                          "cacert", "clientcert", "clientkey", "sni"}) {
      modem.sendAtWaitOk(String("AT+QSSLCFG=\"") + k + "\"," + String(ctx), buffer, 3000);
    }
  }
  return true;
}

bool QuectelHttpsClient::stepConfigureHttpBasics() {
  setState(HttpsState::ConfigureHttps);
  const uint8_t ctx = sslCtxForMode(mode);
  String buffer;
  const String cmds[] = {
    "AT+QHTTPCFG=\"contextid\"," + String(pdpContextId),
    "AT+QHTTPCFG=\"sslctxid\"," + String(ctx),
    "AT+QHTTPCFG=\"requestheader\",0", // required by the existing QHTTPGETEX OTA range-request path
    "AT+QHTTPCFG=\"responseheader\",0",
  };
  for (const String& cmd : cmds) {
    if (!modem.sendAtWaitOk(cmd, buffer, kAtTimeoutMs)) {
      fail(HttpsState::ConfigureHttps, "Command failed: " + cmd);
      return false;
    }
    delay(30);
  }
  // A URL cached under a different sslctxid belongs to the wrong session.
  modem.invalidateUrlCache();
  logInfo("[HttpsClient] HTTPS configured: contextid=" + String(pdpContextId) + " sslctxid=" + String(ctx));
  return true;
}

bool QuectelHttpsClient::configure() {
  setState(HttpsState::SelectSecurityMode);
  logInfo("[HttpsClient] configure() mode=" + String(toString(mode)) + " sslctxid=" + String(sslCtxForMode(mode)));

  if (!stepInitializeModem()) return false;
  if (!stepActivatePdp()) return false;
  if (!stepSynchronizeTime()) return false;
  if (!stepCheckAndUploadCertificates()) return false;
  if (!stepConfigureSslContext()) return false;
  if (!stepConfigureHttpBasics()) return false;

  setState(HttpsState::Completed);
  return true;
}

// ---- requests -----------------------------------------------------------

bool QuectelHttpsClient::get(const String& url, String& body, int& httpCode, uint32_t timeoutMs) {
  setState(HttpsState::SetUrl);
  logInfo("[HttpsClient] GET " + url + " (mode=" + toString(mode) + " sslctxid=" + String(sslCtxForMode(mode)) + ")");

  bool ok = false;
  for (uint8_t attempt = 1; attempt <= maxRetries + 1; attempt++) {
    setState(HttpsState::SendRequest);
    ok = modem.httpsGet(url, body, httpCode, timeoutMs);
    if (ok) break;

    setState(HttpsState::Failed);
    if (attempt > maxRetries) break;
    // Datasheet remediation (HTTP(S) Application Note §4.5, "Sending
    // GET/POST Requests Failure"): deactivate and reactivate the PDP
    // context, then resend the request.
    logInfo("[HttpsClient] GET failed (attempt " + String(attempt) + "/" + String(maxRetries + 1) +
            "); bouncing PDP context " + String(pdpContextId) + " per datasheet §4.5 and retrying.");
    modem.bouncePdp(pdpContextId);
  }

  setState(ok ? HttpsState::ValidateResponse : HttpsState::Failed);
  if (!ok) {
    logInfo("[HttpsClient] AT+QIGETERROR after failed GET: " + modem.lastIpError());
    fail(HttpsState::WaitForHttpResult, "GET failed. http=" + String(httpCode) + " url=" + url);
    return false;
  }
  logInfo("[HttpsClient] GET OK http=" + String(httpCode) + " bytes=" + String(body.length()));
  setState(HttpsState::Completed);
  return true;
}

bool QuectelHttpsClient::post(const String& url, const String& payload, String& body, int& httpCode,
                               const String& contentType, uint32_t timeoutMs) {
  setState(HttpsState::SetUrl);
  logInfo("[HttpsClient] POST " + url + " (mode=" + toString(mode) + " sslctxid=" + String(sslCtxForMode(mode)) +
          ", " + String(payload.length()) + " bytes)");

  bool ok = false;
  for (uint8_t attempt = 1; attempt <= maxRetries + 1; attempt++) {
    setState(HttpsState::SendRequest);
    ok = modem.httpsPost(url, payload, contentType, body, httpCode, timeoutMs);
    if (ok) break;

    setState(HttpsState::Failed);
    if (attempt > maxRetries) break;
    // Same datasheet-documented remediation as get() -- see §4.5 there.
    logInfo("[HttpsClient] POST failed (attempt " + String(attempt) + "/" + String(maxRetries + 1) +
            "); bouncing PDP context " + String(pdpContextId) + " per datasheet §4.5 and retrying.");
    modem.bouncePdp(pdpContextId);
  }

  setState(ok ? HttpsState::ValidateResponse : HttpsState::Failed);
  if (!ok) {
    fail(HttpsState::WaitForHttpResult, "POST failed. http=" + String(httpCode) + " url=" + url);
    return false;
  }
  logInfo("[HttpsClient] POST OK http=" + String(httpCode) + " bytes=" + String(body.length()));
  setState(HttpsState::Completed);
  return true;
}

bool QuectelHttpsClient::getRange(const String& url, uint32_t offset, uint32_t length,
                                   QuectelModem::ChunkDataCallback onData, void* userData,
                                   uint32_t timeoutMs) {
  setState(HttpsState::SendRequest);
  logInfo("[HttpsClient] GET-RANGE " + url + " offset=" + String(offset) + " length=" + String(length) +
          " (mode=" + toString(mode) + " sslctxid=" + String(sslCtxForMode(mode)) + ")");
  const bool ok = modem.httpsGetRange(url, offset, length, onData, userData, timeoutMs);
  setState(ok ? HttpsState::Completed : HttpsState::Failed);
  if (!ok) fail(HttpsState::ReadResponse, "GET-RANGE failed at offset=" + String(offset));
  return ok;
}

void QuectelHttpsClient::stop() {
  setState(HttpsState::StopHttps);
  modem.stop();
}

} // namespace QuectelHttpsNS
