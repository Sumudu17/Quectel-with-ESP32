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

uint8_t QuectelHttpsClient::sslCtxForMode(HttpsSecurityMode m) const {
  switch (m) {
    case HttpsSecurityMode::NoVerification: return 0;
    case HttpsSecurityMode::ServerVerification: return 1;
    case HttpsSecurityMode::MutualTLS: return 2;
  }
  return 0;
}

// ---- UFS certificate management -------------------------------------

bool QuectelHttpsClient::ufsFileMatches(const String& filename, const char* expectedContent) {
  const size_t expectedLen = expectedContent ? strlen(expectedContent) : 0;
  String buffer;
  if (!modem.sendAtWaitOk("AT+QFLST=\"UFS:*\"", buffer, kAtTimeoutMs)) {
    logInfo("[HttpsClient] AT+QFLST failed; assuming " + filename + " is not present.");
    return false;
  }
  // Lines look like: +QFLST: "UFS:ca.pem",1234 -- the listing always
  // prefixes the storage id, unlike the "UFS:ca.pem" form used when
  // referencing the file in AT+QFDEL/AT+QFUPL/AT+QSSLCFG.
  String needle = "\"UFS:" + filename + "\",";
  int idx = buffer.indexOf(needle);
  if (idx < 0) return false;
  int start = idx + needle.length();
  int end = start;
  while (end < (int)buffer.length() && isDigit(buffer.charAt(end))) end++;
  long sizeOnDevice = buffer.substring(start, end).toInt();
  const bool matches = (sizeOnDevice == (long)expectedLen);
  logInfo("[HttpsClient] UFS:" + filename + " -- on device=" + String(sizeOnDevice) +
          " bytes, expected=" + String((unsigned)expectedLen) +
          " bytes -> " + (matches ? "match, skipping upload" : "mismatch/missing, will (re)upload"));
  return matches;
}

bool QuectelHttpsClient::ufsDeleteFile(const String& filename) {
  String buffer;
  // Only called when replacement is actually necessary (checked by the
  // caller via ufsFileMatches() first) -- never unconditionally.
  logInfo("[HttpsClient] Deleting stale UFS:" + filename);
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

bool QuectelHttpsClient::readCclkValid() {
  String buffer;
  if (!modem.sendAtWaitOk("AT+CCLK?", buffer, 5000)) return false;
  // "+CCLK: "26/08/28,12:00:00+00"" -- treat any year >= 24 (2024) as plausible.
  int idx = buffer.indexOf("+CCLK: \"");
  if (idx < 0) return false;
  int yy = buffer.substring(idx + 8, idx + 10).toInt();
  const bool valid = (yy >= 24);
  logInfo(String("[HttpsClient] AT+CCLK? -> ") + (valid ? "time looks valid" : "time looks INVALID/unset") +
          " (raw: " + buffer.substring(idx, idx + 30) + ")");
  return valid;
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
  if (!readCclkValid()) {
    fail(HttpsState::SynchronizeTime,
         "Modem clock (AT+CCLK?) is not set/plausible. Certificate expiry/validity checks "
         "(ignorelocaltime=0) require a valid modem time; sync it via the network (CTZU) "
         "or AT+CCLK before using ServerVerification/MutualTLS.");
    return false;
  }
  return true;
}

bool QuectelHttpsClient::stepCheckAndUploadCertificates() {
  setState(HttpsState::CheckCertificates);
  if (!requiresVerification(mode)) {
    logInfo("[HttpsClient] NoVerification mode -- no certificates needed.");
    return true;
  }
  if (!certsDirty && certsUploadedOk) {
    logInfo("[HttpsClient] Certificates already verified present this boot -- skipping UFS check.");
    return true;
  }

  if (!caCertPem || strlen(caCertPem) == 0) {
    fail(HttpsState::CheckCertificates, "No CA certificate configured (call setCaCert()).");
    return false;
  }

  bool needCa = !ufsFileMatches("ca.pem", caCertPem);
  bool needCrt = false, needKey = false;
  if (requiresClientCert(mode)) {
    if (!clientCertPem || strlen(clientCertPem) == 0) {
      fail(HttpsState::CheckCertificates, "MutualTLS requires a client certificate (call setClientCert()).");
      return false;
    }
    if (!clientKeyPem || strlen(clientKeyPem) == 0) {
      fail(HttpsState::CheckCertificates, "MutualTLS requires a client private key (call setClientKey()).");
      return false;
    }
    needCrt = !ufsFileMatches("client.crt", clientCertPem);
    needKey = !ufsFileMatches("client.key", clientKeyPem);
  }

  if (!needCa && !needCrt && !needKey) {
    logInfo("[HttpsClient] All required certificates already present and matching on UFS.");
    certsUploadedOk = true;
    certsDirty = false;
    return true;
  }

  setState(HttpsState::UploadCertificates);
  if (needCa) {
    ufsDeleteFile("ca.pem");
    if (!ufsUploadFile("ca.pem", caCertPem)) return false;
  }
  if (needCrt) {
    ufsDeleteFile("client.crt");
    if (!ufsUploadFile("client.crt", clientCertPem)) return false;
  }
  if (needKey) {
    ufsDeleteFile("client.key");
    if (!ufsUploadFile("client.key", clientKeyPem)) return false;
  }

  certsUploadedOk = true;
  certsDirty = false;
  return true;
}

bool QuectelHttpsClient::stepConfigureSslContext() {
  setState(HttpsState::ConfigureSslContext);
  const uint8_t ctx = sslCtxForMode(mode);
  if (sslContextConfigured[ctx]) {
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

  if (!run("AT+QSSLCFG=\"sslversion\"," + String(ctx) + ",3")) return false; // TLS 1.2
  if (!run("AT+QSSLCFG=\"ciphersuite\"," + String(ctx) + ",0xFFFF")) return false;
  if (!run("AT+QSSLCFG=\"sni\"," + String(ctx) + ",1")) return false;

  switch (mode) {
    case HttpsSecurityMode::NoVerification:
      if (!run("AT+QSSLCFG=\"seclevel\"," + String(ctx) + ",0")) return false;
      if (!run("AT+QSSLCFG=\"ignorelocaltime\"," + String(ctx) + ",1")) return false;
      break;
    case HttpsSecurityMode::ServerVerification:
      if (!run("AT+QSSLCFG=\"cacert\"," + String(ctx) + ",\"UFS:ca.pem\"")) return false;
      if (!run("AT+QSSLCFG=\"seclevel\"," + String(ctx) + ",1")) return false;
      if (!run("AT+QSSLCFG=\"ignorelocaltime\"," + String(ctx) + ",0")) return false;
      break;
    case HttpsSecurityMode::MutualTLS:
      if (!run("AT+QSSLCFG=\"cacert\"," + String(ctx) + ",\"UFS:ca.pem\"")) return false;
      if (!run("AT+QSSLCFG=\"clientcert\"," + String(ctx) + ",\"UFS:client.crt\"")) return false;
      if (!run("AT+QSSLCFG=\"clientkey\"," + String(ctx) + ",\"UFS:client.key\"")) return false;
      if (!run("AT+QSSLCFG=\"seclevel\"," + String(ctx) + ",2")) return false;
      if (!run("AT+QSSLCFG=\"ignorelocaltime\"," + String(ctx) + ",0")) return false;
      break;
  }

  sslContextConfigured[ctx] = true;
  logInfo("[HttpsClient] SSL context " + String(ctx) + " configured for " + toString(mode) + ".");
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
