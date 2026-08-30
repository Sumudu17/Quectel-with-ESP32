#pragma once
//
// Shared scaffolding for the four MQTT examples (mqtt_tcp_example,
// mqtt_tls_no_verify_example, mqtt_tls_ca_example, mqtt_mtls_example).
//
// Each example's main.cpp fills in an MqttExampleConfig and calls
// mqttExampleSetup()/mqttExampleLoop() from its own setup()/loop(). Only one
// example .cpp is ever compiled per PlatformIO env (build_src_filter), so the
// file-scope objects here are single-instance in practice -- this mirrors how
// examples/https_*.cpp each carry their own modem/client objects, just without
// copy-pasting the whole reconnect state machine four times.
//
// Behaviour (matches the HTTPS examples): after a one-time modem bring-up +
// mqtt.configure() + connect() + subscribe(), it publishes one test message
// every 5 s forever, prints every received message, and on link loss probes
// AT / registration / PDP and rebuilds only what dropped, with a non-blocking
// 5/10/20/30 s backoff. It never resets the modem for an ordinary MQTT
// failure and never weakens the TLS mode.

#include <Arduino.h>
#include <HardwareSerial.h>
#include <string.h>
#include "QuectelModem.h"
#include "QuectelMqttClient.h"

using namespace QuectelMqttNS;

struct MqttExampleConfig {
  const char*      name;        // human label, e.g. "TlsMutual"
  MqttSecurityMode mode;
  const char*      host;
  uint16_t         port;
  const char*      clientId;
  const char*      username;    // "" when the mode uses no MQTT username/password
  const char*      password;
  const char*      subTopic;
  const char*      pubTopic;
  const char*      caCert;      // nullptr when not needed for this mode
  const char*      clientCert;  // nullptr when not needed
  const char*      clientKey;   // nullptr when not needed
  uint8_t          sslCtxId;    // ignored for PlainTcp
};

