#include "QuectelModem.h"
#include <new>

namespace {
constexpr uint32_t kAtOkTimeoutMs = 10000;
}

QuectelModem::QuectelModem(HardwareSerial& serialRef, uint8_t pwrKeyPinArg,
                           int8_t rxPinArg, int8_t txPinArg, uint32_t baudArg)
  : serial(serialRef), pwrKeyPin(pwrKeyPinArg), rxPin(rxPinArg), txPin(txPinArg),
    baud(baudArg) {}

void QuectelModem::logLine(const String& s) {
  if (logEnabled) Serial.println(s);
}

void QuectelModem::begin() {
  const bool activeLow = QUECTEL_PWRKEY_ACTIVE_LOW;
  pinMode(pwrKeyPin, OUTPUT);
  digitalWrite(pwrKeyPin, activeLow ? HIGH : LOW); // idle / not-asserted level

  serial.setRxBufferSize(QUECTEL_UART_RX_BUFFER_SIZE);
  serial.begin(baud, SERIAL_8N1, rxPin, txPin);
  logLine("[QuectelModem] UART started (RX=" + String(rxPin) + " TX=" + String(txPin) +
          " @" + String(baud) + ")");
}

void QuectelModem::drainSerial() {
  while (serial.available()) {
    serial.read();
    yield();
  }
}

void QuectelModem::pulsePwrKey() {
  const bool activeLow = QUECTEL_PWRKEY_ACTIVE_LOW;
  logLine("[QuectelModem] ASSERT PWRKEY (GPIO" + String(pwrKeyPin) + " -> " +
          String(activeLow ? "LOW" : "HIGH") + ")");
  digitalWrite(pwrKeyPin, activeLow ? LOW : HIGH);
  delay(QUECTEL_PWRKEY_HOLD_MS);
  logLine("[QuectelModem] RELEASE PWRKEY (GPIO" + String(pwrKeyPin) + " -> " +
          String(activeLow ? "HIGH" : "LOW") + ")");
  digitalWrite(pwrKeyPin, activeLow ? HIGH : LOW);
}

// Byte-exact scanner: consumes serial data one byte at a time and returns
// immediately once `token` has been fully matched, without reading (or
// losing) anything beyond it. This matters for CONNECT, where the very
// next bytes on the wire are the response body -- textual or binary.
bool QuectelModem::waitForToken(String& buffer, const char* token, uint32_t timeoutMs) {
  buffer = "";
  const size_t tokenLen = strlen(token);
  size_t matched = 0;
  const unsigned long start = millis();

  while (millis() - start < timeoutMs) {
    if (serial.available()) {
      const char c = (char)serial.read();
      buffer += c;
      if (logEnabled) Serial.print(c);
      if (buffer.length() > 2048) buffer.remove(0, buffer.length() - 1024);

      if (c == token[matched]) {
        matched++;
        if (matched == tokenLen) return true;
      } else {
        matched = (c == token[0]) ? 1 : 0;
      }
    } else {
      delay(2);
      yield();
    }
  }
  return false;
}

bool QuectelModem::sendAtWaitOk(const String& cmd, String& buffer, uint32_t timeoutMs) {
  logLine(">> " + cmd);
  drainSerial();
  serial.println(cmd);

  buffer = "";
  const unsigned long start = millis();
  while (millis() - start < timeoutMs) {
    while (serial.available()) {
      const char c = (char)serial.read();
      buffer += c;
      if (logEnabled) Serial.print(c);
      if (buffer.length() > 2048) buffer.remove(0, buffer.length() - 1024);
      yield();
    }
    if (buffer.indexOf("ERROR") >= 0) return false;
    if (buffer.indexOf("\r\nOK") >= 0 || buffer.indexOf("\nOK") >= 0 || buffer.endsWith("OK")) return true;
    delay(5);
  }
  logLine("[QuectelModem][ERROR] Timeout waiting for OK: " + cmd);
  return false;
}

bool QuectelModem::modemIsResponsive(uint32_t timeoutMs) {
  String buffer;
  return sendAtWaitOk("AT", buffer, timeoutMs);
}

bool QuectelModem::waitForRdy(uint32_t timeoutMs) {
  String buffer;
  return waitForToken(buffer, "RDY", timeoutMs);
}

