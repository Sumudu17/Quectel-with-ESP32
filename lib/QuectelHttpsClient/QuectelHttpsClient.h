#pragma once

#include <Arduino.h>
#include "QuectelModem.h"

// Reusable HTTPS/TLS layer on top of QuectelModem, supporting three
// security modes against independent Quectel SSL contexts:
//
//   NoVerification    -> SSL context 0 (compatibility/testing only)
//   ServerVerification-> SSL context 1 (CA-pinned; used by QuectelOTA)
//   MutualTLS         -> SSL context 2 (CA + client cert + client key)
//
// This class owns everything that is specific to *how* a request is
// secured -- certificate upload/bookkeeping to Quectel UFS, per-context
// TLS/cipher/SNI/seclevel configuration, and modem-time validation before
// verification-enabled requests. It does not re-implement AT-command or
// UART plumbing: GET/ranged-GET/POST transactions are delegated straight
// to QuectelModem (a friend of this class), which already implements that
// reliably (see QuectelModem.h/.cpp, proven by QuectelOTA on real
// hardware). Only the SSL-context selection changes underneath those calls.
//
// The public methods below are implemented as a sequential, blocking state
// machine (see HttpsState) rather than a polled non-blocking one, to match
// this codebase's existing synchronous design (QuectelModem's own AT
// primitives are blocking). Every step of the sequence is still named and
// logged individually so the flow matches the state machine this library
// was designed around.
namespace QuectelHttpsNS {

enum class HttpsSecurityMode {
  NoVerification,
  ServerVerification,
  MutualTLS,
};

enum class HttpsState {
  InitializeModem,
  ActivatePdp,
  SynchronizeTime,
  CheckCertificates,
  UploadCertificates,
  SelectSecurityMode,
  ConfigureSslContext,
  ConfigureHttps,
  SetUrl,
  SendRequest,
  WaitForHttpResult,
  ReadResponse,
  ValidateResponse,
  StopHttps,
  Completed,
  Retry,
  Failed,
};

const char* toString(HttpsSecurityMode mode);
const char* toString(HttpsState state);

class QuectelHttpsClient {
public:
  explicit QuectelHttpsClient(QuectelModem& modemRef, uint8_t pdpContextId = 1);

  // Selects which SSL context (and therefore which cert set / seclevel)
  // subsequent configure()/get()/post()/getRange() calls use. Does not
  // itself talk to the modem -- call configure() after switching modes.
  void setSecurityMode(HttpsSecurityMode mode);
  HttpsSecurityMode getSecurityMode() const { return mode; }

  // Certificate PEM bytes for ServerVerification/MutualTLS. Pass exact
  // file contents (e.g. from a build-generated header) -- formatting and
  // newlines are preserved byte-for-byte all the way to Quectel UFS.
  // clientCert/clientKey are only required for MutualTLS.
  void setCaCert(const char* pem) { caCertPem = pem; certsDirty = true; }
  void setClientCert(const char* pem) { clientCertPem = pem; certsDirty = true; }
  void setClientKey(const char* pem) { clientKeyPem = pem; certsDirty = true; }

  // Extra attempts for get()/post() after an initial failure (default 2,
  // i.e. up to 3 tries total). Between attempts, the PDP context is
  // deactivated/reactivated (AT+QIDEACT/AT+QIACT) per the Quectel HTTP(S)
  // Application Note §4.5 ("Sending GET/POST Requests Failure") remediation
  // -- this recovers from a stale/wedged IP session but cannot succeed
  // against a destination that is unreachable at the network level (e.g. a
  // firewalled port), so a request will still legitimately fail after
  // exhausting retries in that case. Not applied to getRange(): OTA already
  // has its own whole-image retry loop at a higher level (QuectelOTA), and
  // bouncing PDP mid-chunk-stream is deliberately left to that layer.
  void setMaxRetries(uint8_t retries) { maxRetries = retries; }

  // Runs InitializeModem..ConfigureHttps for the currently selected mode:
  // verifies PDP is active, validates modem time (verification modes
  // only), checks Quectel UFS for existing/matching certs and uploads only
  // what is missing or changed, then configures the mode's SSL context and
  // AT+QHTTPCFG basics. Idempotent -- safe to call again after switching
  // modes or on every boot (it will not re-upload unchanged certificates
  // and will not re-run AT+QSSLCFG for a context already configured this
  // boot). Blocking; matches this library's existing synchronous design.
  bool configure();

  // HTTPS GET, full body (JSON/text). Delegates to QuectelModem::httpsGet.
  bool get(const String& url, String& body, int& httpCode, uint32_t timeoutMs = 30000);

  // HTTPS POST, full body response. Delegates to QuectelModem::httpsPost.
  bool post(const String& url, const String& payload, String& body, int& httpCode,
            const String& contentType = "application/json", uint32_t timeoutMs = 30000);

  // Byte-ranged HTTPS GET for OTA-style streaming (AT+QHTTPGETEX). Pure
  // passthrough to QuectelModem::httpsGetRange once this mode's SSL
  // context is selected -- OTA's chunking/MD5/flash-write logic in
  // QuectelOTA is completely untouched by this class.
  bool getRange(const String& url, uint32_t offset, uint32_t length,
                QuectelModem::ChunkDataCallback onData, void* userData,
                uint32_t timeoutMs = 60000);

  void stop();

  HttpsState lastState() const { return state; }
  const String& lastError() const { return lastErrorMsg; }

  QuectelModem& getModem() { return modem; }

private:
  QuectelModem& modem;
  uint8_t pdpContextId;
  HttpsSecurityMode mode = HttpsSecurityMode::NoVerification;
  HttpsState state = HttpsState::InitializeModem;
  String lastErrorMsg;
  uint8_t maxRetries = 2;

  const char* caCertPem = nullptr;
  const char* clientCertPem = nullptr;
  const char* clientKeyPem = nullptr;
  bool certsDirty = true; // forces a UFS check the first time / after a setXCert() call

  // Per-SSL-context (0/1/2) "already configured this boot" flags, so
  // repeated configure() calls (e.g. re-entering the same mode) don't
  // needlessly resend AT+QSSLCFG on every request.
  bool sslContextConfigured[3] = {false, false, false};
  bool certsUploadedOk = false;

  uint8_t sslCtxForMode(HttpsSecurityMode m) const;
  bool requiresVerification(HttpsSecurityMode m) const {
    return m != HttpsSecurityMode::NoVerification;
  }
  bool requiresClientCert(HttpsSecurityMode m) const {
    return m == HttpsSecurityMode::MutualTLS;
  }

  void setState(HttpsState s);
  void logInfo(const String& s);
  void fail(HttpsState atState, const String& message);

  bool stepInitializeModem();
  bool stepActivatePdp();
  bool stepSynchronizeTime();
  bool stepCheckAndUploadCertificates();
  bool stepConfigureSslContext();
  bool stepConfigureHttpBasics();

  // UFS helpers (use QuectelModem's private AT primitives via friendship).
  bool ufsFileMatches(const String& filename, const char* expectedContent);
  bool ufsUploadFile(const String& filename, const char* content);
  bool ufsDeleteFile(const String& filename);
  bool readCclkValid();
};

} // namespace QuectelHttpsNS