namespace {

MqttExampleConfig g_cfg;

HardwareSerial     g_modemSerial(2);
QuectelModem       g_modem(g_modemSerial);
QuectelMqttClient  g_mqtt(g_modem, /*clientIdx=*/0, /*pdpContextId=*/1);

// ---- tunables (same shape as the HTTPS examples) -------------------------
const uint32_t kPublishIntervalMs   = 5000;
const uint8_t  kFailsBeforeRecover  = 2;
const uint32_t kBackoff[]           = {5000, 10000, 20000, 30000};
const uint8_t  kBackoffCount        = sizeof(kBackoff) / sizeof(kBackoff[0]);

enum class Phase : uint8_t { LinkSetup, MqttSetup, Running, Recover, Backoff };

Phase       g_phase   = Phase::LinkSetup;
Phase       g_resume  = Phase::LinkSetup;
uint32_t    g_dueMs   = 0;
uint32_t    g_pubNum  = 0;
uint32_t    g_rxNum   = 0;
uint32_t    g_fails   = 0;
uint8_t     g_boIdx   = 0;
uint32_t    g_recover = 0;
const char* g_state   = "INIT";
bool        g_uartUp  = false;

bool timeUp()       { return (int32_t)(millis() - g_dueMs) >= 0; }
void clearBackoff() { g_boIdx = 0; }

void setConnState(const char* s) {
  if (strcmp(s, g_state) != 0) {
    g_state = s;
    Serial.print(F("[state] connection = "));
    Serial.println(s);
  }
}

void enterBackoff(Phase resume, const char* why) {
  const uint32_t d = kBackoff[g_boIdx < kBackoffCount ? g_boIdx : kBackoffCount - 1];
  Serial.printf("[backoff] %s -- next attempt in %lus (step %u/%u, recoveries so far %lu)\n",
                why, (unsigned long)(d / 1000), (unsigned)(g_boIdx + 1),
                (unsigned)kBackoffCount, (unsigned long)g_recover);
  g_dueMs  = millis() + d;
  if (g_boIdx < kBackoffCount - 1) g_boIdx++;
  g_resume = resume;
  g_phase  = Phase::Backoff;
}

// A configure() failure here is a certificate / TLS-context problem, not a
// connectivity problem -- do not reset anything.
bool looksLikeTlsIssue(MqttState s) {
  return s == MqttState::CheckCertificates ||
         s == MqttState::UploadCertificates ||
         s == MqttState::ConfigureSslContext;
}

void onMqttMessage(const char* topic, const uint8_t* payload, size_t len, void*) {
  g_rxNum++;
  Serial.printf("\n<<<< MQTT message #%lu  topic=\"%s\"  %u bytes\n",
                (unsigned long)g_rxNum, topic, (unsigned)len);
  Serial.print(F("     payload: "));
  Serial.write(payload, len);
  Serial.println();
}

// ---- link bring-up / probing (same as the HTTPS examples) --------------
bool bringUpModem() {
  if (!g_uartUp) { g_modem.begin(); g_uartUp = true; }
  Serial.println(F("[link] bringing up: AT / SIM / network / PDP ..."));
  if (!g_modem.ensureReady(30000))           { Serial.println(F("[link] FAIL: no AT response")); return false; }
  if (!g_modem.waitSimReady(10000))          { Serial.println(F("[link] FAIL: SIM not ready"));  return false; }
  if (!g_modem.waitNetworkRegistered(60000)) { Serial.println(F("[link] FAIL: not registered")); return false; }
  if (!g_modem.activatePdp(1, 30000))        { Serial.println(F("[link] FAIL: PDP activation")); return false; }
  Serial.println(F("[link] OK: SIM + network + PDP context 1 up"));
  return true;
}

bool probeRegistered() {
  String r;
  bool creg = false, cgatt = false;
  if (g_modem.sendRawCommand("AT+CREG?", r, 5000)) {
    int i = r.indexOf("+CREG:");
    if (i >= 0) {
      int c = r.indexOf(',', i);
      if (c > 0) { int s = r.substring(c + 1).toInt(); creg = (s == 1 || s == 5); }
    }
  }
  if (g_modem.sendRawCommand("AT+CGATT?", r, 5000)) cgatt = (r.indexOf("+CGATT: 1") >= 0);
  return creg && cgatt;
}

bool probePdpActive() {
  String r;
  if (!g_modem.sendRawCommand("AT+QIACT?", r, 5000)) return false;
  return r.indexOf("+QIACT: 1,1") >= 0;
}

enum class Recover : uint8_t { Recovered, LinkHealthy, StillDown };

Recover probeAndRecover() {
  bool changed = false;
  String r;

  const bool atOk = g_modem.sendRawCommand("AT", r, 2000);
  Serial.printf("[recover]   modem AT ........ %s\n", atOk ? "OK" : "NO RESPONSE");
  if (!atOk) {
    if (!g_modem.ensureReady(30000))  return Recover::StillDown;
    if (!g_modem.waitSimReady(10000)) return Recover::StillDown;
    changed = true;
  }

  const bool reg = probeRegistered();
  Serial.printf("[recover]   registration ... %s\n", reg ? "OK" : "DOWN");
  if (!reg || changed) {
    if (!g_modem.waitNetworkRegistered(60000)) return Recover::StillDown;
    changed = true;
  }

  const bool pdp = probePdpActive();
  Serial.printf("[recover]   PDP context 1 .. %s\n", pdp ? "ACTIVE" : "DOWN");
  if (!pdp || changed) {
    if (!g_modem.bouncePdp(1, 30000)) return Recover::StillDown;
    changed = true;
  }

  if (changed) {
    Serial.println(F("[recover] link layer restored -- will re-run mqtt.configure()/connect() "
                     "(no cert re-upload; modem UFS is non-volatile)."));
    return Recover::Recovered;
  }
  return Recover::LinkHealthy;
}

void applyCertsAndConfig() {
  g_mqtt.setSecurityMode(g_cfg.mode);
  g_mqtt.setSslContextId(g_cfg.sslCtxId);
  g_mqtt.setBroker(g_cfg.host, g_cfg.port);
  g_mqtt.setClientId(g_cfg.clientId);
  if (g_cfg.username && g_cfg.username[0]) g_mqtt.setCredentials(g_cfg.username, g_cfg.password);
  if (g_cfg.caCert)     g_mqtt.setCaCert(g_cfg.caCert);
  if (g_cfg.clientCert) g_mqtt.setClientCert(g_cfg.clientCert);
  if (g_cfg.clientKey)  g_mqtt.setClientKey(g_cfg.clientKey);
}

bool mqttBringUp() {
  setConnState("CONFIGURING");
  applyCertsAndConfig();
  if (!g_mqtt.configure()) return false;
  setConnState("CONNECTING-MQTT");
  if (!g_mqtt.connect()) return false;
  setConnState("SUBSCRIBING");
  if (!g_mqtt.subscribe(g_cfg.subTopic, 1)) return false;
  Serial.printf("[mqtt] subscribed to \"%s\"\n", g_cfg.subTopic);
  return true;
}

void doPublish() {
  g_pubNum++;
  char msg[96];
  snprintf(msg, sizeof(msg), "%s #%lu @%lums from EG800Z",
           g_cfg.name, (unsigned long)g_pubNum, (unsigned long)millis());
  Serial.println();
  Serial.printf(">>>> publish #%lu  topic=\"%s\"\n", (unsigned long)g_pubNum, g_cfg.pubTopic);
  Serial.printf("     mode=%s state=%s\n", g_cfg.name, g_state);
  const uint32_t t0 = millis();
  const bool ok = g_mqtt.publish(g_cfg.pubTopic, msg, /*qos=*/1, /*retain=*/false);
  const uint32_t dt = millis() - t0;
  if (ok) {
    Serial.printf("     result: OK   %lums   \"%s\"\n", (unsigned long)dt, msg);
  } else {
    Serial.printf("     result: FAIL   state=%s   %lums\n", toString(g_mqtt.lastState()), (unsigned long)dt);
    Serial.printf("     error : %s\n", g_mqtt.lastError().c_str());
  }
}

// ---- entry points the example main.cpp calls ---------------------------
void mqttExampleSetup(const MqttExampleConfig& cfg) {
  g_cfg = cfg;
  Serial.begin(115200);
  delay(2000);
  Serial.println();
  Serial.println(F("=================================================="));
  Serial.printf (" MQTT continuous test -- mode: %s\n", g_cfg.name);
  Serial.printf (" broker   : %s:%u\n", g_cfg.host, g_cfg.port);
  Serial.printf (" sub/pub  : %s  |  %s\n", g_cfg.subTopic, g_cfg.pubTopic);
  Serial.println(F(" one publish every 5s; auto-reconnect on link loss"));
  Serial.println(F("=================================================="));

  g_mqtt.onMessage(onMqttMessage);
  g_mqtt.setKeepAlive(60);

  g_phase = Phase::LinkSetup;
  g_dueMs = millis();
}

void mqttExampleLoop() {
  // Pump URCs every iteration so +QMTRECV / +QMTSTAT are seen promptly.
  g_mqtt.loop();

  switch (g_phase) {

    case Phase::LinkSetup:
      setConnState("CONNECTING");
      if (bringUpModem()) { clearBackoff(); g_phase = Phase::MqttSetup; }
      else { g_recover++; enterBackoff(Phase::LinkSetup, "modem/network bring-up failed"); }
      break;

    case Phase::MqttSetup: {
      if (mqttBringUp()) {
        clearBackoff();
        setConnState("ONLINE");
        g_dueMs = millis();               // first publish immediately
        g_phase = Phase::Running;
        break;
      }
      const MqttState st = g_mqtt.lastState();
      Serial.printf("[mqtt] bring-up FAILED at state=%s err=\"%s\"\n",
                    toString(st), g_mqtt.lastError().c_str());
      g_recover++;
      if (looksLikeTlsIssue(st)) {
        Serial.println(F("[mqtt] certificate / TLS-context failure -- NOT a link fault. "
                         "TLS mode preserved, modem NOT reset. Retrying slowly (30s)."));
        g_dueMs  = millis() + kBackoff[kBackoffCount - 1];
        g_resume = Phase::MqttSetup;
        g_phase  = Phase::Backoff;
      } else {
        enterBackoff(Phase::LinkSetup, "MQTT bring-up failed (link layer)");
      }
      break;
    }

    case Phase::Running:
      if (!g_mqtt.isConnected()) {
        Serial.println(F("[mqtt] connection lost (URC) -- entering recovery."));
        g_phase = Phase::Recover;
        break;
      }
      if (timeUp()) {
        doPublish();
        const uint32_t now = millis();
        do { g_dueMs += kPublishIntervalMs; } while ((int32_t)(now - g_dueMs) >= 0);
        if (g_mqtt.isConnected() && g_mqtt.lastState() != MqttState::Failed) {
          g_fails = 0; g_recover = 0; clearBackoff(); setConnState("ONLINE");
        } else if (++g_fails >= kFailsBeforeRecover) {
          g_phase = Phase::Recover;
        }
      }
      break;

    case Phase::Recover: {
      setConnState("RECOVERING");
      g_recover++;
      Serial.printf("\n[recover] attempt %lu -- probing link layers (consecutive fails: %lu)\n",
                    (unsigned long)g_recover, (unsigned long)g_fails);
      g_mqtt.disconnect();               // tear down the stale MQTT session
      const Recover r = probeAndRecover();
      if (r == Recover::Recovered || r == Recover::LinkHealthy) {
        g_fails = 0; clearBackoff();
        g_phase = Phase::MqttSetup;      // re-run configure()/connect()/subscribe()
      } else {
        setConnState("OFFLINE");
        enterBackoff(Phase::Recover, "link still down after recovery attempt");
      }
      break;
    }

    case Phase::Backoff:
      if (timeUp()) { Serial.println(F("[backoff] wait elapsed -- resuming.")); g_phase = g_resume; }
      break;
  }

  delay(10);
}

} // namespace