bool QuectelModem::ensureReady(uint32_t overallTimeoutMs) {
  const unsigned long start = millis();

  // Never blindly toggle PWRKEY: probe AT first.
  for (uint8_t i = 0; i < 4; i++) {
    if (modemIsResponsive(1000)) {
      logLine("[QuectelModem] Modem already ON (AT responsive).");
      return true;
    }
    delay(100);
  }

  logLine("[QuectelModem] Modem appears OFF, pulsing PWRKEY...");
  pulsePwrKey();

  const uint32_t rdyTimeout = (overallTimeoutMs > 10000) ? 10000 : overallTimeoutMs;
  const bool rdy = waitForRdy(rdyTimeout);
  logLine(rdy ? "[QuectelModem] RDY received after power-on."
              : "[QuectelModem] RDY not seen after power-on (continuing to AT probe).");

  while (millis() - start < overallTimeoutMs) {
    if (modemIsResponsive(1000)) {
      logLine("[QuectelModem] Modem responded to AT after power-on.");
      return true;
    }
    delay(200);
  }

  logLine("[QuectelModem][ERROR] No AT response after power-on attempt.");
  return false;
}

bool QuectelModem::waitSimReady(uint32_t timeoutMs) {
  const unsigned long start = millis();
  String buffer;
  while (millis() - start < timeoutMs) {
    if (sendAtWaitOk("AT+CPIN?", buffer, 5000) && buffer.indexOf("+CPIN: READY") >= 0) {
      logLine("[QuectelModem] SIM ready.");
      return true;
    }
    delay(1000);
  }
  logLine("[QuectelModem][ERROR] SIM not ready (AT+CPIN? != READY).");
  return false;
}

bool QuectelModem::waitNetworkRegistered(uint32_t timeoutMs) {
  const unsigned long start = millis();
  String buffer;

  // Attach PS domain (idempotent if already attached).
  sendAtWaitOk("AT+CGATT=1", buffer, 10000);

  while (millis() - start < timeoutMs) {
    bool creg = false, cgatt = false;
    if (sendAtWaitOk("AT+CREG?", buffer, 5000)) {
      // +CREG: <n>,<stat> -- stat 1 (home) or 5 (roaming) means registered.
      int idx = buffer.indexOf("+CREG:");
      if (idx >= 0) {
        int comma = buffer.indexOf(',', idx);
        if (comma >= 0) {
          int stat = buffer.substring(comma + 1).toInt();
          creg = (stat == 1 || stat == 5);
        }
      }
    }
    if (sendAtWaitOk("AT+CGATT?", buffer, 5000)) {
      cgatt = (buffer.indexOf("+CGATT: 1") >= 0);
    }
    if (creg && cgatt) {
      logLine("[QuectelModem] Network registered and PS-attached.");
      return true;
    }
    delay(1000);
  }
  logLine("[QuectelModem][ERROR] Network registration timed out.");
  return false;
}

bool QuectelModem::activatePdp(uint8_t contextId, uint32_t timeoutMs) {
  String buffer;
  if (sendAtWaitOk("AT+QIACT?", buffer, 5000)) {
    String marker = "+QIACT: " + String(contextId) + ",1";
    if (buffer.indexOf(marker) >= 0) {
      logLine("[QuectelModem] PDP context " + String(contextId) + " already active.");
      return true;
    }
  }

  logLine("[QuectelModem] Activating PDP context " + String(contextId) + "...");
  if (!sendAtWaitOk("AT+QIACT=" + String(contextId), buffer, timeoutMs)) {
    logLine("[QuectelModem][ERROR] AT+QIACT failed.");
    return false;
  }

  if (sendAtWaitOk("AT+QIACT?", buffer, 5000)) {
    String marker = "+QIACT: " + String(contextId) + ",1";
    if (buffer.indexOf(marker) >= 0) {
      logLine("[QuectelModem] PDP context " + String(contextId) + " activated.");
      return true;
    }
  }
  logLine("[QuectelModem][ERROR] PDP context did not report active after AT+QIACT.");
  return false;
}

