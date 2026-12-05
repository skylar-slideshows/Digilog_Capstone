/**
  **********************************************************************************
  * MIX FILES - DIGILOG CONSOLE (Master controller)
  **********************************************************************************
  * @file mix/mix_file.c
  * @brief See mix_file.h.
  *
  * The file (version 4; the remote app reads and writes the same JSON, keeping what it doesn't edit):
  *   { "version": 4, "current_channel": "Channel 1",
  *     "channels": { "Channel 1": { "name": "...",
  *                                  "knobs":   { "<tag>": 0-65535, ... },
  *                                  "toggles": { "<tag>": true/false, ... },
  *                                  "cycles":  { "input_src": 0/1/2 },
  *                                  "insert": null, "chain": null }, ... },
  *     "master": { "knobs":   { "aux_return_1": 0-65535, ... "aux_return_4", "master_fader": 0-65535 },
  *                 "toggles": { "aux_return_1_to_mix": true/false, ... } },
  *     "automation": [ [ms, channel, "<tag>", value], ... ] }
  * "channels" and "master" are the static mix: each control's value wherever it has no moves
  * (before its first). "automation" is every move in time order: ms from 00:00:00:00 on the DAW's
  * SMPTE timecode, the channel (1-16, or "master"), the control's tag (the app's, or the master's
  * as above) and its value (knobs 0-65535, switches 0/1, the input type 0/1/2).
  * Versions 2 and 3 still load (version 3's per-control automation isn't read: re-record it).
  * Loading reads the file a few bytes at a time and writes the moves straight to the card's
  * store (mix_store.c), so a mix of any size needs only small buffers.
  **********************************************************************************
*/

#include "mix/mix_file.h"
#include "mix/master_fader.h"
#include "mix/mix_state.h"
#include "mix/mix_store.h"
#include "mix/automation.h"
#include "FreeRTOS_apps/bucket_link.h"
#include "control_integration/control_interface.h"
#include "CONFIG.h"
#include "app_fatfs.h" // USERFatFs, USERFile, USERPath (CubeMX)
#include "ff.h"
#include "FreeRTOS.h"
#include "task.h"
#include "semphr.h"
#include "cmsis_os2.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define MOUNT_RETRY_MS 2000U
#define AUTOSAVE_SUFFIX " (autosave)"
#define TMP_FILE "0:/AUTOSAVE.TMP"
#define META_BYTES 256U           // every file's header (see mix_file.h): a rename rewrites just this
#define META_HEAD  "{\"meta\": {"

static FIL s_copy; // the second file open while an old file is copied with a header in front


/*=============================== THE APP'S NAMES FOR THE CONTROLS ================================*/
// from the app's CONFIG.yaml: knob tag by ud id, toggles by sw id; the master's own

static const char *const KNOB_TAGS[MIX_KNOBS] = {
    "input",      "send_1",     "send_1_pan",  "send_2",     "send_2_pan", "send_3",      "send_3_pan",
    "send_4",     "eq_1_gain",  "eq_1_freq",   "eq_2_gain",  "eq_2_freq",  "eq_2_q",      "eq_3_gain",
    "eq_3_freq",  "eq_3_q",     "eq_4_gain",   "eq_4_freq",  "comp_input", "comp_atk",    "comp_thresh",
    "comp_rel",   "comp_deess", "comp_ratio",  "comp_output", "pan",       "fader",
};

#define TOGGLE_SEL (-1) // "sel" is kept with the toggles but isn't a switch
static const struct { const char *tag; int8_t sw; } TOGGLES[] = {
    {"phase", 1}, {"48v", 2}, {"hpf", 3}, {"solo", 4}, {"mute", 5}, {"sel", TOGGLE_SEL}, {"insert", 6}, {"pre", 7},
    {"eq_off", 8}, {"comp_off", 9}, {"sends_off", 10}, // the bypasses: saved, and automated like the others
};
#define TOGGLE_COUNT ((uint8_t)(sizeof(TOGGLES) / sizeof(TOGGLES[0])))

static int8_t knob_id (const char *tag)
{
    for (uint8_t i = 0; i < MIX_KNOBS; i++) if (strcmp(tag, KNOB_TAGS[i]) == 0) return (int8_t)i;
    return -1;
}

static int8_t toggle_index (const char *tag)
{
    for (uint8_t i = 0; i < TOGGLE_COUNT; i++) if (strcmp(tag, TOGGLES[i].tag) == 0) return (int8_t)i;
    return -1;
}

/** A channel lane's tag: a knob's, "input_src", or a toggle's */
static const char *lane_tag (uint8_t lane)
{
    if (lane < MIX_KNOBS) return KNOB_TAGS[lane];
    if (lane == AUTO_LANE_SW(0)) return "input_src";
    for (uint8_t i = 0; i < TOGGLE_COUNT; i++) if (TOGGLES[i].sw == (int8_t)(lane - MIX_KNOBS)) return TOGGLES[i].tag;
    return NULL;
}

/** A tag's lane on a channel; -1 if none */
static int8_t channel_lane (const char *tag)
{
    const int8_t k = knob_id(tag);
    if (k >= 0) return k;
    if (strcmp(tag, "input_src") == 0) return (int8_t)AUTO_LANE_SW(0);
    const int8_t t = toggle_index(tag);
    return (t >= 0 && TOGGLES[t].sw != TOGGLE_SEL) ? (int8_t)AUTO_LANE_SW(TOGGLES[t].sw) : -1;
}

/** The master's: "aux_return_2" -> 1, "aux_return_2_to_mix" -> AUX_RETURNS + 1; -1 if neither */
static int8_t master_lane (const char *tag)
{
    unsigned n = 0;
    char rest[12] = "";
    if (sscanf(tag, "aux_return_%u%11s", &n, rest) < 1 || n < 1U || n > AUX_RETURNS) return -1;
    if (rest[0] == '\0') return (int8_t)(n - 1U);
    if (strcmp(rest, "_to_mix") == 0) return (int8_t)(AUX_RETURNS + n - 1U);
    return -1;
}

static void master_tag (uint8_t lane, char *out, size_t size)
{
    if (lane < AUX_RETURNS) snprintf(out, size, "aux_return_%u", (unsigned)(lane + 1U));
    else snprintf(out, size, "aux_return_%u_to_mix", (unsigned)(lane - AUX_RETURNS + 1U));
}


/*=============================== CLOCK ================================*/

static volatile uint32_t s_base_s;     // seconds since 2000-01-01 00:00:00 at s_base_tick
static volatile TickType_t s_base_tick;
static volatile bool s_clock_set;

// days since 1970-01-01 (H. Hinnant's civil-calendar algorithms)
static int32_t days_from_civil (int32_t y, uint32_t m, uint32_t d)
{
    y -= (m <= 2U);
    const int32_t era = (y >= 0 ? y : y - 399) / 400;
    const uint32_t yoe = (uint32_t)(y - era * 400);
    const uint32_t doy = (153U * (m > 2U ? m - 3U : m + 9U) + 2U) / 5U + d - 1U;
    const uint32_t doe = yoe * 365U + yoe / 4U - yoe / 100U + doy;
    return era * 146097 + (int32_t)doe - 719468;
}

static void civil_from_days (int32_t z, mix_time_t *t)
{
    z += 719468;
    const int32_t era = (z >= 0 ? z : z - 146096) / 146097;
    const uint32_t doe = (uint32_t)(z - era * 146097);
    const uint32_t yoe = (doe - doe / 1460U + doe / 36524U - doe / 146096U) / 365U;
    const uint32_t doy = doe - (365U * yoe + yoe / 4U - yoe / 100U);
    const uint32_t mp = (5U * doy + 2U) / 153U;
    const uint32_t d = doy - (153U * mp + 2U) / 5U + 1U;
    const uint32_t m = mp < 10U ? mp + 3U : mp - 9U;
    t->year = (uint16_t)((int32_t)yoe + era * 400 + (m <= 2U));
    t->month = (uint8_t)m;
    t->day = (uint8_t)d;
}

