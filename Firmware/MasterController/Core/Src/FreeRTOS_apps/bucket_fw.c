/**
  **********************************************************************************
  * BUCKET FIRMWARE - DIGILOG CONSOLE (Master controller)
  **********************************************************************************
  * @file FreeRTOS_apps/bucket_fw.c
  * @brief See bucket_fw.h. Three tasks use this: the remote relay task (the app's upload), the display
  *        task (the update's pace: the ring, timeouts, the next bucket) and the bucket link task (the
  *        windows and the buckets' answers). The file object is only touched with s_lock held; the ring
  *        has one writer (display task: data, then ring_end) and one reader (link task, below ring_end).
  **********************************************************************************
*/

#include "FreeRTOS_apps/bucket_fw.h"
#include "FreeRTOS_apps/bucket_link.h"
#include "FreeRTOS_apps/remote_cmd_handler.h"
#include "FreeRTOS_apps/alerts.h"
#include "CONFIG.h"
#include "FreeRTOS.h"
#include "task.h"
#include "semphr.h"
#include "app_fatfs.h" // USERPath (and FatFs)
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/* The bucket's side (its fw_update.h): the same numbers */
#define FRAME_BYTES 64U
#define FRAME_MARK  0xFEU
#define FRAME_DATA  56U
#define IMAGE_MAX   (254UL * 1024UL)
typedef struct { char magic[16]; char version[12]; char date[12]; char time[12]; } info_t; // its fw_info_t
static const char MAGIC[16] = {'D', 'G', 'L', 'G', '-', 'B', 'K', 'T', '-', 'F', 'W', '-', 'I', 'N', 'F', 'O'};

#define RING_BYTES     512U
#define AHEAD_MAX      (3U * FRAME_DATA) // sent ahead of what the bucket has confirmed
#define STALL_WINDOWS  8U                // frame windows without progress: start again from what it has
#define NORMAL_EVERY   10U               // every tenth window to it is an ordinary one
#define UPLOAD_IDLE_MS 15000U            // an upload the app has stopped sending is dropped
#define ABORT_WINDOWS  40U               // "%fwx%" goes in this many windows (an idle bucket never says "fw I")
#define SETTLE_MS      120000U          // after an update a bucket confirms it, copies it into bank 1 and restarts once more

enum { OWNER_NONE = 0, OWNER_UPLOAD, OWNER_UPDATE };

static FIL s_fil;                    // BUCKET.TMP while receiving, BUCKET.BIN while checking or sending
static SemaphoreHandle_t s_lock;
static StaticSemaphore_t s_lock_mem;
static uint8_t s_ring[RING_BYTES];   // the image as it's sent; scratch when checking a file
static volatile uint8_t s_owner;

static struct
{
    bool open;
    uint32_t size, crc, next;
    TickType_t last;
} s_up;
static volatile uint32_t s_received;
static bucket_fw_info_t s_received_info;

static struct
{
    volatile bucket_fw_phase_t phase;
    int8_t b;                    // the bucket being updated
    uint8_t todo, ok, failed;
    char why[4][12];
    bool finished;
    bucket_fw_info_t img;
    volatile uint32_t acked;     // its "fw R <next>"
    volatile uint32_t ring_base, ring_end;
    uint32_t send_off;           // link task
    uint32_t acked_seen;         // link task: acked when last looked at
    uint8_t windows, stalled;    // link task
    volatile uint8_t erase_left;
    volatile uint8_t result;     // set by either task, acted on by the display task: 1 updated, 2 failed
    volatile const char *result_why;
    volatile uint8_t abort_mask; // buckets still to be told "%fwx%"
    uint8_t abort_sent[4];       // link task: how many times each has been
    uint32_t installed[4];       // the build each bucket was last updated to (0: none since start-up)
    TickType_t settle_until[4];  // ...and until when it may go quiet without that being a fault
    TickType_t phase_at, progress_at;
    uint32_t progress_seen;
    uint8_t logged_tenth;
} u = {.b = -1};

/*=============================== SHARED BITS ================================*/

