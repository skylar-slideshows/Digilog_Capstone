/**
  **********************************************************************************
  * MIXES SCREEN - DIGILOG CONSOLE (Master controller)
  **********************************************************************************
  * @file display/ui_mixes.c
  * @brief See ui_mixes.h. Laid out for 1024 x 600. The list only ever has ROWS row objects,
  *        whose text changes as it scrolls, so a long list costs no more of LVGL's memory.
  **********************************************************************************
*/

#include "display/ui_mixes.h"
#include "mix/mix_file.h"
#include "FreeRTOS_apps/bucket_link.h"
#include "FreeRTOS_apps/remote_cmd_handler.h"
#include "mix/automation.h"
#include "mix/master_fader.h"
#include "control_integration/control_interface.h"
#include "FreeRTOS_apps/alerts.h"
#include "FreeRTOS_apps/bucket_fw.h"
#include "CONFIG.h"
#include "FreeRTOS.h"
#include "task.h"
#include "lvgl.h"
#include <stdio.h>
#include <string.h>

#define SCREEN_W 1024
#define SCREEN_H 600

#define HEADER_H  64
#define LIST_X    24
#define LIST_Y    112
#define MF_W      150                             // the master fader's column, right of the list
#define MF_X      (SCREEN_W - 24 - MF_W)
#define LIST_W    (MF_X - 16 - LIST_X)
#define ROW_H     40
#define ROWS      9
#define ROW_TEXT  72 // a row's text: "<mix> (<saved>) (autosave)" at most
#define KEY_W     196
#define KEY_H     52
#define KEY_Y     (SCREEN_H - KEY_H - 8)
#define MSG_Y     (KEY_Y - 44)

#define MSG_MS         5000U // a message stays this long
#define MOUNT_RETRY_MS 2000U // no card: try again this often

// centres of the four soft keys: over B0-B3 (panel: buttons at 57.6, 102.6, 147.6, 192.6 mm, screen
// window 46-204 mm), the outer two pulled in to stay on the screen
static const int16_t KEY_CX[SCREEN_BUTTONS] = {102, 367, 658, 922};

#define C_BG       0x101418
#define C_HEADER   0x1C2228
#define C_TEXT     0xFFFFFF
#define C_DIM      0x8A949E
#define C_CURSOR   0x2E6FD8 // the row the knob is on
#define C_CHOSEN   0xE08A1E // the mix chosen (load / delete offered)
#define C_KEY      0x2A3138
#define C_MSG      0xF2C400
#define C_MF_TRACK 0x3A424A // the master fader's slot...
#define C_MF_CAP   0xD0D6DC // ...its cap...
#define C_MF_EDGE  0x2A3138 // ...and its column's edge (C_CURSOR while the knob sets it)
#define C_MF_MAX   0xE0302C // flashing red: a channel can't go any louder

#define MF_FLASH_MS 250U

typedef enum
{
    MODE_BROWSE,
    MODE_VERSIONS,        // a mix's versions, the newest first: BACK, LOAD, RENAME, DELETE
    MODE_CONFIRM_DELETE,
    MODE_CONFIRM_FORMAT,
    MODE_MASTER,          // MASTER soft key on: the knob sets the master fader
    MODE_CONFIRM_UPDATE,  // UPDATE pressed: the bucket firmware on the card, and which buckets it would update
    MODE_UPDATING,        // the buckets being updated, one at a time (FreeRTOS_apps/bucket_fw.h)
} ui_mode_t;

static struct
{
    mix_entry_t list[MIX_LIST_MAX];    // every version on the card, the newest first
    uint16_t count, cursor, top;
    uint8_t group_first[MIX_LIST_MAX]; // each mix: its newest version (an index into list), the newest mixes first
    uint8_t group_count[MIX_LIST_MAX]; // ...and how many versions it has
    uint16_t groups;
    char open_mix[MIX_TITLE_MAX + 1];  // the mix whose versions are shown
    uint16_t main_cursor, main_top;    // the MIXES page's place, kept while a mix is open
    char title_text[MIX_TITLE_MAX + 1];
    struct
    {
        uint32_t token;                // 0: not asking
        uint8_t kind;                  // ASK_NEW, ASK_MIX, ASK_VERSION
        char target[MIX_NAME_MAX + 1]; // the mix (ASK_NEW, ASK_MIX) or the version's file
    } ask;
    uint32_t ask_seq;
    ui_mode_t mode;
    mix_result_t card;
    TickType_t last_mount_try, msg_until;
    uint32_t clock_shown; // seconds of the clock last drawn
    int8_t box_status[BUCKET_COUNT];

    lv_obj_t *row[ROWS], *empty, *clock, *card_label, *msg, *auto_rec, *title;
    uint32_t moves_shown;   // the automation count last drawn
    int8_t wait_shown;      // why AUTO REC was waiting, as last drawn
    uint32_t autosaves;     // autosaves announced
    int8_t rec_shown;       // AUTO REC as last drawn (and its flash)
    lv_obj_t *key[SCREEN_BUTTONS];

    // What the rows, soft keys and card line show now: only what changes is set again, because LVGL redraws a
    // label whenever its text is set, even to the same text (a knob turn used to redraw every row)
    char row_text[ROWS][ROW_TEXT];
    uint32_t row_colour[ROWS];        // the cursor's colour, or 0: the row style's own
    int8_t row_on[ROWS];              // -1: not set yet
    const char *empty_text;
    int8_t empty_on;
    const char *key_text[SCREEN_BUTTONS];
    uint8_t key_flash;
    bool keys_known;
    char card_text[128];
    lv_obj_t *box[BUCKET_COUNT];

    // the master fader's column: as last drawn
    lv_obj_t *mf_box, *mf_cap, *mf_value, *mf_title;
    int32_t mf_shown_p;     // -1: not drawn yet
    int8_t mf_shown_look;   // 0 normal, 1 the knob sets it, plus 2 while flashing red

    // bucket firmware (FreeRTOS_apps/bucket_fw.h)
    bucket_fw_info_t fw;              // the file the UPDATE screen offers
    uint8_t fw_mask;                  // the buckets it would update
    char fw_saved[MIX_NAME_MAX + 1];  // the mix saved just before ("" if it couldn't be)
    uint32_t fw_received_seen;        // files received from the app, as last said
    TickType_t fw_shown_at, fw_done_at;
    bool fw_done;                     // the update has finished: the mix goes back once the buckets are there

    // an alert (alerts.c) over everything until a button under the screen is pressed
    lv_obj_t *alert_box, *alert_text, *alert_hint;
    bool alert_shown;
    char alert_shown_text[ALERT_TEXT_MAX + 1];
    uint8_t alert_waiting_shown;
} s;


/*=============================== STYLES ================================*/
// Shared styles: set once, used by many objects. Styles set on each object separately would each take
// LVGL heap, and LVGL's heap is kept small on the master (lv_conf.h).

static lv_style_t st_plain;  // a filled, square box with nothing else
static lv_style_t st_row;    // a list row: a label with its own background
static lv_style_t st_key;    // a soft key: a label with its own background, text centred
static lv_style_t st_box;    // a bucket's box in the header
static lv_style_t st_big;    // white text, the large font
static lv_style_t st_small;  // grey text, the small font