#define DAYS_1970_TO_2000 10957

void mix_clock_set (const mix_time_t *t)
{
    if (t == NULL || t->year < 2000U || t->year > 2099U || t->month < 1U || t->month > 12U || t->day < 1U ||
        t->day > 31U || t->hour > 23U || t->minute > 59U || t->second > 59U)
    {
        return;
    }
    const uint32_t days = (uint32_t)(days_from_civil(t->year, t->month, t->day) - DAYS_1970_TO_2000);
    const uint32_t s = days * 86400U + t->hour * 3600U + t->minute * 60U + t->second;
    taskENTER_CRITICAL();
    s_base_s = s;
    s_base_tick = xTaskGetTickCount();
    s_clock_set = true;
    taskEXIT_CRITICAL();
}

bool mix_clock_is_set (void)
{
    return s_clock_set;
}

void mix_clock_now (mix_time_t *t)
{
    if (t == NULL) return;
    taskENTER_CRITICAL();
    const uint32_t base = s_base_s;
    const TickType_t since = xTaskGetTickCount() - s_base_tick;
    taskEXIT_CRITICAL();
    const uint32_t s = base + (uint32_t)(since / configTICK_RATE_HZ);
    civil_from_days((int32_t)(s / 86400U) + DAYS_1970_TO_2000, t);
    const uint32_t sod = s % 86400U;
    t->hour = (uint8_t)(sod / 3600U);
    t->minute = (uint8_t)((sod / 60U) % 60U);
    t->second = (uint8_t)(sod % 60U);
}

uint32_t mix_clock_fattime (void)
{
    mix_time_t t;
    mix_clock_now(&t);
    if (!s_clock_set) t.year = 2026; // never set: at least a plausible year (FAT dates start at 1980)
    return ((uint32_t)(t.year - 1980U) << 25) | ((uint32_t)t.month << 21) | ((uint32_t)t.day << 16) |
           ((uint32_t)t.hour << 11) | ((uint32_t)t.minute << 5) | ((uint32_t)t.second >> 1);
}


/*=============================== THE CARD ================================*/

static bool s_mounted, s_store_ready;
static TickType_t s_last_mount_try;
static bool s_tried_mount;

static void path_of (char *out, size_t size, const char *name)
{
    snprintf(out, size, "%s%s", USERPath, name); // "0:/" + "14-05-33.dgl"
}

/** After a failed operation: if the card itself failed, mount it again next time */
static void card_failed (FRESULT fr)
{
    if (fr == FR_DISK_ERR || fr == FR_NOT_READY || fr == FR_INT_ERR || fr == FR_INVALID_OBJECT || fr == FR_TIMEOUT)
    {
        s_mounted = false;
        (void)f_mount(NULL, USERPath, 0);
    }
}

static mix_result_t do_mount (void)
{
    s_tried_mount = true;
    s_last_mount_try = xTaskGetTickCount();
    if (s_mounted) return MIX_OK;
    const FRESULT fr = f_mount(&USERFatFs, USERPath, 1); // 1: mount now, so we know
    if (fr == FR_OK)
    {
        s_mounted = true;
        if (!s_store_ready) // the first time: the mix has no moves yet (the last session's files go)
        {
            static const uint64_t none[AUTO_CHANNELS] = {0};
            store_reset();
            s_store_ready = true;
            automation_store_loaded(none);
        }
        return MIX_OK;
    }
    (void)f_mount(NULL, USERPath, 0);
    if (fr == FR_NO_FILESYSTEM) return MIX_NOT_FORMATTED;
    if (fr == FR_NOT_READY || fr == FR_DISK_ERR) return MIX_NO_CARD;
    return MIX_DISK_ERROR;
}

static mix_result_t do_format (void)
{
    if (do_mount() != MIX_NOT_FORMATTED) return MIX_DISK_ERROR; // only an unformatted card
    static uint8_t work[_MAX_SS];
    if (f_mkfs(USERPath, FM_ANY, 0, work, sizeof(work)) != FR_OK) return MIX_DISK_ERROR;
    return do_mount();
}

static bool is_dgl (const char *name)
{
    const char *dot = strrchr(name, '.');
    return dot != NULL && (dot[1] == 'D' || dot[1] == 'd') && (dot[2] == 'G' || dot[2] == 'g') &&
           (dot[3] == 'L' || dot[3] == 'l') && dot[4] == '\0';
}

/*=============================== VERSIONS: THE HEADER ================================*/

static uint32_t stamp_of (const mix_time_t *t)
{
    const uint32_t days = (uint32_t)(days_from_civil(t->year, t->month, t->day) - DAYS_1970_TO_2000);
    return days * 86400U + t->hour * 3600U + t->minute * 60U + t->second;
}

static uint32_t now_stamp (void)
{
    mix_time_t t;
    mix_clock_now(&t);
    return stamp_of(&t);
}

void mix_file_time_text (uint32_t saved, char *out, size_t size)
{
    mix_time_t t;
    civil_from_days((int32_t)(saved / 86400U) + DAYS_1970_TO_2000, &t);
    const uint32_t sod = saved % 86400U;
    snprintf(out, size, "%04u-%02u-%02u %02u:%02u:%02u", t.year, t.month, t.day, (unsigned)(sod / 3600U),
             (unsigned)((sod / 60U) % 60U), (unsigned)(sod % 60U));
}

static int digits (const char *s, uint8_t n)
{
    int v = 0;
    for (uint8_t i = 0; i < n; i++)
    {
        if (s[i] < '0' || s[i] > '9') return -1;
        v = v * 10 + (s[i] - '0');
    }
    return v;
}

/** "2026-12-02 00:34:02" -> seconds since 2000 (0 if it can't be read) */
static uint32_t stamp_from_text (const char *s)
{
    if (strlen(s) < 19U || s[4] != '-' || s[7] != '-' || s[10] != ' ' || s[13] != ':' || s[16] != ':') return 0;
    const int y = digits(s, 4), mo = digits(s + 5, 2), d = digits(s + 8, 2);
    const int h = digits(s + 11, 2), mi = digits(s + 14, 2), se = digits(s + 17, 2);
    if (y < 2000 || mo < 1 || mo > 12 || d < 1 || d > 31 || h < 0 || h > 23 || mi < 0 || mi > 59 || se < 0 || se > 59) return 0;
    const mix_time_t t = {(uint16_t)y, (uint8_t)mo, (uint8_t)d, (uint8_t)h, (uint8_t)mi, (uint8_t)se};
    return stamp_of(&t);
}

void mix_file_clean_name (const char *in, char out[MIX_TITLE_MAX + 1])
{
    size_t n = 0;
    for (; in != NULL && *in != '\0' && n < MIX_TITLE_MAX; in++)
    {
        const char c = *in;
        if (c < 0x20 || c > 0x7E || c == '"' || c == '\\' || c == '%' || c == '$' || c == '^' || c == '#') continue;
        if (c == ' ' && n == 0U) continue; // no leading spaces
        out[n++] = c;
    }
    while (n > 0U && out[n - 1U] == ' ') n--;
    out[n] = '\0';
}

/** A new mix with no name yet: "Mix 2026-12-02 00:34" (the remote app asks for one; RENAME changes it) */
static void provisional_name (char out[MIX_TITLE_MAX + 1])
{
    mix_time_t t;
    mix_clock_now(&t);
    snprintf(out, MIX_TITLE_MAX + 1U, "Mix %04u-%02u-%02u %02u:%02u", t.year, t.month, t.day, t.hour, t.minute);
}

/** The header: exactly META_BYTES characters, the last a newline (plus a terminating zero). Names are
 *  clean (mix_file_clean_name), so nothing in them needs escaping. */