bool QuectelModem::bouncePdp(uint8_t contextId, uint32_t timeoutMs) {
  String buffer;
  logLine("[QuectelModem] Bouncing PDP context " + String(contextId) + " (deactivate/reactivate)...");
  sendAtWaitOk("AT+QIDEACT=" + String(contextId), buffer, timeoutMs);
  lastUrlValid = false; // any cached QHTTPURL session is gone with the PDP context
  return activatePdp(contextId, timeoutMs);
}

bool QuectelModem::softReset(uint32_t rdyTimeoutMs, uint32_t atTimeoutMs) {
  String buffer;
  logLine("[QuectelModem] Soft-resetting modem (AT+CFUN=1,1)...");
  drainSerial();
  serial.println("AT+CFUN=1,1");
  // The module drops the UART/echoes OK then reboots; don't require OK,
  // just wait for RDY like a power-on.
  waitForToken(buffer, "OK", 5000);

  httpsConfigured = false;
  lastUrlValid = false;

  const bool rdy = waitForRdy(rdyTimeoutMs);
  logLine(rdy ? "[QuectelModem] RDY received after soft reset."
              : "[QuectelModem] RDY not seen after soft reset (continuing to AT probe).");

  for (uint8_t i = 0; i < 5; i++) {
    if (modemIsResponsive(atTimeoutMs)) {
      logLine("[QuectelModem] Modem responded to AT after soft reset.");
      return true;
    }
    delay(200);
  }
  logLine("[QuectelModem][ERROR] No AT response after soft reset.");
  return false;
}

bool QuectelModem::configureHttps(uint8_t sslCtxId, uint8_t pdpContextId) {
  if (httpsConfigured) return true;

  logLine("[QuectelModem] Configuring HTTPS context...");
  String buffer;
  const String cmds[] = {
    "AT+QHTTPCFG=\"contextid\"," + String(pdpContextId),
    "AT+QHTTPCFG=\"sslctxid\"," + String(sslCtxId),
    "AT+QHTTPCFG=\"requestheader\",0",
    "AT+QHTTPCFG=\"responseheader\",0",
    "AT+QSSLCFG=\"sslversion\"," + String(sslCtxId) + ",4",
    "AT+QSSLCFG=\"ciphersuite\"," + String(sslCtxId) + ",0xFFFF",
    "AT+QSSLCFG=\"seclevel\"," + String(sslCtxId) + ",0",
    "AT+QSSLCFG=\"ignorelocaltime\"," + String(sslCtxId) + ",1",
    "AT+QSSLCFG=\"sni\"," + String(sslCtxId) + ",1",
  };

  for (const String& cmd : cmds) {
    if (!sendAtWaitOk(cmd, buffer, kAtOkTimeoutMs)) {
      logLine("[QuectelModem][ERROR] HTTPS config failed at: " + cmd);
      return false;
    }
    delay(30);
  }

  httpsConfigured = true;
  lastUrlValid = false; // force URL to be re-set on the (now-configured) context
  logLine("[QuectelModem] HTTPS context configured.");
  return true;
}

bool QuectelModem::ensureUrlSet(const String& url, uint32_t timeoutMs) {
  if (lastUrlValid && lastUrl == url) return true;

  const int urlLen = url.length();
  const String cmd = "AT+QHTTPURL=" + String(urlLen) + "," + String(timeoutMs / 1000);
  logLine(">> " + cmd);
  drainSerial();
  serial.println(cmd);

  String buffer;
  if (!waitForToken(buffer, "CONNECT", timeoutMs)) {
    logLine("[QuectelModem][ERROR] Timeout waiting for CONNECT (QHTTPURL).");
    return false;
  }

  logLine(">> " + url + " (" + String(urlLen) + " bytes)");
  serial.print(url); // no newline: length must match urlLen exactly

  buffer = "";
  if (!waitForToken(buffer, "OK", timeoutMs)) {
    logLine("[QuectelModem][ERROR] Timeout waiting for OK after URL input.");
    return false;
  }

  lastUrl = url;
  lastUrlValid = true;
  return true;
}

// Consumes the CRLF (if present) that immediately follows CONNECT and
// precedes the actual response payload, without disturbing binary data
// that follows it.
static void consumeOptionalCRLF(HardwareSerial& serial) {
  unsigned long start = millis();
  while (millis() - start < 200) {
    if (serial.available()) {
      if (serial.peek() == '\r') serial.read();
      break;
    }
    delay(1);
  }
  start = millis();
  while (millis() - start < 200) {
    if (serial.available()) {
      if (serial.peek() == '\n') serial.read();
      break;
    }
    delay(1);
  }
}

