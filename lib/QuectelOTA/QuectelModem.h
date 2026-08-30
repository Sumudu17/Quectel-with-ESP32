#pragma once

#include <Arduino.h>
#include <HardwareSerial.h>
#include "QuectelPins.h"

// Low-level AT-command driver for the Quectel EG800Z-CN modem.
//
// Responsible for: power-on sequencing (PWRKEY, never toggled blindly),
// SIM/network/PDP readiness, HTTPS context configuration, and HTTP(S)
// GET transfers -- including AT+QHTTPGETEX ranged/binary-safe reads used
// by QuectelOTA to stream firmware without buffering it whole.
//
// AT command behavior follows:
//   Quectel HTTP(S) Application Note (QHTTPCFG/QHTTPURL/QHTTPGETEX/QHTTPREAD)
//   Quectel AT Commands Manual (CPIN/CREG/CGATT/QIACT)
// Only commands documented there are used; nothing is invented.
namespace QuectelHttpsNS { class QuectelHttpsClient; }
namespace QuectelMqttNS { class QuectelMqttClient; }

class QuectelModem {
  // QuectelHttpsClient reuses this class's private AT-command primitives
  // (sendAtWaitOk, waitForToken, drainSerial, readBinaryBody, the raw
  // HardwareSerial) for certificate upload and per-mode SSL-context setup,
  // instead of re-implementing UART/AT plumbing that already exists here.
  friend class QuectelHttpsNS::QuectelHttpsClient;
  // QuectelMqttClient (lib/QuectelMqttClient) reuses the same primitives for
  // AT+QFUPL certificate upload, per-context AT+QSSLCFG, the AT+QMT* command
  // set, and non-blocking +QMTRECV/+QMTSTAT/+QMTPING URC polling on the raw
  // HardwareSerial -- again instead of duplicating UART/AT plumbing.
  friend class QuectelMqttNS::QuectelMqttClient;

public:
  // Called with successive raw byte buffers while streaming a ranged GET.
  // Return false to abort the transfer early.
  typedef bool (*ChunkDataCallback)(const uint8_t* data, size_t len, void* userData);

  explicit QuectelModem(HardwareSerial& serial,
                         uint8_t pwrKeyPin = QUECTEL_MODEM_PWRKEY_PIN,
                         int8_t rxPin = QUECTEL_MODEM_RX_PIN,
                         int8_t txPin = QUECTEL_MODEM_TX_PIN,
                         uint32_t baud = QUECTEL_MODEM_BAUD);

  // Opens the UART and configures the PWRKEY GPIO. Does not power-cycle
  // the modem -- call ensureReady() for that.
  void begin();

  // Checks whether the modem is already answering AT (multiple probes)
  // before touching PWRKEY at all. Only pulses PWRKEY (and waits for RDY)
  // if the modem was genuinely unresponsive.
  bool ensureReady(uint32_t overallTimeoutMs = 30000);

  bool waitSimReady(uint32_t timeoutMs = 10000);
  bool waitNetworkRegistered(uint32_t timeoutMs = 60000);
  bool activatePdp(uint8_t contextId = 1, uint32_t timeoutMs = 30000);

  // Deactivates then reactivates the PDP context, tearing down the entire
  // TCP/IP stack (not just the HTTP layer touched by AT+QHTTPSTOP). Used
  // as a diagnostic/mitigation for HTTP(S) session state that outlives a
  // completed AT+QHTTPGET/QHTTPREAD cycle.
  bool bouncePdp(uint8_t contextId = 1, uint32_t timeoutMs = 30000);

  // Full software reset via AT+CFUN=1,1 (documented UE reset). Clears SIM/
  // network/PDP/HTTP(S) state entirely -- SIM readiness, network
  // registration, PDP activation, and HTTPS config must all be redone
  // afterwards. Used when a PDP bounce alone is not enough to clear
  // leftover HTTP(S) client state from a prior request.
  bool softReset(uint32_t rdyTimeoutMs = 15000, uint32_t atTimeoutMs = 10000);

  // One-time (idempotent) HTTPS context setup: PDP context id, SSL context
  // id, TLS version, cipher suite, cert verification level. Mirrors the
  // configuration already proven against this fleet's servers in
  // QuectelHttps.cpp (seclevel=0: server auth relies on the APN/VPN
  // boundary rather than a pinned CA -- matches production behavior).
  bool configureHttps(uint8_t sslCtxId = 2, uint8_t pdpContextId = 1);

