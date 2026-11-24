// mot_sync.c — see mot_sync.h.
#include "mot_sync.h"
#include "k210_file.h"
#include "k210_boot.h"
#include "legs.h"
#include "k210_link.h"
#include "microphone.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <dirent.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_spiffs.h"
#include "esp_rom_crc.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "cJSON.h"

static const char *TAG = "mot_sync";

#define MOT_DIR          "/spiffs/mot"
#define MEDIA_TABLE      "/spiffs/mot_media.txt"
#define MEDIA_TABLE_TMP  "/spiffs/mot_media.tm_"
#define K210_PROFILE     "/spiffs/json/profile.json"     // the stock boot reads the same path
#define K210_MOT_FMT     "/spiffs/mot/%s.mot"            // stock motion loader FUN_40143a50
#define PROFILE_MAX      (512 * 1024)                    // stock profile.json: ~180 KB
#define MOT_MAX          65536                           // legs.c MAX_FILE (stock files <= 6.3 KB)
#define PROFILE_TIMEOUT_MS 30000                         // ~18 chunks of 10 KB
#define MOT_TIMEOUT_MS   10000                           // stock reader: 10 s for FILE_DONE
#define FS_MARGIN        8192
#define MAX_TIMEOUTS_IN_A_ROW 8                          // and nothing downloaded yet: the K210 is not serving files
#define FRAME_LEN        20

typedef enum { F_OK = 0, F_MISSING, F_BAD } fstate_t;

typedef struct {
    char     mot[36];
    char     media[36];
    uint8_t  mp3;
    uint32_t mp3_ms;
    bool     has_sum;     // size + crc recorded in the table
    uint32_t size, crc;   // of the file as downloaded (CRC-32, esp_rom_crc32_le)
    uint8_t  fs;          // fstate_t found by the check (or after a download)
} entry_t;

static mot_sync_status_t s_st;
static volatile bool s_running;
static bool s_full;
static uint8_t *s_io;                                    // MOT_MAX read buffer for the check
static bool s_logged_mot_enc;

const char *mot_sync_state_name(mot_sync_state_t st)
{
    static const char *n[] = { "off", "checking", "waiting", "profile", "fetching", "done", "failed" };
    return (unsigned)st < sizeof(n) / sizeof(n[0]) ? n[st] : "?";
}

void mot_sync_get_status(mot_sync_status_t *out) { *out = s_st; }

static void *big_alloc(size_t n)
{
    void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : malloc(n);
}

static bool name_ok(const char *name)
{
    size_t len = strlen(name);
    if (!len || len > 35 || strstr(name, "..")) return false;
    for (const char *c = name; *c; c++)
        if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') ||
              *c == '_' || *c == '-' || *c == '.')) return false;
    return true;
}

// ---- .mot check: same frame rule as legs.c ----
static bool frame_ok(const uint8_t *f)
{
    if (f[0] != 0x55 || f[1] != 0xAA || f[2] != 0x55 || f[3] != 0xAA) return false;
    if (f[4] != 0x02 && f[4] != 0x0E) return false;
    if (f[19] != 0xED) return false;
    uint32_t sum = 0;
    for (int i = 4; i <= 17; i++) sum += f[i];
    return (sum & 0xFF) == f[18];
}

// Strict: a whole number of frames and every frame valid. All 582 stock files pass
// (checked on the files themselves), so a failure means a damaged file.
static bool mot_strict_ok(const uint8_t *b, size_t len)
{
    if (len < FRAME_LEN || len % FRAME_LEN) return false;
    for (size_t i = 0; i < len; i += FRAME_LEN)
        if (!frame_ok(b + i)) return false;
    return true;
}

static uint32_t crc_of(const uint8_t *b, size_t len) { return esp_rom_crc32_le(0, b, len); }