bool QuectelModem::readBinaryBody(uint32_t expectedLen, ChunkDataCallback onData,
                                  void* userData, uint32_t timeoutMs) {
  // Hard ceiling on a single physical transaction. expectedLen comes from
  // parsing the modem's own "+QHTTPGET: <err>,<code>,<content_length>" URC
  // line; if that ever comes back malformed (e.g. stale/interleaved bytes
  // from a prior failed transaction not fully drained, or a negative
  // <content_length> wrapping to a huge value when cast to uint32_t), a raw
  // `new uint8_t[expectedLen]` would allocate wildly and every subsequent
  // indexed write corrupts unrelated heap memory. This was observed for
  // real: a bad content_length on a retry attempt led to garbled binary
  // (raw ESP32 core string-table bytes) being printed to the log instead
  // of clean AT responses. Reject anything above a generous multiple of
  // the largest sane sub-chunk size instead of trusting the modem blindly.
  static constexpr uint32_t kMaxBinaryBodyBytes = 262144; // 256 KiB
  if (expectedLen == 0 || expectedLen > kMaxBinaryBodyBytes) {
    logLine("[QuectelModem][ERROR] Refusing to allocate for implausible content_length=" +
            String(expectedLen) + " (modem response likely malformed/stale).");
    return false;
  }

  // Buffer the ENTIRE physical transaction before calling onData -- bounded
  // by the caller's sub-chunk size (a few KB), never the whole firmware.
  // This is deliberate: onData for a real OTA write calls Update.write(),
  // and a real SPI flash erase/program can briefly stall interrupts on
  // ESP32. Doing that WHILE still receiving UART bytes for this same
  // transaction caused reproducible data loss during isolation testing
  // (confirmed: adding real flash writes to an otherwise 100%-reliable
  // transfer reproduced the exact "modem gave up early" symptom, at
  // exactly the first 4KB flash-sector boundary). Buffering fully first,
  // then handing off to the consumer only once the UART side is completely
  // read and the modem's own success trailer is verified, removes flash
  // I/O from the receive path entirely.
  uint8_t* buf = new (std::nothrow) uint8_t[expectedLen];
  if (!buf) {
    logLine("[QuectelModem][ERROR] Allocation failed for " + String(expectedLen) + " bytes.");
    return false;
  }
  uint32_t received = 0;
  const unsigned long start = millis();
  unsigned long lastByteAt = millis();
  // NOTE: an earlier version of this loop also scanned every incoming byte
  // for the literal ASCII text "+QHTTPREAD:", to detect the modem giving up
  // mid-transfer and sending its error trailer instead of the remaining
  // payload. That was removed: it produced a reproducible false positive
  // when the firmware image itself happened to contain that exact 11-byte
  // sequence (unsurprising for compiled ESP32/Arduino binaries carrying
  // AT-command string literals), aborting a transfer that was actually
  // fine at the exact same byte offset every single time. Genuine early
  // termination -- the modem truly stops sending -- is still caught below
  // by the "no data for 15s" stall guard, without needing to interpret
  // in-flight bytes as anything other than opaque payload.

  while (received < expectedLen) {
    if (millis() - start > timeoutMs) {
      logLine("[QuectelModem][ERROR] Timeout reading binary body (" + String(received) +
              "/" + String(expectedLen) + " bytes).");
      delete[] buf;
      return false;
    }
    int avail = serial.available();
    if (avail <= 0) {
      // Give up early (well before the overall timeout) once the modem has
      // gone silent mid-transfer for a while -- a stall this long with no
      // bytes at all is not going to self-resolve, and failing fast here
      // lets the caller retry sooner instead of burning the full timeoutMs.
      if (millis() - lastByteAt > 15000) {
        logLine("[QuectelModem][ERROR] No data for 15s mid-transfer (" + String(received) +
                "/" + String(expectedLen) + " bytes) -- giving up early.");
        delete[] buf;
        return false;
      }
      delay(2);
      yield();
      continue;
    }
    size_t want = expectedLen - received;
    if ((size_t)avail < want) want = (size_t)avail;

    for (size_t i = 0; i < want; i++) {
      buf[received + i] = (uint8_t)serial.read();
    }
    received += want;
    lastByteAt = millis();
    yield();
  }

  // Drain trailer: "\r\nOK\r\n\r\n+QHTTPREAD: <err>\r\n"
  String trailer;
  if (!waitForToken(trailer, "+QHTTPREAD:", 5000)) {
    logLine("[QuectelModem][ERROR] Missing +QHTTPREAD trailer after binary body.");
    delete[] buf;
    return false;
  }
  // Read the error code digits that follow.
  String digits;
  unsigned long dstart = millis();
  bool sawDigit = false;
  while (millis() - dstart < 500) {
    if (serial.available()) {
      char c = (char)serial.peek();
      if (c == ' ') { serial.read(); continue; }
      if (isDigit(c) || (c == '-' && !sawDigit)) {
        serial.read();
        digits += c;
        sawDigit = true;
      } else {
        break;
      }
    } else {
      delay(2);
    }
  }
  int err = digits.length() ? digits.toInt() : -1;
  if (err != 0) {
    logLine("[QuectelModem][ERROR] +QHTTPREAD reported err=" + String(err));
    delete[] buf;
    return false;
  }

  // UART reception is fully done and verified successful -- only now is it
  // safe to hand the buffer to the consumer (flash write / MD5 / etc.),
  // with no risk of a flash-timing stall corrupting the still-in-progress
  // UART read.
  bool ok = true;
  if (onData) ok = onData(buf, expectedLen, userData);
  delete[] buf;
  if (!ok) {
    logLine("[QuectelModem][ERROR] Binary read aborted by consumer.");
    return false;
  }
  return true;
}

