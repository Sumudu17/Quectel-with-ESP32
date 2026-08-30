// Continuous HTTPS test -- Mode: mutual TLS (Quectel SSL seclevel 2).
//
//   Endpoint : https://185.2.101.222:3008/test
//   Build    : pio run -e https_mtls
//   Upload   : pio run -e https_mtls -t upload
//   Monitor  : pio device monitor -e https_mtls              (COM3, 115200 8N1)
//
// Self-contained. After a one-time modem bring-up + HTTPS configure() it
// issues one GET every 5 s, forever, using non-blocking millis() timing and
// the QuectelHttpsClient state machine for each transaction. Only one
// request runs at a time; ticks that would fall due while a (blocking)
// request is in flight are skipped, never queued.
//
// Automatic reconnection: on repeated request failure it probes the link
// layers (AT / registration / PDP context) and restores only the one that
// dropped, with a non-blocking 5 / 10 / 20 / 30 s backoff. It never restarts
// the modem for an ordinary HTTP failure, never re-uploads certificates per
// request, and never weakens the TLS mode to get a request through. It does
// not give up permanently.
//
// Reuses the shared QuectelHttpsClient + QuectelModem libraries unchanged.
// src/main.cpp (OTA) and the OTA / MQTT TLS material on the modem are not
// touched: this env uses SSL context 5 and htls_-prefixed UFS file names.

#include <Arduino.h>
#include <HardwareSerial.h>
#include <string.h>
#include "QuectelModem.h"
#include "QuectelHttpsClient.h"
// Build-generated (gitignored): kHttpsTestCaCert / kHttpsTestClientCrt /
// kHttpsTestClientKey from certs/https_test/*.
#include "QuectelCerts.generated.h"

using namespace QuectelHttpsNS;

// ===================================================================
//  Per-mode configuration -- the ONLY part that differs between the
//  three continuous examples.
// ===================================================================
static const char*             kModeName = "MutualTLS";
static const char*             kUrl      = "https://185.2.101.222:3008/test";
static const HttpsSecurityMode kMode     = HttpsSecurityMode::MutualTLS;

static HardwareSerial   ModemSerial(2);
static QuectelModem      modem(ModemSerial);
static QuectelHttpsClient https(modem, /*pdpContextId=*/1);

// Re-applied after a link layer is rebuilt so configure() re-asserts the
// SSL context. MutualTLS pins the server against the embedded CA and
// presents the embedded ESP32-Client certificate + key.
static void reapplyCerts() {
  https.setCaCert(kHttpsTestCaCert);
  https.setClientCert(kHttpsTestClientCrt);
  https.setClientKey(kHttpsTestClientKey);
}
// ===================================================================

// ---- tunables -----------------------------------------------------
static const uint32_t kIntervalMs         = 5000;   // GET cadence
static const uint32_t kGetTimeoutMs       = 20000;  // per-request ceiling
static const uint8_t  kFailsBeforeRecover = 2;      // consecutive GET fails -> probe layers
static const uint32_t kBackoff[]          = {5000, 10000, 20000, 30000};
static const uint8_t  kBackoffCount       = sizeof(kBackoff) / sizeof(kBackoff[0]);

// ---- non-blocking state machine ---------------------------------
enum class Phase : uint8_t {
  LinkSetup,   // bring modem/SIM/network/PDP up
  HttpsSetup,  // https.configure() for kMode
  Running,     // steady state: fire a GET every kIntervalMs
  Recover,     // a layer dropped -- probe and restore it
  Backoff,     // non-blocking wait, then resume g_resume
};

static Phase       g_phase   = Phase::LinkSetup;
static Phase       g_resume  = Phase::LinkSetup;
static uint32_t    g_dueMs   = 0;
static uint32_t    g_reqNum  = 0;
static uint32_t    g_fails   = 0;   // consecutive request failures
static uint8_t     g_boIdx   = 0;   // backoff step
static uint32_t    g_recover = 0;   // total recovery attempts (never resets the loop)
static const char* g_state   = "INIT";
static bool        g_uartUp  = false;

static bool timeUp()      { return (int32_t)(millis() - g_dueMs) >= 0; }
static void clearBackoff() { g_boIdx = 0; }

static void setState(const char* s) {
  if (strcmp(s, g_state) != 0) {
    g_state = s;
    Serial.print(F("[state] connection = "));
    Serial.println(s);
  }
}

static void enterBackoff(Phase resume, const char* why) {
  const uint32_t d = kBackoff[g_boIdx < kBackoffCount ? g_boIdx : kBackoffCount - 1];
  Serial.printf("[backoff] %s -- next attempt in %lus (step %u/%u, recovery attempts so far %lu)\n",
                why, (unsigned long)(d / 1000), (unsigned)(g_boIdx + 1),
                (unsigned)kBackoffCount, (unsigned long)g_recover);
  g_dueMs  = millis() + d;
  if (g_boIdx < kBackoffCount - 1) g_boIdx++;
  g_resume = resume;
  g_phase  = Phase::Backoff;
}

