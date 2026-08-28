#include <Arduino.h>
#include <HardwareSerial.h>
#include "QuectelOTA.h"
// Build-generated (gitignored): embeds certs/ca.pem etc. as C++ strings.
// See tools/generate_certs_header.py and lib/QuectelHttpsClient/README.md.
#include "QuectelCerts.generated.h"

using namespace QuectelOTANS;

// EG800Z-CN wired to ESP32 hardware UART2 (see platformio.ini / QuectelPins.h
// for the ThingsNode_PCB_V1 pin map: RX=26, TX=27, PWRKEY=GPIO5).
static HardwareSerial ModemSerial(2);
static QuectelOTA ota(ModemSerial);

static const char* kMetadataUrl = "https://satraders.lilium.lk/bin/firmware_info.php";

void statusCallback(OtaStage stage, const String& message, int progressPct, void* /*userData*/) {
  if (progressPct >= 0) {
    Serial.printf("[APP] stage=%s progress=%d%% : %s\n", toString(stage), progressPct, message.c_str());
  }
}

void setup() {
  Serial.begin(115200);
  delay(2000);
  Serial.println();
  Serial.println(F("=================================================="));
  Serial.println(F(" QuectelOTA test app -- ESP32 + EG800Z-CN HTTP OTA"));
  Serial.println(F("=================================================="));

  ota.onStatus(statusCallback);
  // CA certificate the OTA HTTPS transport (ServerVerification / SSL
  // context 1) verifies the update server's certificate against.
  ota.setCaCert(kCaPemCert);
  ota.setMaxChunkRetries(3);
  ota.setSubChunkSize(4096 * 2);
  ota.setPreferPlainHttpForFirmware(false);
  // Debug mode: prints every raw AT command + modem response, and the raw
  // JSON metadata body. Set to false to silence all of that and keep only
  // the high-level [OTA]/[APP] status lines.
  ota.setDebugMode(true);

  if (!ota.begin()) {
    Serial.println(F("[APP] Modem bring-up failed. Halting."));
    while (true) delay(1000);
  }

  Serial.println(F("[APP] Modem ready. Starting OTA update check..."));
  OtaResult result = ota.update(kMetadataUrl);

  // Only reached on failure -- success path restarts the device inside update().
  Serial.print(F("[APP] OTA finished with result: "));
  Serial.println(toString(result));
}

void loop() {
  delay(1000);
}