bool QuectelModem::httpsGet(const String& url, String& body, int& httpCode, uint32_t timeoutMs) {
  body = "";
  httpCode = 0;

  if (!ensureUrlSet(url, timeoutMs)) return false;

  const uint32_t rsptime = timeoutMs / 1000;
  String buffer;
  drainSerial();
  logLine(">> AT+QHTTPGET=" + String(rsptime));
  serial.println("AT+QHTTPGET=" + String(rsptime));

  if (!waitForToken(buffer, "OK", timeoutMs)) {
    logLine("[QuectelModem][ERROR] Timeout waiting for OK (QHTTPGET).");
    return false;
  }

  buffer = "";
  if (!waitForToken(buffer, "+QHTTPGET:", timeoutMs)) {
    logLine("[QuectelModem][ERROR] Timeout waiting for +QHTTPGET URC.");
    return false;
  }
  // Read the rest of the URC line: <err>[,<httprspcode>[,<content_length>]]
  String urcLine;
  {
    unsigned long ls = millis();
    while (millis() - ls < 2000) {
      if (serial.available()) {
        char c = (char)serial.read();
        if (logEnabled) Serial.print(c);
        if (c == '\r' || c == '\n') { if (urcLine.length()) break; else continue; }
        urcLine += c;
      } else {
        delay(2);
      }
    }
  }
  urcLine.trim();
  int c1 = urcLine.indexOf(',');
  int err = (c1 >= 0) ? urcLine.substring(0, c1).toInt() : urcLine.toInt();
  int contentLen = 0;
  if (c1 >= 0) {
    int c2 = urcLine.indexOf(',', c1 + 1);
    if (c2 >= 0) {
      httpCode = urcLine.substring(c1 + 1, c2).toInt();
      contentLen = urcLine.substring(c2 + 1).toInt();
    } else {
      httpCode = urcLine.substring(c1 + 1).toInt();
    }
  }

  if (err != 0 || httpCode < 200 || httpCode >= 300) {
    logLine("[QuectelModem][ERROR] HTTPS GET failed. err=" + String(err) + " http=" + String(httpCode));
    return false;
  }
  if (contentLen <= 0) {
    logLine("[QuectelModem][ERROR] HTTPS GET reported zero-length body.");
    return false;
  }

  drainSerial();
  logLine(">> AT+QHTTPREAD=" + String(rsptime));
  serial.println("AT+QHTTPREAD=" + String(rsptime));

  buffer = "";
  if (!waitForToken(buffer, "CONNECT", timeoutMs)) {
    logLine("[QuectelModem][ERROR] Timeout waiting for CONNECT (QHTTPREAD).");
    return false;
  }
  consumeOptionalCRLF(serial);

  // Body is textual JSON here (small), safe to accumulate directly.
  struct Ctx { String* out; } ctx{&body};
  auto cb = [](const uint8_t* data, size_t len, void* ud) -> bool {
    Ctx* c = static_cast<Ctx*>(ud);
    for (size_t i = 0; i < len; i++) *c->out += (char)data[i];
    return true;
  };
  if (!readBinaryBody((uint32_t)contentLen, cb, &ctx, timeoutMs)) {
    return false;
  }

  return true;
}