static void meta_text (char out[META_BYTES + 1], const char *mix, const char *title, uint32_t saved, bool autosave, bool automation)
{
    char when[24];
    mix_file_time_text(saved, when, sizeof(when));
    int n = snprintf(out, META_BYTES + 1U, META_HEAD "\"mix\": \"%s\", \"title\": \"%s\", \"saved\": \"%s\", \"autosave\": %s, \"automation\": %s},",
                     mix, title, when, autosave ? "true" : "false", automation ? "true" : "false");
    if (n < 0 || n > (int)META_BYTES - 1) n = (int)META_BYTES - 1; // (at most about 140: never)
    memset(out + n, ' ', META_BYTES - 1U - (size_t)n);
    out[META_BYTES - 1U] = '\n';
    out[META_BYTES] = '\0';
}

/** One of the header's strings: the text after key up to its closing quote */
static void meta_string (const char *head, const char *key, char *out, size_t size)
{
    out[0] = '\0';
    const char *p = strstr(head, key);
    if (p == NULL) return;
    p += strlen(key);
    size_t n = 0;
    while (*p != '\0' && *p != '"' && n + 1U < size) out[n++] = *p++;
    out[n] = '\0';
}

typedef enum { ENTRY_NONE = 0, ENTRY_OLD, ENTRY_HEADER } entry_kind_t;

/** What a file is a version of: its header; or, for a file from before headers, its name and date */
static entry_kind_t read_entry (const FILINFO *fno, mix_entry_t *e)
{
    memset(e, 0, sizeof(*e));
    strncpy(e->file, fno->fname, MIX_NAME_MAX);
    char path[MIX_NAME_MAX + 8], head[META_BYTES + 1];
    path_of(path, sizeof(path), fno->fname);
    UINT got = 0;
    if (f_open(&USERFile, path, FA_READ) != FR_OK) return ENTRY_NONE;
    const FRESULT fr = f_read(&USERFile, head, META_BYTES, &got);
    (void)f_close(&USERFile);
    if (fr != FR_OK) return ENTRY_NONE;
    head[got] = '\0';
    if (strncmp(head, META_HEAD, strlen(META_HEAD)) == 0)
    {
        char when[24];
        meta_string(head, "\"mix\": \"", e->mix, sizeof(e->mix));
        meta_string(head, "\"title\": \"", e->title, sizeof(e->title));
        meta_string(head, "\"saved\": \"", when, sizeof(when));
        e->saved = stamp_from_text(when);
        e->autosave = strstr(head, "\"autosave\": true") != NULL;
        e->automation = strstr(head, "\"automation\": true") != NULL;
        if (e->mix[0] != '\0') return ENTRY_HEADER;
    }
    // "<mix>.dgl" or "<mix> (autosave).dgl", saved when the card says
    char base[MIX_NAME_MAX + 1];
    memcpy(base, e->file, sizeof(base));
    char *dot = strrchr(base, '.');
    if (dot != NULL) *dot = '\0';
    const size_t n = strlen(base), suffix = strlen(AUTOSAVE_SUFFIX);
    e->autosave = n >= suffix && strcmp(base + n - suffix, AUTOSAVE_SUFFIX) == 0;
    if (e->autosave) base[n - suffix] = '\0';
    mix_file_clean_name(base, e->mix);
    if (e->mix[0] == '\0') snprintf(e->mix, sizeof(e->mix), "Mix");
    e->title[0] = '\0';
    const mix_time_t t = {(uint16_t)(1980U + (fno->fdate >> 9)), (uint8_t)((fno->fdate >> 5) & 15U), (uint8_t)(fno->fdate & 31U),
                          (uint8_t)(fno->ftime >> 11), (uint8_t)((fno->ftime >> 5) & 63U), (uint8_t)((fno->ftime & 31U) * 2U)};
    e->saved = (t.year >= 2000U && t.month >= 1U && t.month <= 12U && t.day >= 1U) ? stamp_of(&t) : 0U;
    return ENTRY_OLD;
}

static bool listable (const FILINFO *fno)
{
    return (fno->fattrib & (AM_DIR | AM_HID | AM_SYS)) == 0U && is_dgl(fno->fname) && strlen(fno->fname) <= MIX_NAME_MAX;
}

static uint16_t do_list (mix_entry_t *list, uint16_t max)
{
    if (list == NULL || max == 0U || do_mount() != MIX_OK) return 0;
    DIR dir;
    FILINFO fno;
    FRESULT fr = f_opendir(&dir, USERPath);
    if (fr != FR_OK)
    {
        card_failed(fr);
        return 0;
    }
    uint16_t n = 0;
    while ((fr = f_readdir(&dir, &fno)) == FR_OK && fno.fname[0] != '\0')
    {
        mix_entry_t e;
        if (!listable(&fno) || read_entry(&fno, &e) == ENTRY_NONE) continue;
        uint16_t at = n; // the newest first; when the list is full, the oldest gives way
        while (at > 0U && list[at - 1U].saved < e.saved) at--;
        if (at >= max) continue;
        if (n < max) n++;
        for (uint16_t i = (uint16_t)(n - 1U); i > at; i--) list[i] = list[i - 1U];
        list[at] = e;
    }
    (void)f_closedir(&dir);
    if (fr != FR_OK) card_failed(fr);
    return n;
}

static mix_result_t do_delete (const char *name)
{
    const mix_result_t m = do_mount();
    if (m != MIX_OK) return m;
    char path[MIX_NAME_MAX + 8];
    path_of(path, sizeof(path), name);
    const FRESULT fr = f_unlink(path);
    if (fr == FR_OK) return MIX_OK;
    card_failed(fr);
    return (fr == FR_NO_FILE) ? MIX_NOT_FOUND : MIX_DISK_ERROR;
}

const char *mix_file_result_text (mix_result_t r)
{
    switch (r)
    {
        case MIX_OK:            return "OK";
        case MIX_NO_CARD:       return "No SD card";
        case MIX_NOT_FORMATTED: return "The SD card isn't formatted";
        case MIX_DISK_ERROR:    return "SD card error";
        case MIX_NOT_FOUND:     return "That mix isn't on the card";
        case MIX_BAD_FILE:      return "Not a mix this console can read";
        case MIX_EXISTS:        return "No free title for this second: try again";
        case MIX_BUSY:          return "AUTO REC is recording or writing its moves: wait for it";
        default:                return "?";
    }
}


/*=============================== SAVING (JSON out) ================================*/

typedef struct
{
    FIL *f;
    char buf[128];
    uint16_t n;
    bool err;
} writer_t;

static void w_flush (writer_t *w)
{
    if (w->n == 0U || w->err) { w->n = 0; return; }
    UINT done = 0;
    if (f_write(w->f, w->buf, w->n, &done) != FR_OK || done != w->n) w->err = true;
    w->n = 0;
}

static void w_char (writer_t *w, char c)
{
    if (w->n >= sizeof(w->buf)) w_flush(w);
    w->buf[w->n++] = c;
}

static void w_str (writer_t *w, const char *s)
{
    while (*s) w_char(w, *s++);
}

static void w_fmt (writer_t *w, const char *fmt, ...)
{
    char text[64];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    w_str(w, text);
}

static void w_json_string (writer_t *w, const char *s)
{
    w_char(w, '"');
    for (; *s; s++)
    {
        const unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') { w_char(w, '\\'); w_char(w, (char)c); }
        else if (c < 0x20U) w_fmt(w, "\\u%04x", (unsigned)c);
        else w_char(w, (char)c);
    }
    w_char(w, '"');
}

