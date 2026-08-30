#pragma once

#include <Arduino.h>
#include "QuectelModem.h"

// Reusable MQTT / MQTTS layer on top of QuectelModem, mirroring the shape of
// lib/QuectelHttpsClient/. It supports four connection modes against the
// ThingsNode test broker (185.2.101.222):
//
//   PlainTcp        -> AT+QMTCFG="ssl",<i>,0        MQTT/TCP + username/password
//   TlsNoVerify     -> ssl=1, QSSLCFG seclevel 0    MQTTS, broker cert NOT checked
//   TlsServerVerify -> ssl=1, QSSLCFG seclevel 1    MQTTS, broker cert pinned to CA
//   TlsMutual       -> ssl=1, QSSLCFG seclevel 2    MQTTS, mutual TLS (CA+cert+key)
//
// This class owns everything specific to *how* the MQTT session is secured
// and driven -- certificate upload/bookkeeping to Quectel UFS, per-context
// AT+QSSLCFG, the AT+QMTCFG/QMTOPEN/QMTCONN/QMTSUB/QMTPUBEX sequence, and
// non-blocking +QMTRECV / +QMTSTAT / +QMTPING URC handling. It does not
// re-implement AT-command or UART plumbing: it reuses QuectelModem's private
// primitives (sendAtWaitOk, waitForToken, drainSerial, the raw
// HardwareSerial) via friendship -- exactly as QuectelHttpsClient does.
//
// configure()/connect()/subscribe()/publish() are sequential blocking steps
// (matching this codebase's synchronous AT design); loop() is the one
// non-blocking part -- it drains pending URCs and dispatches received
// messages, and must be called frequently from the sketch's loop().
//
// AT-command behaviour follows the Quectel MQTT Application Note
// (AT+QMTCFG/QMTOPEN/QMTCONN/QMTSUB/QMTPUBEX/QMTRECV, +QMTSTAT/+QMTPING) and
// the HTTP(S)/SSL Application Notes (AT+QFUPL, AT+QSSLCFG). Nothing is
// invented; the AT+QSSLCFG values (sslversion 3 = TLS 1.2, sni 1, ciphersuite
// 0XFFFF) are the ones already proven on EG800Z-CN hardware by
// QuectelHttpsClient.
namespace QuectelMqttNS {

enum class MqttSecurityMode {
  PlainTcp,
  TlsNoVerify,
  TlsServerVerify,
  TlsMutual,
};

enum class MqttState {
  InitializeModem,
  ActivatePdp,
  SynchronizeTime,
  CheckCertificates,
  UploadCertificates,
  ConfigureSslContext,
  ConfigureMqtt,
  OpenNetwork,
  ConnectBroker,
  Subscribe,
  Publish,
  Idle,          // configured + connected, pumping URCs in loop()
  Disconnected,  // link dropped (saw +QMTSTAT / +QMTPING failure)
  Failed,
};

const char* toString(MqttSecurityMode mode);
const char* toString(MqttState state);

class QuectelMqttClient {
public:
  // topic/payload are only valid for the duration of the callback. payload is
  // NOT NUL-terminated -- use len. Delivered from loop() when a +QMTRECV URC
  // is parsed.
  typedef void (*MessageCallback)(const char* topic, const uint8_t* payload,
                                  size_t len, void* userData);
  // Fired from loop()/connect()/disconnect() whenever the tracked state
  // changes -- handy for a sketch that just wants to print status.
  typedef void (*StateCallback)(MqttState state, void* userData);

  explicit QuectelMqttClient(QuectelModem& modemRef, uint8_t clientIdx = 0,
                             uint8_t pdpContextId = 1);

  // ---- security / TLS material -------------------------------------------
  void setSecurityMode(MqttSecurityMode mode);
  MqttSecurityMode getSecurityMode() const { return mode; }

  // PEM bytes, passed byte-for-byte to Quectel UFS (see QuectelHttpsClient
  // for the identical mechanism). CA is needed for TlsServerVerify/TlsMutual;
  // client cert+key for TlsMutual. They may also be supplied for TlsNoVerify:
  // this broker's 8883 listener has require_certificate=true, so the modem
  // must still present a client certificate even when it does not verify the
  // server -- setClientCert()/setClientKey() let it do so at seclevel 0.
  void setCaCert(const char* pem) { caCertPem = pem; certsDirty = true; }
  void setClientCert(const char* pem) { clientCertPem = pem; certsDirty = true; }
  void setClientKey(const char* pem) { clientKeyPem = pem; certsDirty = true; }

  // Quectel UFS file names for the CA / client cert / client key. Defaults
  // "mqtt_ca.pem" / "mqtt_client.crt" / "mqtt_client.key" -- prefixed so they
  // never collide with OTA's ca.pem/client.crt/client.key or the HTTPS
  // test's htls_* files on the same modem.
  void setCertFilenames(const char* ca, const char* clientCert, const char* clientKey) {
    caCertFile = ca;
    clientCertFile = clientCert;
    clientKeyFile = clientKey;
    certsDirty = true;
  }

  // SSL context id (AT+QSSLCFG / AT+QMTCFG="ssl", range 0-5). Default 2 --
  // OTA uses 1, the HTTPS test uses 3/4/5, so 2 is free for MQTT.
  void setSslContextId(uint8_t ctx) {
    sslCtxId = ctx;
    sslContextConfigured = false;
  }