bool QuectelModem::httpsPost(const String& url, const String& payload, const String& contentType,
                              String& body, int& httpCode, uint32_t timeoutMs) {
  body = "";
  httpCode = 0;

  if (!ensureUrlSet(url, timeoutMs)) return false;

  if (contentType.length()) {
    String buf;
    sendAtWaitOk("AT+QHTTPCFG=\"contenttype\",1", buf, kAtOkTimeoutMs);
  }

  const uint32_t rsptime = timeoutMs / 1000;
  const int dataLen = payload.length();
  const String cmd = "AT+QHTTPPOST=" + String(dataLen) + "," + String(rsptime) + "," + String(rsptime);
  String buffer;
  drainSerial();
  logLine(">> " + cmd);
  serial.println(cmd);

  if (!waitForToken(buffer, "CONNECT", timeoutMs)) {
    logLine("[QuectelModem][ERROR] Timeout waiting for CONNECT (QHTTPPOST).");
    return false;
  }
  logLine(">> [" + String(dataLen) + " bytes of POST payload]");
  serial.print(payload); // no newline: length must match dataLen exactly

  buffer = "";
  if (!waitForToken(buffer, "+QHTTPPOST:", timeoutMs)) {
    logLine("[QuectelModem][ERROR] Timeout waiting for +QHTTPPOST URC.");
    return false;
  }
  String urcLine;
  {
    unsigned long ls = millis();
    while (millis() - ls < 2000) {
      if (serial.available()) {
        char c = (char)serial.read();
        if (logEnabled) Serial.print(c);
        if (c == '\r' || c == '\n') { if (urcLine.length()) break; else continue; }
        urcLine += c;
      } else {
        delay(2);
      }
    }
  }
  urcLine.trim();
  int c1 = urcLine.indexOf(',');
  int err = (c1 >= 0) ? urcLine.substring(0, c1).toInt() : urcLine.toInt();
  int contentLen = 0;
  if (c1 >= 0) {
    int c2 = urcLine.indexOf(',', c1 + 1);
    if (c2 >= 0) {
      httpCode = urcLine.substring(c1 + 1, c2).toInt();
      contentLen = urcLine.substring(c2 + 1).toInt();
    } else {
      httpCode = urcLine.substring(c1 + 1).toInt();
    }
  }

  if (err != 0 || httpCode < 200 || httpCode >= 300) {
    logLine("[QuectelModem][ERROR] HTTPS POST failed. err=" + String(err) + " http=" + String(httpCode));
    return false;
  }
  if (contentLen <= 0) {
    // Some servers return an empty body on POST -- not an error.
    return true;
  }

  drainSerial();
  logLine(">> AT+QHTTPREAD=" + String(rsptime));
  serial.println("AT+QHTTPREAD=" + String(rsptime));

  buffer = "";
  if (!waitForToken(buffer, "CONNECT", timeoutMs)) {
    logLine("[QuectelModem][ERROR] Timeout waiting for CONNECT (QHTTPREAD after POST).");
    return false;
  }
  consumeOptionalCRLF(serial);

  struct Ctx { String* out; } ctx{&body};
  auto cb = [](const uint8_t* data, size_t len, void* ud) -> bool {
    Ctx* c = static_cast<Ctx*>(ud);
    for (size_t i = 0; i < len; i++) *c->out += (char)data[i];
    return true;
  };
  return readBinaryBody((uint32_t)contentLen, cb, &ctx, timeoutMs);
}