static void write_channel (writer_t *w, uint16_t ch, bool last)
{
    mix_channel_t v;
    mix_state_get(ch, &v);
    char name[CHANNEL_NAME_MAX + 1];
    bucket_link_name_get(ch, name);
    char label[16];
    snprintf(label, sizeof(label), "Channel %u", (unsigned)(ch + 1U));

    w_str(w, "    ");
    w_json_string(w, label);
    w_str(w, ": {\n      \"name\": ");
    w_json_string(w, name[0] ? name : label); // unnamed: the app's own default name
    w_str(w, ",\n      \"knobs\": {\n");
    for (uint8_t id = 0; id < MIX_KNOBS; id++)
    {
        w_fmt(w, "        \"%s\": %u%s\n", KNOB_TAGS[id], (unsigned)v.knob[id], id + 1U < MIX_KNOBS ? "," : "");
    }
    w_str(w, "      },\n      \"toggles\": {\n");
    for (uint8_t i = 0; i < TOGGLE_COUNT; i++)
    {
        const bool on = TOGGLES[i].sw == TOGGLE_SEL ? v.sel : v.sw[TOGGLES[i].sw] != 0U;
        w_fmt(w, "        \"%s\": %s%s\n", TOGGLES[i].tag, on ? "true" : "false", i + 1U < TOGGLE_COUNT ? "," : "");
    }
    w_fmt(w, "      },\n      \"cycles\": {\n        \"input_src\": %u\n      },\n", (unsigned)v.sw[0]);
    w_fmt(w, "      \"insert\": null,\n      \"chain\": null\n    }%s\n", last ? "" : ",");
}

static void write_master (writer_t *w)
{
    char tag[24];
    w_str(w, "  \"master\": {\n    \"knobs\": {\n");
    for (uint8_t i = 0; i < AUX_RETURNS; i++)
    {
        master_tag(i, tag, sizeof(tag));
        w_fmt(w, "      \"%s\": %u,\n", tag, (unsigned)mix_state_get_master(i));
    }
    w_fmt(w, "      \"master_fader\": %u\n", (unsigned)master_fader_get()); // not automated: one value per mix
    w_str(w, "    },\n    \"toggles\": {\n");
    for (uint8_t i = 0; i < AUX_RETURNS; i++)
    {
        master_tag((uint8_t)(AUX_RETURNS + i), tag, sizeof(tag));
        w_fmt(w, "      \"%s\": %s%s\n", tag, mix_state_get_master((uint8_t)(AUX_RETURNS + i)) ? "true" : "false", i + 1U < AUX_RETURNS ? "," : "");
    }
    w_str(w, "    }\n  },\n");
}

/** Every move, in time order, straight from the card's store */
static void write_automation (writer_t *w)
{
    static store_ev_t chunk[32];
    w_str(w, "  \"automation\": [");
    const uint32_t n = store_count();
    bool first = true;
    for (uint32_t i = 0; i < n && !w->err;)
    {
        uint16_t got = 0;
        if (!store_read(i, chunk, 32, &got) || got == 0U) { w->err = true; break; }
        for (uint16_t j = 0; j < got; j++)
        {
            const store_ev_t *e = &chunk[j];
            char tag[24];
            if (e->ch == AUTO_MASTER_CH) master_tag(e->lane, tag, sizeof(tag));
            else
            {
                const char *t = lane_tag(e->lane);
                if (t == NULL) continue;
                snprintf(tag, sizeof(tag), "%s", t);
            }
            if (e->ch == AUTO_MASTER_CH) w_fmt(w, "%s\n    [%lu, \"master\", \"%s\", %u]", first ? "" : ",", (unsigned long)e->t, tag, (unsigned)e->value);
            else w_fmt(w, "%s\n    [%lu, %u, \"%s\", %u]", first ? "" : ",", (unsigned long)e->t, (unsigned)(e->ch + 1U), tag, (unsigned)e->value);
            first = false;
        }
        i += got;
    }
    w_str(w, first ? "]\n" : "\n  ]\n");
}

/** The whole mix to a file. new_only: fail if it exists; otherwise written alongside and renamed over it. */
static mix_result_t save_as (const char *name, bool new_only, const char *mix, const char *title, uint32_t saved, bool autosave, bool automation)
{
    char path[MIX_NAME_MAX + 8];
    path_of(path, sizeof(path), name);
    const char *target = new_only ? path : TMP_FILE;
    FRESULT fr = f_open(&USERFile, target, FA_WRITE | (new_only ? FA_CREATE_NEW : FA_CREATE_ALWAYS));
    if (fr == FR_EXIST) return MIX_EXISTS;
    if (fr != FR_OK)
    {
        card_failed(fr);
        return MIX_DISK_ERROR;
    }
    writer_t w = {.f = &USERFile};
    char head[META_BYTES + 1];
    meta_text(head, mix, title, saved, autosave, automation);
    w_str(&w, head); // "{"meta": {...}," then the mix as it always was
    w_str(&w, "  \"version\": 4,\n  \"current_channel\": \"Channel 1\",\n  \"channels\": {\n");
    for (uint16_t ch = 0; ch < CONSOLE_CHANNELS; ch++) write_channel(&w, ch, ch + 1U == CONSOLE_CHANNELS);
    w_str(&w, "  },\n");
    write_master(&w);
    write_automation(&w);
    w_str(&w, "}\n");
    w_flush(&w);
    fr = f_close(&USERFile);
    if (w.err || fr != FR_OK)
    {
        (void)f_unlink(target); // no half-written mixes
        card_failed(fr != FR_OK ? fr : FR_DISK_ERR);
        return MIX_DISK_ERROR;
    }
    if (!new_only)
    {
        (void)f_unlink(path);
        if (f_rename(TMP_FILE, path) != FR_OK) return MIX_DISK_ERROR;
    }
    return MIX_OK;
}

// what was last saved, for autosave
static uint32_t s_saved_changes, s_saved_moves;
static TickType_t s_saved_at;
static char s_mix[MIX_TITLE_MAX + 1];          // the mix autosave saves into: the one last saved or loaded
static char s_autosave_file[MIX_NAME_MAX + 1]; // its autosave file, once known ("" until then)
static char s_automation_file[MIX_NAME_MAX + 1]; // its "(automation)" file, likewise
static volatile uint32_t s_autosaves;
static char s_autosave_name[MIX_NAME_MAX + 1];

static void mark_saved (void)
{
    s_saved_changes = mix_state_changes();
    s_saved_moves = automation_moves_recorded();
    s_saved_at = xTaskGetTickCount();
}

static void set_current_mix (const char *mix)
{
    if (strcmp(s_mix, mix) == 0) return;
    taskENTER_CRITICAL();
    snprintf(s_mix, sizeof(s_mix), "%s", mix);
    taskEXIT_CRITICAL();
    s_autosave_file[0] = '\0'; // found (or made) at its first autosave
    s_automation_file[0] = '\0';
}

void mix_file_current_mix (char out[MIX_TITLE_MAX + 1])
{
    taskENTER_CRITICAL();
    memcpy(out, s_mix, sizeof(s_mix));
    taskEXIT_CRITICAL();
}

/** A new file's name: when it was saved ("2026-12-02 00-34-02.dgl", " (2)" for a second one that second) */
static void time_file (char out[MIX_NAME_MAX + 1], const mix_time_t *t, uint8_t attempt, const char *suffix)
{
    int n = snprintf(out, MIX_NAME_MAX + 1U, "%04u-%02u-%02u %02u-%02u-%02u", t->year, t->month, t->day, t->hour, t->minute, t->second);
    if (attempt > 0U && n > 0) n += snprintf(out + n, MIX_NAME_MAX + 1U - (size_t)n, " (%u)", (unsigned)attempt + 1U);
    if (n > 0) snprintf(out + n, MIX_NAME_MAX + 1U - (size_t)n, "%s.dgl", suffix);
}

static mix_result_t do_save_version (const char *mix, char saved_file[MIX_NAME_MAX + 1])
{
    if (automation_busy()) return MIX_BUSY; // its moves aren't all in the store yet
    const mix_result_t m = do_mount();
    if (m != MIX_OK) return m;
    char name[MIX_TITLE_MAX + 1];
    mix_file_clean_name(mix, name);
    if (name[0] == '\0') provisional_name(name);
    mix_time_t t;
    mix_clock_now(&t);
    for (uint8_t attempt = 0; attempt < 10U; attempt++)
    {
        char file[MIX_NAME_MAX + 1];
        time_file(file, &t, attempt, "");
        const mix_result_t r = save_as(file, true, name, "", stamp_of(&t), false, false);
        if (r == MIX_EXISTS) continue; // saved twice in a second: the next name
        if (r == MIX_OK)
        {
            if (saved_file != NULL) memcpy(saved_file, file, sizeof(file));
            set_current_mix(name);
            mark_saved();
        }
        return r;
    }
    return MIX_EXISTS;
}