  // ---- broker / session -------------------------------------------------
  void setBroker(const String& host, uint16_t port) { brokerHost = host; brokerPort = port; }
  void setClientId(const String& id) { clientId = id; }
  // Only sent by connect() in PlainTcp mode (methods 2-4 use no MQTT
  // username/password -- the client certificate is the identity).
  void setCredentials(const String& user, const String& pass) { username = user; password = pass; }
  void setKeepAlive(uint16_t seconds) { keepAliveSec = seconds; }
  void setCleanSession(bool clean) { cleanSession = clean; }

  // ---- callbacks ------------------------------------------------------
  void onMessage(MessageCallback cb, void* userData = nullptr) { msgCb = cb; msgCbUser = userData; }
  void onStateChange(StateCallback cb, void* userData = nullptr) { stateCb = cb; stateCbUser = userData; }

  // ---- lifecycle -----------------------------------------------------
  // InitializeModem..ConfigureMqtt for the current mode: verifies PDP is
  // active, validates modem time (verification modes only), uploads only the
  // certs that are missing/changed, runs AT+QSSLCFG for the context, then
  // AT+QMTCFG basics. Does NOT open or connect. Idempotent.
  bool configure();

  // AT+QMTOPEN then AT+QMTCONN. Returns true once +QMTCONN reports
  // "Connection Accepted". Safe to call again to reconnect.
  bool connect();

  bool subscribe(const String& topic, uint8_t qos = 1);
  bool unsubscribe(const String& topic);
  bool publish(const String& topic, const String& payload, uint8_t qos = 0, bool retain = false);

  // AT+QMTDISC + AT+QMTCLOSE (best effort).
  void disconnect();

  // Non-blocking URC pump. Call often from loop(). Parses +QMTRECV (dispatch
  // to onMessage), +QMTSTAT / +QMTPING (mark link lost -> isConnected() goes
  // false, state -> Disconnected). Returns the number of +QMTRECV messages
  // dispatched this call.
  int loop();

  bool isConnected() const { return connected; }
  MqttState lastState() const { return state; }
  const String& lastError() const { return lastErrorMsg; }
  int lastConnAckCode() const { return lastConnAck; } // +QMTCONN <ret_code>, -1 if none

  QuectelModem& getModem() { return modem; }

private:
  QuectelModem& modem;
  uint8_t clientIdx;
  uint8_t pdpContextId;
  uint8_t sslCtxId = 2;

  MqttSecurityMode mode = MqttSecurityMode::PlainTcp;
  MqttState state = MqttState::InitializeModem;
  String lastErrorMsg;
  bool connected = false;
  int lastConnAck = -1;
  uint16_t nextMsgId = 1;

  String brokerHost;
  uint16_t brokerPort = 1883;
  String clientId = "quectel-eg800z";
  String username;
  String password;
  uint16_t keepAliveSec = 60;
  bool cleanSession = true;

  const char* caCertPem = nullptr;
  const char* clientCertPem = nullptr;
  const char* clientKeyPem = nullptr;
  bool certsDirty = true;

  String caCertFile = "mqtt_ca.pem";
  String clientCertFile = "mqtt_client.crt";
  String clientKeyFile = "mqtt_client.key";

  // FNV-1a of the PEM last uploaded to UFS this boot, per slot
  // ([0]=CA [1]=client cert [2]=client key). 0 = nothing uploaded this boot
  // -> any same-named file on UFS is from a previous session and is deleted
  // and re-uploaded (size alone is never trusted). Mirrors QuectelHttpsClient.
  uint32_t uploadedPemHash[3] = {0, 0, 0};
  bool certsUploadedOk = false;
  bool sslContextConfigured = false;
  bool mqttConfigured = false;

  MessageCallback msgCb = nullptr;
  void* msgCbUser = nullptr;
  StateCallback stateCb = nullptr;
  void* stateCbUser = nullptr;

  // Rolling buffer for loop()'s line-oriented URC scan.
  String urcBuf;

  static uint32_t fnv1a(const char* s);

  bool usesTls() const { return mode != MqttSecurityMode::PlainTcp; }
  bool requiresCaCert() const {
    return mode == MqttSecurityMode::TlsServerVerify || mode == MqttSecurityMode::TlsMutual;
  }
  bool requiresClientCert() const { return mode == MqttSecurityMode::TlsMutual; }

  void setState(MqttState s);
  void logInfo(const String& s);
  void fail(MqttState atState, const String& message);

  bool stepInitializeModem();
  bool stepActivatePdp();
  bool stepSynchronizeTime();
  bool stepCheckAndUploadCertificates();
  bool stepConfigureSslContext();
  bool stepConfigureMqtt();

  // UFS + time helpers -- same approach as QuectelHttpsClient (kept local so
  // this library is self-contained; QuectelHttpsClient's copies are private).
  bool ufsUploadFile(const String& filename, const char* content);
  bool ufsDeleteFile(const String& filename);
  void ufsLogListing();
  bool ensureCertOnUfs(int slot, const String& filename, const char* pem);
  bool readCclkValid();
  bool syncModemTimeFromNetwork();

  // AT+QMT* helpers.
  bool waitQmtUrc(const char* prefix, String& line, uint32_t timeoutMs);
  bool sendQmtOpen();
  bool sendQmtConn();
  void handleUrcLine(const String& line, int& dispatched);
};

} // namespace QuectelMqttNS