bool QuectelModem::httpsGetRange(const String& url, uint32_t offset, uint32_t length,
                                 ChunkDataCallback onData, void* userData, uint32_t timeoutMs) {
  if (!ensureUrlSet(url, timeoutMs)) return false;

  const uint32_t rsptime = timeoutMs / 1000;
  uint32_t done = 0;
  bool firstRequest = true;

  while (done < length) {
    uint32_t subLen = length - done;
    if (subLen > subChunkSize) subLen = subChunkSize;
    uint32_t subOffset = offset + done;

    // A short pacing gap before every ranged request after the first: the
    // very first AT+QHTTPGETEX/QHTTPREAD on a fresh QHTTPURL session
    // reliably delivered its full payload, but the next one consistently
    // stalled partway through at the same byte offset every time -- even
    // after forcing a brand-new QHTTPURL session per request (ruled that
    // out). That pattern matches origin-side throttling on rapid
    // back-to-back Range requests to the same resource (common on shared
    // hosting / reverse proxies), not a modem or ESP32-side bug.
    if (!firstRequest) delay(interRequestDelayMs);
    firstRequest = false;

    String cmd = "AT+QHTTPGETEX=" + String(rsptime) + "," + String(subOffset) + "," + String(subLen);
    String buffer;
    drainSerial();
    logLine(">> " + cmd);
    serial.println(cmd);

    if (!waitForToken(buffer, "OK", timeoutMs)) {
      logLine("[QuectelModem][ERROR] Timeout waiting for OK (QHTTPGETEX).");
      return false;
    }

    buffer = "";
    if (!waitForToken(buffer, "+QHTTPGET:", timeoutMs)) {
      logLine("[QuectelModem][ERROR] Timeout waiting for +QHTTPGET URC (ranged).");
      return false;
    }
    String urcLine;
    unsigned long ls = millis();
    while (millis() - ls < 2000) {
      if (serial.available()) {
        char c = (char)serial.read();
        if (logEnabled) Serial.print(c);
        if (c == '\r' || c == '\n') { if (urcLine.length()) break; else continue; }
        urcLine += c;
      } else {
        delay(2);
      }
    }
    urcLine.trim();
    int c1 = urcLine.indexOf(',');
    int err = (c1 >= 0) ? urcLine.substring(0, c1).toInt() : urcLine.toInt();
    int httpCode = 0, contentLen = 0;
    if (c1 >= 0) {
      int c2 = urcLine.indexOf(',', c1 + 1);
      if (c2 >= 0) {
        httpCode = urcLine.substring(c1 + 1, c2).toInt();
        contentLen = urcLine.substring(c2 + 1).toInt();
      } else {
        // <err>,<httprspcode> with no <content_length> (server omitted
        // Content-Length, e.g. chunked transfer encoding).
        httpCode = urcLine.substring(c1 + 1).toInt();
      }
    }

    if (err != 0 || httpCode != 206 || contentLen <= 0) {
      logLine("[QuectelModem][ERROR] QHTTPGETEX failed. err=" + String(err) +
              " http=" + String(httpCode) + " len=" + String(contentLen) +
              " (offset=" + String(subOffset) + " size=" + String(subLen) + ")");
      return false;
    }

    drainSerial();
    String readCmd = "AT+QHTTPREAD=" + String(rsptime);
    logLine(">> " + readCmd);
    serial.println(readCmd);

    buffer = "";
    if (!waitForToken(buffer, "CONNECT", timeoutMs)) {
      logLine("[QuectelModem][ERROR] Timeout waiting for CONNECT (QHTTPREAD, ranged).");
      return false;
    }
    consumeOptionalCRLF(serial);

    if (!readBinaryBody((uint32_t)contentLen, onData, userData, timeoutMs)) {
      return false;
    }

    done += (uint32_t)contentLen;
  }

  return true;
}

void QuectelModem::stop() {
  String buffer;
  sendAtWaitOk("AT+QHTTPSTOP", buffer, kAtOkTimeoutMs);
  delay(200);
  drainSerial();
}

String QuectelModem::lastIpError() {
  String buffer;
  sendAtWaitOk("AT+QIGETERROR", buffer, 3000);
  buffer.replace("\r", " ");
  buffer.replace("\n", " ");
  buffer.trim();
  return buffer;
}