// Read the file back and judge it. With a recorded size + CRC (any file this module
// downloaded) the comparison is exact: missing bytes, a cut at a frame boundary and
// flipped bits all fail. Without one (a table from an older build or the old SPIFFS
// image) the strict frame check decides, and a passing file gets its size + CRC
// recorded now (*learned = true).
static fstate_t check_entry(entry_t *e, bool *learned)
{
    char path[64]; snprintf(path, sizeof(path), MOT_DIR "/%s.mot", e->mot);
    struct stat st;
    if (stat(path, &st) != 0) return F_MISSING;
    if (st.st_size < FRAME_LEN || st.st_size > MOT_MAX) {
        ESP_LOGW(TAG, "%s: %ld bytes, not a motion file", e->mot, (long)st.st_size);
        return F_BAD;
    }
    if (e->has_sum && (uint32_t)st.st_size != e->size) {
        ESP_LOGW(TAG, "%s: %ld bytes, expected %u (incomplete)", e->mot, (long)st.st_size, (unsigned)e->size);
        return F_BAD;
    }
    FILE *fp = fopen(path, "rb");
    if (!fp) return F_MISSING;
    size_t got = fread(s_io, 1, st.st_size, fp);
    fclose(fp);
    if (got != (size_t)st.st_size) { ESP_LOGW(TAG, "%s: read %u of %ld bytes", e->mot, (unsigned)got, (long)st.st_size); return F_BAD; }
    uint32_t crc = crc_of(s_io, got);
    if (e->has_sum) {
        if (crc != e->crc) { ESP_LOGW(TAG, "%s: CRC %08lx, expected %08lx (corrupted)", e->mot, (unsigned long)crc, (unsigned long)e->crc); return F_BAD; }
        return F_OK;
    }
    if (!mot_strict_ok(s_io, got)) { ESP_LOGW(TAG, "%s: invalid frames (corrupted)", e->mot); return F_BAD; }
    e->has_sum = true; e->size = (uint32_t)got; e->crc = crc;
    *learned = true;
    return F_OK;
}

// Leftovers of a download or table write cut by a reset.
static void remove_temp_files(void)
{
    remove(MEDIA_TABLE_TMP);
    DIR *d = opendir(MOT_DIR);
    if (!d) return;
    char names[16][40];
    int n = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL && n < 16) {
        size_t len = strlen(de->d_name);
        if (len > 4 && len < 40 && strcmp(de->d_name + len - 4, ".mo_") == 0) strlcpy(names[n++], de->d_name, sizeof(names[0]));
    }
    closedir(d);
    for (int i = 0; i < n; i++) {
        char p[64]; snprintf(p, sizeof(p), MOT_DIR "/%s", names[i]);
        remove(p);
        ESP_LOGW(TAG, "removed unfinished download %s", names[i]);
    }
}

// ---- the list ----
static int load_table(entry_t **out)
{
    FILE *fp = fopen(MEDIA_TABLE, "r");
    if (!fp) return -1;
    int cap = 256, n = 0;
    entry_t *v = big_alloc(cap * sizeof(*v));
    char line[128];
    while (v && fgets(line, sizeof(line), fp)) {
        entry_t e = { 0 };
        int flag = 0; unsigned ms = 0, size = 0, crc = 0;
        int got = sscanf(line, "%35s %35s %d %u %u %x", e.mot, e.media, &flag, &ms, &size, &crc);
        if (got < 1 || !name_ok(e.mot)) continue;
        if (got < 2) strlcpy(e.media, e.mot, sizeof(e.media));
        if (got >= 6 && size >= FRAME_LEN) { e.has_sum = true; e.size = size; e.crc = crc; }
        if (n == cap) {
            entry_t *nv = big_alloc(cap * 2 * sizeof(*v));
            if (!nv) break;
            memcpy(nv, v, n * sizeof(*v)); free(v); v = nv; cap *= 2;
        }
        e.mp3 = flag != 0; e.mp3_ms = ms;
        v[n++] = e;
    }
    fclose(fp);
    if (!v) return -1;
    *out = v;
    return n;
}

// ---- profile.json, one array element at a time ----
// A cJSON tree of the whole ~180 KB file needs ~1.2 MB (14 600 nodes): more than the
// free PSRAM. So the text is walked with a small scanner and each element of the
// "media" and "animation" arrays (a few hundred bytes) is parsed alone and freed.