static void styles_init (void)
{
    lv_style_init(&st_plain);
    lv_style_set_bg_opa(&st_plain, LV_OPA_COVER);
    lv_style_set_border_width(&st_plain, 0);
    lv_style_set_radius(&st_plain, 0);
    lv_style_set_pad_all(&st_plain, 0);

    lv_style_init(&st_row);
    lv_style_set_bg_opa(&st_row, LV_OPA_COVER);
    lv_style_set_bg_color(&st_row, lv_color_hex(C_BG));
    lv_style_set_radius(&st_row, 6);
    lv_style_set_pad_left(&st_row, 16);
    lv_style_set_pad_top(&st_row, 2);
    lv_style_set_text_font(&st_row, &lv_font_montserrat_28);
    lv_style_set_text_color(&st_row, lv_color_hex(C_TEXT));

    lv_style_init(&st_key);
    lv_style_set_bg_opa(&st_key, LV_OPA_COVER);
    lv_style_set_bg_color(&st_key, lv_color_hex(C_KEY));
    lv_style_set_radius(&st_key, 6);
    lv_style_set_pad_top(&st_key, (KEY_H - 32) / 2);
    lv_style_set_text_align(&st_key, LV_TEXT_ALIGN_CENTER);
    lv_style_set_text_font(&st_key, &lv_font_montserrat_28);
    lv_style_set_text_color(&st_key, lv_color_hex(C_TEXT));

    lv_style_init(&st_box);
    lv_style_set_bg_opa(&st_box, LV_OPA_COVER);
    lv_style_set_radius(&st_box, 6);
    lv_style_set_pad_top(&st_box, 9);
    lv_style_set_text_align(&st_box, LV_TEXT_ALIGN_CENTER);
    lv_style_set_text_font(&st_box, &lv_font_montserrat_14);
    lv_style_set_text_color(&st_box, lv_color_hex(0x000000));

    lv_style_init(&st_big);
    lv_style_set_text_font(&st_big, &lv_font_montserrat_28);
    lv_style_set_text_color(&st_big, lv_color_hex(C_TEXT));

    lv_style_init(&st_small);
    lv_style_set_text_font(&st_small, &lv_font_montserrat_14);
    lv_style_set_text_color(&st_small, lv_color_hex(C_DIM));
}

/** A label of a fixed size and position, drawn with a style */
static lv_obj_t *label_at (lv_obj_t *parent, lv_style_t *style, int32_t x, int32_t y, int32_t w, int32_t h)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_add_style(l, style, 0);
    lv_label_set_text(l, "");
    lv_obj_set_pos(l, x, y);
    if (w > 0) lv_obj_set_size(l, w, h);
    return l;
}


static void message (const char *t)
{
    lv_label_set_text(s.msg, t);
    s.msg_until = xTaskGetTickCount() + pdMS_TO_TICKS(MSG_MS);
}

static lv_color_t status_colour (bucket_status_t st)
{
    switch (st)
    {
        case BUCKET_PRESENT: return lv_color_hex(0x22C24A); // green: there
        case BUCKET_GONE:    return lv_color_hex(0xD8302C); // red: not connected (still asked)
        default:             return lv_color_hex(0xF2C400); // yellow: asking, connecting, gone quiet
    }
}


/*=============================== DRAWING ================================*/

/*=============================== MIXES AND VERSIONS ================================*/

enum { ASK_NEW = 1, ASK_MIX, ASK_VERSION };

static bool on_versions (void)
{
    return s.mode == MODE_VERSIONS || s.mode == MODE_CONFIRM_DELETE;
}

/** The MIXES page: each mix once, the one with the newest version first */
static void make_groups (void)
{
    s.groups = 0;
    for (uint16_t i = 0; i < s.count; i++)
    {
        uint16_t g = 0;
        while (g < s.groups && strcmp(s.list[s.group_first[g]].mix, s.list[i].mix) != 0) g++;
        if (g == s.groups)
        {
            s.group_first[g] = (uint8_t)i;
            s.group_count[g] = 0;
            s.groups++;
        }
        s.group_count[g]++;
    }
}

/** The open mix's row-th version (an index into list), or -1 */
static int16_t version_entry (uint16_t row)
{
    for (uint16_t i = 0; i < s.count; i++)
    {
        if (strcmp(s.list[i].mix, s.open_mix) != 0) continue;
        if (row == 0U) return (int16_t)i;
        row--;
    }
    return -1;
}

static uint16_t version_count (void)
{
    uint16_t n = 0;
    for (uint16_t i = 0; i < s.count; i++) if (strcmp(s.list[i].mix, s.open_mix) == 0) n++;
    return n;
}

/** Rows on the page: the MIXES page has "+ New mix" first */
static uint16_t rows_now (void)
{
    if (on_versions()) return version_count();
    return s.card == MIX_OK ? (uint16_t)(1U + s.groups) : 0U;
}

/** A version as listed: its own name, or "<mix> (<saved>)", " (autosave)" after an autosave's */
static void version_text (const mix_entry_t *e, char *out, size_t size)
{
    if (e->title[0] != '\0')
    {
        snprintf(out, size, "%s", e->title);
        return;
    }
    char when[24];
    mix_file_time_text(e->saved, when, sizeof(when));
    snprintf(out, size, "%s (%s)%s", e->mix, when, e->autosave ? " (autosave)" : (e->automation ? " (automation)" : ""));
}

/** A file as listed (it may not be in the list: then its file name) */
static void file_text (const char *file, char *out, size_t size)
{
    for (uint16_t i = 0; i < s.count; i++)
    {
        if (strcmp(s.list[i].file, file) == 0)
        {
            version_text(&s.list[i], out, size);
            return;
        }
    }
    snprintf(out, size, "%s", file);
}

static void row_text_for (uint16_t row, char *out, size_t size)
{
    if (on_versions())
    {
        const int16_t i = version_entry(row);
        if (i >= 0) version_text(&s.list[i], out, size);
        else out[0] = '\0';
        return;
    }
    if (row == 0U)
    {
        snprintf(out, size, "+ New mix");
        return;
    }
    const uint16_t g = (uint16_t)(row - 1U);
    snprintf(out, size, "%s   (%u version%s)", s.list[s.group_first[g]].mix, (unsigned)s.group_count[g], s.group_count[g] == 1U ? "" : "s");
}

/** The mixes page row of a mix (0 if it isn't there) */
static uint16_t row_of_mix (const char *mix)
{
    for (uint16_t g = 0; g < s.groups; g++) if (strcmp(s.list[s.group_first[g]].mix, mix) == 0) return (uint16_t)(g + 1U);
    return 0;
}

/** "MIXES", or the open mix's name; the clock and AUTO REC follow it */
static void draw_title (void)
{
    const char *t = on_versions() ? s.open_mix : "MIXES";
    if (strcmp(t, s.title_text) == 0) return;
    snprintf(s.title_text, sizeof(s.title_text), "%s", t);
    lv_label_set_text(s.title, t);
    lv_obj_update_layout(s.title);
    lv_obj_align_to(s.clock, s.title, LV_ALIGN_OUT_RIGHT_MID, 32, 0);
    lv_obj_update_layout(s.clock);
    lv_obj_align_to(s.auto_rec, s.clock, LV_ALIGN_OUT_RIGHT_MID, 32, 0);
}

