#include <Arduino.h>
#include <HardwareSerial.h>
#include "QuectelModem.h"
#include "QuectelHttpsClient.h"
// Build-generated (gitignored): embeds certs/https_test/{ca.crt,client1.crt,
// client1.key} as C++ string literals -> kHttpsTestCaCert / kHttpsTestClientCrt
// / kHttpsTestClientKey. See tools/generate_certs_header.py and
// lib/QuectelHttpsClient/README.md.
#include "QuectelCerts.generated.h"

using namespace QuectelHttpsNS;

// ---------------------------------------------------------------------------
// TLS-mode test endpoints (thingsnode-https-test bundle). Direct-IP; the
// server certificate's SAN covers IP 185.2.101.222, so CA verification works
// without a host name. Verified from a workstation with curl/openssl before
// touching firmware:
//   3006 /test  no server verification    -> HTTP 200 {"listener":"no-verify"}
//   3007 /test  CA/server verification     -> HTTP 200 {"listener":"ca-verify"}
//   3008 /test  mutual TLS                 -> HTTP 200 {"listener":"mtls", clientCertificateVerified:true}
//   3008 /test  with NO client cert        -> TLS alert "certificate required", no HTTP response
// These replace the old mosquitto.thingsnode.cc:3005/3006/3007 URLs. They are
// NOT the OTA metadata/firmware URLs (those live in src/main.cpp, untouched).
// ---------------------------------------------------------------------------
static const char* kUrlNoVerify = "https://185.2.101.222:3006/test";
static const char* kUrlServerVerify = "https://185.2.101.222:3007/test";
static const char* kUrlMutualTls = "https://185.2.101.222:3008/test";

static HardwareSerial ModemSerial(2);
static QuectelModem modem(ModemSerial);
static QuectelHttpsClient https(modem, /*pdpContextId=*/1);

static int passCount = 0;
static int failCount = 0;

static void expect(bool condition, const String& label) {
  Serial.println(String(condition ? "[PASS] " : "[FAIL] ") + label);
  if (condition) passCount++; else failCount++;
}

// Runs one GET against `url` under `mode` and reports pass/fail.
// `expectSuccess` = false marks this as a negative test (success is the
// failure in that case).
static bool runGetTest(const char* label, HttpsSecurityMode mode, const String& url, bool expectSuccess) {
  Serial.println();
  Serial.println("==================================================");
  Serial.println(String("TEST: ") + label);
  Serial.println("==================================================");

  https.setSecurityMode(mode);
  bool ok = https.configure();
  if (ok) {
    String body;
    int httpCode = 0;
    ok = https.get(url, body, httpCode, 20000);
    if (ok) {
      Serial.println("[TEST] HTTP " + String(httpCode) + ", " + String(body.length()) + " bytes:");
      Serial.println(body.substring(0, 400));
    }
    https.stop();
  }

  const bool testPassed = (ok == expectSuccess);
  expect(testPassed, String(label) + (expectSuccess ? " (expected success)" : " (expected failure)") +
                        " -> " + (ok ? "request succeeded" : "request failed: " + https.lastError()));
  return testPassed;
}

