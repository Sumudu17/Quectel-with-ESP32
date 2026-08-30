// Standalone HTTPS test -- Mode: mutual TLS (Quectel SSL seclevel 2).
//
//   Endpoint : https://185.2.101.222:3008/test
//   Build    : pio run -e https_mtls
//   Upload   : pio run -e https_mtls -t upload
//   Monitor  : pio device monitor -e https_mtls              (COM3, 115200 8N1)
//
// Self-contained: brings the modem up, presents the embedded ESP32-Client
// certificate + key, verifies the server against the embedded ThingsNode-CA,
// runs this one GET, prints the HTTP status / body / errors. Reuses the
// shared QuectelHttpsClient + QuectelModem libraries. src/main.cpp (OTA) is
// not touched.

#include <Arduino.h>
#include <HardwareSerial.h>
#include "QuectelModem.h"
#include "QuectelHttpsClient.h"
// Build-generated (gitignored): kHttpsTestCaCert / kHttpsTestClientCrt /
// kHttpsTestClientKey from certs/https_test/*.
#include "QuectelCerts.generated.h"

using namespace QuectelHttpsNS;

static const char* kUrl = "https://185.2.101.222:3008/test";

static HardwareSerial ModemSerial(2);
static QuectelModem modem(ModemSerial);
static QuectelHttpsClient https(modem, /*pdpContextId=*/1);

static void bringUpModem() {
  modem.begin();
  if (!modem.ensureReady(30000) || !modem.waitSimReady(10000) ||
      !modem.waitNetworkRegistered(60000) || !modem.activatePdp(1, 30000)) {
    Serial.println(F("[TEST] Modem bring-up failed. Halting."));
    while (true) delay(1000);
  }
  Serial.println(F("[TEST] Modem ready.\n"));
}

static void runRequest() {
  Serial.println(F("=================================================="));
  Serial.print(F("MODE: MutualTLS\nURL : "));
  Serial.println(kUrl);
  Serial.println(F("=================================================="));

  https.setSecurityMode(HttpsSecurityMode::MutualTLS);
  if (!https.configure()) {
    Serial.print(F("[RESULT] FAIL - configure(): "));
    Serial.println(https.lastError());
    return;
  }

  String body;
  int httpCode = 0;
  const bool ok = https.get(kUrl, body, httpCode, 20000);
  https.stop();

  if (ok) {
    Serial.printf("[RESULT] PASS - HTTP %d, %u bytes\n", httpCode, (unsigned)body.length());
    Serial.println(F("---- response body ----"));
    Serial.println(body);
    Serial.println(F("-----------------------"));
  } else {
    Serial.printf("[RESULT] FAIL - HTTP %d, error: %s\n", httpCode, https.lastError().c_str());
  }
}

void setup() {
  Serial.begin(115200);
  delay(2000);
  Serial.println();
  Serial.println(F("=================================================="));
  Serial.println(F(" HTTPS test - Mode: MutualTLS (port 3008)"));
  Serial.println(F("=================================================="));

  bringUpModem();

  // SSL context 5 + CA + client cert/key. Contexts 3/4/5 and htls_ file
  // names keep this test off the contexts / UFS files MQTT and OTA use.
  https.setSslContextIds(/*noVerify=*/3, /*serverVerify=*/4, /*mutualTls=*/5);
  https.setCertFilenames("htls_ca.pem", "htls_client.crt", "htls_client.key");
  https.setMaxRetries(1);
  https.setCaCert(kHttpsTestCaCert);
  https.setClientCert(kHttpsTestClientCrt);
  https.setClientKey(kHttpsTestClientKey);

  runRequest();
  Serial.println(F("\n[TEST] Done."));
}

void loop() {
  delay(1000);
}