/** The file the current mix's autosave (or its "(automation)" version) goes into: the one on the card already,
 *  else a new one */
static void find_kind_file (bool automation, char out[MIX_NAME_MAX + 1])
{
    DIR dir;
    FILINFO fno;
    out[0] = '\0';
    if (f_opendir(&dir, USERPath) == FR_OK)
    {
        while (f_readdir(&dir, &fno) == FR_OK && fno.fname[0] != '\0')
        {
            mix_entry_t e;
            if (!listable(&fno) || read_entry(&fno, &e) == ENTRY_NONE) continue;
            if ((automation ? e.automation : e.autosave) && strcmp(e.mix, s_mix) == 0)
            {
                memcpy(out, e.file, MIX_NAME_MAX + 1U);
                break;
            }
        }
        (void)f_closedir(&dir);
    }
    if (out[0] == '\0')
    {
        mix_time_t t;
        mix_clock_now(&t);
        time_file(out, &t, 0, automation ? " (automation)" : AUTOSAVE_SUFFIX);
    }
}

/** An AUTO REC pass has been written into the mix: the mix (its moves with it) into its "(automation)" version */
static void automation_save (void)
{
    if (!s_mounted) return;
    if (s_mix[0] == '\0')
    {
        char name[MIX_TITLE_MAX + 1];
        provisional_name(name);
        set_current_mix(name);
    }
    if (s_automation_file[0] == '\0') find_kind_file(true, s_automation_file);
    if (save_as(s_automation_file, false, s_mix, "", now_stamp(), false, true) == MIX_OK)
    {
        memcpy(s_autosave_name, s_automation_file, sizeof(s_autosave_name));
        s_autosaves++;
        printf("\r\nAUTO REC: the pass saved into %s (%s)\n", s_mix, s_automation_file);
    }
    mark_saved();
}

/** Autosave: AUTOSAVE_PERIOD_MS after the last save if the mix changed, or after AUTOSAVE_AFTER_MOVES moves */
static void autosave_check (void)
{
    if (!s_mounted || automation_busy()) return;
    const bool changed = mix_state_changes() != s_saved_changes;
    const uint32_t moves = automation_moves_recorded() - s_saved_moves;
    const bool period = changed && (TickType_t)(xTaskGetTickCount() - s_saved_at) >= pdMS_TO_TICKS(AUTOSAVE_PERIOD_MS);
    if (!period && moves < AUTOSAVE_AFTER_MOVES) return;

    if (s_mix[0] == '\0') // a mix started here and never saved: named with the time (RENAME on the MIXES page)
    {
        char name[MIX_TITLE_MAX + 1];
        provisional_name(name);
        set_current_mix(name);
    }
    if (s_autosave_file[0] == '\0') find_kind_file(false, s_autosave_file);
    if (save_as(s_autosave_file, false, s_mix, "", now_stamp(), true, false) == MIX_OK)
    {
        memcpy(s_autosave_name, s_autosave_file, sizeof(s_autosave_name));
        s_autosaves++;
        printf("\r\nAutosaved %s (%s)\n", s_mix, s_autosave_file);
    }
    mark_saved(); // even if it failed: try again a period later, not every pass
}

/** Rewrites a file's header with mix and/or title (NULL: as it is), keeping when it was saved and whether it's an
 *  autosave. A file from before headers is copied with one in front, and the copy replaces it. */
static mix_result_t set_header (const char *file, const char *mix, const char *title)
{
    char path[MIX_NAME_MAX + 8];
    path_of(path, sizeof(path), file);
    FILINFO fno;
    FRESULT fr = f_stat(path, &fno);
    if (fr != FR_OK)
    {
        if (fr == FR_NO_FILE) return MIX_NOT_FOUND;
        card_failed(fr);
        return MIX_DISK_ERROR;
    }
    mix_entry_t e;
    const entry_kind_t kind = read_entry(&fno, &e);
    if (kind == ENTRY_NONE) return MIX_DISK_ERROR;
    char head[META_BYTES + 1];
    meta_text(head, mix != NULL ? mix : e.mix, title != NULL ? title : e.title, e.saved != 0U ? e.saved : now_stamp(), e.autosave, e.automation);
    UINT put = 0;
    if (kind == ENTRY_HEADER) // in place
    {
        fr = f_open(&USERFile, path, FA_WRITE | FA_OPEN_EXISTING);
        if (fr == FR_OK)
        {
            fr = f_write(&USERFile, head, META_BYTES, &put);
            const FRESULT c = f_close(&USERFile);
            if (fr == FR_OK) fr = c;
        }
        if (fr != FR_OK || put != META_BYTES)
        {
            card_failed(fr != FR_OK ? fr : FR_DISK_ERR);
            return MIX_DISK_ERROR;
        }
        return MIX_OK;
    }
    // from before headers: the header, then the old file after its opening brace, into a copy that replaces it
    fr = f_open(&USERFile, path, FA_READ);
    if (fr == FR_OK)
    {
        fr = f_open(&s_copy, TMP_FILE, FA_WRITE | FA_CREATE_ALWAYS);
        if (fr != FR_OK) (void)f_close(&USERFile);
    }
    if (fr != FR_OK)
    {
        card_failed(fr);
        return MIX_DISK_ERROR;
    }
    fr = f_write(&s_copy, head, META_BYTES, &put);
    if (put != META_BYTES) fr = FR_DISK_ERR;
    bool brace = false;
    char buf[256];
    UINT got = 1;
    while (fr == FR_OK && got > 0U)
    {
        fr = f_read(&USERFile, buf, sizeof(buf), &got);
        size_t from = 0;
        if (!brace)
        {
            while (from < got && buf[from] != '{') from++;
            if (from >= got) continue;
            brace = true;
            from++;
        }
        if (fr == FR_OK && got > from)
        {
            fr = f_write(&s_copy, buf + from, got - (UINT)from, &put);
            if (put != got - (UINT)from) fr = FR_DISK_ERR;
        }
    }
    const FRESULT c1 = f_close(&USERFile), c2 = f_close(&s_copy);
    if (fr == FR_OK) fr = c1 != FR_OK ? c1 : c2;
    if (fr != FR_OK || !brace)
    {
        (void)f_unlink(TMP_FILE);
        if (fr != FR_OK) card_failed(fr);
        return fr != FR_OK ? MIX_DISK_ERROR : MIX_BAD_FILE;
    }
    (void)f_unlink(path);
    if (f_rename(TMP_FILE, path) != FR_OK) return MIX_DISK_ERROR;
    return MIX_OK;
}

static mix_result_t do_rename_version (const char *file, const char *title)
{
    const mix_result_t m = do_mount();
    if (m != MIX_OK) return m;
    char t[MIX_TITLE_MAX + 1];
    mix_file_clean_name(title, t);
    return set_header(file, NULL, t); // "" takes its own name away
}

