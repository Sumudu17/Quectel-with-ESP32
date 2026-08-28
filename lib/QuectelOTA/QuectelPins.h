#pragma once

// Hardware configuration for the Quectel EG800Z-CN modem link.
//
// Values below are taken from the ThingsNode production firmware's
// [env:ThingsNode_PCB_V1] pin map (E:\Projects\ThingsNode New 4G Modem
// Firmware\lib\CommInterface\CommConfig.h). Only the V1 values were used,
// per project instructions. Override any of these with a build_flag
// (-D QUECTEL_xxx=...) if a different board revision is ever targeted.

#ifndef QUECTEL_MODEM_RX_PIN
#define QUECTEL_MODEM_RX_PIN 26   // ESP32 RX <- modem TX
#endif

#ifndef QUECTEL_MODEM_TX_PIN
#define QUECTEL_MODEM_TX_PIN 27   // ESP32 TX -> modem RX
#endif

#ifndef QUECTEL_MODEM_BAUD
#define QUECTEL_MODEM_BAUD 115200
#endif

#ifndef QUECTEL_MODEM_PWRKEY_PIN
#define QUECTEL_MODEM_PWRKEY_PIN 5
#endif

// GPIO sense for the PWRKEY transistor on ThingsNode PCB V1: driving the
// GPIO HIGH turns the transistor on, which pulls the module's PWRKEY pin
// LOW (active). So from the ESP32 side this is "active-high" (activeLow=false).
#ifndef QUECTEL_PWRKEY_ACTIVE_LOW
#define QUECTEL_PWRKEY_ACTIVE_LOW 0
#endif

// Must be >= 500ms per EG800Z datasheet; production firmware uses 800ms.
#ifndef QUECTEL_PWRKEY_HOLD_MS
#define QUECTEL_PWRKEY_HOLD_MS 800
#endif

// Must stay comfortably larger than QuectelModem's subChunkSize (default
// 8192): the modem can burst an entire AT+QHTTPREAD payload over UART
// faster than the drain loop keeps up (worse under concurrent USB debug
// logging), and the ESP32 UART driver silently drops bytes once this ring
// buffer fills -- which manifests as a binary-read stall/timeout partway
// through a chunk, not a clean error. 16384 matches the buffer size
// already proven in production (see reference project's QuectelConfig.h).
#ifndef QUECTEL_UART_RX_BUFFER_SIZE
#define QUECTEL_UART_RX_BUFFER_SIZE 16384
#endif
