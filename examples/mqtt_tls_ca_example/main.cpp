// Continuous MQTT test -- Method 3: MQTTS with server verification (port 8883).
//
//   Broker  : 185.2.101.222:8883
//   TLS     : enabled, TLS 1.2. The broker certificate IS verified against
//             the ThingsNode CA (Quectel QSSLCFG seclevel 1, cacert set,
//             ignorelocaltime 0 -> a valid modem clock is required and is
//             fetched via NITZ / AT+QLTS if not already set).
//   Auth    : none -- no MQTT username/password, no client certificate. The
//             8883 listener has require_certificate=false; this mode only
//             authenticates the broker, not the device.
//   Build   : pio run -e mqtt_tls_ca_example
//   Upload  : pio run -e mqtt_tls_ca_example -t upload
//   Monitor : pio device monitor -e mqtt_tls_ca_example     (COM3, 115200 8N1)
//
// Reuses QuectelModem + QuectelMqttClient unchanged. SSL context 2.

#include "QuectelModem.h"
#include "QuectelMqttClient.h"
#include "../mqtt_example_common.h"
#include "QuectelCerts.generated.h"

void setup() {
  MqttExampleConfig cfg = {};
  cfg.name       = "TlsServerVerify";
  cfg.mode       = MqttSecurityMode::TlsServerVerify;
  cfg.host       = "185.2.101.222";
  cfg.port       = 8883;
  cfg.clientId   = "eg800z-mqtt-tls-ca";
  cfg.username   = "";
  cfg.password   = "";
  cfg.subTopic   = "thingsnode/eg800z/tls/cmd";
  cfg.pubTopic   = "thingsnode/eg800z/tls/telemetry";
  cfg.caCert     = kHttpsTestCaCert;   // verify the broker against this CA
  cfg.clientCert = nullptr;            // no client cert (8883 does not require one)
  cfg.clientKey  = nullptr;
  cfg.sslCtxId   = 2;
  mqttExampleSetup(cfg);
}

void loop() {
  mqttExampleLoop();
}