static void draw_list (void)
{
    const uint16_t rows = rows_now();
    // keep the cursor in view
    if (s.cursor < s.top) s.top = s.cursor;
    if (s.cursor >= s.top + ROWS) s.top = (uint16_t)(s.cursor - ROWS + 1U);
    if (s.top + ROWS > rows) s.top = rows > ROWS ? (uint16_t)(rows - ROWS) : 0U;

    for (uint16_t i = 0; i < ROWS; i++)
    {
        const uint16_t idx = (uint16_t)(s.top + i);
        const int8_t on = idx < rows ? 1 : 0;
        if (on != s.row_on[i])
        {
            lv_obj_set_hidden(s.row[i], on == 0);
            s.row_on[i] = on;
        }
        if (on == 0) continue;
        char text[ROW_TEXT];
        row_text_for(idx, text, sizeof(text));
        if (strcmp(text, s.row_text[i]) != 0)
        {
            lv_label_set_text(s.row[i], text);
            memcpy(s.row_text[i], text, sizeof(text));
        }
        // the cursor's row: its own colour (one local style); the others: the row style's
        const uint32_t c = idx != s.cursor ? 0U : (s.mode == MODE_MASTER ? C_KEY : (s.mode == MODE_CONFIRM_DELETE ? C_CHOSEN : C_CURSOR));
        if (c != s.row_colour[i])
        {
            if (c != 0U) lv_obj_set_style_bg_color(s.row[i], lv_color_hex(c), 0);
            else lv_obj_remove_local_style_prop(s.row[i], LV_STYLE_BG_COLOR, 0);
            s.row_colour[i] = c;
        }
    }

    // a card that can't be used: why, where the list would be
    const char *empty = s.card != MIX_OK ? mix_file_result_text(s.card) : "";
    if (empty != s.empty_text)
    {
        lv_label_set_text(s.empty, empty);
        s.empty_text = empty;
    }
    const int8_t empty_on = s.card != MIX_OK ? 1 : 0;
    if (empty_on != s.empty_on)
    {
        lv_obj_set_hidden(s.empty, empty_on == 0);
        s.empty_on = empty_on;
    }
    draw_title();
}

/** What each soft key is in the current mode ("" for none), and which buttons are lit or flash */
static void keys_for_mode (const char *label[SCREEN_BUTTONS], uint8_t *on_mask, uint8_t *flash_mask)
{
    uint8_t on = 0, flash = 0;
    for (uint8_t k = 0; k < SCREEN_BUTTONS; k++) label[k] = "";
    switch (s.mode)
    {
        case MODE_BROWSE:
            if (s.card == MIX_OK)
            {
                label[0] = "SAVE NEW"; // on "+ New mix": a new mix; on a mix: a new version of it
                label[1] = "UPDATE";   // bucket firmware from the card
                if (s.cursor > 0U && s.cursor <= s.groups) label[2] = "RENAME"; // the mix under the cursor
                label[3] = "MASTER";   // the knob to the master fader
                on = 0x1;
            }
            else
            {
                label[2] = "MASTER";
                if (s.card == MIX_NOT_FORMATTED) { label[3] = "FORMAT"; on = 0x8; }
            }
            break;
        case MODE_CONFIRM_UPDATE:
            label[1] = "UPDATE"; label[3] = "CANCEL";
            flash = 0x2; on = 0x8;
            break;
        case MODE_UPDATING:
            label[3] = "CANCEL";
            on = 0x8;
            break;
        case MODE_MASTER: // MASTER where it was pressed, 0 dB beside it
            label[s.card == MIX_OK ? 3 : 2] = "MASTER";
            label[s.card == MIX_OK ? 2 : 3] = "0 dB";
            on = 0x4 | 0x8;
            break;
        case MODE_VERSIONS:
            label[0] = "BACK"; label[1] = "LOAD"; label[2] = "RENAME"; label[3] = "DELETE";
            on = 0x2;
            break;
        case MODE_CONFIRM_DELETE:
            label[0] = "CANCEL"; label[3] = "DELETE";
            flash = 0x8; on = 0x1;
            break;
        case MODE_CONFIRM_FORMAT:
            label[0] = "CANCEL"; label[3] = "FORMAT";
            flash = 0x8; on = 0x1;
            break;
    }
    *on_mask = on;
    *flash_mask = flash;
}

/** The soft keys and their buttons' lights for the mode */
static void draw_keys (void)
{
    const char *label[SCREEN_BUTTONS];
    uint8_t on, flash;
    keys_for_mode(label, &on, &flash);
    for (uint8_t k = 0; k < SCREEN_BUTTONS; k++)
    {
        if (!s.keys_known || strcmp(label[k], s.key_text[k]) != 0)
        {
            lv_label_set_text(s.key[k], label[k]);
            lv_obj_set_hidden(s.key[k], label[k][0] == '\0');
            s.key_text[k] = label[k];
        }
        const uint8_t bit = (uint8_t)(1U << k);
        if (!s.keys_known || ((flash ^ s.key_flash) & bit) != 0U)
        {
            if ((flash & bit) != 0U) lv_obj_set_style_bg_color(s.key[k], lv_color_hex(C_CHOSEN), 0); // offered
            else lv_obj_remove_local_style_prop(s.key[k], LV_STYLE_BG_COLOR, 0);
        }
    }
    s.key_flash = flash;
    s.keys_known = true;
    control_set_screen_leds(on, flash); // (the alert box sets the lights too: always restored here)
}

static void draw_card_line (void)
{
    char t[128];
    int n;
    if (s.card == MIX_OK) n = snprintf(t, sizeof(t), "SD card: %u mix%s, %u version%s", (unsigned)s.groups, s.groups == 1U ? "" : "es",
                                       (unsigned)s.count, s.count == 1U ? "" : "s");
    else n = snprintf(t, sizeof(t), "%s", mix_file_result_text(s.card));
    const uint32_t moves = automation_event_count();
    if (n > 0 && (size_t)n < sizeof(t))
    {
        const char *note = "";
        switch (automation_waiting())
        {
            case AUTO_WAIT_PLAY:     note = "  -  AUTO REC: waiting for play"; break;
            case AUTO_WAIT_TIMECODE: note = "  -  AUTO REC: no SMPTE timecode from the DAW"; break;
            case AUTO_WAIT_SAVING:   note = "  -  AUTO REC: writing the last pass"; break;
            default: if (automation_full()) note = "  -  moves lost: the card couldn't keep up"; break;
        }
        snprintf(t + n, sizeof(t) - (size_t)n, "     Automation: %lu moves%s", (unsigned long)moves, note);
    }
    if (strcmp(t, s.card_text) != 0)
    {
        lv_label_set_text(s.card_label, t);
        memcpy(s.card_text, t, sizeof(t));
    }
    s.moves_shown = moves;
    s.wait_shown = (int8_t)automation_waiting();
}
static void redraw (void)
{
    draw_list();
    draw_keys();
    draw_card_line();
}

