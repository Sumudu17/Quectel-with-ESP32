#include "QuectelOTA.h"
#include <ArduinoJson.h>
#include <MD5Builder.h>
#include <Update.h>
#include <esp_system.h>

namespace QuectelOTANS {

namespace {
constexpr uint32_t kAtTimeoutMs = 30000;
constexpr uint32_t kPdpTimeoutMs = 60000;
constexpr uint32_t kNetworkTimeoutMs = 60000;
constexpr uint32_t kMetadataTimeoutMs = 30000;
constexpr uint32_t kChunkTimeoutMs = 90000;

bool isHexMd5(const String& s) {
  if (s.length() != 32) return false;
  for (unsigned int i = 0; i < s.length(); i++) {
    if (!isHexadecimalDigit(s.charAt(i))) return false;
  }
  return true;
}

struct ChunkStreamCtx {
  MD5Builder* chunkMd5;
  MD5Builder* fullMd5;
  bool writeOk = true;
  uint32_t chunkBaseOffset = 0;   // absolute file offset where this chunk starts
  uint32_t bytesInChunk = 0;      // bytes streamed so far within this chunk
  uint32_t firmwareTotalSize = 0; // for overall percent calculation
};

bool chunkStreamCallback(const uint8_t* data, size_t len, void* userData) {
  ChunkStreamCtx* ctx = static_cast<ChunkStreamCtx*>(userData);
  uint8_t* mutableData = const_cast<uint8_t*>(data);

  ctx->chunkMd5->add(mutableData, (uint16_t)len);
  ctx->fullMd5->add(mutableData, (uint16_t)len);

  const size_t written = Update.write(mutableData, len);
  if (written != len) {
    Serial.println("[OTA][ERROR] Update.write short write: " + String(written) + "/" + String(len));
    ctx->writeOk = false;
    return false;
  }

  // Overall download progress, printed once per physical sub-chunk.
  ctx->bytesInChunk += len;
  const uint32_t absolutePos = ctx->chunkBaseOffset + ctx->bytesInChunk;
  const float percent = (absolutePos * 100.0f) / (float)ctx->firmwareTotalSize;
  Serial.println("[OTA] Progress: " + String(percent, 1) + "%  (" +
                  String(absolutePos) + "/" + String(ctx->firmwareTotalSize) + " bytes)");

  return true;
}

} // namespace

const char* toString(OtaStage stage) {
  switch (stage) {
    case OtaStage::Idle: return "Idle";
    case OtaStage::ModemInit: return "ModemInit";
    case OtaStage::CheckingMetadata: return "CheckingMetadata";
    case OtaStage::DownloadingMetadata: return "DownloadingMetadata";
    case OtaStage::MetadataInvalid: return "MetadataInvalid";
    case OtaStage::StartingOta: return "StartingOta";
    case OtaStage::DownloadingChunk: return "DownloadingChunk";
    case OtaStage::VerifyingChunk: return "VerifyingChunk";
    case OtaStage::RetryingChunk: return "RetryingChunk";
    case OtaStage::VerifyingFirmware: return "VerifyingFirmware";
    case OtaStage::Success: return "Success";
    case OtaStage::Failed: return "Failed";
    case OtaStage::Restarting: return "Restarting";
  }
  return "Unknown";
}

const char* toString(OtaResult result) {
  switch (result) {
    case OtaResult::Success: return "Success";
    case OtaResult::ErrModemNotReady: return "ErrModemNotReady";
    case OtaResult::ErrSimNotReady: return "ErrSimNotReady";
    case OtaResult::ErrNetworkNotRegistered: return "ErrNetworkNotRegistered";
    case OtaResult::ErrPdpActivation: return "ErrPdpActivation";
    case OtaResult::ErrHttpsConfig: return "ErrHttpsConfig";
    case OtaResult::ErrMetadataDownload: return "ErrMetadataDownload";
    case OtaResult::ErrMetadataInvalid: return "ErrMetadataInvalid";
    case OtaResult::ErrOtaBegin: return "ErrOtaBegin";
    case OtaResult::ErrChunkDownload: return "ErrChunkDownload";
    case OtaResult::ErrChunkMd5Mismatch: return "ErrChunkMd5Mismatch";
    case OtaResult::ErrFirmwareMd5Mismatch: return "ErrFirmwareMd5Mismatch";
    case OtaResult::ErrOtaWrite: return "ErrOtaWrite";
    case OtaResult::ErrOtaEnd: return "ErrOtaEnd";
  }
  return "Unknown";
}

QuectelOTA::QuectelOTA(HardwareSerial& modemSerial, uint8_t pwrKeyPin, int8_t rxPin,
                       int8_t txPin, uint32_t baud)
  : modem(modemSerial, pwrKeyPin, rxPin, txPin, baud), httpsClient(modem, kPdpContextId) {}

void QuectelOTA::onStatus(OtaStatusCallback cb, void* userData) {
  statusCb = cb;
  statusUserData = userData;
}

void QuectelOTA::setDebugMode(bool enable) {
  debugMode = enable;
  modem.setLogEnabled(enable); // raw AT command traffic echo
}

void QuectelOTA::report(OtaStage stage, const String& message, int progressPct) {
  Serial.print("[OTA] ");
  Serial.print(toString(stage));
  Serial.print(": ");
  Serial.println(message);
  if (statusCb) statusCb(stage, message, progressPct, statusUserData);
}

bool QuectelOTA::begin() {
  report(OtaStage::ModemInit, "Starting UART and probing modem...");
  modem.begin();

  if (!modem.ensureReady(kAtTimeoutMs)) {
    report(OtaStage::Failed, "Modem did not respond after power-on sequence.");
    return false;
  }
  if (!modem.waitSimReady(10000)) {
    report(OtaStage::Failed, "SIM not ready (check AT+CPIN?).");
    return false;
  }
  if (!modem.waitNetworkRegistered(kNetworkTimeoutMs)) {
    report(OtaStage::Failed, "Network registration timed out.");
    return false;
  }
  if (!modem.activatePdp(kPdpContextId, kPdpTimeoutMs)) {
    report(OtaStage::Failed, "PDP context activation failed.");
    return false;
  }

  // HTTPS transport: CA-pinned server verification (SSL context 1) via the
  // shared QuectelHttpsClient library, instead of the old no-verification
  // configureHttps(). Requires setCaCert() to have been called first.
  httpsClient.setSecurityMode(QuectelHttpsNS::HttpsSecurityMode::ServerVerification);
  if (!httpsClient.configure()) {
    report(OtaStage::Failed, "HTTPS (ServerVerification) configuration failed: " + httpsClient.lastError());
    return false;
  }

  report(OtaStage::Idle, "Modem ready.");
  return true;
}

bool QuectelOTA::fetchMetadata(const String& url, FirmwareMetadata& meta) {
  report(OtaStage::DownloadingMetadata, "GET " + url);
  String body;
  int httpCode = 0;
  if (!httpsClient.get(url, body, httpCode, kMetadataTimeoutMs)) {
    report(OtaStage::MetadataInvalid, "Metadata download failed (http=" + String(httpCode) + ").");
    return false;
  }
  if (debugMode) {
    Serial.println("[DEBUG] Metadata HTTP code: " + String(httpCode));
    Serial.println("[DEBUG] Metadata JSON response:");
    Serial.println(body);
  }
  return parseMetadata(body, meta);
}

bool QuectelOTA::parseMetadata(const String& json, FirmwareMetadata& meta) {
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, json);
  if (err) {
    report(OtaStage::MetadataInvalid, String("JSON parse error: ") + err.c_str());
    return false;
  }

