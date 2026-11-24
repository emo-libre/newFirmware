// k210_file.h — read a file from the K210's SD card, as the stock firmware does
// (esp32_read_k210_sdcard_file / motion_parse_file).
//
// Sequence, verified in the stock ESP32 image (firmwares/ghidraExtracted-elfPartition1.c):
//   ESP32 -> 2C 00 00 00            file session begin (motion loader FUN_40143a50)
//   ESP32 -> ext 03 "<path>"        read request, the NUL is part of the payload (FUN_401e0164),
//                                   the K210 ACKs it (FE)
//   K210  -> 04 lenL lenH 00        FILE_CHUNK: read len bytes over SPI with mode byte 2
//                                   (RX task FUN_401d8768 -> spi_recv_data FUN_401d9ec4(buf,0,0,len,2));
//                                   spi_recv_data byte-reverses every 32-bit word (FUN_40274a98),
//                                   exactly like the mic read (mode 1)
//   K210  -> 05 00 00 00            FILE_DONE (FUN_401e012c wakes the reader)
//   ESP32 -> 2D 00 00 00            file session end
// The stock reader waits up to 10 s for FILE_DONE. Chunks are 10240 bytes (handoff capture),
// the last one shorter; the file is the concatenation of the `len` bytes of each chunk.
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

void k210_file_init(void);

// Read `path` (as the K210 names it, e.g. "/spiffs/mot/look_around_1.mot") into a new
// heap buffer (PSRAM when available, one extra NUL byte appended). Caller frees *out.
// One reader at a time; blocks the caller up to timeout_ms.
// first_byte: the byte the file is known to start with ('{' for JSON, 0x55 for a .mot),
// or -1. It decides the byte order from the first chunk: raw[0] == first_byte -> bytes
// kept as received; otherwise every 32-bit word is reversed, as the stock spi_recv_data does.
//   ESP_ERR_INVALID_STATE  the link is busy (booting, mic open, utterance, speaking): try later
//   ESP_ERR_NOT_FOUND      FILE_DONE without data
//   ESP_ERR_TIMEOUT        no data / no FILE_DONE in time
//   ESP_ERR_INVALID_SIZE   larger than max_len
esp_err_t k210_file_read(const char *path, uint8_t **out, size_t *out_len, size_t max_len, uint32_t timeout_ms,
                         int first_byte);

// The K210 hands some SD files over encrypted (profile.json does). The stock profile
// loader (FUN_401e0470) checks the first byte: not '{' -> FUN_401e03e0 decrypts in place,
// AES-128-ECB with a 16-byte key, len/16 whole blocks, the last len%16 bytes left as
// they are. Same here (ESP32 hardware AES). The key is not in the repository: it comes
// from EMO_PROFILE_KEY in <project>/.env at build time (main/CMakeLists.txt).
// ESP_OK, an AES error, or ESP_ERR_NOT_SUPPORTED when the build has no key.
esp_err_t k210_file_decrypt(uint8_t *buf, size_t len);

// False when the build has no EMO_PROFILE_KEY: encrypted files cannot be read.
bool k210_file_can_decrypt(void);

// True while a read owns the link: the speaker does not enter MODE_SPK and the mic
// does not open until it is over.
bool k210_file_busy(void);

// Link RX hooks (k210_link.c only).
void k210_file_on_chunk(uint16_t len);   // 04: always reads the chunk, the K210 waits for it
void k210_file_on_done(void);            // 05

#ifdef __cplusplus
}
#endif