/** The alert overlay: shows the oldest alert waiting, or goes away when there's none */
static void show_alert (const char *text, uint8_t waiting)
{
    if (text == NULL)
    {
        lv_obj_set_hidden(s.alert_box, true);
        s.alert_shown = false;
        return;
    }
    strncpy(s.alert_shown_text, text, sizeof(s.alert_shown_text) - 1U);
    s.alert_shown_text[sizeof(s.alert_shown_text) - 1U] = '\0';
    s.alert_waiting_shown = waiting;
    s.alert_shown = true;
    lv_label_set_text(s.alert_text, s.alert_shown_text);
    if (waiting > 1U) lv_label_set_text_fmt(s.alert_hint, "Press any button under the screen to continue  (%u more waiting)", (unsigned)(waiting - 1U));
    else lv_label_set_text(s.alert_hint, "Press any button under the screen to continue");
    lv_obj_set_hidden(s.alert_box, false);
    control_set_screen_leds(0, 0x0F); // all four flash: any of them
}


/*=============================== THE CARD ================================*/

static void reread_list (void)
{
    s.count = (s.card == MIX_OK) ? mix_file_list(s.list, MIX_LIST_MAX) : 0U;
    make_groups();
    if (on_versions() && version_count() == 0U) // its last version went: back to the mixes
    {
        s.mode = MODE_BROWSE;
        s.cursor = s.main_cursor;
        s.top = s.main_top;
    }
    const uint16_t rows = rows_now();
    if (s.cursor >= rows) s.cursor = rows ? (uint16_t)(rows - 1U) : 0U;
}

static void try_mount (void)
{
    s.last_mount_try = xTaskGetTickCount();
    const mix_result_t before = s.card;
    s.card = mix_file_mount();
    if (s.card != before || s.card == MIX_OK) reread_list();
    if (s.card != MIX_OK && s.mode != MODE_CONFIRM_FORMAT) s.mode = MODE_BROWSE;
}

/** Shows a message now, before a long card operation holds the screen up */
static void busy (const char *t)
{
    lv_label_set_text(s.msg, t);
    lv_refr_now(NULL);
}


/*=============================== ACTIONS ================================*/

/** Asks the remote app for a name (false if it isn't connected) */
static bool ask_app (uint8_t kind, const char *target, const char *current)
{
    if (!remote_app_connected()) return false;
    s.ask.token = ++s.ask_seq;
    if (s.ask.token == 0U) s.ask.token = ++s.ask_seq;
    s.ask.kind = kind;
    snprintf(s.ask.target, sizeof(s.ask.target), "%s", target);
    remote_ask_name(s.ask.token, kind == ASK_NEW ? "new" : (kind == ASK_MIX ? "mix" : "version"), current);
    return true;
}

/** SAVE NEW: on "+ New mix", a new mix (the app asks for its name); on a mix, a new version of it */
static void save_new (void)
{
    const bool new_mix = s.cursor == 0U || s.cursor > s.groups;
    char mix[MIX_TITLE_MAX + 1] = "";
    if (!new_mix) snprintf(mix, sizeof(mix), "%s", s.list[s.group_first[s.cursor - 1U]].mix);
    busy("Saving...");
    char file[MIX_NAME_MAX + 1] = "";
    const mix_result_t r = mix_file_save_version(mix, file); // "": a new mix, named with the time for now
    if (r != MIX_OK)
    {
        s.card = mix_file_mount();
        message(mix_file_result_text(r));
        reread_list();
        return;
    }
    reread_list();
    char saved_mix[MIX_TITLE_MAX + 1];
    mix_file_current_mix(saved_mix);
    s.cursor = row_of_mix(saved_mix); // onto its mix
    char t[128];
    if (!new_mix) snprintf(t, sizeof(t), "Saved a new version of %s", saved_mix);
    else if (ask_app(ASK_NEW, saved_mix, saved_mix)) snprintf(t, sizeof(t), "Saved a new mix: type its name in the remote app");
    else snprintf(t, sizeof(t), "Saved a new mix as \"%s\" (with the remote app connected, RENAME names it)", saved_mix);
    message(t);
}

/** The app's answer: a mix's new name, or a version's own name */
static void apply_name (const char *typed)
{
    char name[MIX_TITLE_MAX + 1], t[128];
    mix_file_clean_name(typed, name);
    if (name[0] == '\0' && s.ask.kind != ASK_VERSION) return; // nothing left of it: keep the name it has
    busy("Renaming...");
    mix_result_t r;
    if (s.ask.kind == ASK_VERSION) r = mix_file_rename_version(s.ask.target, name);
    else
    {
        r = mix_file_rename_mix(s.ask.target, name);
        if (r == MIX_OK && on_versions() && strcmp(s.open_mix, s.ask.target) == 0) snprintf(s.open_mix, sizeof(s.open_mix), "%s", name);
    }
    reread_list();
    if (r == MIX_OK && s.ask.kind != ASK_VERSION && !on_versions() && s.mode == MODE_BROWSE) s.cursor = row_of_mix(name);
    if (r != MIX_OK) snprintf(t, sizeof(t), "Not renamed: %s", mix_file_result_text(r));
    else if (name[0] == '\0') snprintf(t, sizeof(t), "That version has no name of its own now");
    else snprintf(t, sizeof(t), "Renamed: %s", name);
    message(t);
}

/** LOAD (or the knob) on a version */
static void load_version (void)
{
    const int16_t i = version_entry(s.cursor);
    if (i < 0) return;
    char file[MIX_NAME_MAX + 1], shown[ROW_TEXT], t[160];
    memcpy(file, s.list[i].file, sizeof(file));
    version_text(&s.list[i], shown, sizeof(shown));
    snprintf(t, sizeof(t), "Loading %s...", shown);
    busy(t);

    mix_load_report_t rep;
    const mix_result_t r = mix_file_load(file, &rep);
    if (r != MIX_OK)
    {
        snprintf(t, sizeof(t), "%s: %s", shown, mix_file_result_text(r));
    }
    else
    {
        int n = snprintf(t, sizeof(t), "Loaded %s: %u connected, %u not connected", shown, (unsigned)rep.sent, (unsigned)rep.skipped);
        if (rep.moves > 0U && n > 0 && (size_t)n < sizeof(t)) n += snprintf(t + n, sizeof(t) - (size_t)n, ", %lu moves", (unsigned long)rep.moves);
        if (rep.moves_lost > 0U && n > 0 && (size_t)n < sizeof(t)) n += snprintf(t + n, sizeof(t) - (size_t)n, " (%lu skipped)", (unsigned long)rep.moves_lost);
        if (rep.old_layout && n > 0 && (size_t)n < sizeof(t)) snprintf(t + n, sizeof(t) - (size_t)n, " (old automation not read)");
    }
    message(t);
}

static void delete_version (void)
{
    const int16_t i = version_entry(s.cursor);
    if (i < 0) return;
    char file[MIX_NAME_MAX + 1], shown[ROW_TEXT], t[ROW_TEXT + 24];
    memcpy(file, s.list[i].file, sizeof(file));
    version_text(&s.list[i], shown, sizeof(shown));
    const mix_result_t r = mix_file_delete(file);
    if (r == MIX_OK) snprintf(t, sizeof(t), "Deleted %s", shown);
    else snprintf(t, sizeof(t), "%s: %s", shown, mix_file_result_text(r));
    message(t);
    reread_list();
}

static void format_card (void)
{
    busy("Formatting the SD card...");
    const mix_result_t r = mix_file_format();
    s.card = mix_file_mount();
    reread_list();
    message(r == MIX_OK ? "SD card formatted" : mix_file_result_text(r));
}