  meta.clear();
  meta.version = doc["version"] | "";
  meta.firmwareUrl = doc["firmware_url"] | "";

  if (preferPlainHttpForFirmware && meta.firmwareUrl.startsWith("https://")) {
    String rewritten = "http://" + meta.firmwareUrl.substring(8);
    report(OtaStage::CheckingMetadata,
           "Rewriting firmware_url to plain HTTP for the binary transfer (" +
           meta.firmwareUrl + " -> " + rewritten +
           "); integrity is still enforced via per-chunk and full-image MD5.");
    meta.firmwareUrl = rewritten;
  }

  meta.firmwareSize = doc["firmware_size"] | 0;
  meta.chunkSize = doc["chunk_size"] | 0;
  meta.totalChunks = doc["total_chunks"] | 0;
  meta.firmwareMd5 = doc["firmware_md5"] | "";
  meta.firmwareMd5.toLowerCase();

  JsonArrayConst chunksArr = doc["chunks"].as<JsonArrayConst>();
  const uint32_t n = chunksArr.size();
  if (n == 0) {
    report(OtaStage::MetadataInvalid, "Metadata has no chunks.");
    return false;
  }

  meta.chunks = new ChunkMeta[n];
  meta.chunkCount = n;
  uint32_t i = 0;
  for (JsonObjectConst c : chunksArr) {
    meta.chunks[i].index = c["index"] | i;
    meta.chunks[i].offset = c["offset"] | 0;
    meta.chunks[i].size = c["size"] | 0;
    meta.chunks[i].md5 = (const char*)(c["md5"] | "");
    meta.chunks[i].md5.toLowerCase();
    i++;
  }

