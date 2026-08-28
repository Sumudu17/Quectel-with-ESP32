#include <Arduino.h>
#include <HardwareSerial.h>
#include "QuectelModem.h"
#include "QuectelHttpsClient.h"
// Build-generated (gitignored): embeds certs/ca.pem, certs/client.crt,
// certs/client.key as C++ string literals. See
// tools/generate_certs_header.py and lib/QuectelHttpsClient/README.md.
#include "QuectelCerts.generated.h"

using namespace QuectelHttpsNS;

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
      Serial.println(body.substring(0, 300));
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
  Serial.println(F("=================================================="));

  modem.begin();
  if (!modem.ensureReady(30000) || !modem.waitSimReady(10000) ||
      !modem.waitNetworkRegistered(60000) || !modem.activatePdp(1, 30000)) {
    Serial.println(F("[TEST] Modem bring-up failed. Halting."));
    while (true) delay(1000);
  }
  Serial.println(F("[TEST] Modem ready.\n"));

  https.setCaCert(kCaPemCert);
  https.setClientCert(kClientCrtCert);
  https.setClientKey(kClientKeyCert);

  // ---- Positive tests: one per security mode -----------------------
  runGetTest("Mode 1: NoVerification (port 3005)", HttpsSecurityMode::NoVerification,
             "https://mosquitto.thingsnode.cc:3005/", true);

  runGetTest("Mode 2: ServerVerification (port 3006)", HttpsSecurityMode::ServerVerification,
             "https://mosquitto.thingsnode.cc:3006/", true);

  runGetTest("Mode 3: MutualTLS (port 3007)", HttpsSecurityMode::MutualTLS,
             "https://mosquitto.thingsnode.cc:3007/", true);

  // ---- Negative tests -------------------------------------------------
  // These deliberately misconfigure the client and expect configure()/get()
  // to fail, not succeed.

  // Port 3006 without ca.pem: clear the CA before configuring.
  https.setCaCert("");
  runGetTest("Negative: ServerVerification with NO ca.pem (port 3006)",
             HttpsSecurityMode::ServerVerification, "https://mosquitto.thingsnode.cc:3006/", false);
  https.setCaCert(kCaPemCert); // restore for subsequent tests

  // Port 3007 without client.crt.
  https.setClientCert("");
  runGetTest("Negative: MutualTLS with NO client.crt (port 3007)",
             HttpsSecurityMode::MutualTLS, "https://mosquitto.thingsnode.cc:3007/", false);
  https.setClientCert(kClientCrtCert);

  // Port 3007 without client.key.
  https.setClientKey("");
  runGetTest("Negative: MutualTLS with NO client.key (port 3007)",
             HttpsSecurityMode::MutualTLS, "https://mosquitto.thingsnode.cc:3007/", false);
  https.setClientKey(kClientKeyCert);

  // Port 3007 with client.key replaced by an unrelated key (CA cert content
  // used as a stand-in "wrong" key -- guaranteed not to match client.crt).
  https.setClientKey(kCaPemCert);
  runGetTest("Negative: MutualTLS with MISMATCHED client.key (port 3007)",
             HttpsSecurityMode::MutualTLS, "https://mosquitto.thingsnode.cc:3007/", false);
  https.setClientKey(kClientKeyCert);

  // Corrupted CA certificate (flip a byte inside a copy of the PEM).
  {
    static char corrupted[8192];
    strncpy(corrupted, kCaPemCert, sizeof(corrupted) - 1);
    corrupted[sizeof(corrupted) - 1] = '\0';
    // Flip a base64 character inside the certificate body (leaves the
    // ----BEGIN/END---- markers intact so it's still "PEM-shaped").
    for (size_t i = 0; i < sizeof(corrupted); i++) {
      if (isalnum((unsigned char)corrupted[i]) && i > 60) {
        corrupted[i] = (corrupted[i] == 'A') ? 'B' : 'A';
        break;
      }
    }
    https.setCaCert(corrupted);
    runGetTest("Negative: ServerVerification with CORRUPTED ca.pem (port 3006)",
               HttpsSecurityMode::ServerVerification, "https://mosquitto.thingsnode.cc:3006/", false);
    https.setCaCert(kCaPemCert);
  }

  Serial.println();
  Serial.println("==================================================");
  Serial.println("SUMMARY: " + String(passCount) + " passed, " + String(failCount) + " failed");
  Serial.println("==================================================");
}

void loop() {
  delay(1000);
}