/*=============================== BUCKET FIRMWARE ================================*/

/** UPDATE: what's on the card, and which buckets it would update (those answering with an older build) */
static void fw_offer (void)
{
    busy("Checking the bucket firmware on the card...");
    char t[200];
    if (!bucket_fw_check(&s.fw))
    {
        if (strcmp(s.fw.why, "none") == 0) message("No bucket firmware on the card: send one from the app (Flash Firmware window)");
        else
        {
            snprintf(t, sizeof(t), "%s on the card can't be used (%s): send it again from the app", BUCKET_FW_FILE, s.fw.why);
            message(t);
        }
        return;
    }
    uint8_t mask = 0;
    int n = snprintf(t, sizeof(t), "Bucket firmware %s, built %s %s. Update", s.fw.version, s.fw.date, s.fw.time);
    for (uint8_t b = 0; b < BUCKET_COUNT; b++)
    {
        char v[12];
        uint32_t stamp = 0;
        if (bucket_link_status(b) != BUCKET_PRESENT) continue;
        const bool known = bucket_link_firmware(b, v, &stamp);
        if (known && stamp >= s.fw.stamp) continue; // already on it (or newer)
        mask |= (uint8_t)(1U << b);
        if (n > 0 && n < (int)sizeof(t)) n += snprintf(&t[n], sizeof(t) - (size_t)n, " bucket %u (%s)", (unsigned)(b + 1U), known ? v : "older");
    }
    if (mask == 0U)
    {
        snprintf(t, sizeof(t), "Every bucket that answers already has %s (built %s %s)", s.fw.version, s.fw.date, s.fw.time);
        message(t);
        return;
    }
    if (n > 0 && n < (int)sizeof(t)) snprintf(&t[n], sizeof(t) - (size_t)n, "? About 30 s each; the mix is saved first and loaded back after. UPDATE again: start");
    s.fw_mask = mask;
    s.mode = MODE_CONFIRM_UPDATE;
    message(t);
}

static void fw_begin (void)
{
    // the mix first: an updated bucket restarts with its controls at default, and gets the mix back after
    busy("Saving the mix before the update...");
    s.fw_saved[0] = '\0';
    char mix[MIX_TITLE_MAX + 1];
    mix_file_current_mix(mix); // a new version of the mix in hand ("" : a new mix)
    if (s.card != MIX_OK || mix_file_save_version(mix, s.fw_saved) != MIX_OK) s.fw_saved[0] = '\0';
    reread_list();
    if (!bucket_fw_start(s.fw_mask))
    {
        s.mode = MODE_BROWSE;
        message("The update couldn't start (the card is busy, or the file changed): try again");
        return;
    }
    s.mode = MODE_UPDATING;
    s.fw_done = false;
    s.fw_shown_at = 0;
}

/** The update's progress as the screen message, without logging it each time (bucket_fw logs every 10%) */
static void fw_show_progress (TickType_t now)
{
    if (s.fw_shown_at != 0U && (TickType_t)(now - s.fw_shown_at) < pdMS_TO_TICKS(300)) return;
    s.fw_shown_at = now;
    bucket_fw_progress_t p;
    bucket_fw_progress(&p);
    if (p.bucket < 0) return;
    char t[96];
    switch (p.phase)
    {
        case BUCKET_FW_SEND:
            snprintf(t, sizeof(t), "Updating bucket %d to %s: %lu%%", p.bucket + 1, s.fw.version,
                     (unsigned long)(p.size ? (uint64_t)p.sent * 100U / p.size : 0U));
            break;
        case BUCKET_FW_ERASE:   snprintf(t, sizeof(t), "Updating bucket %d to %s: making room", p.bucket + 1, s.fw.version); break;
        case BUCKET_FW_END:     snprintf(t, sizeof(t), "Updating bucket %d to %s: it's checking it", p.bucket + 1, s.fw.version); break;
        case BUCKET_FW_RESTART: snprintf(t, sizeof(t), "Updating bucket %d to %s: restarting", p.bucket + 1, s.fw.version); break;
        default:                snprintf(t, sizeof(t), "Updating bucket %d to %s: starting", p.bucket + 1, s.fw.version); break;
    }
    lv_label_set_text(s.msg, t);
    s.msg_until = now + pdMS_TO_TICKS(MSG_MS);
}

/** A bucket's (or the master's) reason for not updating, in words */
static const char *fw_why_text (const char *why)
{
    static const struct { const char *code, *text; } WHY[] = {
        {"old", "it already runs this build or a newer one"},
        {"settle", "it's still settling its last update into place (try again in a minute)"},
        {"crc", "the image arrived damaged"},
        {"bank", "its flash bank check failed"},
        {"dbank", "its flash isn't in dual-bank mode"},
        {"big", "its own firmware is too big for updates (a Debug build?)"},
        {"size", "the image is the wrong size"},
        {"erase", "its flash didn't erase"},
        {"prog", "its flash didn't take the image"},
        {"image", "the file isn't a bucket image"},
        {"stalled", "the transfer stopped"},
        {"no start", "it didn't start the update"},
        {"no answer", "it didn't answer at the end"},
        {"no restart", "it didn't come back after restarting"},
        {"old start", "it restarted into its old firmware"},
        {"restarted", "it restarted in the middle"},
        {"lost", "it lost the update"},
        {"not there", "it stopped answering"},
        {"card", "the SD card couldn't be read"},
        {"cancelled", "the update was cancelled"},
    };
    for (size_t i = 0; i < sizeof(WHY) / sizeof(WHY[0]); i++) if (strcmp(why, WHY[i].code) == 0) return WHY[i].text;
    return why;
}

/** Finished: once the updated buckets are back (or 15 s on), the saved mix goes back into them; then say how it went */
static void fw_finish (TickType_t now)
{
    bucket_fw_progress_t p;
    bucket_fw_progress(&p);
    if (!s.fw_done)
    {
        s.fw_done = true;
        s.fw_done_at = now;
        busy("Update done: waiting for the buckets to come back...");
    }
    bool back = true;
    for (uint8_t b = 0; b < BUCKET_COUNT; b++) if (((p.ok >> b) & 1U) && bucket_link_status(b) != BUCKET_PRESENT) back = false;
    if (!back && (TickType_t)(now - s.fw_done_at) < pdMS_TO_TICKS(15000)) return;

    char t[200];
    int n = 0;
    if (p.ok != 0U)
    {
        n = snprintf(t, sizeof(t), "Bucket firmware %s now on bucket", s.fw.version);
        for (uint8_t b = 0; b < BUCKET_COUNT; b++) if ((p.ok >> b) & 1U) n += snprintf(&t[n], sizeof(t) - (size_t)n, " %u", (unsigned)(b + 1U));
        n += snprintf(&t[n], sizeof(t) - (size_t)n, ".");
    }
    else n = snprintf(t, sizeof(t), "No bucket was updated.");
    if (s.fw_saved[0] != '\0' && p.ok != 0U)
    {
        mix_load_report_t rep;
        char shown[ROW_TEXT];
        file_text(s.fw_saved, shown, sizeof(shown));
        const mix_result_t r = mix_file_load(s.fw_saved, &rep);
        if (n > 0 && n < (int)sizeof(t))
            snprintf(&t[n], sizeof(t) - (size_t)n, r == MIX_OK ? " The mix (%s) is back in it." : " The mix (%s) couldn't be loaded back: load it yourself.", shown);
    }
    message(t);
    for (uint8_t b = 0; b < BUCKET_COUNT; b++)
    {
        if (((p.failed >> b) & 1U) == 0U) continue;
        alert_post("Bucket %u wasn't updated: %s. It keeps the firmware it has; try again, or flash it with ST-Link.",
                   (unsigned)(b + 1U), fw_why_text(p.why[b]));
    }
    s.mode = MODE_BROWSE;
    reread_list();
}