static mix_result_t do_rename_mix (const char *mix, const char *new_name)
{
    const mix_result_t m = do_mount();
    if (m != MIX_OK) return m;
    char to[MIX_TITLE_MAX + 1];
    mix_file_clean_name(new_name, to);
    if (to[0] == '\0') return MIX_NOT_FOUND;
    // files with a header are rewritten on the way through the folder; one from before headers at a time
    // after it (its copy changes the folder), and then round again
    mix_result_t r = MIX_NOT_FOUND;
    for (uint8_t round = 0; round < MIX_LIST_MAX + 1U; round++)
    {
        DIR dir;
        FILINFO fno;
        if (f_opendir(&dir, USERPath) != FR_OK) return MIX_DISK_ERROR;
        char old[MIX_NAME_MAX + 1] = "";
        while (f_readdir(&dir, &fno) == FR_OK && fno.fname[0] != '\0')
        {
            mix_entry_t e;
            if (!listable(&fno)) continue;
            const entry_kind_t kind = read_entry(&fno, &e);
            if (kind == ENTRY_NONE || strcmp(e.mix, mix) != 0) continue;
            if (kind == ENTRY_OLD) { memcpy(old, e.file, sizeof(old)); break; }
            r = set_header(e.file, to, NULL);
            if (r != MIX_OK) break;
        }
        (void)f_closedir(&dir);
        if (r != MIX_OK && r != MIX_NOT_FOUND) return r;
        if (old[0] == '\0') break;
        r = set_header(old, to, NULL);
        if (r != MIX_OK) return r;
    }
    if (r == MIX_OK && strcmp(s_mix, mix) == 0)
    {
        taskENTER_CRITICAL();
        memcpy(s_mix, to, sizeof(s_mix)); // autosave carries on into the same file
        taskEXIT_CRITICAL();
    }
    return r;
}

uint32_t mix_file_autosaves (char name[MIX_NAME_MAX + 1])
{
    if (name != NULL) memcpy(name, s_autosave_name, MIX_NAME_MAX + 1);
    return s_autosaves;
}


/*=============================== LOADING (JSON in) ================================*/

#define KEY_MAX   24 // longest key kept (longer ones can't be ours)
#define DEPTH_MAX 8  // nesting this console reads (the file has 4)

typedef struct
{
    FIL *f;
    char buf[128];
    UINT len, pos;
    bool eof, err;
} reader_t;

/** What the parser fills for the channel being read */
typedef struct
{
    int16_t channel; //!< console channel of the object being read; -1 none
    mix_channel_t v; //!< the file's values (the bucket's defaults for anything missing)
    char name[CHANNEL_NAME_MAX + 1];
} pending_t;

typedef struct
{
    reader_t r;
    char path[DEPTH_MAX][KEY_MAX + 1]; // the key at each depth
    uint16_t elem[DEPTH_MAX + 1];      // the element being read in an array at each depth
    pending_t p;
    mix_load_report_t *report;
    uint16_t master[MIX_MASTER];       // "master"
    bool have_master;
    uint16_t master_fader;             // "master": { "knobs": { "master_fader": P } }
    bool have_master_fader;
    // "automation": the move being read, [ms, channel, "tag", value]
    uint32_t auto_t, last_t;
    int16_t auto_ch;
    char auto_tag[KEY_MAX + 1];
    bool store_ok;
    uint64_t used[AUTO_CHANNELS];
} loader_t;

static int r_peek (reader_t *r)
{
    if (r->pos >= r->len)
    {
        if (r->eof || r->err) return -1;
        if (f_read(r->f, r->buf, sizeof(r->buf), &r->len) != FR_OK) { r->err = true; return -1; }
        r->pos = 0;
        if (r->len == 0U) { r->eof = true; return -1; }
    }
    return (unsigned char)r->buf[r->pos];
}

static int r_next (reader_t *r)
{
    const int c = r_peek(r);
    if (c >= 0) r->pos++;
    return c;
}

static void r_ws (reader_t *r)
{
    int c;
    while ((c = r_peek(r)) == ' ' || c == '\t' || c == '\r' || c == '\n') r->pos++;
}

/** A JSON string (after its opening quote), kept up to size-1 characters; escapes simplified */
static bool r_string (reader_t *r, char *out, size_t size)
{
    size_t n = 0;
    for (;;)
    {
        int c = r_next(r);
        if (c < 0) return false;
        if (c == '"') break;
        if (c == '\\')
        {
            c = r_next(r);
            if (c < 0) return false;
            if (c == 'u') { for (uint8_t k = 0; k < 4U; k++) if (r_next(r) < 0) return false; c = '?'; }
            else if (c == 'n' || c == 't' || c == 'r' || c == 'b' || c == 'f') c = ' ';
        }
        if (n + 1U < size) out[n++] = (char)c;
    }
    out[n] = '\0';
    return true;
}

typedef enum { LEAF_STRING, LEAF_NUMBER, LEAF_BOOL, LEAF_NULL } leaf_t;

/** One move read: into the new store, if it's in time order */
static void take_move (loader_t *L, int32_t number)
{
    int8_t lane = -1;
    int32_t v = number < 0 ? 0 : number > 65535 ? 65535 : number;
    if (L->auto_ch == AUTO_MASTER_CH)
    {
        lane = master_lane(L->auto_tag);
        if (lane >= AUX_RETURNS) v = v != 0;
    }
    else if (L->auto_ch >= 0 && L->auto_ch < CONSOLE_CHANNELS)
    {
        lane = channel_lane(L->auto_tag);
        if (lane == AUTO_LANE_SW(0) && v > 2) v = 2;
        else if (lane > AUTO_LANE_SW(0)) v = v != 0;
    }
    if (lane < 0) return; // not a control this console has
    if (!L->store_ok || L->auto_t < L->last_t) { L->report->moves_lost++; return; }
    const store_ev_t e = {L->auto_t, (uint8_t)L->auto_ch, (uint8_t)lane, (uint16_t)v};
    if (!store_new_put(&e)) { L->store_ok = false; L->report->moves_lost++; return; }
    L->last_t = L->auto_t;
    L->used[L->auto_ch] |= 1ULL << lane;
    L->report->moves++;
}

static void leaf (loader_t *L, uint8_t depth, leaf_t type, const char *text, int32_t number)
{
    pending_t *p = &L->p;
    if (strcmp(L->path[0], "automation") == 0)
    {
        // [ms, channel, "tag", value]: its items are at depth 3
        if (depth != 3U) return;
        switch (L->elem[2])
        {
            case 0: L->auto_t = number < 0 ? 0U : (uint32_t)number; L->auto_ch = -1; L->auto_tag[0] = '\0'; break;
            case 1:
                if (type == LEAF_NUMBER && number >= 1 && number <= CONSOLE_CHANNELS) L->auto_ch = (int16_t)(number - 1);
                else if (type == LEAF_STRING && strcmp(text, "master") == 0) L->auto_ch = AUTO_MASTER_CH;
                break;
            case 2: if (type == LEAF_STRING) { strncpy(L->auto_tag, text, KEY_MAX); L->auto_tag[KEY_MAX] = '\0'; } break;
            case 3: if (type == LEAF_NUMBER || type == LEAF_BOOL) take_move(L, number); break;
            default: break;
        }
        return;
    }
    if (strcmp(L->path[0], "master") == 0)
    {
        // "master": { "knobs": { "aux_return_1": 49152, "master_fader": 44380 }, "toggles": { "aux_return_1_to_mix": true } }
        if (depth == 3U && type == LEAF_NUMBER && strcmp(L->path[1], "knobs") == 0 && strcmp(L->path[2], "master_fader") == 0)
        {
            L->master_fader = (uint16_t)(number < 0 ? 0 : number > 65535 ? 65535 : number);
            L->have_master_fader = true;
            return;
        }
        const int8_t lane = (depth == 3U) ? master_lane(L->path[2]) : -1;
        if (lane < 0 || (type != LEAF_NUMBER && type != LEAF_BOOL)) return;
        L->master[lane] = (uint16_t)(lane >= AUX_RETURNS ? (number != 0) : (number < 0 ? 0 : number > 65535 ? 65535 : number));
        L->have_master = true;
        return;
    }
    if (p->channel < 0 || strcmp(L->path[0], "channels") != 0) return;

    if (depth == 3U && strcmp(L->path[2], "name") == 0 && type == LEAF_STRING)
    {
        strncpy(p->name, text, CHANNEL_NAME_MAX);
        p->name[CHANNEL_NAME_MAX] = '\0';
    }
    else if (depth == 4U && (type == LEAF_NUMBER || type == LEAF_BOOL))
    {
        const char *group = L->path[2], *tag = L->path[3];
        if (strcmp(group, "knobs") == 0 && type == LEAF_NUMBER)
        {
            const int8_t id = knob_id(tag);
            if (id >= 0) p->v.knob[id] = (uint16_t)(number < 0 ? 0 : number > 65535 ? 65535 : number);
        }
        else if (strcmp(group, "toggles") == 0)
        {
            const int8_t i = toggle_index(tag);
            if (i >= 0)
            {
                if (TOGGLES[i].sw == TOGGLE_SEL) p->v.sel = number != 0;
                else p->v.sw[TOGGLES[i].sw] = number != 0 ? 1U : 0U;
            }
        }
        else if (strcmp(group, "cycles") == 0 && type == LEAF_NUMBER && strcmp(tag, "input_src") == 0)
        {
            p->v.sw[0] = (uint8_t)(number < 0 ? 0 : number > 2 ? 2 : number);
        }
    }
}

