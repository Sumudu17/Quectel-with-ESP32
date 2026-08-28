#pragma once

#include <Arduino.h>
#include <HardwareSerial.h>
#include <MD5Builder.h>
#include "QuectelModem.h"
#include "QuectelHttpsClient.h"

// High-level OTA orchestrator: fetches JSON metadata over HTTPS, then
// streams the firmware binary from the Quectel modem chunk-by-chunk via
// AT+QHTTPGETEX/AT+QHTTPREAD, verifying each chunk's MD5 and the full
// firmware MD5 before ever activating the new OTA partition. The firmware
// is never buffered whole in RAM -- each UART read is fed straight into
// the ESP32 OTA writer and the running MD5 contexts.
namespace QuectelOTANS {

enum class OtaStage {
  Idle,
  ModemInit,
  CheckingMetadata,
  DownloadingMetadata,
  MetadataInvalid,
  StartingOta,
  DownloadingChunk,
  VerifyingChunk,
  RetryingChunk,
  VerifyingFirmware,
  Success,
  Failed,
  Restarting,
};

enum class OtaResult {
  Success,
  ErrModemNotReady,
  ErrSimNotReady,
  ErrNetworkNotRegistered,
  ErrPdpActivation,
  ErrHttpsConfig,
  ErrMetadataDownload,
  ErrMetadataInvalid,
  ErrOtaBegin,
  ErrChunkDownload,
  ErrChunkMd5Mismatch,
  ErrFirmwareMd5Mismatch,
  ErrOtaWrite,
  ErrOtaEnd,
};

const char* toString(OtaStage stage);
const char* toString(OtaResult result);

struct ChunkMeta {
  uint32_t index;
  uint32_t offset;
  uint32_t size;
  String md5; // lowercase hex, 32 chars
};

struct FirmwareMetadata {
  String version;
  String firmwareUrl;
  uint32_t firmwareSize = 0;
  uint32_t chunkSize = 0;
  uint32_t totalChunks = 0;
  String firmwareMd5; // lowercase hex, 32 chars
  ChunkMeta* chunks = nullptr; // heap-allocated array, owned by FirmwareMetadata
  uint32_t chunkCount = 0;

  ~FirmwareMetadata() { clear(); }
  void clear() {
    delete[] chunks;
    chunks = nullptr;
    chunkCount = 0;
  }
};

// status, human-readable message, and optional progress (0-100, or -1 if n/a)
typedef void (*OtaStatusCallback)(OtaStage stage, const String& message, int progressPct, void* userData);

class QuectelOTA {
public:
  // CA certificate (PEM) used to verify the OTA server's TLS certificate.
  // Must be set before begin() for the HTTPS ServerVerification context to
  // configure successfully. See lib/QuectelHttpsClient/README.md.
  void setCaCert(const char* pem) { httpsClient.setCaCert(pem); }

  explicit QuectelOTA(HardwareSerial& modemSerial,
                       uint8_t pwrKeyPin = QUECTEL_MODEM_PWRKEY_PIN,
                       int8_t rxPin = QUECTEL_MODEM_RX_PIN,
                       int8_t txPin = QUECTEL_MODEM_TX_PIN,
                       uint32_t baud = QUECTEL_MODEM_BAUD);

  // Brings the modem up: UART, power-on-if-needed, SIM, network, PDP,
  // HTTPS context. Safe to call once at startup.
  bool begin();

  // Full OTA flow against a firmware_info.php-style metadata URL. Returns
  // once the process has fully succeeded (and is about to restart) or
  // fully failed (existing firmware untouched).
  OtaResult update(const String& metadataUrl);

  void onStatus(OtaStatusCallback cb, void* userData = nullptr);

  // Max retries per chunk before aborting the whole OTA (default 3).
  void setMaxChunkRetries(uint8_t retries) { maxChunkRetries = retries; }

  // Bytes per physical AT+QHTTPGETEX/QHTTPREAD transaction (default 8192).
  // Metadata chunk_size may be larger (e.g. 262144); each metadata chunk is
  // internally split into transactions of this size.
  void setSubChunkSize(uint32_t bytes) { modem.setSubChunkSize(bytes); }

  // Size of the small streaming buffer used between UART reads and the
  // OTA writer / MD5 updates (default 2048 bytes). Does not need to match
  // subChunkSize.
  void setStreamBufferSize(uint32_t bytes) { streamBufferSize = bytes; }

  // If true (default), rewrite an https:// firmware_url to http:// before
  // downloading firmware bytes. This modem's TLS stack was found (by
  // direct comparison: identical byte range over plain HTTP succeeds
  // every time, over HTTPS it reproducibly stalls ~6KB in) to have a
  // TLS-specific fault against at least one real-world server, while its
  // plain-HTTP transfer path is reliable. Firmware integrity does not
  // depend on transport security here: every chunk and the full image are
  // MD5-verified before the OTA partition is ever activated, so this
  // trades transport confidentiality (not integrity) for reliability.
  // firmware_info.php itself is still fetched over whatever scheme the
  // caller passes to update() -- only the firmware binary URL is affected.
  void setPreferPlainHttpForFirmware(bool enable) { preferPlainHttpForFirmware = enable; }

  // Debug-only verbose output: raw AT command traffic (every command sent
  // and every byte the modem responds with) plus the raw JSON metadata
  // response body. Defaults to on (matches this library's existing
  // behavior); call setDebugMode(false) for production use to keep the
  // serial log to high-level [OTA]/[APP] status lines only. Toggling this
  // only changes what gets printed -- no functional behavior changes.
  void setDebugMode(bool enable);

  QuectelModem& getModem() { return modem; }

private:
  static constexpr uint8_t kPdpContextId = 1;

  QuectelModem modem;
  // OTA's HTTPS transport now goes through the shared, reusable
  // QuectelHttpsClient (see lib/QuectelHttpsClient/) in ServerVerification
  // mode (SSL context 1, CA-pinned) instead of QuectelModem's old
  // ad-hoc configureHttps(). The chunk-download / MD5 / flash-write
  // workflow below (processChunk, update()) is unchanged -- only the
  // transport call each of those makes underneath it changed.
  QuectelHttpsNS::QuectelHttpsClient httpsClient;
  OtaStatusCallback statusCb = nullptr;
  void* statusUserData = nullptr;
  uint8_t maxChunkRetries = 3;
  uint32_t streamBufferSize = 2048;
  bool preferPlainHttpForFirmware = true;
  bool debugMode = true;

  void report(OtaStage stage, const String& message, int progressPct = -1);

  bool fetchMetadata(const String& url, FirmwareMetadata& meta);
  bool parseMetadata(const String& json, FirmwareMetadata& meta);
  bool validateMetadata(const FirmwareMetadata& meta);

  // Downloads+verifies+writes one chunk, with retry. `firmwareMd5Ctx` is
  // updated with every byte streamed, regardless of chunk retries (each
  // retry restarts the *chunk* MD5 only; the running full-firmware MD5 is
  // only advanced once a chunk is confirmed to avoid double-counting).
  OtaResult processChunk(const FirmwareMetadata& meta, const ChunkMeta& chunk,
                          MD5Builder& firmwareMd5Ctx);
};

} // namespace QuectelOTANS