  report(OtaStage::CheckingMetadata,
         "Firmware version: " + meta.version + ", size: " + String(meta.firmwareSize) +
         ", chunks: " + String(meta.chunkCount));

  return validateMetadata(meta);
}

bool QuectelOTA::validateMetadata(const FirmwareMetadata& meta) {
  if (meta.version.length() == 0) {
    report(OtaStage::MetadataInvalid, "Missing version.");
    return false;
  }
  if (!meta.firmwareUrl.startsWith("https://") && !meta.firmwareUrl.startsWith("http://")) {
    report(OtaStage::MetadataInvalid, "Invalid firmware_url.");
    return false;
  }
  if (meta.firmwareSize == 0) {
    report(OtaStage::MetadataInvalid, "firmware_size is zero.");
    return false;
  }
  if (!isHexMd5(meta.firmwareMd5)) {
    report(OtaStage::MetadataInvalid, "firmware_md5 is not a valid 32-char hex string.");
    return false;
  }
  if (meta.chunkCount == 0 || (meta.totalChunks != 0 && meta.totalChunks != meta.chunkCount)) {
    report(OtaStage::MetadataInvalid, "total_chunks does not match chunks[] length.");
    return false;
  }

  uint32_t expectedOffset = 0;
  uint32_t sumSize = 0;
  for (uint32_t i = 0; i < meta.chunkCount; i++) {
    const ChunkMeta& c = meta.chunks[i];
    if (c.size == 0) {
      report(OtaStage::MetadataInvalid, "Chunk " + String(i) + " has zero size.");
      return false;
    }
    if (!isHexMd5(c.md5)) {
      report(OtaStage::MetadataInvalid, "Chunk " + String(i) + " has invalid md5.");
      return false;
    }
    if (c.offset != expectedOffset) {
      report(OtaStage::MetadataInvalid, "Chunk " + String(i) + " offset gap/overlap (expected " +
                                          String(expectedOffset) + ", got " + String(c.offset) + ").");
      return false;
    }
    expectedOffset += c.size;
    sumSize += c.size;
  }
  if (sumSize != meta.firmwareSize) {
    report(OtaStage::MetadataInvalid, "Sum of chunk sizes (" + String(sumSize) +
                                        ") != firmware_size (" + String(meta.firmwareSize) + ").");
    return false;
  }

  report(OtaStage::CheckingMetadata, "Metadata validated OK.");
  return true;
}

OtaResult QuectelOTA::processChunk(const FirmwareMetadata& meta, const ChunkMeta& chunk,
                                   MD5Builder& firmwareMd5Ctx) {
  MD5Builder chunkMd5;
  chunkMd5.begin();

  ChunkStreamCtx ctx;
  ctx.chunkMd5 = &chunkMd5;
  ctx.fullMd5 = &firmwareMd5Ctx;
  ctx.writeOk = true;
  ctx.chunkBaseOffset = chunk.offset;
  ctx.bytesInChunk = 0;
  ctx.firmwareTotalSize = meta.firmwareSize;

  report(OtaStage::DownloadingChunk,
         "Chunk " + String(chunk.index) + "/" + String(meta.chunkCount - 1) +
         " offset=" + String(chunk.offset) + " size=" + String(chunk.size),
         (int)((uint64_t)chunk.offset * 100 / meta.firmwareSize));

  const bool ok = httpsClient.getRange(meta.firmwareUrl, chunk.offset, chunk.size,
                                       chunkStreamCallback, &ctx, kChunkTimeoutMs);
  if (!ctx.writeOk) {
    return OtaResult::ErrOtaWrite;
  }
  if (!ok) {
    report(OtaStage::Failed, "Chunk " + String(chunk.index) + " download failed (AT+QHTTPGETEX/QHTTPREAD).");
    return OtaResult::ErrChunkDownload;
  }

  chunkMd5.calculate();
  const String calculated = chunkMd5.toString();
  report(OtaStage::VerifyingChunk,
         "Chunk " + String(chunk.index) + " MD5 expected=" + chunk.md5 + " calculated=" + calculated);

  if (calculated != chunk.md5) {
    report(OtaStage::Failed, "Chunk " + String(chunk.index) + " MD5 mismatch.");
    return OtaResult::ErrChunkMd5Mismatch;
  }

  report(OtaStage::VerifyingChunk, "Chunk " + String(chunk.index) + " verified OK.");
  return OtaResult::Success;
}

