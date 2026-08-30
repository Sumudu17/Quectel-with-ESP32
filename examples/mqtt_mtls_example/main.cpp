// Continuous MQTT test -- Method 4: MQTTS with mutual TLS (port 8883).
//
//   Broker  : 185.2.101.222:8883
//   TLS     : enabled, TLS 1.2. Mutual authentication (Quectel QSSLCFG
//             seclevel 2): the modem verifies the broker against the
//             ThingsNode CA AND presents its own client certificate + key.
//             The broker validates that client certificate against its CA.
//             ignorelocaltime 0 -> a valid modem clock is required (fetched
//             via NITZ / AT+QLTS if unset).
//             NOTE: the 8883 listener runs require_certificate=false (so
//             Methods 2 and 3, which send no client cert, can also use it),
//             therefore the client cert here is *validated when presented*
//             but not *demanded* by the broker. Listener 8884 is the
//             require_certificate=true variant if strict enforcement is
//             wanted -- just change cfg.port to 8884.
//   Auth    : no MQTT username / password -- the client certificate
//             (CN=ESP32-Client) is the identity.
//   Build   : pio run -e mqtt_mtls_example
//   Upload  : pio run -e mqtt_mtls_example -t upload
//   Monitor : pio device monitor -e mqtt_mtls_example       (COM3, 115200 8N1)
//
// Reuses QuectelModem + QuectelMqttClient unchanged. SSL context 2.

#include "QuectelModem.h"
#include "QuectelMqttClient.h"
#include "../mqtt_example_common.h"
#include "QuectelCerts.generated.h"

void setup() {
  MqttExampleConfig cfg = {};
  cfg.name       = "TlsMutual";
  cfg.mode       = MqttSecurityMode::TlsMutual;
  cfg.host       = "185.2.101.222";
  cfg.port       = 8883;   // 8884 = require_certificate=true variant
  cfg.clientId   = "eg800z-mqtt-mtls";
  cfg.username   = "";
  cfg.password   = "";
  cfg.subTopic   = "thingsnode/eg800z/mtls/cmd";
  cfg.pubTopic   = "thingsnode/eg800z/mtls/telemetry";
  cfg.caCert     = kHttpsTestCaCert;
  cfg.clientCert = kHttpsTestClientCrt;
  cfg.clientKey  = kHttpsTestClientKey;
  cfg.sslCtxId   = 2;
  mqttExampleSetup(cfg);
}

void loop() {
  mqttExampleLoop();
}
