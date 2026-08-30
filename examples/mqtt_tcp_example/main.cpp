// Continuous MQTT test -- Method 1: MQTT over plain TCP (port 1883).
//
//   Broker  : 185.2.101.222:1883
//   Auth    : MQTT username / password (admin) -- broker listener 1883 has
//             allow_anonymous=false + password_file, so a missing or wrong
//             password is rejected at CONNECT.
//   TLS     : none.
//   Build   : pio run -e mqtt_tcp_example
//   Upload  : pio run -e mqtt_tcp_example -t upload
//   Monitor : pio device monitor -e mqtt_tcp_example        (COM3, 115200 8N1)
//
// Self-contained: brings up the modem, connects, subscribes to a test topic,
// publishes one message every 5 s, prints every received message, and
// auto-reconnects on link loss. Reuses QuectelModem + QuectelMqttClient
// unchanged. src/main.cpp (OTA) is excluded from this env.

#include "QuectelModem.h"
#include "QuectelMqttClient.h"
#include "../mqtt_example_common.h"

void setup() {
  MqttExampleConfig cfg = {};
  cfg.name       = "PlainTcp";
  cfg.mode       = MqttSecurityMode::PlainTcp;
  cfg.host       = "185.2.101.222";
  cfg.port       = 1883;
  cfg.clientId   = "eg800z-mqtt-tcp";
  cfg.username   = "admin";
  cfg.password   = "admin#@321";
  cfg.subTopic   = "thingsnode/eg800z/tcp/cmd";
  cfg.pubTopic   = "thingsnode/eg800z/tcp/telemetry";
  cfg.caCert     = nullptr;
  cfg.clientCert = nullptr;
  cfg.clientKey  = nullptr;
  cfg.sslCtxId   = 2; // unused for PlainTcp
  mqttExampleSetup(cfg);
}

void loop() {
  mqttExampleLoop();
}