// A configure() failure at one of these states is a certificate / TLS
// context problem, not a connectivity problem -- do not reset anything.
static bool looksLikeTlsIssue(HttpsState s) {
  return s == HttpsState::CheckCertificates ||
         s == HttpsState::UploadCertificates ||
         s == HttpsState::SelectSecurityMode ||
         s == HttpsState::ConfigureSslContext;
}

// ---- link bring-up / probing -----------------------------------
static bool bringUpModem() {
  if (!g_uartUp) { modem.begin(); g_uartUp = true; }
  Serial.println(F("[link] bringing up: AT / SIM / network / PDP ..."));
  if (!modem.ensureReady(30000))           { Serial.println(F("[link] FAIL: no AT response"));        return false; }
  if (!modem.waitSimReady(10000))          { Serial.println(F("[link] FAIL: SIM not ready"));         return false; }
  if (!modem.waitNetworkRegistered(60000)) { Serial.println(F("[link] FAIL: not registered"));        return false; }
  if (!modem.activatePdp(1, 30000))        { Serial.println(F("[link] FAIL: PDP activation"));         return false; }
  Serial.println(F("[link] OK: SIM + network + PDP context 1 up"));
  return true;
}

static bool probeRegistered() {
  String r;
  bool creg = false, cgatt = false;
  if (modem.sendRawCommand("AT+CREG?", r, 5000)) {
    int i = r.indexOf("+CREG:");
    if (i >= 0) {
      int c = r.indexOf(',', i);
      if (c > 0) { int s = r.substring(c + 1).toInt(); creg = (s == 1 || s == 5); }
    }
  }
  if (modem.sendRawCommand("AT+CGATT?", r, 5000)) cgatt = (r.indexOf("+CGATT: 1") >= 0);
  return creg && cgatt;
}

static bool probePdpActive() {
  String r;
  if (!modem.sendRawCommand("AT+QIACT?", r, 5000)) return false;
  return r.indexOf("+QIACT: 1,1") >= 0;
}

enum class Recover : uint8_t { Recovered, LinkHealthy, StillDown };

// Restore only the layer that is actually down. Returns:
//   Recovered   - a layer was rebuilt; caller must re-run https.configure()
//   LinkHealthy - AT + registration + PDP are all fine (failure is above the
//                 link: server-side, or certificate/authentication)
//   StillDown   - a layer is down and could not be restored this attempt
static Recover probeAndRecover() {
  bool changed = false;
  String r;

  const bool atOk = modem.sendRawCommand("AT", r, 2000);
  Serial.printf("[recover]   modem AT ........ %s\n", atOk ? "OK" : "NO RESPONSE");
  if (!atOk) {
    if (!modem.ensureReady(30000))  return Recover::StillDown;
    if (!modem.waitSimReady(10000)) return Recover::StillDown;
    changed = true;
  }

  const bool reg = probeRegistered();
  Serial.printf("[recover]   registration ... %s\n", reg ? "OK" : "DOWN");
  if (!reg || changed) {
    if (!modem.waitNetworkRegistered(60000)) return Recover::StillDown;
    changed = true;
  }

  const bool pdp = probePdpActive();
  Serial.printf("[recover]   PDP context 1 .. %s\n", pdp ? "ACTIVE" : "DOWN");
  if (!pdp || changed) {
    modem.invalidateUrlCache();
    if (!modem.bouncePdp(1, 30000)) return Recover::StillDown;
    changed = true;
  }

  if (changed) {
    Serial.println(F("[recover] link layer restored -- re-asserting HTTPS config "
                     "(no cert re-upload; modem UFS is non-volatile)."));
    https.setSslContextIds(3, 4, 5);   // resets "ssl ctx configured" -> QSSLCFG re-issued
    https.setCertFilenames("htls_ca.pem", "htls_client.crt", "htls_client.key");
    reapplyCerts();
    return Recover::Recovered;
  }
  return Recover::LinkHealthy;
}

// ---- one request ----------------------------------------------
static bool performRequest() {
  g_reqNum++;
  Serial.println();
  Serial.printf("======== request #%lu ========\n", (unsigned long)g_reqNum);
  Serial.printf("  mode  : %s\n", kModeName);
  Serial.printf("  url   : %s\n", kUrl);
  Serial.printf("  state : %s\n", g_state);

  String body;
  int http = 0;
  const uint32_t t0 = millis();
  const bool ok = https.get(kUrl, body, http, kGetTimeoutMs);
  https.stop();                                   // finish + clean up before returning
  const uint32_t dt = millis() - t0;

  if (ok) {
    Serial.printf("  result: OK   HTTP %d   %u bytes   %lums\n",
                  http, (unsigned)body.length(), (unsigned long)dt);
    Serial.print(F("  body  : "));
    Serial.println(body);
  } else {
    Serial.printf("  result: FAIL   HTTP %d   state=%s   %lums\n",
                  http, toString(https.lastState()), (unsigned long)dt);
    Serial.printf("  error : %s\n", https.lastError().c_str());
    Serial.printf("  note  : consecutive failures now %lu (probe link at %u)\n",
                  (unsigned long)(g_fails + 1), (unsigned)kFailsBeforeRecover);
  }
  return ok;
}