/** Sends one command to a bucket, waiting for room in its queue */
static bool send_cmd (uint8_t bucket, const char *fmt, ...)
{
    char cmd[40];
    va_list ap;
    va_start(ap, fmt);
    const int len = vsnprintf(cmd, sizeof(cmd), fmt, ap);
    va_end(ap);
    return len > 0 && bucket_link_send_wait(bucket, cmd, (uint16_t)len, 1000U);
}

/** The channel object just finished: into the mix, and to its bucket if it's connected */
static void apply_channel (loader_t *L)
{
    const pending_t *p = &L->p;
    const uint16_t ch = (uint16_t)p->channel;
    if (p->channel < 0 || ch >= CONSOLE_CHANNELS) return;
    L->report->channels++;

    for (uint8_t id = 0; id < MIX_KNOBS; id++) mix_state_set_knob(ch, id, p->v.knob[id]);
    for (uint8_t id = 0; id < MIX_SWITCHES; id++) mix_state_set_switch(ch, id, p->v.sw[id]);

    // a name that is just the app's default ("Channel 3" on channel 3) is no name
    char label[16];
    snprintf(label, sizeof(label), "Channel %u", (unsigned)(ch + 1U));
    bucket_link_name(ch, strcmp(p->name, label) == 0 ? "" : p->name); // kept, and sent when the bucket is there

    const uint8_t bucket = (uint8_t)(ch / CHANNELS_PER_BUCKET);
    const unsigned local = ch % CHANNELS_PER_BUCKET;
    if (!bucket_link_listening(bucket))
    {
        L->report->skipped++;
        return;
    }
    // the input type first: the bucket only takes +48V on the mic input
    bool ok = send_cmd(bucket, "%%sw %u 0 %u%u%%", local, (unsigned)(p->v.sw[0] >> 1), (unsigned)(p->v.sw[0] & 1U));
    for (uint8_t id = 1; id < MIX_SWITCHES && ok; id++) ok = send_cmd(bucket, "%%sw %u %u %u%%", local, (unsigned)id, (unsigned)p->v.sw[id]);
    for (uint8_t id = 0; id < MIX_KNOBS && ok; id++) ok = send_cmd(bucket, "%%ud %u %u %u%%", local, (unsigned)id, (unsigned)p->v.knob[id]);
    if (ok) L->report->sent++;
    else L->report->skipped++; // it went away mid-load
}

static bool parse_value (loader_t *L, uint8_t depth);

static bool parse_object (loader_t *L, uint8_t depth)
{
    reader_t *r = &L->r;
    if (depth == 1U && strcmp(L->path[0], "automation") == 0) L->report->old_layout = true; // version 3's: not read
    r_ws(r);
    if (r_peek(r) == '}') { r->pos++; return true; }
    for (;;)
    {
        r_ws(r);
        if (r_next(r) != '"') return false;
        char key[KEY_MAX + 1];
        if (!r_string(r, key, sizeof(key))) return false;
        r_ws(r);
        if (r_next(r) != ':') return false;
        if (depth < DEPTH_MAX) memcpy(L->path[depth], key, sizeof(key));

        // a channel object starts: "Channel N" inside "channels"
        const bool channel_obj = depth == 1U && strcmp(L->path[0], "channels") == 0;
        if (channel_obj)
        {
            unsigned n = 0;
            L->p.channel = (sscanf(key, "Channel %u", &n) == 1 && n >= 1U) ? (int16_t)(n - 1U) : -1;
            for (uint8_t id = 0; id < MIX_KNOBS; id++) L->p.v.knob[id] = mix_state_default_knob(id);
            for (uint8_t id = 0; id < MIX_SWITCHES; id++) L->p.v.sw[id] = mix_state_default_switch(id);
            L->p.v.sel = false;
            L->p.name[0] = '\0';
        }
        if (!parse_value(L, (uint8_t)(depth + 1U))) return false;
        if (channel_obj)
        {
            apply_channel(L);
            L->p.channel = -1;
        }

        r_ws(r);
        const int c = r_next(r);
        if (c == '}') return true;
        if (c != ',') return false;
    }
}

static bool parse_array (loader_t *L, uint8_t depth)
{
    reader_t *r = &L->r;
    r_ws(r);
    if (r_peek(r) == ']') { r->pos++; return true; }
    for (uint16_t i = 0;; i++)
    {
        if (depth <= DEPTH_MAX) L->elem[depth] = i;
        if (!parse_value(L, (uint8_t)(depth + 1U))) return false;
        r_ws(r);
        const int c = r_next(r);
        if (c == ']') return true;
        if (c != ',') return false;
    }
}

static bool literal (reader_t *r, const char *rest)
{
    for (; *rest; rest++) if (r_next(r) != *rest) return false;
    return true;
}

static bool parse_value (loader_t *L, uint8_t depth)
{
    reader_t *r = &L->r;
    if (depth > DEPTH_MAX) return false;
    r_ws(r);
    const int c = r_next(r);
    switch (c)
    {
        case '{': return parse_object(L, depth);
        case '[': return parse_array(L, depth);
        case '"':
        {
            char text[KEY_MAX + 8];
            if (!r_string(r, text, sizeof(text))) return false;
            leaf(L, depth, LEAF_STRING, text, 0);
            return true;
        }
        case 't': if (!literal(r, "rue")) return false; leaf(L, depth, LEAF_BOOL, NULL, 1); return true;
        case 'f': if (!literal(r, "alse")) return false; leaf(L, depth, LEAF_BOOL, NULL, 0); return true;
        case 'n': if (!literal(r, "ull")) return false; leaf(L, depth, LEAF_NULL, NULL, 0); return true;
        default: break;
    }
    if (c == '-' || (c >= '0' && c <= '9'))
    {
        // a number: the whole part (the app writes whole numbers); fraction and exponent read past
        const bool negative = c == '-';
        int32_t v = negative ? 0 : c - '0';
        int n;
        while ((n = r_peek(r)) >= '0' && n <= '9') { r->pos++; if (v < 100000000) v = v * 10 + (n - '0'); }
        while ((n = r_peek(r)) == '.' || n == 'e' || n == 'E' || n == '+' || n == '-' || (n >= '0' && n <= '9')) r->pos++;
        leaf(L, depth, LEAF_NUMBER, NULL, negative ? -v : v);
        return true;
    }
    return false;
}

