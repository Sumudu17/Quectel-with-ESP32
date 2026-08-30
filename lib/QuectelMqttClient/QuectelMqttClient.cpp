#include "QuectelMqttClient.h"

namespace QuectelMqttNS {

namespace {
constexpr uint32_t kAtTimeoutMs     = 10000;
constexpr uint32_t kUploadTimeoutMs = 20000;
constexpr uint32_t kOpenTimeoutMs   = 45000;  // AT+QMTOPEN URC, "determined by network"
constexpr uint32_t kConnTimeoutMs   = 20000;  // AT+QMTCONN URC
constexpr uint32_t kSubTimeoutMs    = 20000;
constexpr uint32_t kPubTimeoutMs    = 20000;

uint16_t sumChecksum(const char* data, size_t len) {
  uint32_t sum = 0;
  for (size_t i = 0; i < len; i++) sum += (uint8_t)data[i];
  return (uint16_t)(sum & 0xFFFF);
}

// Two-digit build year from __DATE__ ("Mmm dd yyyy"), used as the plausibility
// floor for AT+CCLK? in verification modes -- same rationale as
// QuectelHttpsClient (a clock earlier than the build year cannot validate the
// embedded certs).
int buildYearTwoDigit() {
  const char* d = __DATE__;
  int y = atoi(d + 7);
  return y % 100;
}
} // namespace

const char* toString(MqttSecurityMode mode) {
  switch (mode) {
    case MqttSecurityMode::PlainTcp:        return "PlainTcp";
    case MqttSecurityMode::TlsNoVerify:     return "TlsNoVerify";
    case MqttSecurityMode::TlsServerVerify: return "TlsServerVerify";
    case MqttSecurityMode::TlsMutual:       return "TlsMutual";
  }
  return "Unknown";
}

const char* toString(MqttState state) {
  switch (state) {
    case MqttState::InitializeModem:     return "InitializeModem";
    case MqttState::ActivatePdp:         return "ActivatePdp";
    case MqttState::SynchronizeTime:     return "SynchronizeTime";
    case MqttState::CheckCertificates:   return "CheckCertificates";
    case MqttState::UploadCertificates:  return "UploadCertificates";
    case MqttState::ConfigureSslContext: return "ConfigureSslContext";
    case MqttState::ConfigureMqtt:       return "ConfigureMqtt";
    case MqttState::OpenNetwork:         return "OpenNetwork";
    case MqttState::ConnectBroker:       return "ConnectBroker";
    case MqttState::Subscribe:           return "Subscribe";
    case MqttState::Publish:             return "Publish";
    case MqttState::Idle:                return "Idle";
    case MqttState::Disconnected:        return "Disconnected";
    case MqttState::Failed:              return "Failed";
  }
  return "Unknown";
}

QuectelMqttClient::QuectelMqttClient(QuectelModem& modemRef, uint8_t clientIdxArg,
                                     uint8_t pdpContextIdArg)
  : modem(modemRef), clientIdx(clientIdxArg), pdpContextId(pdpContextIdArg) {}

void QuectelMqttClient::setState(MqttState s) {
  if (state != s) {
    state = s;
    logInfo(String("[MqttClient] state=") + toString(s));
    if (stateCb) stateCb(s, stateCbUser);
  }
}

void QuectelMqttClient::logInfo(const String& s) {
  if (modem.isLogEnabled()) Serial.println(s);
}

void QuectelMqttClient::fail(MqttState atState, const String& message) {
  lastErrorMsg = message;
  setState(MqttState::Failed);
  Serial.println("[MqttClient][ERROR] (" + String(toString(atState)) + ") " + message);
}

void QuectelMqttClient::setSecurityMode(MqttSecurityMode m) {
  if (mode != m) {
    certsDirty = true;
    sslContextConfigured = false;
    mqttConfigured = false;
  }
  mode = m;
}

uint32_t QuectelMqttClient::fnv1a(const char* s) {
  uint32_t h = 2166136261u;
  if (s) {
    for (; *s; ++s) { h ^= (uint8_t)*s; h *= 16777619u; }
  }
  return h;
}

// ---- UFS certificate management (same shape as QuectelHttpsClient) --------

void QuectelMqttClient::ufsLogListing() {
  String buffer;
  if (modem.sendAtWaitOk("AT+QFLST=\"UFS:*\"", buffer, kAtTimeoutMs)) {
    logInfo("[MqttClient] UFS listing (diagnostic; size alone does not prove a cert is current):");
    if (modem.isLogEnabled()) Serial.println(buffer);
  } else {
    logInfo("[MqttClient] AT+QFLST failed (non-fatal; will (re)upload anyway).");
  }
}

bool QuectelMqttClient::ufsDeleteFile(const String& filename) {
  String buffer;
  logInfo("[MqttClient] Deleting any existing UFS:" + filename);
  modem.sendAtWaitOk("AT+QFDEL=\"UFS:" + filename + "\"", buffer, kAtTimeoutMs);
  return true; // ERROR (file absent) is fine here
}

bool QuectelMqttClient::ufsUploadFile(const String& filename, const char* content) {
  const size_t len = content ? strlen(content) : 0;
  if (len == 0) {
    fail(MqttState::UploadCertificates, filename + " has no content (empty PEM) -- call setCaCert()/setClientCert()/setClientKey() first.");
    return false;
  }

  const String cmd = "AT+QFUPL=\"UFS:" + filename + "\"," + String((unsigned)len) + ",100";
  logInfo("[MqttClient] >> " + cmd + "  (uploading " + String((unsigned)len) + " bytes; content not logged)");
  modem.drainSerial();
  modem.serial.println(cmd);

  String buffer;
  if (!modem.waitForToken(buffer, "CONNECT", kUploadTimeoutMs)) {
    fail(MqttState::UploadCertificates, "Timeout waiting for CONNECT (QFUPL " + filename + ").");
    return false;
  }

  modem.serial.print(content); // exact bytes, no added newline, never re-logged

  buffer = "";
  if (!modem.waitForToken(buffer, "+QFUPL:", kUploadTimeoutMs)) {
    fail(MqttState::UploadCertificates, "No +QFUPL response for " + filename + " (UFS full / incomplete upload?).");
    return false;
  }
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
  long reportedChecksum = (comma >= 0) ? (long)strtol(rest.substring(comma + 1).c_str(), nullptr, 16) : -1;
  uint16_t ourChecksum = sumChecksum(content, len);
  logInfo("[MqttClient] " + filename + " uploaded_size=" + String(uploadedSize) +
          " modem_checksum=" + String(reportedChecksum) +
          " local_checksum=" + String(ourChecksum) +
          " (checksum diagnostic only; size is authoritative)");

  String okBuf;
  if (!modem.waitForToken(okBuf, "OK", kAtTimeoutMs)) {
    fail(MqttState::UploadCertificates, "No OK after +QFUPL for " + filename + ".");
    return false;
  }
  if (uploadedSize != (long)len) {
    fail(MqttState::UploadCertificates, filename + " upload incomplete: uploaded=" +
                                         String(uploadedSize) + " expected=" + String((unsigned)len));
    return false;
  }
  logInfo("[MqttClient] UFS:" + filename + " uploaded OK (" + String((unsigned)len) + " bytes).");
  return true;
}

bool QuectelMqttClient::ensureCertOnUfs(int slot, const String& filename, const char* pem) {
  const uint32_t h = fnv1a(pem);
  if (uploadedPemHash[slot] == h && h != 0) {
    logInfo("[MqttClient] UFS:" + filename + " already holds this exact content (this boot) -- skipping.");
    return true;
  }
  setState(MqttState::UploadCertificates);
  ufsDeleteFile(filename);
  if (!ufsUploadFile(filename, pem)) return false;
  uploadedPemHash[slot] = h;
  // A re-uploaded file needs its AT+QSSLCFG="cacert"/"clientcert"/"clientkey"
  // re-issued for the new bytes to take effect (the parsed cert is cached in
  // the SSL context) -- same EG800Z quirk QuectelHttpsClient documents.
  sslContextConfigured = false;
  return true;
}

// ---- modem-time helpers (verification modes only) ----------------------

bool QuectelMqttClient::readCclkValid() {
  String buffer;
  if (!modem.sendAtWaitOk("AT+CCLK?", buffer, 5000)) return false;
  int idx = buffer.indexOf("+CCLK: \"");
  if (idx < 0) return false;
  int yy = buffer.substring(idx + 8, idx + 10).toInt();
  const int floorYy = buildYearTwoDigit();
  const bool valid = (yy >= floorYy && yy < 90);
  logInfo(String("[MqttClient] AT+CCLK? -> ") + (valid ? "time looks valid" : "time looks INVALID/unset") +
          " (need year >= " + String(floorYy) + ")");
  return valid;
}

bool QuectelMqttClient::syncModemTimeFromNetwork() {
  String buffer;
  modem.sendAtWaitOk("AT+CTZU=1", buffer, 5000); // best-effort NITZ auto-update

  for (uint8_t attempt = 0; attempt < 8; attempt++) {
    if (modem.sendAtWaitOk("AT+QLTS=2", buffer, 5000)) {
      int q = buffer.indexOf("+QLTS: \"");
      if (q >= 0) {
        int close = buffer.indexOf('"', q + 8);
        String ts = (close > q) ? buffer.substring(q + 8, close) : String("");
        if (ts.length() >= 21 && ts.charAt(4) == '/') {
          String cclk = ts.substring(2);                // "yy/MM/dd,hh:mm:ss+zz"
          int comma = cclk.indexOf(',', 9);             // strip trailing ",<dst>"
          if (comma >= 0) cclk = cclk.substring(0, comma);
          logInfo("[MqttClient] Network time from AT+QLTS: " + ts + " -> AT+CCLK=\"" + cclk + "\"");
          modem.sendAtWaitOk("AT+CCLK=\"" + cclk + "\"", buffer, 5000);
          if (readCclkValid()) return true;
        }
      }
    }
    delay(2000);
  }
  return readCclkValid();
}

// ---- state-machine steps --------------------------------------------------

bool QuectelMqttClient::stepInitializeModem() {
  setState(MqttState::InitializeModem);
  String buffer;
  if (!modem.sendAtWaitOk("AT", buffer, 2000)) {
    fail(MqttState::InitializeModem, "Modem not responding to AT.");
    return false;
  }
  return true;
}

bool QuectelMqttClient::stepActivatePdp() {
  setState(MqttState::ActivatePdp);
  if (!modem.activatePdp(pdpContextId, 30000)) {
    fail(MqttState::ActivatePdp, "PDP context " + String(pdpContextId) + " activation failed.");
    return false;
  }
  return true;
}

bool QuectelMqttClient::stepSynchronizeTime() {
  setState(MqttState::SynchronizeTime);
  if (!requiresCaCert()) {
    logInfo("[MqttClient] Mode does not verify the broker -- skipping modem-time validation.");
    return true;
  }
  if (readCclkValid()) return true;
  logInfo("[MqttClient] Modem clock not valid yet -- attempting network time sync (CTZU + AT+QLTS).");
  if (syncModemTimeFromNetwork()) return true;
  fail(MqttState::SynchronizeTime,
       "Modem clock (AT+CCLK?) is not set/plausible and AT+QLTS returned nothing. Broker-certificate "
       "validity checks (ignorelocaltime=0) need a valid modem time; the network is not providing NITZ.");
  return false;
}

bool QuectelMqttClient::stepCheckAndUploadCertificates() {
  setState(MqttState::CheckCertificates);
  if (!usesTls()) {
    logInfo("[MqttClient] PlainTcp -- no certificates needed.");
    return true;
  }
  if (!certsDirty && certsUploadedOk) {
    logInfo("[MqttClient] Certificates already uploaded this boot for the active set -- skipping.");
    return true;
  }

  if (requiresCaCert() && (!caCertPem || strlen(caCertPem) == 0)) {
    fail(MqttState::CheckCertificates, String(toString(mode)) + " needs a CA certificate (call setCaCert()).");
    return false;
  }
  if (requiresClientCert()) {
    if (!clientCertPem || strlen(clientCertPem) == 0) {
      fail(MqttState::CheckCertificates, "TlsMutual needs a client certificate (call setClientCert()).");
      return false;
    }
    if (!clientKeyPem || strlen(clientKeyPem) == 0) {
      fail(MqttState::CheckCertificates, "TlsMutual needs a client private key (call setClientKey()).");
      return false;
    }
  }

  ufsLogListing();

  // Upload whatever PEMs are configured. The broker's 8883 listener has
  // require_certificate=true, so client cert+key are uploaded for
  // TlsNoVerify / TlsServerVerify too when the sketch supplies them.
  if (caCertPem && strlen(caCertPem)) {
    if (!ensureCertOnUfs(0, caCertFile, caCertPem)) return false;
  }
  if (clientCertPem && strlen(clientCertPem)) {
    if (!ensureCertOnUfs(1, clientCertFile, clientCertPem)) return false;
  }
  if (clientKeyPem && strlen(clientKeyPem)) {
    if (!ensureCertOnUfs(2, clientKeyFile, clientKeyPem)) return false;
  }

  certsUploadedOk = true;
  certsDirty = false;
  return true;
}

bool QuectelMqttClient::stepConfigureSslContext() {
  setState(MqttState::ConfigureSslContext);
  if (!usesTls()) return true;
  if (sslContextConfigured) {
    logInfo("[MqttClient] SSL context " + String(sslCtxId) + " already configured this boot.");
    return true;
  }

  String buffer;
  auto run = [&](const String& cmd) -> bool {
    if (!modem.sendAtWaitOk(cmd, buffer, kAtTimeoutMs)) {
      fail(MqttState::ConfigureSslContext, "Command failed: " + cmd);
      return false;
    }
    delay(30);
    return true;
  };

  const String c = String(sslCtxId);
  // sslversion 3 = TLS 1.2, ciphersuite 0XFFFF = "all", sni 1 -- the exact
  // values QuectelHttpsClient proved on EG800Z-CN hardware. SNI must stay 1:
  // on this firmware sni=0 breaks every verification-enabled handshake, even
  // to a bare-IP host.
  if (!run("AT+QSSLCFG=\"sslversion\"," + c + ",3")) return false;
  if (!run("AT+QSSLCFG=\"ciphersuite\"," + c + ",0XFFFF")) return false;
  if (!run("AT+QSSLCFG=\"sni\"," + c + ",1")) return false;

  if (caCertPem && strlen(caCertPem)) {
    if (!run("AT+QSSLCFG=\"cacert\"," + c + ",\"UFS:" + caCertFile + "\"")) return false;
  }
  if (clientCertPem && strlen(clientCertPem)) {
    if (!run("AT+QSSLCFG=\"clientcert\"," + c + ",\"UFS:" + clientCertFile + "\"")) return false;
  }
  if (clientKeyPem && strlen(clientKeyPem)) {
    if (!run("AT+QSSLCFG=\"clientkey\"," + c + ",\"UFS:" + clientKeyFile + "\"")) return false;
  }

  int seclevel = 0;
  int ignoreTime = 1;
  switch (mode) {
    case MqttSecurityMode::TlsNoVerify:     seclevel = 0; ignoreTime = 1; break;
    case MqttSecurityMode::TlsServerVerify: seclevel = 1; ignoreTime = 0; break;
    case MqttSecurityMode::TlsMutual:       seclevel = 2; ignoreTime = 0; break;
    case MqttSecurityMode::PlainTcp:        break; // unreachable (usesTls() guard)
  }
  if (!run("AT+QSSLCFG=\"seclevel\"," + c + "," + String(seclevel))) return false;
  if (!run("AT+QSSLCFG=\"ignorelocaltime\"," + c + "," + String(ignoreTime))) return false;

  sslContextConfigured = true;
  logInfo("[MqttClient] SSL context " + c + " configured for " + toString(mode) +
          " (seclevel=" + String(seclevel) + ").");

  if (modem.isLogEnabled()) {
    for (const char* k : {"sslversion", "ciphersuite", "seclevel", "ignorelocaltime",
                          "cacert", "clientcert", "clientkey", "sni"}) {
      modem.sendAtWaitOk(String("AT+QSSLCFG=\"") + k + "\"," + c, buffer, 3000);
    }
  }
  return true;
}

bool QuectelMqttClient::stepConfigureMqtt() {
  setState(MqttState::ConfigureMqtt);
  String buffer;
  auto run = [&](const String& cmd) -> bool {
    if (!modem.sendAtWaitOk(cmd, buffer, kAtTimeoutMs)) {
      fail(MqttState::ConfigureMqtt, "Command failed: " + cmd);
      return false;
    }
    delay(30);
    return true;
  };

  const String i = String(clientIdx);
  if (!run("AT+QMTCFG=\"pdpcid\"," + i + "," + String(pdpContextId))) return false;
  if (usesTls()) {
    if (!run("AT+QMTCFG=\"ssl\"," + i + ",1," + String(sslCtxId))) return false;
  } else {
    if (!run("AT+QMTCFG=\"ssl\"," + i + ",0")) return false;
  }
  if (!run("AT+QMTCFG=\"version\"," + i + ",4")) return false;                 // MQTT 3.1.1
  if (!run("AT+QMTCFG=\"keepalive\"," + i + "," + String(keepAliveSec))) return false;
  if (!run("AT+QMTCFG=\"session\"," + i + "," + String(cleanSession ? 1 : 0))) return false;
  // recv/mode: message contained in URC (0), length included (1) -- loop()
  // parses the +QMTRECV URC directly instead of doing a follow-up AT+QMTRECV.
  if (!run("AT+QMTCFG=\"recv/mode\"," + i + ",0,1")) return false;

  mqttConfigured = true;
  logInfo("[MqttClient] MQTT configured: client=" + i + " pdpcid=" + String(pdpContextId) +
          (usesTls() ? (" ssl=1 ctx=" + String(sslCtxId)) : String(" ssl=0")));
  return true;
}

bool QuectelMqttClient::configure() {
  logInfo("[MqttClient] configure() mode=" + String(toString(mode)) +
          (usesTls() ? (" sslctxid=" + String(sslCtxId)) : String()));
  if (!stepInitializeModem()) return false;
  if (!stepActivatePdp()) return false;
  if (!stepSynchronizeTime()) return false;
  if (!stepCheckAndUploadCertificates()) return false;
  if (!stepConfigureSslContext()) return false;
  if (!stepConfigureMqtt()) return false;
  setState(MqttState::Idle);
  return true;
}

// ---- URC helper ---------------------------------------------------------

// Sends `cmd`, then waits for a line beginning with `urcPrefix`, returning the
// remainder of that line (trimmed) in `outLine`. Fails fast on a bare ERROR.
bool QuectelMqttClient::waitQmtUrc(const char* urcPrefix, String& outLine, uint32_t timeoutMs) {
  String scan;
  const size_t plen = strlen(urcPrefix);
  size_t matched = 0;
  const unsigned long start = millis();
  bool sawCr = false;
  (void)sawCr;

  while (millis() - start < timeoutMs) {
    if (!modem.serial.available()) { delay(2); yield(); continue; }
    char ch = (char)modem.serial.read();
    if (modem.isLogEnabled()) Serial.print(ch);
    scan += ch;
    if (scan.length() > 1024) scan.remove(0, scan.length() - 512);

    // Fail fast on a standalone ERROR (not the tail of some URC token).
    if (scan.endsWith("ERROR\r") || scan.endsWith("ERROR\n")) return false;

    if (ch == urcPrefix[matched]) {
      matched++;
      if (matched == plen) {
        // Collect the rest of the line.
        outLine = "";
        unsigned long ls = millis();
        while (millis() - ls < 3000) {
          if (modem.serial.available()) {
            char c = (char)modem.serial.read();
            if (modem.isLogEnabled()) Serial.print(c);
            if (c == '\r' || c == '\n') { if (outLine.length()) break; else continue; }
            outLine += c;
          } else {
            delay(2);
          }
        }
        outLine.trim();
        return true;
      }
    } else {
      matched = (ch == urcPrefix[0]) ? 1 : 0;
    }
  }
  return false;
}

// ---- connect / subscribe / publish ------------------------------------

bool QuectelMqttClient::sendQmtOpen() {
  setState(MqttState::OpenNetwork);
  const String i = String(clientIdx);

  // If a stale network is still open for this client id, QMTOPEN reports
  // result 2 ("MQTT identifier is occupied"). Close and retry once.
  for (uint8_t attempt = 0; attempt < 2; attempt++) {
    String buffer;
    const String cmd = "AT+QMTOPEN=" + i + ",\"" + brokerHost + "\"," + String(brokerPort);
    logInfo("[MqttClient] >> " + cmd);
    modem.drainSerial();
    modem.serial.println(cmd);

    String line;
    if (!waitQmtUrc("+QMTOPEN:", line, kOpenTimeoutMs)) {
      fail(MqttState::OpenNetwork, "No +QMTOPEN URC (or ERROR) for " + brokerHost + ":" + String(brokerPort));
      return false;
    }
    // "<client_idx>,<result>"
    int comma = line.indexOf(',');
    int result = (comma >= 0) ? line.substring(comma + 1).toInt() : -99;
    logInfo("[MqttClient] +QMTOPEN result=" + String(result));
    if (result == 0) return true;
    if (result == 2 && attempt == 0) {
      logInfo("[MqttClient] client id occupied -- AT+QMTCLOSE and retrying QMTOPEN.");
      String b;
      modem.sendAtWaitOk("AT+QMTCLOSE=" + i, b, 10000);
      delay(500);
      continue;
    }
    fail(MqttState::OpenNetwork, "AT+QMTOPEN failed, result=" + String(result) +
         " (0=ok 1=badparam 2=idbusy 3=pdpfail 4=dnsfail 5=neterr -1=open failed)");
    return false;
  }
  return false;
}

bool QuectelMqttClient::sendQmtConn() {
  setState(MqttState::ConnectBroker);
  lastConnAck = -1;
  const String i = String(clientIdx);

  String cmd = "AT+QMTCONN=" + i + ",\"" + clientId + "\"";
  if (mode == MqttSecurityMode::PlainTcp && username.length()) {
    cmd += ",\"" + username + "\",\"" + password + "\"";
  }
  logInfo("[MqttClient] >> AT+QMTCONN=" + i + ",\"" + clientId + "\"" +
          ((mode == MqttSecurityMode::PlainTcp && username.length()) ? ",\"<user>\",\"<pass>\"" : ""));
  modem.drainSerial();
  modem.serial.println(cmd);

  String line;
  if (!waitQmtUrc("+QMTCONN:", line, kConnTimeoutMs)) {
    fail(MqttState::ConnectBroker, "No +QMTCONN URC (or ERROR).");
    return false;
  }
  // "<client_idx>,<result>[,<ret_code>]"
  int c1 = line.indexOf(',');
  int c2 = (c1 >= 0) ? line.indexOf(',', c1 + 1) : -1;
  int result = (c1 >= 0) ? line.substring(c1 + 1, (c2 >= 0 ? c2 : line.length())).toInt() : -99;
  lastConnAck = (c2 >= 0) ? line.substring(c2 + 1).toInt() : -1;
  logInfo("[MqttClient] +QMTCONN result=" + String(result) + " ret_code=" + String(lastConnAck));

  if (result == 0 && lastConnAck == 0) {
    connected = true;
    setState(MqttState::Idle);
    return true;
  }
  fail(MqttState::ConnectBroker, "AT+QMTCONN rejected: result=" + String(result) +
       " ret_code=" + String(lastConnAck) +
       " (ret_code 1=bad protover 2=id rejected 3=server unavail 4=bad user/pass 5=not authorized)");
  return false;
}

bool QuectelMqttClient::connect() {
  if (!mqttConfigured) {
    fail(MqttState::ConnectBroker, "connect() called before a successful configure().");
    return false;
  }
  if (brokerHost.length() == 0) {
    fail(MqttState::ConnectBroker, "No broker set -- call setBroker(host, port).");
    return false;
  }
  if (!sendQmtOpen()) return false;
  if (!sendQmtConn()) return false;
  logInfo("[MqttClient] Connected to " + brokerHost + ":" + String(brokerPort) +
          " as \"" + clientId + "\" (" + toString(mode) + ").");
  return true;
}

bool QuectelMqttClient::subscribe(const String& topic, uint8_t qos) {
  if (!connected) { fail(MqttState::Subscribe, "subscribe() while not connected."); return false; }
  setState(MqttState::Subscribe);
  uint16_t mid = nextMsgId++;
  if (nextMsgId == 0) nextMsgId = 1;

  const String cmd = "AT+QMTSUB=" + String(clientIdx) + "," + String(mid) + ",\"" + topic + "\"," + String(qos);
  logInfo("[MqttClient] >> " + cmd);
  modem.drainSerial();
  modem.serial.println(cmd);

  String line;
  if (!waitQmtUrc("+QMTSUB:", line, kSubTimeoutMs)) {
    fail(MqttState::Subscribe, "No +QMTSUB URC (or ERROR) for topic " + topic);
    return false;
  }
  // "<client_idx>,<msgid>,<result>[,<value>]"
  int c1 = line.indexOf(',');
  int c2 = (c1 >= 0) ? line.indexOf(',', c1 + 1) : -1;
  int c3 = (c2 >= 0) ? line.indexOf(',', c2 + 1) : -1;
  int result = (c2 >= 0) ? line.substring(c2 + 1, (c3 >= 0 ? c3 : line.length())).toInt() : -99;
  int value  = (c3 >= 0) ? line.substring(c3 + 1).toInt() : -1;
  logInfo("[MqttClient] +QMTSUB result=" + String(result) + " grantedQoS/value=" + String(value));
  if (result == 0 && value != 128) {
    setState(MqttState::Idle);
    logInfo("[MqttClient] Subscribed to \"" + topic + "\" (granted QoS " + String(value) + ").");
    return true;
  }
  fail(MqttState::Subscribe, "AT+QMTSUB failed for " + topic + ": result=" + String(result) +
       " value=" + String(value) + " (result 1=retransmit 2=send failed; value 128=broker refused)");
  return false;
}

bool QuectelMqttClient::unsubscribe(const String& topic) {
  if (!connected) { fail(MqttState::Subscribe, "unsubscribe() while not connected."); return false; }
  uint16_t mid = nextMsgId++;
  if (nextMsgId == 0) nextMsgId = 1;
  const String cmd = "AT+QMTUNS=" + String(clientIdx) + "," + String(mid) + ",\"" + topic + "\"";
  logInfo("[MqttClient] >> " + cmd);
  modem.drainSerial();
  modem.serial.println(cmd);
  String line;
  if (!waitQmtUrc("+QMTUNS:", line, kSubTimeoutMs)) {
    fail(MqttState::Subscribe, "No +QMTUNS URC (or ERROR) for topic " + topic);
    return false;
  }
  int c2 = line.indexOf(',', line.indexOf(',') + 1);
  int result = (c2 >= 0) ? line.substring(c2 + 1).toInt() : -99;
  logInfo("[MqttClient] +QMTUNS result=" + String(result));
  return result == 0;
}

bool QuectelMqttClient::publish(const String& topic, const String& payload, uint8_t qos, bool retain) {
  if (!connected) { fail(MqttState::Publish, "publish() while not connected."); return false; }
  setState(MqttState::Publish);

  uint16_t mid = 0;
  if (qos > 0) { mid = nextMsgId++; if (nextMsgId == 0) nextMsgId = 1; }
  const int len = payload.length();

  const String cmd = "AT+QMTPUBEX=" + String(clientIdx) + "," + String(mid) + "," + String(qos) + "," +
                     String(retain ? 1 : 0) + ",\"" + topic + "\"," + String(len);
  logInfo("[MqttClient] >> " + cmd + "  (" + String(len) + " byte payload)");
  modem.drainSerial();
  modem.serial.println(cmd);

  String buffer;
  if (!modem.waitForToken(buffer, ">", 8000)) {
    fail(MqttState::Publish, "No '>' prompt after AT+QMTPUBEX.");
    return false;
  }
  modem.serial.print(payload); // exactly <len> bytes, no trailing newline

  String line;
  if (!waitQmtUrc("+QMTPUBEX:", line, kPubTimeoutMs)) {
    fail(MqttState::Publish, "No +QMTPUBEX URC (or ERROR) after publishing to " + topic);
    return false;
  }
  // "<client_idx>,<msgid>,<result>[,<value>]"
  int c1 = line.indexOf(',');
  int c2 = (c1 >= 0) ? line.indexOf(',', c1 + 1) : -1;
  int c3 = (c2 >= 0) ? line.indexOf(',', c2 + 1) : -1;
  int result = (c2 >= 0) ? line.substring(c2 + 1, (c3 >= 0 ? c3 : line.length())).toInt() : -99;
  logInfo("[MqttClient] +QMTPUBEX result=" + String(result));
  if (result == 0) {
    setState(MqttState::Idle);
    return true;
  }
  fail(MqttState::Publish, "AT+QMTPUBEX failed for " + topic + ": result=" + String(result) +
       " (1=retransmit 2=send failed)");
  return false;
}

void QuectelMqttClient::disconnect() {
  String buffer;
  if (connected) {
    logInfo("[MqttClient] AT+QMTDISC=" + String(clientIdx));
    modem.sendAtWaitOk("AT+QMTDISC=" + String(clientIdx), buffer, 10000);
  }
  modem.sendAtWaitOk("AT+QMTCLOSE=" + String(clientIdx), buffer, 10000);
  connected = false;
  setState(MqttState::Disconnected);
}

// ---- non-blocking URC pump ------------------------------------------------

void QuectelMqttClient::handleUrcLine(const String& line, int& dispatched) {
  if (line.startsWith("+QMTRECV:")) {
    // Two shapes are possible; recv/mode 0 gives the full one:
    //   +QMTRECV: <idx>,<msgid>,"<topic>",<len>,"<payload>"
    //   +QMTRECV: <idx>,<recv_id>                (buffer-store notice -- ignore)
    String rest = line.substring(strlen("+QMTRECV:"));
    rest.trim();
    int c1 = rest.indexOf(',');
    if (c1 < 0) return;
    int c2 = rest.indexOf(',', c1 + 1);
    if (c2 < 0) { // just "<idx>,<recv_id>" -- nothing to dispatch in URC mode
      return;
    }
    int q1 = rest.indexOf('"', c2 + 1);
    int q2 = (q1 >= 0) ? rest.indexOf('"', q1 + 1) : -1;
    if (q1 < 0 || q2 < 0) return;
    String topic = rest.substring(q1 + 1, q2);

    int c3 = rest.indexOf(',', q2 + 1);
    if (c3 < 0) return;
    int c4 = rest.indexOf(',', c3 + 1);
    int plen = (c4 >= 0) ? rest.substring(c3 + 1, c4).toInt() : -1;

    int p1 = rest.indexOf('"', (c4 >= 0 ? c4 : c3) + 1);
    String payload;
    if (p1 >= 0) {
      if (plen >= 0 && p1 + 1 + plen <= (int)rest.length()) {
        payload = rest.substring(p1 + 1, p1 + 1 + plen);
      } else {
        int p2 = rest.lastIndexOf('"');
        payload = (p2 > p1) ? rest.substring(p1 + 1, p2) : rest.substring(p1 + 1);
      }
    }
    if (msgCb) {
      msgCb(topic.c_str(), reinterpret_cast<const uint8_t*>(payload.c_str()), payload.length(), msgCbUser);
    }
    dispatched++;
    return;
  }

  if (line.startsWith("+QMTSTAT:")) {
    String rest = line.substring(strlen("+QMTSTAT:"));
    int comma = rest.indexOf(',');
    int err = (comma >= 0) ? rest.substring(comma + 1).toInt() : -1;
    lastErrorMsg = "link dropped (+QMTSTAT err=" + String(err) + ")";
    connected = false;
    setState(MqttState::Disconnected);
    logInfo("[MqttClient] " + lastErrorMsg);
    return;
  }

  if (line.startsWith("+QMTPING:")) {
    String rest = line.substring(strlen("+QMTPING:"));
    int comma = rest.indexOf(',');
    int result = (comma >= 0) ? rest.substring(comma + 1).toInt() : -1;
    if (result != 0) {
      lastErrorMsg = "keep-alive PING failed (+QMTPING result=" + String(result) + ")";
      connected = false;
      setState(MqttState::Disconnected);
      logInfo("[MqttClient] " + lastErrorMsg);
    }
    return;
  }

  if (line.startsWith("+QMTDISC:")) {
    connected = false;
    setState(MqttState::Disconnected);
    logInfo("[MqttClient] broker/link reported disconnect (" + line + ").");
    return;
  }
}

int QuectelMqttClient::loop() {
  int dispatched = 0;
  while (modem.serial.available()) {
    char c = (char)modem.serial.read();
    if (modem.isLogEnabled()) Serial.print(c);
    urcBuf += c;
    if (urcBuf.length() > 4096) urcBuf.remove(0, urcBuf.length() - 2048);
  }
  int nl;
  while ((nl = urcBuf.indexOf('\n')) >= 0) {
    String lineStr = urcBuf.substring(0, nl);
    urcBuf.remove(0, nl + 1);
    lineStr.trim();
    if (lineStr.length()) handleUrcLine(lineStr, dispatched);
  }
  return dispatched;
}

} // namespace QuectelMqttNS