static void press (uint8_t key)
{
    switch (s.mode)
    {
        case MODE_BROWSE:
            if (s.card == MIX_OK)
            {
                if (key == 0U) save_new();
                else if (key == 1U) fw_offer();
                else if (key == 2U && s.cursor > 0U && s.cursor <= s.groups)
                {
                    const char *mix = s.list[s.group_first[s.cursor - 1U]].mix;
                    message(ask_app(ASK_MIX, mix, mix) ? "Type the mix's new name in the remote app" : "Connect the remote app to type a name");
                }
                else if (key == 3U)
                {
                    s.mode = MODE_MASTER;
                    message("The knob now sets the master fader (CTRL held: finer steps)");
                }
            }
            else if (key == 2U)
            {
                s.mode = MODE_MASTER;
                message("The knob now sets the master fader (CTRL held: finer steps)");
            }
            else if (key == 3U && s.card == MIX_NOT_FORMATTED)
            {
                s.mode = MODE_CONFIRM_FORMAT;
                message("Press FORMAT again to format the SD card (anything on it is lost)");
            }
            break;
        case MODE_VERSIONS:
            if (key == 0U) // BACK: the mixes, where it was
            {
                s.mode = MODE_BROWSE;
                s.cursor = s.main_cursor;
                s.top = s.main_top;
                message("");
            }
            else if (key == 1U) load_version();
            else if (key == 2U)
            {
                const int16_t i = version_entry(s.cursor);
                if (i >= 0)
                {
                    char shown[ROW_TEXT];
                    version_text(&s.list[i], shown, sizeof(shown));
                    message(ask_app(ASK_VERSION, s.list[i].file, shown) ? "Type this version's name in the remote app" : "Connect the remote app to type a name");
                }
            }
            else if (key == 3U)
            {
                const int16_t i = version_entry(s.cursor);
                if (i >= 0)
                {
                    char shown[ROW_TEXT], t[ROW_TEXT + 40];
                    version_text(&s.list[i], shown, sizeof(shown));
                    snprintf(t, sizeof(t), "Press DELETE again to delete %s", shown);
                    message(t);
                    s.mode = MODE_CONFIRM_DELETE;
                }
            }
            break;
        case MODE_CONFIRM_DELETE:
            if (key == 3U) delete_version();
            else message("");
            if (s.mode == MODE_CONFIRM_DELETE) s.mode = MODE_VERSIONS; // (back on the mixes if it was the last)
            break;
        case MODE_CONFIRM_FORMAT:
            if (key == 3U) format_card();
            else message("");
            s.mode = MODE_BROWSE;
            break;
        case MODE_CONFIRM_UPDATE:
            if (key == 1U) fw_begin();
            else { s.mode = MODE_BROWSE; message(""); }
            break;
        case MODE_UPDATING:
            if (key == 3U)
            {
                bucket_fw_cancel();
                message("Update stopped: the bucket it was on keeps its old firmware");
            }
            break;
        case MODE_MASTER:
            if (key == (s.card == MIX_OK ? 3U : 2U)) { s.mode = MODE_BROWSE; message(""); }
            else if (key == (s.card == MIX_OK ? 2U : 3U)) master_fader_set(MASTER_FADER_0DB_P);
            break;
    }
}

/*=============================== MASTER FADER ================================*/
// The column right of the list: "MASTER", a slot with a cap at the master fader's position (a channel fader's
// scale), the level under it. Its edge goes blue while the knob sets it (MASTER soft key); the cap and the edge
// flash red while any channel asks for more than its output VCAs give (bucket_link_at_max).

#define MF_Y        LIST_Y
#define MF_H        (ROWS * ROW_H - 4)
#define MF_SLOT_W   6
#define MF_SLOT_X   (MF_X + MF_W - 44)
#define MF_SLOT_TOP (MF_Y + 54)
#define MF_SLOT_H   (MF_H - 54 - 58)
#define MF_CAP_W    34
#define MF_CAP_H    14

static int32_t mf_row (uint16_t p)
{
    return MF_SLOT_TOP + (int32_t)((uint32_t)(65535U - p) * (uint32_t)MF_SLOT_H / 65535U);
}

static void master_fader_create (lv_obj_t *scr)
{
    s.mf_box = lv_obj_create(scr);
    lv_obj_add_style(s.mf_box, &st_plain, 0);
    lv_obj_set_style_bg_color(s.mf_box, lv_color_hex(C_BG), 0);
    lv_obj_set_style_radius(s.mf_box, 6, 0);
    lv_obj_set_style_border_width(s.mf_box, 3, 0);
    lv_obj_set_style_border_color(s.mf_box, lv_color_hex(C_MF_EDGE), 0);
    lv_obj_set_pos(s.mf_box, MF_X, MF_Y);
    lv_obj_set_size(s.mf_box, MF_W, MF_H);
    lv_obj_set_scrollable(s.mf_box, false);

    s.mf_title = label_at(scr, &st_big, MF_X, MF_Y + 10, MF_W, 34);
    lv_obj_set_style_text_align(s.mf_title, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(s.mf_title, "MASTER");

    lv_obj_t *slot = lv_obj_create(scr);
    lv_obj_add_style(slot, &st_plain, 0);
    lv_obj_set_style_bg_color(slot, lv_color_hex(C_MF_TRACK), 0);
    lv_obj_set_pos(slot, MF_SLOT_X, MF_SLOT_TOP);
    lv_obj_set_size(slot, MF_SLOT_W, MF_SLOT_H);

    // the scale: a channel fader's marks (P from its law, mix/master_fader.c)
    static const struct { uint16_t p; const char *text; } MARK[] = {
        {65535, "+12"}, {57140, "+6"}, {44380, "0"}, {32007, "-6"}, {23612, "-12"}, {18160, "-20"},
        {8828, "-40"}, {0, "-inf"}, // -60 (P 2543) would sit on top of -inf
    };
    for (uint8_t i = 0; i < sizeof(MARK) / sizeof(MARK[0]); i++)
    {
        lv_obj_t *l = label_at(scr, &st_small, MF_X + 8, mf_row(MARK[i].p) - 8, MF_SLOT_X - 16 - (MF_X + 8), 18);
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_RIGHT, 0);
        lv_label_set_text(l, MARK[i].text);
    }

    s.mf_cap = lv_obj_create(scr);
    lv_obj_add_style(s.mf_cap, &st_plain, 0);
    lv_obj_set_style_radius(s.mf_cap, 3, 0);
    lv_obj_set_style_bg_color(s.mf_cap, lv_color_hex(C_MF_CAP), 0);
    lv_obj_set_size(s.mf_cap, MF_CAP_W, MF_CAP_H);
    lv_obj_set_pos(s.mf_cap, MF_SLOT_X + MF_SLOT_W / 2 - MF_CAP_W / 2, mf_row(MASTER_FADER_0DB_P) - MF_CAP_H / 2);

    s.mf_value = label_at(scr, &st_big, MF_X, MF_Y + MF_H - 46, MF_W, 34);
    lv_obj_set_style_text_align(s.mf_value, LV_TEXT_ALIGN_CENTER, 0);
    s.mf_shown_p = -1;
    s.mf_shown_look = -1;
}