// ---- Arduino entry points ------------------------------------
void setup() {
  Serial.begin(115200);
  delay(2000);
  Serial.println();
  Serial.println(F("=================================================="));
  Serial.printf (" HTTPS continuous test -- mode: %s\n", kModeName);
  Serial.printf (" endpoint : %s\n", kUrl);
  Serial.println(F(" one GET every 5s; auto-reconnect on link loss"));
  Serial.println(F("=================================================="));

  // SSL context 5 + htls_ UFS names -> never touches the contexts / files
  // the production MQTT and OTA paths use.
  https.setSslContextIds(/*noVerify=*/3, /*serverVerify=*/4, /*mutualTls=*/5);
  https.setCertFilenames("htls_ca.pem", "htls_client.crt", "htls_client.key");
  // This sketch owns all retry/backoff policy; the library does exactly one
  // attempt per get() and reports the outcome.
  https.setMaxRetries(0);
  reapplyCerts();

  g_phase = Phase::LinkSetup;
  g_dueMs = millis();
}

void loop() {
  switch (g_phase) {

    case Phase::LinkSetup:
      setState("CONNECTING");
      if (bringUpModem()) {
        clearBackoff();
        g_phase = Phase::HttpsSetup;
      } else {
        g_recover++;
        enterBackoff(Phase::LinkSetup, "modem/network bring-up failed");
      }
      break;

    case Phase::HttpsSetup: {
      setState("CONFIGURING");
      https.setSecurityMode(kMode);              // TLS mode is fixed for this sketch
      if (https.configure()) {
        clearBackoff();
        setState("ONLINE");
        g_dueMs = millis();                      // first request immediately
        g_phase = Phase::Running;
        break;
      }
      const HttpsState st = https.lastState();
      Serial.printf("[configure] FAILED at state=%s err=\"%s\"\n",
                    toString(st), https.lastError().c_str());
      g_recover++;
      if (looksLikeTlsIssue(st)) {
        Serial.println(F("[configure] certificate / TLS-context failure -- NOT a link fault. "
                         "TLS mode preserved, modem NOT reset. Retrying slowly (30s)."));
        g_dueMs  = millis() + kBackoff[kBackoffCount - 1];
        g_resume = Phase::HttpsSetup;
        g_phase  = Phase::Backoff;
      } else {
        enterBackoff(Phase::LinkSetup, "HTTPS configure failed (link layer)");
      }
      break;
    }

    case Phase::Running:
      if (timeUp()) {
        const bool ok = performRequest();

        // Re-arm on a fixed 5s cadence, skipping any ticks that came due
        // while the blocking request ran -- do not queue them.
        const uint32_t now = millis();
        do { g_dueMs += kIntervalMs; } while ((int32_t)(now - g_dueMs) >= 0);

        if (ok) {
          g_fails   = 0;
          g_recover = 0;
          clearBackoff();
          setState("ONLINE");
        } else if (++g_fails >= kFailsBeforeRecover) {
          g_phase = Phase::Recover;
        }
      }
      break;

    case Phase::Recover: {
      setState("RECOVERING");
      g_recover++;
      Serial.printf("\n[recover] attempt %lu -- probing link layers (consecutive fails: %lu)\n",
                    (unsigned long)g_recover, (unsigned long)g_fails);
      const Recover r = probeAndRecover();
      if (r == Recover::Recovered) {
        g_fails = 0;
        clearBackoff();
        g_phase = Phase::HttpsSetup;             // re-assert QHTTPCFG / QSSLCFG
      } else if (r == Recover::LinkHealthy) {
        setState("LINK-OK / REQUEST-FAILING");
        Serial.println(F("[recover] AT + registration + PDP all healthy, yet requests keep "
                         "failing. Looks like a server-side or certificate/authentication "
                         "problem, not connectivity. Modem NOT reset, TLS mode NOT changed. "
                         "Backing off 30s and retrying."));
        g_fails  = 0;                            // avoid a tight fail->recover spin
        g_dueMs  = millis() + kBackoff[kBackoffCount - 1];
        g_resume = Phase::Running;
        g_phase  = Phase::Backoff;
      } else {
        setState("OFFLINE");
        enterBackoff(Phase::Recover, "link still down after recovery attempt");
      }
      break;
    }

    case Phase::Backoff:
      if (timeUp()) {
        Serial.println(F("[backoff] wait elapsed -- resuming."));
        g_phase = g_resume;
      }
      break;
  }

  delay(10);
}