void setup() {
  Serial.begin(115200);
  delay(2000);
  Serial.println();
  Serial.println(F("=================================================="));
  Serial.println(F(" QuectelHttpsClient TLS-mode test app"));
  Serial.println(F(" endpoints: 185.2.101.222:3006/3007/3008 /test"));
  Serial.println(F("=================================================="));

  modem.begin();
  if (!modem.ensureReady(30000) || !modem.waitSimReady(10000) ||
      !modem.waitNetworkRegistered(60000) || !modem.activatePdp(1, 30000)) {
    Serial.println(F("[TEST] Modem bring-up failed. Halting."));
    while (true) delay(1000);
  }
  Serial.println(F("[TEST] Modem ready.\n"));

  // --- Isolation from MQTT/OTA -----------------------------------------
  // MQTT (production firmware) owns SSL contexts 1/2 and UFS files
  // client.crt / client.key at mTLS port 8884; QuectelOTA's transport owns
  // context 1 and UFS ca.pem. Give this test its own contexts (3/4/5) and
  // its own "htls_"-prefixed UFS files so nothing here reads or overwrites
  // that shared state. The client identity happens to be the same one the
  // broker authorises, but it is uploaded under a distinct name.
  https.setSslContextIds(/*noVerify=*/3, /*serverVerify=*/4, /*mutualTls=*/5);
  https.setCertFilenames("htls_ca.pem", "htls_client.crt", "htls_client.key");
  // Keep the negative-path runs from taking minutes: 1 retry (2 attempts).
  https.setMaxRetries(1);

  https.setCaCert(kHttpsTestCaCert);
  https.setClientCert(kHttpsTestClientCrt);
  https.setClientKey(kHttpsTestClientKey);

  // ---- Positive tests: one per security mode -----------------------
  runGetTest("Mode 1: NoVerification (port 3006)", HttpsSecurityMode::NoVerification,
             kUrlNoVerify, true);

  runGetTest("Mode 2: ServerVerification (port 3007)", HttpsSecurityMode::ServerVerification,
             kUrlServerVerify, true);

  runGetTest("Mode 3: MutualTLS (port 3008)", HttpsSecurityMode::MutualTLS,
             kUrlMutualTls, true);

  // ---- Negative tests -------------------------------------------------
  // These deliberately misconfigure the client and expect configure()/get()
  // to fail, not succeed. None of them must silently downgrade to a
  // no-verification connection.

  // Port 3007 without a CA: clear it before configuring.
  https.setCaCert("");
  runGetTest("Negative: ServerVerification with NO CA (port 3007)",
             HttpsSecurityMode::ServerVerification, kUrlServerVerify, false);
  https.setCaCert(kHttpsTestCaCert); // restore for subsequent tests

  // Port 3008 without client.crt.
  https.setClientCert("");
  runGetTest("Negative: MutualTLS with NO client cert (port 3008)",
             HttpsSecurityMode::MutualTLS, kUrlMutualTls, false);
  https.setClientCert(kHttpsTestClientCrt);

  // Port 3008 without client.key.
  https.setClientKey("");
  runGetTest("Negative: MutualTLS with NO client key (port 3008)",
             HttpsSecurityMode::MutualTLS, kUrlMutualTls, false);
  https.setClientKey(kHttpsTestClientKey);

  // Port 3008 with client.key replaced by unrelated PEM (the CA cert, which
  // is a valid PEM but definitely not the key that matches client1.crt).
  https.setClientKey(kHttpsTestCaCert);
  runGetTest("Negative: MutualTLS with MISMATCHED client key (port 3008)",
             HttpsSecurityMode::MutualTLS, kUrlMutualTls, false);
  https.setClientKey(kHttpsTestClientKey);

  // Wrong (but perfectly valid) CA: ISRG Root X1. The 185.2.101.222 server
  // cert is issued by ThingsNode-CA and does NOT chain to it, so server
  // verification must fail. This also proves the client actually re-loads a
  // changed CA into the SSL context rather than reusing a previously-parsed
  // one (Mode 2 above just succeeded with the correct CA under the same
  // htls_ca.pem name / context 4).
  https.setCaCert(kCaPemCert);
  runGetTest("Negative: ServerVerification with WRONG CA / ISRG Root X1 (port 3007)",
             HttpsSecurityMode::ServerVerification, kUrlServerVerify, false);
  https.setCaCert(kHttpsTestCaCert);

  Serial.println();
  Serial.println("==================================================");
  Serial.println("SUMMARY: " + String(passCount) + " passed, " + String(failCount) + " failed");
  Serial.println("==================================================");
}

void loop() {
  delay(1000);
}
