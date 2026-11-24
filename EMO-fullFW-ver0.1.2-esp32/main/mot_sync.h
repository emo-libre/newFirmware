// mot_sync.h — keep the stock motion files on the ESP32's SPIFFS intact, downloading
// them from the K210's SD card, so the firmware image and the repository carry no
// proprietary assets.
//
// At every boot, in the background:
//   1. The list: /spiffs/mot_media.txt, one motion per line
//      "mot media mp3flag mp3_ms size crc32" (legs.c reads the first four). Missing:
//      after the K210 boot, read /spiffs/json/profile.json from the K210
//      (k210_file_read) and derive the list + motion -> face/song table from it.
//   2. Integrity check of every listed motion, without the K210: the file is read back
//      and its size and CRC-32 compared with the table. Lines without size/CRC (older
//      table, old SPIFFS image) are judged by the strict frame check (whole frames, every
//      frame valid: all 582 stock files pass) and their size/CRC recorded.
//      Leftover temp files of an interrupted download are deleted.
//   3. Missing, incomplete or corrupted motions are read from the K210 again
//      ("/spiffs/mot/<name>.mot", the path the stock motion loader asks for), checked
//      (strict frames), written to a temp file, renamed and read back (CRC). A damaged
//      file is only replaced by a good copy. Only this step waits for the K210 boot.
//   4. The table is (re)written: a derived one lists only the motions now intact, so
//      motions named in profile.json but absent from the card are not asked for at
//      every boot; a loaded one keeps all lines (failed downloads retry next boot).
// POST /api/motion {"action":"sync"} runs it again, "full":true starts over from
// profile.json.
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    MOT_SYNC_OFF = 0,     // not started (disabled in menuconfig)
    MOT_SYNC_CHECKING,    // integrity check of the files in SPIFFS
    MOT_SYNC_WAITING,     // waiting for the K210 boot / an idle link
    MOT_SYNC_PROFILE,     // reading profile.json from the K210
    MOT_SYNC_FETCHING,    // downloading motions
    MOT_SYNC_DONE,
    MOT_SYNC_FAILED,
} mot_sync_state_t;

typedef struct {
    mot_sync_state_t state;
    uint16_t total;       // motions in the list
    uint16_t checked;     // checked so far
    uint16_t intact;      // passed the check
    uint16_t missing;     // not in SPIFFS
    uint16_t corrupt;     // wrong size, CRC mismatch or invalid frames
    uint16_t fetched;     // downloaded in this run
    uint16_t failed;      // could not be downloaded in this run
    char     current[40]; // motion being downloaded
    char     error[48];   // why the run failed ("" if not)
} mot_sync_status_t;

// Start a run in the background. full: delete /spiffs/mot_media.txt first, so the
// list is rebuilt from profile.json. ESP_ERR_INVALID_STATE: a run is already going.
esp_err_t mot_sync_start(bool full);

void        mot_sync_get_status(mot_sync_status_t *out);
const char *mot_sync_state_name(mot_sync_state_t st);

#ifdef __cplusplus
}
#endif