uint32_t bucket_fw_crc32 (uint32_t crc, const uint8_t *p, size_t n)
{
    static const uint32_t T[16] = {
        0x00000000UL, 0x1DB71064UL, 0x3B6E20C8UL, 0x26D930ACUL, 0x76DC4190UL, 0x6B6B51F4UL, 0x4DB26158UL, 0x5005713CUL,
        0xEDB88320UL, 0xF00F9344UL, 0xD6D6A3E8UL, 0xCB61B38CUL, 0x9B64C2B0UL, 0x86D3D2D4UL, 0xA00AE278UL, 0xBDBDF21CUL,
    };
    crc = ~crc;
    while (n--)
    {
        crc ^= *p++;
        crc = (crc >> 4) ^ T[crc & 15U];
        crc = (crc >> 4) ^ T[crc & 15U];
    }
    return ~crc;
}

uint16_t bucket_fw_crc16 (const uint8_t *p, size_t n)
{
    uint16_t c = 0xFFFFU;
    while (n--)
    {
        c ^= (uint16_t)((uint16_t)*p++ << 8);
        for (uint8_t i = 0; i < 8U; i++) c = (c & 0x8000U) ? (uint16_t)((c << 1) ^ 0x1021U) : (uint16_t)(c << 1);
    }
    return c;
}

static int two (const char *s) { return (s[0] < '0' || s[0] > '9' || s[1] < '0' || s[1] > '9') ? -1 : (s[0] - '0') * 10 + (s[1] - '0'); }

