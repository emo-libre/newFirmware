// k210_file.c — see k210_file.h.
#include "k210_file.h"
#include "k210_link.h"
#include "k210_uart.h"
#include "k210_spi.h"
#include "microphone.h"
#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_heap_caps.h"
#include "aes/esp_aes.h"                     // ESP32 hardware AES (CONFIG_MBEDTLS_HARDWARE_AES)
#include "sdkconfig.h"
#if !CONFIG_MBEDTLS_HARDWARE_AES
#error "k210_file_decrypt uses the ESP32 AES peripheral: enable CONFIG_MBEDTLS_HARDWARE_AES (menuconfig > mbedTLS)"
#endif
#include "esp_timer.h"
#include "esp_log.h"

static const char *TAG = "k210_file";

#define FILE_MODE         2                  // SPI mode byte of a FILE_CHUNK read (stock RX task, cmd 04)
#define CHUNK_MAX         K210_SPI_MAX_XFER  // stock chunks are 10240; the bus allows 16384
#define FIRST_CHUNK_MS    3000               // request sent, nothing back for this long -> give up
#define CHUNK_GAP_MS      3000               // data started, then silence for this long -> give up
#define CLAIM_SETTLE_MS   150                // after raising busy: let an RX-task tick that saw "not busy" finish

static SemaphoreHandle_t s_api;              // one reader at a time
static SemaphoreHandle_t s_done;             // given by the RX task on FILE_DONE
static volatile bool s_busy;                 // a read owns the link (speaker / mic hold off)
static volatile bool s_active;               // chunks belong to the current read
static uint8_t *s_dma;                       // DMA scratch for one chunk (internal RAM)
static uint8_t *s_buf;                       // the file being assembled
static size_t s_len, s_cap, s_max;
static volatile esp_err_t s_err;
static int s_first = -1;                     // expected first byte of the file, -1 unknown
static int s_swap = -1;                      // -1 undecided, 0 bytes in order, 1 words reversed
static volatile int64_t s_last_chunk_us;
static uint32_t s_chunks;

bool k210_file_busy(void) { return s_busy; }

static void *big_alloc(size_t n)
{
    void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : malloc(n);
}

static bool grow(size_t need)
{
    if (need + 1 <= s_cap) return true;
    size_t cap = s_cap ? s_cap * 2 : 16384;
    while (cap < need + 1) cap *= 2;
    if (cap > s_max + 1) cap = s_max + 1;
    if (cap < need + 1) return false;
    uint8_t *nb = big_alloc(cap);
    if (!nb) return false;
    if (s_buf) { memcpy(nb, s_buf, s_len); free(s_buf); }
    s_buf = nb; s_cap = cap;
    return true;
}