static mix_result_t do_load (const char *name, mix_load_report_t *report)
{
    static mix_load_report_t dummy;
    if (report == NULL) report = &dummy;
    *report = (mix_load_report_t){0};
    if (automation_busy()) return MIX_BUSY;
    const mix_result_t m = do_mount();
    if (m != MIX_OK) return m;

    char path[MIX_NAME_MAX + 8];
    path_of(path, sizeof(path), name);
    FRESULT fr = f_open(&USERFile, path, FA_READ);
    if (fr != FR_OK)
    {
        card_failed(fr);
        return (fr == FR_NO_FILE) ? MIX_NOT_FOUND : MIX_DISK_ERROR;
    }

    static loader_t L; // kept off the task's stack
    memset(&L, 0, sizeof(L));
    L.r.f = &USERFile;
    L.p.channel = -1;
    L.auto_ch = -1;
    L.report = report;
    for (uint8_t i = 0; i < MIX_MASTER; i++) L.master[i] = mix_state_get_master(i); // anything not in the file stays
    L.store_ok = store_new_open(); // its moves go straight to the card

    const bool parsed = parse_value(&L, 0);
    const bool read_error = L.r.err;
    (void)f_close(&USERFile);

    master_fader_set(L.have_master_fader ? L.master_fader : MASTER_FADER_0DB_P); // a mix from before it: 0 dB
    if (L.have_master)
    {
        uint16_t level[AUX_RETURNS];
        bool to_mix[AUX_RETURNS];
        for (uint8_t i = 0; i < AUX_RETURNS; i++)
        {
            mix_state_set_master(i, L.master[i]);
            mix_state_set_master((uint8_t)(AUX_RETURNS + i), L.master[AUX_RETURNS + i]);
            level[i] = L.master[i];
            to_mix[i] = L.master[AUX_RETURNS + i] != 0U;
        }
        control_set_aux_returns(level, to_mix);
    }
    // the file's moves replace the mix's (none, for a version 2 or 3 file)
    const bool keep = parsed && !read_error && L.store_ok;
    if (store_new_close(keep) && keep) automation_store_loaded(L.used);

    if (read_error)
    {
        card_failed(FR_DISK_ERR);
        return MIX_DISK_ERROR;
    }
    if (!parsed || report->channels == 0U) return MIX_BAD_FILE;

    // autosave now saves into this file's mix
    {
        char path[MIX_NAME_MAX + 8];
        path_of(path, sizeof(path), name);
        FILINFO fno;
        mix_entry_t e;
        if (f_stat(path, &fno) == FR_OK && read_entry(&fno, &e) != ENTRY_NONE) set_current_mix(e.mix);
    }
    mark_saved();
    return MIX_OK;
}


/*=============================== THE STORAGE TASK ================================*/

typedef enum { JOB_NONE = 0, JOB_MOUNT, JOB_LIST, JOB_SAVE, JOB_LOAD, JOB_DELETE, JOB_FORMAT, JOB_RENAME_MIX, JOB_RENAME_VERSION } job_op_t;

static struct
{
    volatile job_op_t op;
    const char *name, *name2;
    mix_entry_t *list;
    uint16_t max, count;
    char *saved;
    mix_load_report_t *report;
    mix_result_t result;
} s_job;

static TaskHandle_t s_task;
static SemaphoreHandle_t s_job_lock, s_job_done;
static StaticSemaphore_t s_job_lock_mem, s_job_done_mem;
static uint32_t s_stack[768]; // 3 KB: FatFs, the JSON reader and writer
static StaticTask_t s_tcb;

static void do_job (void)
{
    switch (s_job.op)
    {
        case JOB_MOUNT:  s_job.result = do_mount(); break;
        case JOB_LIST:   s_job.count = do_list(s_job.list, s_job.max); s_job.result = MIX_OK; break;
        case JOB_SAVE:   s_job.result = do_save_version(s_job.name, s_job.saved); break;
        case JOB_RENAME_MIX:     s_job.result = do_rename_mix(s_job.name, s_job.name2); break;
        case JOB_RENAME_VERSION: s_job.result = do_rename_version(s_job.name, s_job.name2); break;
        case JOB_LOAD:   s_job.result = do_load(s_job.name, s_job.report); break;
        case JOB_DELETE: s_job.result = do_delete(s_job.name); break;
        case JOB_FORMAT: s_job.result = do_format(); break;
        default: break;
    }
    s_job.op = JOB_NONE;
}

/** Hands the job in s_job to the storage task and waits for it (or does it here, before the tasks run) */
static void run_job (void)
{
    if (s_task == NULL || xTaskGetSchedulerState() != taskSCHEDULER_RUNNING || xTaskGetCurrentTaskHandle() == s_task)
    {
        do_job();
        return;
    }
    xTaskNotifyGive(s_task);
    (void)xSemaphoreTake(s_job_done, portMAX_DELAY);
}

static void job_begin (job_op_t op)
{
    if (s_job_lock != NULL) (void)xSemaphoreTake(s_job_lock, portMAX_DELAY); // one at a time
    s_job.op = op;
}

static void job_end (void)
{
    if (s_job_lock != NULL) (void)xSemaphoreGive(s_job_lock);
}

mix_result_t mix_file_mount (void)
{
    job_begin(JOB_MOUNT);
    run_job();
    const mix_result_t r = s_job.result;
    job_end();
    return r;
}

uint16_t mix_file_list (mix_entry_t *list, uint16_t max)
{
    job_begin(JOB_LIST);
    s_job.list = list;
    s_job.max = max;
    run_job();
    const uint16_t n = s_job.count;
    job_end();
    return n;
}

mix_result_t mix_file_save_version (const char *mix, char saved_file[MIX_NAME_MAX + 1])
{
    job_begin(JOB_SAVE);
    s_job.name = mix;
    s_job.saved = saved_file;
    run_job();
    const mix_result_t r = s_job.result;
    job_end();
    return r;
}

mix_result_t mix_file_rename_mix (const char *mix, const char *new_name)
{
    job_begin(JOB_RENAME_MIX);
    s_job.name = mix;
    s_job.name2 = new_name;
    run_job();
    const mix_result_t r = s_job.result;
    job_end();
    return r;
}

mix_result_t mix_file_rename_version (const char *file, const char *title)
{
    job_begin(JOB_RENAME_VERSION);
    s_job.name = file;
    s_job.name2 = title;
    run_job();
    const mix_result_t r = s_job.result;
    job_end();
    return r;
}

mix_result_t mix_file_load (const char *name, mix_load_report_t *report)
{
    job_begin(JOB_LOAD);
    s_job.name = name;
    s_job.report = report;
    run_job();
    const mix_result_t r = s_job.result;
    job_end();
    return r;
}

mix_result_t mix_file_delete (const char *name)
{
    job_begin(JOB_DELETE);
    s_job.name = name;
    run_job();
    const mix_result_t r = s_job.result;
    job_end();
    return r;
}

mix_result_t mix_file_format (void)
{
    job_begin(JOB_FORMAT);
    run_job();
    const mix_result_t r = s_job.result;
    job_end();
    return r;
}

void mix_file_wake (void)
{
    if (s_task != NULL) xTaskNotifyGive(s_task);
}

void mix_file_service (void)
{
    // the card: mounted at start, and tried again every couple of seconds while it isn't there
    if (!s_mounted && (!s_tried_mount || (TickType_t)(xTaskGetTickCount() - s_last_mount_try) >= pdMS_TO_TICKS(MOUNT_RETRY_MS)))
    {
        (void)do_mount();
    }
    if (s_job.op != JOB_NONE) // the screen's
    {
        do_job();
        (void)xSemaphoreGive(s_job_done);
    }
    if (s_mounted) automation_service(); // moves to and from the card
    if (automation_take_pass_written()) automation_save(); // a pass written in: the mix's "(automation)" version
    autosave_check();
}

static void storage_task (void *argument)
{
    (void)argument;
    for (;;)
    {
        (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100)); // woken for work, or every 100 ms
        mix_file_service();
    }
}

void mix_file_start (void)
{
    s_job_lock = xSemaphoreCreateMutexStatic(&s_job_lock_mem);
    s_job_done = xSemaphoreCreateBinaryStatic(&s_job_done_mem);
    mark_saved();
    static const osThreadAttr_t attr = {
        .name = "mix_storage",
        // below the bucket link (which never waits on it), above the display (which waits on it)
        .priority = osPriorityLow4,
        .stack_mem = s_stack,
        .stack_size = sizeof(s_stack),
        .cb_mem = &s_tcb,
        .cb_size = sizeof(s_tcb),
    };
    s_task = (TaskHandle_t)osThreadNew(storage_task, NULL, &attr);
}