uint32_t bucket_fw_stamp_of (const char *date, const char *time)
{
    static const char MONTHS[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
    int month = -1;
    for (int i = 0; i < 12; i++) if (strncmp(date, &MONTHS[3 * i], 3) == 0) month = i;
    const int day = date[4] == ' ' ? two((const char[]){'0', date[5]}) : two(&date[4]);
    const int y_hi = two(&date[7]), y_lo = two(&date[9]);
    const int hh = two(&time[0]), mm = two(&time[3]), ss = two(&time[6]);
    if (month < 0 || day < 1 || day > 31 || y_hi != 20 || y_lo < 0 || hh < 0 || hh > 23 || mm < 0 || mm > 59 || ss < 0 || ss > 59 ||
        date[3] != ' ' || date[6] != ' ' || time[2] != ':' || time[5] != ':') return 0;
    return (((((uint32_t)y_lo * 12U + (uint32_t)month) * 31U + (uint32_t)(day - 1)) * 24U + (uint32_t)hh) * 60U + (uint32_t)mm) * 60U + (uint32_t)ss + 1U;
}

static void lock (void)
{
    taskENTER_CRITICAL();
    if (s_lock == NULL) s_lock = xSemaphoreCreateMutexStatic(&s_lock_mem);
    taskEXIT_CRITICAL();
    (void)xSemaphoreTake(s_lock, portMAX_DELAY);
}

static void unlock (void) { (void)xSemaphoreGive(s_lock); }

static void path_of (char *out, size_t size, const char *name) { snprintf(out, size, "%s%s", USERPath, name); }

/** Size, CRC-32, the bucket's first two vectors and its marker. Uses s_fil and s_ring: with s_lock held. */
static bool check_file (const char *name, bucket_fw_info_t *out)
{
    memset(out, 0, sizeof(*out));
    out->why = "none";
    char path[24];
    path_of(path, sizeof(path), name);
    if (f_open(&s_fil, path, FA_READ) != FR_OK) return false;
    out->size = (uint32_t)f_size(&s_fil);
    bool ok = out->size >= 1024U && out->size <= IMAGE_MAX;
    if (!ok) out->why = "size";
    uint32_t crc = 0, at = 0, found = UINT32_MAX, match_at = 0, vec[2] = {0, 0};
    uint8_t match = 0;
    while (ok && at < out->size)
    {
        UINT got = 0;
        if (f_read(&s_fil, s_ring, RING_BYTES, &got) != FR_OK || got == 0U) { ok = false; out->why = "read"; break; }
        if (at == 0U) memcpy(vec, s_ring, sizeof(vec));
        crc = bucket_fw_crc32(crc, s_ring, got);
        for (UINT i = 0; i < got && found == UINT32_MAX; i++) // the magic, starting 4-byte aligned
        {
            const uint8_t c = s_ring[i];
            if (match > 0U && c == (uint8_t)MAGIC[match])
            {
                if (++match == sizeof(MAGIC)) found = match_at;
                continue;
            }
            match = 0;
            if (((at + i) & 3U) == 0U && c == (uint8_t)MAGIC[0]) { match = 1; match_at = at + i; }
        }
        at += got;
    }
    out->crc = crc;
    info_t info;
    UINT got = 0;
    if (ok && (found == UINT32_MAX || f_lseek(&s_fil, found) != FR_OK || f_read(&s_fil, &info, sizeof(info), &got) != FR_OK || got != sizeof(info)))
    {
        ok = false;
        out->why = "not bucket"; // no bucket marker: some other .bin (the master's?)
    }
    (void)f_close(&s_fil);
    if (!ok) return false;
    const bool vectors = vec[0] >= 0x20000000UL && vec[0] <= 0x20020000UL && (vec[1] & 1U) && vec[1] >= 0x08000000UL && vec[1] < 0x08000000UL + IMAGE_MAX;
    memcpy(out->version, info.version, sizeof(out->version) - 1);
    memcpy(out->date, info.date, sizeof(out->date) - 1);
    memcpy(out->time, info.time, sizeof(out->time) - 1);
    out->stamp = bucket_fw_stamp_of(out->date, out->time);
    if (!vectors || out->stamp == 0U) { out->why = "not bucket"; return false; }
    out->ok = true;
    out->why = "";
    return true;
}

bool bucket_fw_check (bucket_fw_info_t *out)
{
    lock();
    bool ok = false;
    if (s_owner == OWNER_NONE) ok = check_file(BUCKET_FW_FILE, out);
    else { memset(out, 0, sizeof(*out)); out->why = "busy"; }
    unlock();
    return ok;
}

uint32_t bucket_fw_received (bucket_fw_info_t *out)
{
    if (out != NULL) *out = s_received_info;
    return s_received;
}

/*=============================== FROM THE APP (relay task) ================================*/

static void reply (const char *fmt, ...)
{
    char t[96];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(t, sizeof(t) - 1, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if (n > (int)sizeof(t) - 2) n = (int)sizeof(t) - 2;
    remote_report(t, (uint16_t)n);
}

static const char *skip (const char *p) { while (*p == ' ') p++; return p; }

static bool number (const char **p, uint32_t *out)
{
    const char *s = skip(*p);
    if (*s < '0' || *s > '9') return false;
    uint64_t v = 0;
    while (*s >= '0' && *s <= '9') { v = v * 10U + (uint64_t)(*s - '0'); if (v > 0xFFFFFFFFULL) return false; s++; }
    *p = s;
    *out = (uint32_t)v;
    return true;
}

static int b64 (char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

/** Base64 to bytes, in place (the output is shorter than the input). -1 if it isn't base64. */
static int b64_decode (char *s)
{
    uint8_t *out = (uint8_t *)s;
    int n = 0;
    uint32_t acc = 0;
    int bits = 0;
    for (const char *p = s; *p != '\0' && *p != '='; p++)
    {
        const int v = b64(*p);
        if (v < 0) return -1;
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8)
        {
            bits -= 8;
            out[n++] = (uint8_t)(acc >> bits);
        }
    }
    return n;
}

static void upload_drop (void)
{
    char path[24];
    if (s_up.open) (void)f_close(&s_fil);
    path_of(path, sizeof(path), BUCKET_FW_TEMP);
    (void)f_unlink(path);
    s_up.open = false;
    if (s_owner == OWNER_UPLOAD) s_owner = OWNER_NONE;
}

void bucket_fw_command (char *frame)
{
    const char *p = skip(frame + 2); // after "fw"
    lock();
    if (strncmp(p, "open", 4) == 0)
    {
        p += 4;
        uint32_t size, crc;
        char path[24];
        path_of(path, sizeof(path), BUCKET_FW_TEMP);
        if (!number(&p, &size) || !number(&p, &crc)) reply("$fw err format^");
        else if (size < 1024U || size > IMAGE_MAX) reply("$fw err size^");
        else if (s_owner == OWNER_UPDATE) reply("$fw err busy^"); // the buckets are being updated
        else
        {
            if (s_up.open) upload_drop(); // a new start
            if (f_open(&s_fil, path, FA_WRITE | FA_CREATE_ALWAYS) != FR_OK) reply("$fw err card^");
            else
            {
                s_owner = OWNER_UPLOAD;
                s_up = (typeof(s_up)){true, size, crc, 0, xTaskGetTickCount()};
                printf("\r\nBucket firmware: receiving %lu bytes from the app\r\n", (unsigned long)size);
                reply("$fw ok 0^");
            }
        }
    }
    else if (strncmp(p, "d ", 2) == 0)
    {
        p += 2;
        uint32_t off;
        if (!s_up.open) reply("$fw err closed^");
        else if (!number(&p, &off)) reply("$fw err format^");
        else if (off != s_up.next) reply("$fw ack %lu^", (unsigned long)s_up.next); // a repeat, or ahead: from here
        else
        {
            char *data = (char *)skip(p);
            const int n = b64_decode(data);
            UINT put = 0;
            s_up.last = xTaskGetTickCount();
            if (n <= 0 || off + (uint32_t)n > s_up.size) reply("$fw err data^");
            else if (f_write(&s_fil, data, (UINT)n, &put) != FR_OK || put != (UINT)n) { upload_drop(); reply("$fw err write^"); }
            else
            {
                s_up.next += (uint32_t)n;
                reply("$fw ack %lu^", (unsigned long)s_up.next);
            }
        }
    }
    else if (strncmp(p, "close", 5) == 0)
    {
        if (!s_up.open) reply("$fw err closed^");
        else if (s_up.next != s_up.size) reply("$fw err short %lu^", (unsigned long)s_up.next);
        else
        {
            const bool closed = f_close(&s_fil) == FR_OK;
            s_up.open = false;
            bucket_fw_info_t info;
            const bool good = closed && check_file(BUCKET_FW_TEMP, &info) && info.crc == s_up.crc;
            if (!good)
            {
                upload_drop();
                reply("$fw err %s^", !closed ? "card" : !info.ok ? info.why : "crc");
            }
            else
            {
                char from[24], to[24];
                path_of(from, sizeof(from), BUCKET_FW_TEMP);
                path_of(to, sizeof(to), BUCKET_FW_FILE);
                (void)f_unlink(to);
                if (f_rename(from, to) != FR_OK) { upload_drop(); reply("$fw err card^"); }
                else
                {
                    s_owner = OWNER_NONE;
                    s_received_info = info;
                    s_received++;
                    printf("\r\nBucket firmware: %s (built %s %s) received, %lu bytes, kept as %s\r\n", info.version, info.date,
                           info.time, (unsigned long)info.size, BUCKET_FW_FILE);
                    reply("$fw done %s|%s|%s^", info.version, info.date, info.time);
                }
            }
        }
    }
    else if (strncmp(p, "abort", 5) == 0)
    {
        if (s_up.open || s_owner == OWNER_UPLOAD) upload_drop();
        reply("$fw ok 0^");
    }
    else if (strncmp(p, "info", 4) == 0)
    {
        bucket_fw_info_t info;
        if (s_owner != OWNER_NONE) reply("$fw err busy^");
        else if (check_file(BUCKET_FW_FILE, &info)) reply("$fw have %s|%s|%s|%lu^", info.version, info.date, info.time, (unsigned long)info.size);
        else reply("$fw none^");
    }
    else reply("$fw err command^");
    unlock();
}

/*=============================== TO THE BUCKETS ================================*/

static void finish_bucket (bool updated, const char *why)
{
    const uint8_t bit = (uint8_t)(1U << u.b);
    if (updated)
    {
        u.ok |= bit;
        u.installed[u.b] = u.img.stamp;
        u.settle_until[u.b] = xTaskGetTickCount() + pdMS_TO_TICKS(SETTLE_MS);
    }
    else
    {
        u.failed |= bit;
        snprintf(u.why[u.b], sizeof(u.why[u.b]), "%s", why);
        u.abort_sent[u.b] = 0;
        u.abort_mask |= bit; // tell it to drop what it has (it keeps its old firmware)
    }
    printf("\r\nBucket firmware: bucket %u %s%s\r\n", (unsigned)(u.b + 1), updated ? "updated to " : "not updated: ",
           updated ? u.img.version : why);
    u.todo &= (uint8_t)~bit;
}

/** On to the next bucket in u.todo, or the end */
static void next_bucket (void)
{
    int8_t b = -1;
    for (uint8_t i = 0; i < BUCKET_COUNT && b < 0; i++) if ((u.todo >> i) & 1U) b = (int8_t)i;
    u.result = 0;
    u.acked = 0;
    u.ring_base = u.ring_end = 0;
    u.send_off = u.acked_seen = 0;
    u.windows = u.stalled = 0;
    u.logged_tenth = 0;
    u.phase_at = u.progress_at = xTaskGetTickCount();
    u.progress_seen = 0;
    if (b < 0)
    {
        u.b = -1;
        u.phase = BUCKET_FW_IDLE;
        u.finished = true;
        lock();
        (void)f_close(&s_fil);
        s_owner = OWNER_NONE;
        unlock();
        printf("\r\nBucket firmware: finished (updated 0x%X, failed 0x%X)\r\n", (unsigned)u.ok, (unsigned)u.failed);
        return;
    }
    u.b = b;
    u.phase = BUCKET_FW_BEGIN;
    printf("\r\nBucket firmware: updating bucket %u to %s\r\n", (unsigned)(b + 1), u.img.version);
}

bool bucket_fw_start (uint8_t mask)
{
    if (u.phase != BUCKET_FW_IDLE || mask == 0U) return false;
    lock();
    bool ok = s_owner == OWNER_NONE && check_file(BUCKET_FW_FILE, &u.img);
    if (ok)
    {
        char path[24];
        path_of(path, sizeof(path), BUCKET_FW_FILE);
        ok = f_open(&s_fil, path, FA_READ) == FR_OK;
        if (ok) s_owner = OWNER_UPDATE;
    }
    unlock();
    if (!ok) return false;
    u.todo = mask;
    u.ok = u.failed = 0;
    u.finished = false;
    memset(u.why, 0, sizeof(u.why));
    next_bucket();
    return true;
}

void bucket_fw_cancel (void)
{
    if (u.phase == BUCKET_FW_IDLE) return;
    if (u.b >= 0 && u.phase != BUCKET_FW_RESTART) finish_bucket(false, "cancelled");
    u.todo = 0;
    next_bucket(); // none left: the end
}

/** Keeps the ring ahead of what the bucket has (display task, s_lock held) */
static bool refill (void)
{
    const uint32_t acked = u.acked;
    if (acked > u.ring_base && acked <= u.ring_end) u.ring_base = acked; // it has these: their room is free again
    while (u.ring_end < u.img.size && u.ring_end - u.ring_base < RING_BYTES)
    {
        const uint32_t pos = u.ring_end % RING_BYTES;
        uint32_t want = RING_BYTES - (u.ring_end - u.ring_base);
        if (want > RING_BYTES - pos) want = RING_BYTES - pos;
        if (want > u.img.size - u.ring_end) want = u.img.size - u.ring_end;
        UINT got = 0;
        if (f_lseek(&s_fil, u.ring_end) != FR_OK || f_read(&s_fil, &s_ring[pos], (UINT)want, &got) != FR_OK || got == 0U) return false;
        __DMB(); // the data is in before the link task can see it
        u.ring_end += got;
    }
    return true;
}

void bucket_fw_service (void)
{
    const TickType_t now = xTaskGetTickCount();
    if (s_up.open && (TickType_t)(now - s_up.last) > pdMS_TO_TICKS(UPLOAD_IDLE_MS)) // the app stopped sending
    {
        lock();
        if (s_up.open) { upload_drop(); printf("\r\nBucket firmware: the app stopped sending; dropped\r\n"); }
        unlock();
    }
    if (u.phase == BUCKET_FW_IDLE || u.b < 0) return;

    if (u.phase <= BUCKET_FW_SEND)
    {
        lock();
        const bool ok = refill();
        unlock();
        if (!ok) { finish_bucket(false, "card"); next_bucket(); return; }
    }
    if (u.acked != u.progress_seen) { u.progress_seen = u.acked; u.progress_at = now; }
    if (u.phase == BUCKET_FW_SEND && u.img.size > 0U)
    {
        const uint8_t tenth = (uint8_t)((uint64_t)u.acked * 10U / u.img.size);
        if (tenth != u.logged_tenth) { u.logged_tenth = tenth; printf("\r\nBucket firmware: bucket %u at %u0%%\r\n", (unsigned)(u.b + 1), (unsigned)tenth); }
    }

    // what the link task heard, and time limits
    const uint32_t in_phase = (uint32_t)(now - u.phase_at);
    const char *why = NULL;
    if (u.result == 1U) { finish_bucket(true, ""); next_bucket(); return; }
    if (u.result == 2U) why = (const char *)u.result_why;
    else if (!bucket_link_listening((uint8_t)u.b) && u.phase != BUCKET_FW_RESTART) why = "not there";
    else if ((u.phase == BUCKET_FW_BEGIN || u.phase == BUCKET_FW_ERASE) && in_phase > pdMS_TO_TICKS(BUCKET_FW_ERASE_MS)) why = "no start";
    else if (u.phase == BUCKET_FW_SEND && (uint32_t)(now - u.progress_at) > pdMS_TO_TICKS(BUCKET_FW_STALL_MS)) why = "stalled";
    else if (u.phase == BUCKET_FW_END && in_phase > pdMS_TO_TICKS(BUCKET_FW_CHECK_MS)) why = "no answer";
    else if (u.phase == BUCKET_FW_RESTART && in_phase > pdMS_TO_TICKS(BUCKET_FW_RESTART_MS)) why = "no restart";
    if (why != NULL) { finish_bucket(false, why); next_bucket(); }
}

void bucket_fw_progress (bucket_fw_progress_t *out)
{
    out->phase = u.phase;
    out->bucket = u.b;
    out->sent = u.acked;
    out->size = u.img.size;
    out->todo = u.todo;
    out->ok = u.ok;
    out->failed = u.failed;
    memcpy(out->why, u.why, sizeof(out->why));
    out->finished = u.finished;
}

bool bucket_fw_busy (void)
{
    return u.phase != BUCKET_FW_IDLE || s_up.open;
}

/*=============================== THE LINK TASK ================================*/

static void set_phase (bucket_fw_phase_t ph)
{
    u.phase = ph;
    u.phase_at = xTaskGetTickCount();
}

static bool append (uint8_t *tx, uint16_t *n, uint16_t room, const char *text)
{
    const uint16_t len = (uint16_t)strlen(text);
    if (*n + len > room) return false;
    memcpy(&tx[*n], text, len);
    *n = (uint16_t)(*n + len);
    return true;
}

bool bucket_fw_window (uint8_t bucket, uint8_t *tx, uint16_t *n, uint16_t room)
{
    const uint8_t bit = (uint8_t)(1U << bucket);
    if ((u.abort_mask & bit) != 0U && (u.b != (int8_t)bucket || u.phase == BUCKET_FW_IDLE)) // drop what it has
    {
        if (append(tx, n, room, "%fwx%") && ++u.abort_sent[bucket] >= ABORT_WINDOWS) u.abort_mask &= (uint8_t)~bit;
        return false;
    }
    if (u.b != (int8_t)bucket) return false;
    char cmd[40];
    switch (u.phase)
    {
        case BUCKET_FW_BEGIN:
            snprintf(cmd, sizeof(cmd), "%%fwb %lu %lu%%", (unsigned long)u.img.size, (unsigned long)u.img.crc);
            (void)append(tx, n, room, cmd);
            return false;
        case BUCKET_FW_END:
            (void)append(tx, n, room, "%fwe%");
            return false;
        case BUCKET_FW_SEND:
            break;
        default:
            return false;
    }

    // the image: one frame per window, a few ahead of what it has confirmed
    if (++u.windows % NORMAL_EVERY == 0U) return false; // an ordinary window now and then
    const uint32_t acked = u.acked;
    if (acked != u.acked_seen) { u.acked_seen = acked; u.stalled = 0; }
    else if (u.send_off > acked && ++u.stalled >= STALL_WINDOWS) { u.send_off = acked; u.stalled = 0; } // lost: go back
    if (u.send_off < acked || u.send_off - acked > AHEAD_MAX) u.send_off = acked;
    if (u.send_off >= u.img.size) return false; // all sent: waiting for it to confirm the last
    const uint32_t len = (u.img.size - u.send_off) < FRAME_DATA ? (u.img.size - u.send_off) : FRAME_DATA;
    if (u.send_off < u.ring_base || u.send_off + len > u.ring_end) return false; // not off the card yet
    __DMB();
    memset(tx, 0xFF, FRAME_BYTES);
    tx[0] = FRAME_MARK;
    tx[1] = (uint8_t)u.send_off;
    tx[2] = (uint8_t)(u.send_off >> 8);
    tx[3] = (uint8_t)(u.send_off >> 16);
    tx[4] = (uint8_t)len;
    for (uint32_t i = 0; i < len; i++) tx[5 + i] = s_ring[(u.send_off + i) % RING_BYTES];
    tx[61] = 0;
    const uint16_t crc = bucket_fw_crc16(tx, 62U);
    tx[62] = (uint8_t)crc;
    tx[63] = (uint8_t)(crc >> 8);
    u.send_off += len;
    *n = FRAME_BYTES;
    return true;
}

static void failed (const char *why)
{
    u.result_why = why;
    u.result = 2;
}

void bucket_fw_reply (uint8_t bucket, const char *body, const char *end)
{
    // "fw E 12", "fw R 1A2B8", "fw D", "fw F crc", "fw I"
    if (end - body < 4) return;
    const char kind = body[3];
    if (kind == 'I') u.abort_mask &= (uint8_t)~(1U << bucket); // it has dropped it (or never had one)
    if (u.b != (int8_t)bucket || u.result != 0U) return;
    const char *p = body + 4;
    while (p < end && *p == ' ') p++;
    switch (kind)
    {
        case 'E':
        {
            uint32_t left = 0;
            while (p < end && *p >= '0' && *p <= '9') left = left * 10U + (uint32_t)(*p++ - '0');
            u.erase_left = (uint8_t)(left > 255U ? 255U : left);
            if (u.phase == BUCKET_FW_BEGIN) set_phase(BUCKET_FW_ERASE);
            break;
        }
        case 'R':
        {
            uint32_t next = 0;
            for (; p < end; p++)
            {
                const char c = *p;
                const int d = (c >= '0' && c <= '9') ? c - '0' : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
                if (d < 0) break;
                next = next * 16U + (uint32_t)d;
            }
            if (u.phase == BUCKET_FW_BEGIN || u.phase == BUCKET_FW_ERASE) { u.send_off = next; set_phase(BUCKET_FW_SEND); }
            if (u.phase == BUCKET_FW_SEND || u.phase == BUCKET_FW_END)
            {
                if (next > u.acked && next <= u.img.size) u.acked = next;
                if (u.acked == u.img.size && u.phase == BUCKET_FW_SEND) set_phase(BUCKET_FW_END);
            }
            break;
        }
        case 'D':
            if (u.phase == BUCKET_FW_END) { u.acked = u.img.size; set_phase(BUCKET_FW_RESTART); }
            break;
        case 'F':
        {
            static char why[12];
            size_t len = (size_t)(end - p);
            if (len >= sizeof(why)) len = sizeof(why) - 1;
            memcpy(why, p, len);
            why[len] = '\0';
            failed(why);
            break;
        }
        case 'I':
            if (u.phase == BUCKET_FW_SEND || u.phase == BUCKET_FW_END) failed("lost"); // it isn't updating any more
            break;
        default:
            break;
    }
}

void bucket_fw_hello (uint8_t bucket, uint32_t stamp)
{
    // a bucket updated earlier is back on an older build: the new one didn't prove itself and it went back
    if (bucket < 4U && u.installed[bucket] != 0U && stamp != 0U && stamp < u.installed[bucket])
    {
        u.installed[bucket] = 0;
        alert_post("Bucket %u is back on its previous firmware: the new one didn't prove itself in %u tries "
                   "(it must start and be answered by the master). Nothing is lost; update it again or check the build.",
                   (unsigned)(bucket + 1U), 3U);
    }
    if (u.b != (int8_t)bucket || u.result != 0U) return;
    if (u.phase == BUCKET_FW_RESTART)
    {
        if (stamp == u.img.stamp) u.result = 1; // it's running the new firmware
        else failed("old start");             // it restarted, but not into the new image
    }
    else if (u.phase != BUCKET_FW_BEGIN) failed("restarted"); // it restarted in the middle
}

bool bucket_fw_expected_quiet (uint8_t bucket)
{
    if (u.b == (int8_t)bucket && u.phase != BUCKET_FW_IDLE) return true;
    return bucket < 4U && u.settle_until[bucket] != 0U && (int32_t)(xTaskGetTickCount() - u.settle_until[bucket]) < 0;
}