/** Brings the column up to date: cheap when nothing changed */
static void master_fader_draw (TickType_t now)
{
    const uint16_t p = master_fader_get();
    if ((int32_t)p != s.mf_shown_p)
    {
        s.mf_shown_p = p;
        lv_obj_set_y(s.mf_cap, mf_row(p) - MF_CAP_H / 2);
        char t[16];
        master_fader_text(p, t, sizeof(t));
        lv_label_set_text(s.mf_value, t);
    }

    const uint32_t at_max = bucket_link_at_max();
    const bool red = at_max != 0U && ((now / pdMS_TO_TICKS(MF_FLASH_MS)) & 1U) != 0U;
    const int8_t look = (int8_t)((s.mode == MODE_MASTER ? 1 : 0) | (red ? 2 : 0));
    if (look != s.mf_shown_look)
    {
        s.mf_shown_look = look;
        const uint32_t edge = red ? C_MF_MAX : (s.mode == MODE_MASTER ? C_CURSOR : C_MF_EDGE);
        lv_obj_set_style_border_color(s.mf_box, lv_color_hex(edge), 0);
        lv_obj_set_style_bg_color(s.mf_cap, lv_color_hex(red ? C_MF_MAX : C_MF_CAP), 0);
    }

}


/*=============================== PUBLIC ================================*/

