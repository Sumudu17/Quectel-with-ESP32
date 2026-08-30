// Continuous MQTT test -- Method 2: MQTTS without server verification (port 8883).
//
//   Broker  : 185.2.101.222:8883
//   TLS     : enabled, TLS 1.2. The broker certificate is NOT verified
//             (Quectel QSSLCFG seclevel 0, ignorelocaltime 1).
//   Auth    : none -- no MQTT username/password, no client certificate. The
//             8883 listener has require_certificate=false, so the modem
//             connects with no certificate material at all.
//   Build   : pio run -e mqtt_tls_no_verify_example
//   Upload  : pio run -e mqtt_tls_no_verify_example -t upload
//   Monitor : pio device monitor -e mqtt_tls_no_verify_example  (COM3, 115200 8N1)
//
// Reuses QuectelModem + QuectelMqttClient unchanged. SSL context 2 (OTA uses
// ctx 1, the HTTPS test uses ctx 3-5).

#include "QuectelModem.h"
#include "QuectelMqttClient.h"
#include "../mqtt_example_common.h"

void setup() {
  MqttExampleConfig cfg = {};
  cfg.name       = "TlsNoVerify";
  cfg.mode       = MqttSecurityMode::TlsNoVerify;
  cfg.host       = "185.2.101.222";
  cfg.port       = 8883;
  cfg.clientId   = "eg800z-mqtt-tls-noverify";
  cfg.username   = "";     // no MQTT auth in TLS modes
  cfg.password   = "";
  cfg.subTopic   = "thingsnode/eg800z/tls/cmd";
  cfg.pubTopic   = "thingsnode/eg800z/tls/telemetry";
  cfg.caCert     = nullptr;   // server identity not checked
  cfg.clientCert = nullptr;   // 8883 does not require a client certificate
  cfg.clientKey  = nullptr;
  cfg.sslCtxId   = 2;
  mqttExampleSetup(cfg);
}

void loop() {
  mqttExampleLoop();
}