static const char *ws(const char *p, const char *end)
{
    while (p < end && (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t')) p++;
    return p;
}

// End of the JSON value at p (string with escapes, nested object/array, scalar). NULL: malformed.
static const char *skip_value(const char *p, const char *end)
{
    p = ws(p, end);
    if (p >= end) return NULL;
    if (*p == '"') {
        for (p++; p < end; p++) {
            if (*p == '\\') { p++; continue; }
            if (*p == '"') return p + 1;
        }
        return NULL;
    }
    if (*p == '{' || *p == '[') {
        int depth = 0;
        while (p < end) {
            char c = *p;
            if (c == '"') { p = skip_value(p, end); if (!p) return NULL; continue; }
            if (c == '{' || c == '[') depth++;
            else if ((c == '}' || c == ']') && --depth == 0) return p + 1;
            p++;
        }
        return NULL;
    }
    while (p < end && *p != ',' && *p != '}' && *p != ']' && *p != ' ' && *p != '\n' && *p != '\r' && *p != '\t') p++;
    return p;
}

// Value of `key` in the object at p, NULL if absent / malformed.
static const char *find_key(const char *p, const char *end, const char *key)
{
    size_t kl = strlen(key);
    p = ws(p, end);
    if (p >= end || *p != '{') return NULL;
    p++;
    for (;;) {
        p = ws(p, end);
        if (p >= end || *p != '"') return NULL;
        const char *k = p + 1, *ke = skip_value(p, end);
        if (!ke) return NULL;
        bool match = (size_t)(ke - 1 - k) == kl && memcmp(k, key, kl) == 0;
        p = ws(ke, end);
        if (p >= end || *p != ':') return NULL;
        p = ws(p + 1, end);
        if (match) return p;
        if (!(p = skip_value(p, end))) return NULL;
        p = ws(p, end);
        if (p >= end || *p != ',') return NULL;
        p++;
    }
}

typedef bool (*elem_fn_t)(const cJSON *elem, void *ctx);

// Parse every element of the array at p on its own. Returns the element count, -1: malformed.
static int for_each_elem(const char *p, const char *end, elem_fn_t fn, void *ctx)
{
    p = ws(p, end);
    if (p >= end || *p != '[') return -1;
    p = ws(p + 1, end);
    if (p < end && *p == ']') return 0;
    int count = 0;
    for (;;) {
        const char *s = ws(p, end), *e = skip_value(s, end);
        if (!e) return -1;
        cJSON *el = cJSON_ParseWithLength(s, (size_t)(e - s));
        if (!el) return -1;
        bool ok = fn(el, ctx);
        cJSON_Delete(el);
        if (!ok) return -1;
        if (++count % 32 == 0) vTaskDelay(1);            // keep the idle task fed
        p = ws(e, end);
        if (p < end && *p == ',') { p++; continue; }
        return (p < end && *p == ']') ? count : -1;
    }
}

// What the rule below needs from a media entry
// ["name", ["/spiffs/avi/x.avi", [[0, "/spiffs/mp3/y.mp3"], ...]], seconds]
typedef struct {
    char     name[36];
    uint8_t  avi_by_name;   // video is /spiffs/avi/<name>.avi (video.c plays it by name)
    uint8_t  mp3_000;       // first sound is /spiffs/mp3/<name>_000.mp3 (what video.c pairs)
    uint16_t sec;
} media_t;

typedef struct { media_t *v; int n, cap; } media_tab_t;

static bool add_media(const cJSON *m, void *ctx)
{
    media_tab_t *t = ctx;
    const cJSON *nm = cJSON_GetArrayItem(m, 0);
    if (!cJSON_IsString(nm) || strlen(nm->valuestring) > 35) return true;      // unusable names: skip
    if (t->n == t->cap) {
        int cap = t->cap ? t->cap * 2 : 1024;
        media_t *nv = big_alloc(cap * sizeof(*nv));
        if (!nv) return false;
        if (t->v) { memcpy(nv, t->v, t->n * sizeof(*nv)); free(t->v); }
        t->v = nv; t->cap = cap;
    }
    media_t *e = &t->v[t->n++];
    memset(e, 0, sizeof(*e));
    strlcpy(e->name, nm->valuestring, sizeof(e->name));
    const cJSON *files = cJSON_GetArrayItem(m, 1);
    const cJSON *avi = cJSON_GetArrayItem(files, 0);
    const cJSON *mp3 = cJSON_GetArrayItem(cJSON_GetArrayItem(cJSON_GetArrayItem(files, 1), 0), 1);
    const cJSON *sec = cJSON_GetArrayItem(m, 2);
    char want[64];
    snprintf(want, sizeof(want), "/spiffs/avi/%s.avi", e->name);
    e->avi_by_name = cJSON_IsString(avi) && strcmp(avi->valuestring, want) == 0;
    snprintf(want, sizeof(want), "/spiffs/mp3/%s_000.mp3", e->name);
    e->mp3_000 = cJSON_IsString(mp3) && strcmp(mp3->valuestring, want) == 0;
    e->sec = cJSON_IsNumber(sec) && sec->valuedouble > 0 && sec->valuedouble < 65535 ? (uint16_t)sec->valuedouble : 0;
    return true;
}

static int cmp_media(const void *a, const void *b) { return strcmp(((const media_t *)a)->name, ((const media_t *)b)->name); }

static const media_t *media_find(const media_tab_t *t, const char *name)
{
    media_t key; strlcpy(key.name, name, sizeof(key.name));
    return bsearch(&key, t->v, t->n, sizeof(media_t), cmp_media);
}

typedef struct { const media_tab_t *media; entry_t *v; int n, cap; } anim_ctx_t;

// The table the repository's mot_media.txt was made with (582 lines; same result
// on 571, the other 11 only pick a different face): motion = basename of every
// animation "mot" path; media = the first media of the animations using it that
// video.c can play by name, else the motion's own name; mp3 = that media's sound
// is /spiffs/mp3/<media>_000.mp3; song length = the media's seconds in profile.json
// (dances within 1 % of the real mp3).
static bool add_anim(const cJSON *a, void *ctx)
{
    anim_ctx_t *c = ctx;
    const cJSON *mots = cJSON_GetObjectItemCaseSensitive(a, "mot");
    const cJSON *meds = cJSON_GetObjectItemCaseSensitive(a, "media");
    const cJSON *p;
    cJSON_ArrayForEach(p, mots) {
        if (!cJSON_IsString(p)) continue;
        const char *base = strrchr(p->valuestring, '/');
        base = base ? base + 1 : p->valuestring;
        size_t len = strlen(base);
        if (len < 5 || len - 4 > 35 || strcmp(base + len - 4, ".mot") != 0) continue;
        char name[36]; memcpy(name, base, len - 4); name[len - 4] = 0;
        if (!name_ok(name)) continue;
        int i;
        for (i = 0; i < c->n && strcmp(c->v[i].mot, name) != 0; i++) {}
        if (i == c->n) {
            if (c->n == c->cap) { ESP_LOGW(TAG, "more than %d motions in profile.json, rest ignored", c->cap); return true; }
            memset(&c->v[i], 0, sizeof(c->v[i]));
            strlcpy(c->v[i].mot, name, sizeof(c->v[i].mot));
            c->n++;
        }
        if (c->v[i].media[0]) continue;                   // face already chosen by an earlier animation
        const cJSON *m;
        cJSON_ArrayForEach(m, meds) {
            if (!cJSON_IsString(m) || strlen(m->valuestring) > 35) continue;
            const media_t *md = media_find(c->media, m->valuestring);
            if (md && md->avi_by_name) { strlcpy(c->v[i].media, md->name, sizeof(c->v[i].media)); break; }
        }
    }
    return true;
}

static int parse_profile(const char *json, size_t len, entry_t **out)
{
    const char *end = json + len;
    const char *prof = find_key(json, end, "profile");
    const char *anims = prof ? find_key(prof, end, "animation") : NULL;
    const char *media = prof ? find_key(prof, end, "media") : NULL;
    if (!anims || !media) { ESP_LOGE(TAG, "profile.json: no profile.animation / profile.media"); return -1; }

    media_tab_t mt = { 0 };
    int nm = for_each_elem(media, end, add_media, &mt);
    if (nm < 0) { ESP_LOGE(TAG, "profile.json: media array malformed (after %d entries)", mt.n); free(mt.v); return -1; }
    qsort(mt.v, mt.n, sizeof(media_t), cmp_media);

    anim_ctx_t ac = { .media = &mt, .cap = 1024 };
    ac.v = big_alloc(ac.cap * sizeof(entry_t));
    if (!ac.v) { free(mt.v); return -1; }
    int na = for_each_elem(anims, end, add_anim, &ac);
    if (na < 0) { ESP_LOGE(TAG, "profile.json: animation array malformed (after %d motions)", ac.n); free(mt.v); free(ac.v); return -1; }

    for (int i = 0; i < ac.n; i++) {
        entry_t *e = &ac.v[i];
        if (!e->media[0]) strlcpy(e->media, e->mot, sizeof(e->media));
        const media_t *md = media_find(&mt, e->media);
        if (md && md->mp3_000) { e->mp3 = 1; e->mp3_ms = md->sec * 1000u; }
    }
    ESP_LOGI(TAG, "profile.json: %d animations, %d media, %d motions", na, nm, ac.n);
    free(mt.v);
    *out = ac.v;
    return ac.n;
}

// "mot media mp3flag mp3_ms size crc32" per line (legs.c reads the first four).
// only_ok: leave out motions that are not in SPIFFS intact (a list derived from
// profile.json keeps only what the card really has). A list loaded from the table
// keeps every line, so a motion that failed to download is tried again next boot.
static bool write_table(const entry_t *v, int n, bool only_ok)
{
    FILE *fp = fopen(MEDIA_TABLE_TMP, "w");
    if (!fp) return false;
    bool ok = true;
    for (int i = 0; i < n && ok; i++) {
        if (only_ok && v[i].fs != F_OK) continue;
        if (v[i].has_sum)
            ok = fprintf(fp, "%s %s %u %u %u %08lx\n", v[i].mot, v[i].media, v[i].mp3, (unsigned)v[i].mp3_ms,
                         (unsigned)v[i].size, (unsigned long)v[i].crc) > 0;
        else
            ok = fprintf(fp, "%s %s %u %u\n", v[i].mot, v[i].media, v[i].mp3, (unsigned)v[i].mp3_ms) > 0;
    }
    ok = (fclose(fp) == 0) && ok;
    if (ok) {
        remove(MEDIA_TABLE);                              // SPIFFS rename does not replace
        ok = rename(MEDIA_TABLE_TMP, MEDIA_TABLE) == 0;
    }
    if (!ok) remove(MEDIA_TABLE_TMP);
    return ok;
}

// ---- downloads ----
// No text screen (ext 44) while files are read: after one, the K210 ACKs every file read
// and never sends the data, until it is reset (two boots: profile.json and every .mot
// timed out with 0 chunks after "Motions ..." text, a face put back did not help; the
// boot resets the K210 after its IP screen and the read after that works). Progress is
// on the web page (GET /api/motion). A read that still gets no answer resets the K210
// (k210_boot_recover, ~12 s) and is sent once more; after MAX_RECOVERS resets with no
// good read in between, timeouts are returned as they are.
#define MAX_RECOVERS 3                                   // resets in a row without a good read

static int s_recovers;

static void set_error(const char *e)
{
    strlcpy(s_st.error, e, sizeof(s_st.error));
    ESP_LOGE(TAG, "%s", e);
}

// k210_file_read, waiting while the link is in use (talking, listening).
static esp_err_t read_when_idle(const char *path, uint8_t **buf, size_t *len, size_t max, uint32_t timeout, int first)
{
    bool recovered = false;
    for (;;) {
        esp_err_t e = k210_file_read(path, buf, len, max, timeout, first);
        if (e == ESP_OK) {
            if (recovered) ESP_LOGI(TAG, "%s: read after the K210 reset", path);
            s_recovers = 0;
        }
        if (e == ESP_ERR_TIMEOUT && !recovered && s_recovers < MAX_RECOVERS) {
            s_recovers++;
            ESP_LOGW(TAG, "%s: the K210 ACKs but sends nothing: resetting it (%d/%d), then reading again", path,
                     s_recovers, MAX_RECOVERS);
            s_st.state = MOT_SYNC_WAITING;
            k210_boot_recover("file reads stuck");
            recovered = true;
            continue;
        }
        if (e != ESP_ERR_INVALID_STATE) return e;
        s_st.state = MOT_SYNC_WAITING;
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

// Download one motion, check it, write it (temp file + rename) and read it back.
// On success e->size / e->crc describe the file now in SPIFFS.
static esp_err_t fetch_one(entry_t *ent)
{
    const char *name = ent->mot;
    char k210_path[64]; snprintf(k210_path, sizeof(k210_path), K210_MOT_FMT, name);
    uint8_t *b = NULL; size_t n = 0;
    esp_err_t e = ESP_FAIL;
    for (int tries = 0; tries < 2; tries++) {
        e = read_when_idle(k210_path, &b, &n, MOT_MAX, MOT_TIMEOUT_MS, 0x55);   // a .mot starts 55 AA 55 AA
        s_st.state = MOT_SYNC_FETCHING;
        if (e == ESP_OK && !mot_strict_ok(b, n) && b[0] != 0x55 && !k210_file_can_decrypt()) {
            if (!s_logged_mot_enc) { ESP_LOGW(TAG, "%s is not a plain .mot and this build has no key (EMO_PROFILE_KEY in .env)", name); s_logged_mot_enc = true; }
        } else if (e == ESP_OK && !mot_strict_ok(b, n) && b[0] != 0x55) {
            // Not a plain .mot: try the stock decryption (as for profile.json) on a copy.
            uint8_t *d = big_alloc(n);
            if (d) {
                memcpy(d, b, n);
                if (k210_file_decrypt(d, n) == ESP_OK && mot_strict_ok(d, n)) {
                    if (!s_logged_mot_enc) { ESP_LOGI(TAG, "motion files arrive encrypted: decrypting"); s_logged_mot_enc = true; }
                    memcpy(b, d, n);
                }
                free(d);
            }
        }
        if (e == ESP_OK && !mot_strict_ok(b, n)) {        // damaged on the way: read it again
            ESP_LOGW(TAG, "%s: %u bytes with invalid frames (starts %02X %02X %02X %02X)", name, (unsigned)n,
                     b[0], n > 1 ? b[1] : 0, n > 2 ? b[2] : 0, n > 3 ? b[3] : 0);
            free(b); b = NULL;
            e = ESP_ERR_INVALID_RESPONSE;
            continue;
        }
        if (e == ESP_OK || e == ESP_ERR_NOT_FOUND || e == ESP_ERR_INVALID_SIZE || e == ESP_ERR_TIMEOUT) break;   // a timeout was retried after a reset already
    }
    if (e != ESP_OK) return e;
    uint32_t crc = crc_of(b, n);
    size_t total = 0, used = 0;
    esp_spiffs_info("storage", &total, &used);
    if (total && used + n + FS_MARGIN > total) { free(b); return ESP_ERR_NO_MEM; }

    char tmp[64], dst[64];
    snprintf(tmp, sizeof(tmp), MOT_DIR "/%s.mo_", name);  // not listed by legs.c until renamed
    snprintf(dst, sizeof(dst), MOT_DIR "/%s.mot", name);
    FILE *fp = fopen(tmp, "wb");
    bool ok = fp && fwrite(b, 1, n, fp) == n;
    if (fp) ok = (fclose(fp) == 0) && ok;
    free(b);
    if (ok) { remove(dst); ok = rename(tmp, dst) == 0; }
    if (!ok) { remove(tmp); return ESP_FAIL; }
    entry_t written = *ent;                               // verify what SPIFFS now holds
    written.has_sum = true; written.size = (uint32_t)n; written.crc = crc;
    bool learned = false;
    if (check_entry(&written, &learned) != F_OK) return ESP_ERR_INVALID_CRC;
    ent->has_sum = true; ent->size = (uint32_t)n; ent->crc = crc;
    return ESP_OK;
}

static void sync_task(void *arg)
{
    entry_t *v = NULL;
    bool derived = false, full_fs = false, dirty = false, aborted = false;
    int n, need = 0, not_found = 0, timeouts = 0;
    legs_status_t ls;

    memset(&s_st, 0, sizeof(s_st));
    s_recovers = 0;
    s_st.state = MOT_SYNC_CHECKING;
    legs_get_status(&ls);
    if (!ls.fs_ok) { set_error("SPIFFS not mounted"); s_st.state = MOT_SYNC_FAILED; goto out; }
    s_io = big_alloc(MOT_MAX);
    if (!s_io) { set_error("no memory"); s_st.state = MOT_SYNC_FAILED; goto out; }
    remove_temp_files();
    if (s_full) remove(MEDIA_TABLE);

    n = load_table(&v);
    if (n == 0) {                                         // unreadable table: same as none
        ESP_LOGW(TAG, "%s has no valid line, rebuilding it", MEDIA_TABLE);
        free(v); v = NULL; n = -1;
    }
    if (n < 0) {
        s_st.state = MOT_SYNC_WAITING;                    // the list is on the K210: wait for its boot
        while (!k210_boot_done()) vTaskDelay(pdMS_TO_TICKS(500));
        s_st.state = MOT_SYNC_PROFILE;
        ESP_LOGI(TAG, "no %s: reading the motion list from the K210 (%s)", MEDIA_TABLE, K210_PROFILE);
        // No text screen before this read (see the downloads section).
        uint8_t *json = NULL; size_t jlen = 0;
        esp_err_t e = ESP_FAIL;
        for (int tries = 0; tries < 3; tries++) {
            if (tries) { ESP_LOGW(TAG, "profile.json: %s, trying again", esp_err_to_name(e)); vTaskDelay(pdMS_TO_TICKS(2000)); }
            e = read_when_idle(K210_PROFILE, &json, &jlen, PROFILE_MAX, PROFILE_TIMEOUT_MS, '{');
            if (e != ESP_ERR_TIMEOUT) break;
        }
        if (e != ESP_OK) {
            char msg[48]; snprintf(msg, sizeof(msg), "profile.json: %s", esp_err_to_name(e));
            set_error(msg);
            s_st.state = MOT_SYNC_FAILED;
            goto out;
        }
        if (jlen && json[0] != '{' && !k210_file_can_decrypt()) {   // encrypted, no key in this build
            free(json);
            ESP_LOGE(TAG, "profile.json is encrypted and this build has no key: set EMO_PROFILE_KEY in .env and rebuild");
            set_error("profile.json encrypted: no key (.env)");
            s_st.state = MOT_SYNC_FAILED;
            goto out;
        }
        if (jlen && json[0] != '{') {                     // stock rule: not plain JSON -> encrypted
            esp_err_t de = k210_file_decrypt(json, jlen);
            ESP_LOGI(TAG, "profile.json is encrypted: decrypted (%s), starts \"%.12s\"", esp_err_to_name(de), (const char *)json);
        }
        n = parse_profile((const char *)json, jlen, &v);
        if (n <= 0) {
            char text[33]; size_t k = jlen < 32 ? jlen : 32;     // what came over the wire
            for (size_t i = 0; i < k; i++) text[i] = (json[i] >= 0x20 && json[i] < 0x7F) ? (char)json[i] : '.';
            text[k] = 0;
            ESP_LOGE(TAG, "profile.json starts \"%s\"", text);
            ESP_LOG_BUFFER_HEX_LEVEL(TAG, json, k, ESP_LOG_ERROR);
        }
        free(json);
        if (n <= 0) { set_error("profile.json: no motions (parse failed)"); s_st.state = MOT_SYNC_FAILED; goto out; }
        derived = true;
    }

    // 1. integrity check of every listed motion (no K210 needed)
    s_st.total = (uint16_t)n;
    s_st.state = MOT_SYNC_CHECKING;
    for (int i = 0; i < n; i++) {
        bool learned = false;
        v[i].fs = check_entry(&v[i], &learned);
        if (learned) dirty = true;
        s_st.checked++;
        if (v[i].fs == F_OK) s_st.intact++;
        else if (v[i].fs == F_MISSING) s_st.missing++;
        else s_st.corrupt++;
        if (v[i].fs != F_OK) need++;
        if (i % 16 == 15) vTaskDelay(1);
    }
    ESP_LOGI(TAG, "check: %d motions, %u intact, %u missing, %u incomplete/corrupted", n, s_st.intact,
             s_st.missing, s_st.corrupt);

    // 2. download what is missing or damaged (a damaged file is replaced only by a good copy)
    if (need) {
        s_st.state = MOT_SYNC_WAITING;
        while (!k210_boot_done()) vTaskDelay(pdMS_TO_TICKS(500));
        s_st.state = MOT_SYNC_FETCHING;
    }
    for (int i = 0; i < n && need && !full_fs; i++) {
        if (v[i].fs == F_OK) continue;
        strlcpy(s_st.current, v[i].mot, sizeof(s_st.current));
        esp_err_t e = fetch_one(&v[i]);
        if (e == ESP_OK) {
            v[i].fs = F_OK;
            s_st.fetched++;
            dirty = true;
            timeouts = 0;
            if (s_st.fetched % 50 == 0) ESP_LOGI(TAG, "%u motions downloaded (%d/%d)", s_st.fetched, i + 1, n);
            if (s_st.fetched % 25 == 0) legs_rescan();    // the web list grows while downloading
        } else {
            s_st.failed++;
            if (e == ESP_ERR_NOT_FOUND) not_found++;
            if (e == ESP_ERR_NO_MEM) { full_fs = true; set_error("SPIFFS full"); }
            ESP_LOGW(TAG, "%s: %s", v[i].mot, esp_err_to_name(e));
            if (e == ESP_ERR_TIMEOUT && ++timeouts >= MAX_TIMEOUTS_IN_A_ROW && !s_st.fetched) {
                set_error("the K210 does not answer file reads");
                aborted = true;
                break;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(20));                    // let the wake word and the web breathe
    }
    s_st.current[0] = 0;

    // 3. the table. A derived one is kept only if the misses look like files absent from
    // the card (the stock profile.json names 9 motions that have no file), not a dead
    // link; otherwise the next boot starts over from profile.json. A loaded one keeps
    // every line and is rewritten when sizes / CRCs were learned or files replaced.
    if (derived) {
        if (!aborted && (s_st.failed <= 16 || s_st.failed == not_found)) {
            if (!write_table(v, n, true)) ESP_LOGW(TAG, "could not write %s", MEDIA_TABLE);
        } else {
            ESP_LOGW(TAG, "%u downloads failed: %s not written, the next boot tries again", s_st.failed, MEDIA_TABLE);
        }
    } else if (dirty && !write_table(v, n, false)) {
        ESP_LOGW(TAG, "could not update %s", MEDIA_TABLE);
    }
    if (s_st.fetched) legs_rescan();
    s_st.state = (full_fs || aborted) ? MOT_SYNC_FAILED : MOT_SYNC_DONE;
    ESP_LOGI(TAG, "motions: %u listed, %u intact, %u missing, %u damaged, %u downloaded, %u failed", s_st.total,
             s_st.intact, s_st.missing, s_st.corrupt, s_st.fetched, s_st.failed);
out:
    free(v);
    free(s_io); s_io = NULL;
    s_running = false;
    vTaskDelete(NULL);
}

esp_err_t mot_sync_start(bool full)
{
    if (s_running) return ESP_ERR_INVALID_STATE;
    s_running = true;
    s_full = full;
    k210_file_init();
    if (xTaskCreate(sync_task, "mot_sync", 6144, NULL, 3, NULL) != pdPASS) { s_running = false; return ESP_ERR_NO_MEM; }
    return ESP_OK;
}