void k210_file_on_chunk(uint16_t len)
{
    if (len == 0) return;                                 // stock spi_recv_data refuses len 0 too
    if (!s_dma) s_dma = heap_caps_malloc(CHUNK_MAX + 64, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (!s_dma) { s_err = ESP_ERR_NO_MEM; ESP_LOGE(TAG, "no DMA buffer for a %u-byte chunk", len); return; }
    uint16_t n = len > CHUNK_MAX ? CHUNK_MAX : len;
    if (n != len) { s_err = ESP_ERR_INVALID_SIZE; ESP_LOGE(TAG, "chunk of %u bytes > %u", len, CHUNK_MAX); }
    // Always clock the chunk out, even when nobody asked: the K210 waits for the transfer.
    k210_spi_read(s_dma, n, FILE_MODE, 600);
    if (!s_active) { ESP_LOGW(TAG, "file chunk (%u bytes) with no reader, dropped", n); return; }
    if (s_swap < 0) {                                     // first chunk: settle the byte order
        const uint8_t *r = s_dma;
        s_swap = (s_first >= 0 && r[0] == (uint8_t)s_first) ? 0 : 1;
        // Neither order matches for an encrypted file (profile.json): the stock words-reversed
        // order is kept and the caller decrypts (k210_file_decrypt).
        ESP_LOGI(TAG, "first chunk %02X %02X %02X %02X -> %s", r[0], r[1], r[2], r[3],
                 s_swap ? "32-bit words reversed (as the mic)" : "bytes in order");
    }
    if (s_swap) k210_swap4(s_dma, (n + 3) & ~3u);
    s_chunks++;
    s_last_chunk_us = esp_timer_get_time();
    if (s_err != ESP_OK) return;                          // already failed: drain only
    if (s_len + n > s_max) { s_err = ESP_ERR_INVALID_SIZE; return; }
    if (!grow(s_len + n)) { s_err = ESP_ERR_NO_MEM; return; }
    memcpy(s_buf + s_len, s_dma, n);
    s_len += n;
}

void k210_file_on_done(void)
{
    if (!s_active) return;
    s_active = false;
    xSemaphoreGive(s_done);
}

// Nothing else may be using the link: no boot sequence, mic window, utterance or speech.
static bool link_free(void)
{
    microphone_stats_t m; microphone_get_stats(&m);
    return !k210_link_booting() && k210_link_state() == LINK_IDLE && !m.open && !m.in_session;
}

esp_err_t k210_file_read(const char *path, uint8_t **out, size_t *out_len, size_t max_len, uint32_t timeout_ms,
                         int first_byte)
{
    if (!path || !out || !out_len || strlen(path) + 1 > 255) return ESP_ERR_INVALID_ARG;
    *out = NULL; *out_len = 0;
    if (!s_api) k210_file_init();
    xSemaphoreTake(s_api, portMAX_DELAY);

    if (!link_free()) { xSemaphoreGive(s_api); return ESP_ERR_INVALID_STATE; }
    s_busy = true;                                        // speaker_tick / mic re-open hold off from now
    vTaskDelay(pdMS_TO_TICKS(CLAIM_SETTLE_MS));
    if (!link_free()) { s_busy = false; xSemaphoreGive(s_api); return ESP_ERR_INVALID_STATE; }
    if (!s_dma) s_dma = heap_caps_malloc(CHUNK_MAX + 64, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (!s_dma) { s_busy = false; xSemaphoreGive(s_api); return ESP_ERR_NO_MEM; }

    int64_t t0 = esp_timer_get_time();
    s_buf = NULL; s_len = s_cap = 0; s_max = max_len ? max_len : 512 * 1024;
    s_err = ESP_OK; s_chunks = 0;
    s_first = first_byte; s_swap = -1;
    while (xSemaphoreTake(s_done, 0) == pdTRUE) {}         // drop a stale completion
    s_last_chunk_us = t0;
    s_active = true;

    k210_uart_send_short(0x2C, 0x00, 0x00, 0x00);         // file session begin
    vTaskDelay(pdMS_TO_TICKS(50));
    k210_link_clear_ack();
    k210_uart_send_ext(0x03, path);                       // read request
    bool ack = k210_link_wait_ack(500);                   // stock TX task: 500 ms for the ACK

    esp_err_t e = ESP_OK;
    for (;;) {
        if (xSemaphoreTake(s_done, pdMS_TO_TICKS(50)) == pdTRUE) break;
        int64_t now = esp_timer_get_time();
        if (now - t0 > (int64_t)timeout_ms * 1000) { e = ESP_ERR_TIMEOUT; break; }
        int64_t quiet_ms = (now - s_last_chunk_us) / 1000;
        if (quiet_ms > (s_chunks ? CHUNK_GAP_MS : FIRST_CHUNK_MS)) { e = ESP_ERR_TIMEOUT; break; }
    }
    s_active = false;                                     // late chunks are drained and dropped
    vTaskDelay(pdMS_TO_TICKS(20));
    k210_uart_send_short(0x2D, 0x00, 0x00, 0x00);         // file session end
    vTaskDelay(pdMS_TO_TICKS(20));
    s_busy = false;

    if (e == ESP_OK && s_err != ESP_OK) e = s_err;
    if (e == ESP_OK && s_len == 0) e = ESP_ERR_NOT_FOUND;
    uint32_t ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
    if (e != ESP_OK) {
        free(s_buf);
        ESP_LOGW(TAG, "%s: %s (%s, %u chunks, %u bytes, %u ms)", path, esp_err_to_name(e),
                 ack ? "ACK" : "no ACK", (unsigned)s_chunks, (unsigned)s_len, (unsigned)ms);
    } else {
        s_buf[s_len] = 0;                                 // grow() keeps one spare byte
        *out = s_buf; *out_len = s_len;
        ESP_LOGI(TAG, "%s: %u bytes, %u chunks, %u ms", path, (unsigned)s_len, (unsigned)s_chunks, (unsigned)ms);
    }
    s_buf = NULL; s_len = s_cap = 0;
    xSemaphoreGive(s_api);
    return e;
}

bool k210_file_can_decrypt(void)
{
#ifdef EMO_PROFILE_KEY
    return true;
#else
    return false;
#endif
}

esp_err_t k210_file_decrypt(uint8_t *buf, size_t len)
{
#ifndef EMO_PROFILE_KEY
    (void)buf; (void)len;
    return ESP_ERR_NOT_SUPPORTED;                         // no key in this build (.env)
#else
    // From .env via main/CMakeLists.txt; zero-padded to 16 bytes, as the stock memcpy(key, s, 16)
    // of a shorter NUL-terminated string.
    _Static_assert(sizeof(EMO_PROFILE_KEY) <= 17, "EMO_PROFILE_KEY: at most 16 characters");
    static const uint8_t key[16] = EMO_PROFILE_KEY;
    esp_aes_context ctx;
    esp_aes_init(&ctx);
    int rc = esp_aes_setkey(&ctx, key, 128);
    uint8_t blk[16];
    for (size_t off = 0; rc == 0 && off + 16 <= len; off += 16) {
        memcpy(blk, buf + off, 16);
        rc = esp_aes_crypt_ecb(&ctx, ESP_AES_DECRYPT, blk, buf + off);
        if ((off & 0x3FFF) == 0x3FF0) vTaskDelay(1);      // ~11 000 blocks for profile.json
    }
    esp_aes_free(&ctx);
    return rc == 0 ? ESP_OK : ESP_FAIL;
#endif
}

void k210_file_init(void)
{
    if (!s_api) { s_api = xSemaphoreCreateMutex(); s_done = xSemaphoreCreateBinary(); }
}