  // Full-body HTTPS GET (for small responses like JSON metadata). Reads the
  // entire body into `body`. Not for firmware-sized payloads.
  bool httpsGet(const String& url, String& body, int& httpCode, uint32_t timeoutMs = 30000);

  // Full-body HTTPS POST (JSON/text payloads). Mirrors httpsGet's shape:
  // reads the entire response body into `body`. Not for firmware-sized
  // payloads.
  bool httpsPost(const String& url, const String& payload, const String& contentType,
                  String& body, int& httpCode, uint32_t timeoutMs = 30000);

  // Byte-ranged HTTPS GET via AT+QHTTPGETEX, streamed to `onData` in small
  // sub-chunks (never buffering the whole range). `length` is split
  // internally into sub-range AT+QHTTPGETEX/QHTTPREAD transactions of
  // subChunkSize() bytes each, because large single reads (~32KB+) were
  // observed to truncate silently over this UART bridge.
  bool httpsGetRange(const String& url, uint32_t offset, uint32_t length,
                      ChunkDataCallback onData, void* userData,
                      uint32_t timeoutMs = 60000);

  // Best-effort AT+QHTTPSTOP, used to cancel/clean up after a failure.
  void stop();

  // Maximum bytes requested per physical AT+QHTTPGETEX/QHTTPREAD cycle.
  void setSubChunkSize(uint32_t bytes) { subChunkSize = bytes; }
  uint32_t getSubChunkSize() const { return subChunkSize; }

  // Delay inserted before every ranged sub-chunk request after the first
  // one in a transfer (see httpsGetRange comment). Default 1000ms.
  void setInterRequestDelayMs(uint32_t ms) { interRequestDelayMs = ms; }

  // Escape hatch for callers (e.g. negative-path test apps) that need to
  // issue an arbitrary AT command not otherwise wrapped by this class --
  // delegates to the same primitive every other method here uses.
  bool sendRawCommand(const String& cmd, String& response, uint32_t timeoutMs = 10000) {
    return sendAtWaitOk(cmd, response, timeoutMs);
  }

  void setLogEnabled(bool en) { logEnabled = en; }
  bool isLogEnabled() const { return logEnabled; }

  // Runs AT+QIGETERROR and returns the trimmed result line. Per the SSL /
  // TCP(IP) Application Notes this reports the detail code of the last
  // failed IP/SSL AT command -- useful after a bare "+QHTTPGET: 701".
  String lastIpError();

  // Forces the next httpsGet/httpsPost/httpsGetRange to re-issue
  // AT+QHTTPURL even for a URL identical to the last one -- needed after
  // QuectelHttpsClient switches AT+QHTTPCFG="sslctxid" underneath this
  // class, since a cached URL session belongs to whichever SSL context was
  // active when it was set.
  void invalidateUrlCache() { lastUrlValid = false; }

private:
  HardwareSerial& serial;
  uint8_t pwrKeyPin;
  int8_t rxPin;
  int8_t txPin;
  uint32_t baud;
  bool logEnabled = true;
  bool httpsConfigured = false;
  uint32_t subChunkSize = 8192; // see class comment on httpsGetRange
  uint32_t interRequestDelayMs = 1000;

  String lastUrl;
  bool lastUrlValid = false;

  void logLine(const String& s);
  void drainSerial();
  void readAvailableInto(String& buffer, size_t capLen = 4096);
  bool waitForToken(String& buffer, const char* token, uint32_t timeoutMs);
  bool sendAtWaitOk(const String& cmd, String& buffer, uint32_t timeoutMs = 10000);
  bool modemIsResponsive(uint32_t timeoutMs = 1000);
  void pulsePwrKey();
  bool waitForRdy(uint32_t timeoutMs);

  bool ensureUrlSet(const String& url, uint32_t timeoutMs);
  // Reads exactly `expectedLen` raw bytes following a CONNECT token,
  // streaming them to onData, then drains the OK / +QHTTPREAD: 0 trailer.
  bool readBinaryBody(uint32_t expectedLen, ChunkDataCallback onData, void* userData,
                       uint32_t timeoutMs);
};