OtaResult QuectelOTA::update(const String& metadataUrl) {
  FirmwareMetadata meta;
  if (!fetchMetadata(metadataUrl, meta)) {
    return OtaResult::ErrMetadataInvalid;
  }

  // Clean up the metadata-fetch HTTP(S) session before starting the
  // firmware download.
  modem.stop();

  // NOTE ON RETRY STRATEGY:
  // Update.write() appends sequentially to flash and cannot rewind. To
  // honor "never write bad data past a failed chunk" without buffering an
  // entire 256KiB chunk in RAM (forbidden by the memory requirements), a
  // chunk MD5 mismatch or transport failure aborts the in-progress
  // Update session and restarts the *whole* image download from chunk 0.
  // The currently-running firmware is never touched by any of this --
  // Update.end() only activates the new partition after every chunk AND
  // the full-image MD5 have verified successfully.
  for (uint8_t attempt = 1; attempt <= maxChunkRetries; attempt++) {
    report(OtaStage::StartingOta,
           "Beginning OTA write, size=" + String(meta.firmwareSize) +
           " (attempt " + String(attempt) + "/" + String(maxChunkRetries) + ")");

    if (!Update.begin(meta.firmwareSize, U_FLASH)) {
      report(OtaStage::Failed, "Update.begin() failed: " + String(Update.errorString()));
      return OtaResult::ErrOtaBegin;
    }
    if (!Update.setMD5(meta.firmwareMd5.c_str())) {
      report(OtaStage::Failed, "Update.setMD5() rejected firmware_md5.");
      Update.abort();
      return OtaResult::ErrMetadataInvalid;
    }

    MD5Builder fullMd5;
    fullMd5.begin();

    OtaResult chunkResult = OtaResult::Success;
    for (uint32_t i = 0; i < meta.chunkCount; i++) {
      chunkResult = processChunk(meta, meta.chunks[i], fullMd5);
      if (chunkResult != OtaResult::Success) break;
    }

    if (chunkResult == OtaResult::ErrOtaWrite) {
      // Flash write itself failed (space/hardware) -- retrying won't help.
      Update.abort();
      return chunkResult;
    }

    if (chunkResult != OtaResult::Success) {
      Update.abort();
      if (attempt >= maxChunkRetries) {
        report(OtaStage::Failed, "Retry limit exceeded (" + String(maxChunkRetries) +
                                   "). Aborting OTA. Existing firmware untouched.");
        return chunkResult;
      }
      report(OtaStage::RetryingChunk,
             "Restarting full download after failure (attempt " + String(attempt + 1) +
             "/" + String(maxChunkRetries) + ")");
      // Force a clean AT+QHTTPSTOP and a short settle before retrying: a
      // failed transaction can leave trailing bytes still in flight from
      // the modem, and starting the next AT+QHTTPGETEX immediately risked
      // those stale bytes interleaving with the new response.
      modem.stop();
      delay(500);
      continue;
    }

    // All chunks streamed + individually verified. Cross-check the running
    // full-image MD5 against the metadata's firmware_md5 as a final guard.
    fullMd5.calculate();
    const String fullCalculated = fullMd5.toString();
    report(OtaStage::VerifyingFirmware,
           "Full firmware MD5 expected=" + meta.firmwareMd5 + " calculated=" + fullCalculated);

    if (fullCalculated != meta.firmwareMd5) {
      report(OtaStage::Failed, "Full firmware MD5 mismatch. Aborting OTA. Existing firmware untouched.");
      Update.abort();
      if (attempt >= maxChunkRetries) {
        return OtaResult::ErrFirmwareMd5Mismatch;
      }
      continue;
    }

    if (!Update.end(true)) {
      report(OtaStage::Failed, "Update.end() failed: " + String(Update.errorString()));
      return OtaResult::ErrOtaEnd;
    }

    report(OtaStage::Success, "OTA verified and written. New boot partition set.");
    report(OtaStage::Restarting, "Restarting into new firmware...");
    Serial.flush();
    delay(1000);
    ESP.restart();
    return OtaResult::Success; // unreachable
  }

  return OtaResult::ErrChunkMd5Mismatch;
}

} // namespace QuectelOTANS