void ui_mixes_create (void)
{
    memset(&s, 0, sizeof(s));
    for (uint8_t b = 0; b < BUCKET_COUNT; b++) s.box_status[b] = -1;
    for (uint8_t i = 0; i < ROWS; i++)
    {
        s.row_on[i] = -1;
        s.row_text[i][0] = '\x01'; // nothing the first draw could match
        s.row_colour[i] = 0xFFFFFFFFUL;
    }
    s.empty_on = -1;
    s.card_text[0] = '\x01';
    styles_init();

    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, lv_color_hex(C_BG), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(scr, 0, 0);
    lv_obj_set_scrollable(scr, false);

    // header: title, clock, a box per bucket
    lv_obj_t *header = lv_obj_create(scr);
    lv_obj_add_style(header, &st_plain, 0);
    lv_obj_set_style_bg_color(header, lv_color_hex(C_HEADER), 0);
    lv_obj_set_pos(header, 0, 0);
    lv_obj_set_size(header, SCREEN_W, HEADER_H);
    lv_obj_set_scrollable(header, false);
    s.title = label_at(header, &st_big, 24, (HEADER_H - 32) / 2, 0, 0);
    lv_obj_set_style_max_width(s.title, 400, 0);
    lv_label_set_long_mode(s.title, LV_LABEL_LONG_DOT);
    s.clock = label_at(header, &st_big, 160, (HEADER_H - 32) / 2, 0, 0); // after the title (draw_title)
    lv_obj_set_style_text_color(s.clock, lv_color_hex(C_DIM), 0);

    // AUTO REC: shown while it's on (steady), flashing while it records
    s.auto_rec = label_at(header, &st_box, 330, (HEADER_H - 36) / 2, 130, 36);
    lv_obj_set_style_bg_color(s.auto_rec, lv_color_hex(0xD8302C), 0);
    lv_obj_set_style_text_color(s.auto_rec, lv_color_hex(C_TEXT), 0);
    lv_label_set_text(s.auto_rec, "AUTO REC");
    lv_obj_set_hidden(s.auto_rec, true);
    s.rec_shown = -1;

    // top right: one box per bucket
    const int32_t box_w = 40, box_gap = 6;
    const int32_t boxes_x = SCREEN_W - 24 - BUCKET_COUNT * box_w - (BUCKET_COUNT - 1) * box_gap;
    for (uint8_t b = 0; b < BUCKET_COUNT; b++)
    {
        s.box[b] = label_at(header, &st_box, boxes_x + b * (box_w + box_gap), (HEADER_H - 36) / 2, box_w, 36);
        lv_label_set_text_fmt(s.box[b], "%u", (unsigned)(b + 1U));
    }

    s.card_label = label_at(scr, &st_small, LIST_X, HEADER_H + 16, 0, 0);

    // the list: ROWS rows whose text scrolls
    for (uint8_t i = 0; i < ROWS; i++)
    {
        s.row[i] = label_at(scr, &st_row, LIST_X, LIST_Y + i * ROW_H, LIST_W, ROW_H - 4);
    }
    s.empty = label_at(scr, &st_big, LIST_X + 16, LIST_Y + 6, 0, 0);
    lv_obj_set_style_text_color(s.empty, lv_color_hex(C_DIM), 0);

    s.msg = label_at(scr, &st_big, LIST_X, MSG_Y, 0, 0);
    lv_obj_set_style_text_color(s.msg, lv_color_hex(C_MSG), 0);

    // the soft keys, over B0-B3
    for (uint8_t k = 0; k < SCREEN_BUTTONS; k++)
    {
        s.key[k] = label_at(scr, &st_key, KEY_CX[k] - KEY_W / 2, KEY_Y, KEY_W, KEY_H);
    }

    master_fader_create(scr); // right of the list

    // the alert overlay: on top of everything, hidden until there's an alert
    s.alert_box = lv_obj_create(scr);
    lv_obj_add_style(s.alert_box, &st_plain, 0);
    lv_obj_set_style_bg_color(s.alert_box, lv_color_hex(0x3A1414), 0);
    lv_obj_set_style_border_width(s.alert_box, 3, 0);
    lv_obj_set_style_border_color(s.alert_box, lv_color_hex(C_MSG), 0);
    lv_obj_set_style_radius(s.alert_box, 8, 0);
    lv_obj_set_pos(s.alert_box, 112, 150);
    lv_obj_set_size(s.alert_box, SCREEN_W - 224, 280);
    lv_obj_set_scrollable(s.alert_box, false);
    s.alert_text = lv_label_create(s.alert_box);
    lv_obj_add_style(s.alert_text, &st_big, 0);
    lv_label_set_long_mode(s.alert_text, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_pos(s.alert_text, 24, 20);
    lv_obj_set_size(s.alert_text, SCREEN_W - 224 - 48, 190);
    lv_label_set_text(s.alert_text, "");
    s.alert_hint = label_at(s.alert_box, &st_small, 24, 280 - 40, 0, 0);
    lv_obj_set_style_text_color(s.alert_hint, lv_color_hex(C_MSG), 0);
    lv_obj_set_hidden(s.alert_box, true);

    try_mount();
    redraw();
}

void ui_mixes_update (void)
{
    const TickType_t now = xTaskGetTickCount();
    bool changed = false;

    // the card: try again every couple of seconds while it isn't usable
    if (s.card != MIX_OK && s.mode != MODE_CONFIRM_FORMAT && (TickType_t)(now - s.last_mount_try) >= pdMS_TO_TICKS(MOUNT_RETRY_MS))
    {
        try_mount();
        changed = true;
    }

    // bucket firmware: the update's pace (the ring off the card, time limits, the next bucket), files arriving
    bucket_fw_service();
    {
        bucket_fw_info_t got;
        const uint32_t received = bucket_fw_received(&got);
        if (received != s.fw_received_seen)
        {
            s.fw_received_seen = received;
            char t[120];
            snprintf(t, sizeof(t), "Bucket firmware %s (built %s %s) arrived from the app: press UPDATE to install it", got.version, got.date, got.time);
            message(t);
            changed = true;
        }
    }
    if (s.mode == MODE_UPDATING)
    {
        bucket_fw_progress_t p;
        bucket_fw_progress(&p);
        if (p.finished) { fw_finish(now); changed = s.mode != MODE_UPDATING; }
        else fw_show_progress(now);
    }

    // the knob and the buttons
    screen_input_t in;
    control_take_screen_input(&in);
    if (s.mode == MODE_UPDATING) { in.turns = 0; in.knob_presses = 0; } // only CANCEL does anything meanwhile

    // an alert waits over everything until a button under the screen is pressed; the knob does nothing meanwhile
    {
        char alert[ALERT_TEXT_MAX + 1];
        uint8_t waiting = 0;
        if (alert_peek(alert, sizeof(alert), &waiting))
        {
            uint16_t presses = 0;
            for (uint8_t k = 0; k < SCREEN_BUTTONS; k++) presses = (uint16_t)(presses + in.button_presses[k]);
            if (s.alert_shown && presses > 0U)
            {
                alert_ack(); // acknowledged: the next one (if any) next time round
                printf("\r\nAlert acknowledged\r\n");
            }
            else if (!s.alert_shown || waiting != s.alert_waiting_shown || strcmp(alert, s.alert_shown_text) != 0)
            {
                show_alert(alert, waiting);
            }
            memset(&in, 0, sizeof(in)); // nothing else gets this input
        }
        else if (s.alert_shown)
        {
            show_alert(NULL, 0);
            changed = true; // the list and the soft keys (and their lights) come back
        }
    }

    // a name typed in the remote app, answering the last "$askname"
    {
        uint32_t token = 0;
        char typed[48];
        if (remote_name_take(&token, typed, sizeof(typed)) && token != 0U && token == s.ask.token)
        {
            s.ask.token = 0;
            apply_name(typed);
            changed = true;
        }
    }
    if (in.turns != 0 && s.mode == MODE_MASTER) // the master fader: the list stays where it is
    {
        master_fader_step(in.turns, control_ctrl_held());
        changed = true;
        in.turns = 0;
    }
    if (in.turns != 0)
    {
        if (s.mode == MODE_CONFIRM_DELETE) { s.mode = MODE_VERSIONS; message(""); } // moving on: not deleted
        else if (s.mode != MODE_BROWSE && s.mode != MODE_VERSIONS && s.mode != MODE_CONFIRM_FORMAT) { s.mode = MODE_BROWSE; message(""); }
        const uint16_t rows = rows_now();
        if (rows > 0U)
        {
            int32_t c = (int32_t)s.cursor + in.turns;
            if (c < 0) c = 0;
            if (c >= (int32_t)rows) c = (int32_t)rows - 1;
            s.cursor = (uint16_t)c;
        }
        changed = true;
    }
    for (uint8_t p = 0; p < in.knob_presses; p++)
    {
        if (s.mode == MODE_MASTER) { s.mode = MODE_BROWSE; message(""); }
        else if (s.mode == MODE_BROWSE && s.card == MIX_OK)
        {
            if (s.cursor == 0U || s.cursor > s.groups) save_new(); // "+ New mix"
            else // a mix: its versions, the newest first
            {
                snprintf(s.open_mix, sizeof(s.open_mix), "%s", s.list[s.group_first[s.cursor - 1U]].mix);
                s.main_cursor = s.cursor;
                s.main_top = s.top;
                s.mode = MODE_VERSIONS;
                s.cursor = 0;
                s.top = 0;
                message("");
            }
        }
        else if (s.mode == MODE_VERSIONS) load_version();
        else if (s.mode == MODE_CONFIRM_DELETE) { s.mode = MODE_VERSIONS; message(""); }
        else if (s.mode != MODE_BROWSE) { s.mode = MODE_BROWSE; message(""); }
        changed = true;
    }
    for (uint8_t k = 0; k < SCREEN_BUTTONS; k++)
    {
        for (uint8_t p = 0; p < in.button_presses[k]; p++)
        {
            press(k);
            changed = true;
        }
    }
    if (changed) redraw();

    // the message clears itself
    if (s.msg_until != 0U && (int32_t)(now - s.msg_until) >= 0)
    {
        s.msg_until = 0;
        lv_label_set_text(s.msg, "");
    }

    // the clock, once a second
    mix_time_t t;
    mix_clock_now(&t);
    const uint32_t secs = (uint32_t)t.hour * 3600U + t.minute * 60U + t.second;
    if (secs != s.clock_shown || lv_label_get_text(s.clock)[0] == '\0')
    {
        s.clock_shown = secs;
        if (mix_clock_is_set()) lv_label_set_text_fmt(s.clock, "%02u:%02u:%02u", t.hour, t.minute, t.second);
        else lv_label_set_text_fmt(s.clock, "%02u:%02u:%02u?", t.hour, t.minute, t.second); // ?: the app hasn't set the clock
    }


    // AUTO REC, and the automation count
    const auto_rec_t rec = automation_rec_state();
    const bool flash_on = ((now / pdMS_TO_TICKS(250)) & 1U) != 0U;
    const int8_t rec_draw = (int8_t)(rec == AUTO_REC_OFF ? 0 : (rec == AUTO_REC_ARMED || flash_on) ? 1 : 2);
    if (rec_draw != s.rec_shown)
    {
        s.rec_shown = rec_draw;
        lv_obj_set_hidden(s.auto_rec, rec_draw == 0);
        lv_obj_set_style_bg_opa(s.auto_rec, rec_draw == 1 ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    }
    if (automation_event_count() != s.moves_shown || (int8_t)automation_waiting() != s.wait_shown) draw_card_line();

    // an autosave happened: say so, and list it
    char autosaved[MIX_NAME_MAX + 1];
    const uint32_t autosaves = mix_file_autosaves(autosaved);
    if (autosaves != s.autosaves)
    {
        s.autosaves = autosaves;
        char mix[MIX_TITLE_MAX + 1], t[MIX_TITLE_MAX + 48];
        mix_file_current_mix(mix);
        reread_list();
        bool pass = false;
        for (uint16_t i = 0; i < s.count; i++) if (strcmp(s.list[i].file, autosaved) == 0) pass = s.list[i].automation;
        snprintf(t, sizeof(t), pass ? "AUTO REC: the pass is saved in %s (automation)" : "Autosaved %s", mix);
        message(t);
        draw_list();
        draw_card_line();
    }

    master_fader_draw(now);

    // the buckets' boxes
    for (uint8_t b = 0; b < BUCKET_COUNT; b++)
    {
        const bucket_status_t st = bucket_link_status(b);
        if ((int8_t)st == s.box_status[b]) continue;
        s.box_status[b] = (int8_t)st;
        lv_obj_set_style_bg_color(s.box[b], status_colour(st), 0);
    }
}
