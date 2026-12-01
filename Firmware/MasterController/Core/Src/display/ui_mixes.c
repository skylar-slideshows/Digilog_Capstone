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
#include "FreeRTOS_apps/daw_control.h"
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
    MODE_CHOSEN,
    MODE_CONFIRM_DELETE,
    MODE_CONFIRM_FORMAT,
    MODE_MASTER,          // MASTER soft key on: the knob sets the master fader
    MODE_CONFIRM_UPDATE,  // UPDATE pressed: the bucket firmware on the card, and which buckets it would update
    MODE_UPDATING,        // the buckets being updated, one at a time (FreeRTOS_apps/bucket_fw.h)
} ui_mode_t;

static struct
{
    char names[MIX_LIST_MAX][MIX_NAME_MAX + 1];
    uint16_t count, cursor, top;
    ui_mode_t mode;
    mix_result_t card;
    TickType_t last_mount_try, msg_until;
    uint32_t clock_shown; // seconds of the clock last drawn
    int8_t box_status[BUCKET_COUNT];

    lv_obj_t *row[ROWS], *empty, *clock, *card_label, *msg, *timecode, *auto_rec;
    char tc_text[24];       // the timecode last drawn
    uint32_t moves_shown;   // the automation count last drawn
    int8_t wait_shown;      // why AUTO REC was waiting, as last drawn
    uint32_t autosaves;     // autosaves announced
    int8_t rec_shown;       // AUTO REC as last drawn (and its flash)
    lv_obj_t *key[SCREEN_BUTTONS];
    lv_obj_t *box[BUCKET_COUNT];

    // the master fader's column: as last drawn
    lv_obj_t *mf_box, *mf_cap, *mf_value, *mf_title;
    int32_t mf_shown_p;     // -1: not drawn yet
    int8_t mf_shown_look;   // 0 normal, 1 the knob sets it, plus 2 while flashing red
    uint32_t at_max_shown;  // channels at their maximum, as last printed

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

/** "14-05-33.DGL" -> "14-05-33" */
static void display_name (const char *file, char *out, size_t size)
{
    strncpy(out, file, size - 1U);
    out[size - 1U] = '\0';
    char *dot = strrchr(out, '.');
    if (dot != NULL) *dot = '\0';
}

static void message (const char *t)
{
    lv_label_set_text(s.msg, t);
    s.msg_until = xTaskGetTickCount() + pdMS_TO_TICKS(MSG_MS);
    if (t[0] != '\0') printf("\r\nScreen message: %s\r\n", t);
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

static void draw_list (void)
{
    // keep the cursor in view
    if (s.cursor < s.top) s.top = s.cursor;
    if (s.cursor >= s.top + ROWS) s.top = (uint16_t)(s.cursor - ROWS + 1U);

    for (uint16_t i = 0; i < ROWS; i++)
    {
        const uint16_t idx = (uint16_t)(s.top + i);
        if (idx >= s.count)
        {
            lv_obj_set_hidden(s.row[i], true);
            continue;
        }
        lv_obj_set_hidden(s.row[i], false);
        char name[MIX_NAME_MAX + 1];
        display_name(s.names[idx], name, sizeof(name));
        lv_label_set_text(s.row[i], name);

        // the cursor's row: its own colour (one local style); the others: the row style's
        if (idx == s.cursor)
        {
            const uint32_t c = s.mode == MODE_BROWSE ? C_CURSOR : (s.mode == MODE_MASTER ? C_KEY : C_CHOSEN);
            lv_obj_set_style_bg_color(s.row[i], lv_color_hex(c), 0);
        }
        else lv_obj_remove_local_style_prop(s.row[i], LV_STYLE_BG_COLOR, 0);
    }

    if (s.card != MIX_OK) lv_label_set_text(s.empty, mix_file_result_text(s.card));
    else lv_label_set_text(s.empty, "No mixes on the card yet: SAVE NEW saves the current one");
    lv_obj_set_hidden(s.empty, s.count != 0U);
}

/** What each soft key is in the current mode ("" for none), and which buttons are lit or flash */
static void keys_for_mode (const char *label[SCREEN_BUTTONS], uint8_t *on_mask, uint8_t *flash_mask)
{
    uint8_t on = 0, flash = 0;
    for (uint8_t k = 0; k < SCREEN_BUTTONS; k++) label[k] = "";
    switch (s.mode)
    {
        case MODE_BROWSE:
            if (s.card == MIX_OK) { label[0] = "SAVE NEW"; on = 0x1; }
            else if (s.card == MIX_NOT_FORMATTED) { label[3] = "FORMAT"; on = 0x8; }
            label[2] = "MASTER"; // the knob to the master fader
            if (s.card == MIX_OK) label[1] = "UPDATE"; // bucket firmware from the card
            break;
        case MODE_CONFIRM_UPDATE:
            label[1] = "UPDATE"; label[3] = "CANCEL";
            flash = 0x2; on = 0x8;
            break;
        case MODE_UPDATING:
            label[3] = "CANCEL";
            on = 0x8;
            break;
        case MODE_MASTER:
            label[2] = "MASTER"; label[3] = "0 dB";
            on = 0x4 | 0x8;
            break;
        case MODE_CHOSEN:
            label[0] = "LOAD"; label[1] = "DELETE"; label[3] = "CANCEL";
            flash = 0x1 | 0x2 | 0x8;
            break;
        case MODE_CONFIRM_DELETE:
            label[1] = "DELETE"; label[3] = "CANCEL";
            flash = 0x2; on = 0x8;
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
        lv_label_set_text(s.key[k], label[k]);
        lv_obj_set_hidden(s.key[k], label[k][0] == '\0');
        if (((flash >> k) & 1U) != 0U) lv_obj_set_style_bg_color(s.key[k], lv_color_hex(C_CHOSEN), 0); // offered
        else lv_obj_remove_local_style_prop(s.key[k], LV_STYLE_BG_COLOR, 0);
    }
    control_set_screen_leds(on, flash);
}

static void draw_card_line (void)
{
    char t[128];
    int n;
    if (s.card == MIX_OK) n = snprintf(t, sizeof(t), "SD card: %u mix%s", (unsigned)s.count, s.count == 1U ? "" : "es");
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
    lv_label_set_text(s.card_label, t);
    s.moves_shown = moves;
    s.wait_shown = (int8_t)automation_waiting();
}

/**
 * The screen as text on the log UART (USART2), so the mixes can be used without the screen: every mix on
 * its own line, the one the knob is on in [ ], and what the four buttons under the screen do right now
 * (1 is the leftmost). Printed whenever any of that changes.
 */
static void print_screen (void)
{
    static const struct { const char *key, *says; } SAYS[] = {
        {"SAVE NEW", "Save new mix"}, {"LOAD", "Load mix"}, {"DELETE", "Delete"}, {"CANCEL", "Cancel"}, {"FORMAT", "Format SD card"},
        {"MASTER", "Master fader"}, {"0 dB", "Master fader to 0 dB"}, {"UPDATE", "Update bucket firmware"},
    };
    printf("\r\n==== MIXES ====\r\n");
    if (s.card != MIX_OK) printf("  %s\r\n", mix_file_result_text(s.card));
    else if (s.count == 0U) printf("  (no mixes on the card yet)\r\n");
    for (uint16_t i = 0; i < s.count; i++)
    {
        char name[MIX_NAME_MAX + 1];
        display_name(s.names[i], name, sizeof(name));
        if (i != s.cursor) printf("  %s\r\n", name);
        else printf("[ %s ]%s\r\n", name, (s.mode == MODE_CHOSEN || s.mode == MODE_CONFIRM_DELETE) ? "   <- chosen" : "");
    }
    if (s.alert_shown)
    {
        printf("ALERT: %s\r\n", s.alert_shown_text);
        printf("Buttons: any of 1-4 to acknowledge%s\r\n", s.alert_waiting_shown > 1U ? " (more alerts waiting)" : "");
        return;
    }
    {
        char mf[16];
        master_fader_text(master_fader_get(), mf, sizeof(mf));
        printf("Master fader: %s%s\r\n", mf, s.mode == MODE_MASTER ? "   <- the knob sets it" : "");
    }
    const char *label[SCREEN_BUTTONS];
    uint8_t on, flash;
    keys_for_mode(label, &on, &flash);
    printf("Buttons:");
    for (uint8_t k = 0; k < SCREEN_BUTTONS; k++)
    {
        const char *says = "-";
        for (uint8_t i = 0; i < sizeof(SAYS) / sizeof(SAYS[0]); i++) if (strcmp(label[k], SAYS[i].key) == 0) says = SAYS[i].says;
        printf("  %u. %s", (unsigned)(k + 1U), says);
    }
    printf("\r\n");
    if (s.mode == MODE_BROWSE) printf("Knob: turn to move the [ ], press to choose that mix\r\n");
    else if (s.mode == MODE_CONFIRM_DELETE) printf("Press 2 again to delete it; knob: back\r\n");
    else if (s.mode == MODE_CONFIRM_FORMAT) printf("Press 4 again to format the card (everything on it is lost)\r\n");
    else if (s.mode == MODE_CONFIRM_UPDATE) printf("Press 2 (UPDATE) again to update them; 4 or the knob: no\r\n");
    else if (s.mode == MODE_UPDATING) printf("Bucket firmware going over: 4 (CANCEL) stops it (that bucket keeps its old firmware)\r\n");
    else if (s.mode == MODE_MASTER) printf("Knob: master fader, 0.5 dB a click (0.1 dB with CTRL held); press it or 3: back to the mixes\r\n");
    else printf("Knob: turn or press to go back\r\n");
}

static void redraw (void)
{
    draw_list();
    draw_keys();
    draw_card_line();
    print_screen();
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
    print_screen();
}


/*=============================== THE CARD ================================*/

static void reread_list (void)
{
    s.count = (s.card == MIX_OK) ? mix_file_list(s.names, MIX_LIST_MAX) : 0U;
    if (s.cursor >= s.count) s.cursor = s.count ? (uint16_t)(s.count - 1U) : 0U;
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

static void save_new (void)
{
    busy("Saving...");
    char name[MIX_NAME_MAX + 1] = "";
    const mix_result_t r = mix_file_save_new(name);
    if (r != MIX_OK)
    {
        s.card = mix_file_mount();
        message(mix_file_result_text(r));
        reread_list();
        return;
    }
    reread_list();
    for (uint16_t i = 0; i < s.count; i++) if (strcmp(s.names[i], name) == 0) s.cursor = i; // onto the new one
    char shown[MIX_NAME_MAX + 1], t[MIX_NAME_MAX + 24];
    display_name(name, shown, sizeof(shown));
    snprintf(t, sizeof(t), "Saved %s", shown);
    message(t);
}

static void load_chosen (void)
{
    char shown[MIX_NAME_MAX + 1], t[128];
    display_name(s.names[s.cursor], shown, sizeof(shown));
    snprintf(t, sizeof(t), "Loading %s...", shown);
    busy(t);

    mix_load_report_t rep;
    const mix_result_t r = mix_file_load(s.names[s.cursor], &rep);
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

static void delete_chosen (void)
{
    char shown[MIX_NAME_MAX + 1], t[MIX_NAME_MAX + 24];
    display_name(s.names[s.cursor], shown, sizeof(shown));
    const mix_result_t r = mix_file_delete(s.names[s.cursor]);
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
    if (s.card != MIX_OK || mix_file_save_new(s.fw_saved) != MIX_OK) s.fw_saved[0] = '\0';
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
        char shown[MIX_NAME_MAX + 1];
        display_name(s.fw_saved, shown, sizeof(shown));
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
            if (key == 2U)
            {
                s.mode = MODE_MASTER;
                message("The knob now sets the master fader (CTRL held: finer steps)");
            }
            else if (key == 0U && s.card == MIX_OK) save_new();
            else if (key == 1U && s.card == MIX_OK) fw_offer();
            else if (key == 3U && s.card == MIX_NOT_FORMATTED)
            {
                s.mode = MODE_CONFIRM_FORMAT;
                message("Press FORMAT again to format the SD card (anything on it is lost)");
            }
            break;
        case MODE_CHOSEN:
            if (key == 0U) { load_chosen(); s.mode = MODE_BROWSE; }
            else if (key == 1U)
            {
                char shown[MIX_NAME_MAX + 1], t[MIX_NAME_MAX + 32];
                display_name(s.names[s.cursor], shown, sizeof(shown));
                snprintf(t, sizeof(t), "Press DELETE again to delete %s", shown);
                message(t);
                s.mode = MODE_CONFIRM_DELETE;
            }
            else if (key == 3U) s.mode = MODE_BROWSE;
            break;
        case MODE_CONFIRM_DELETE:
            if (key == 1U) { delete_chosen(); s.mode = MODE_BROWSE; }
            else { s.mode = MODE_CHOSEN; message(""); }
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
            if (key == 2U) { s.mode = MODE_BROWSE; message(""); }
            else if (key == 3U) master_fader_set(MASTER_FADER_0DB_P);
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

    if (at_max != s.at_max_shown) // said once on the log, when it starts or stops
    {
        s.at_max_shown = at_max;
        if (at_max == 0U) printf("\r\nMaster fader: no channel at its maximum now\r\n");
        else
        {
            printf("\r\nMaster fader: at their maximum (can't get any louder):");
            for (uint16_t ch = 0; ch < CONSOLE_CHANNELS; ch++) if ((at_max >> ch) & 1UL) printf(" %02u", (unsigned)(ch + 1U));
            printf("\r\n");
        }
    }
}


/*=============================== PUBLIC ================================*/

void ui_mixes_create (void)
{
    memset(&s, 0, sizeof(s));
    for (uint8_t b = 0; b < BUCKET_COUNT; b++) s.box_status[b] = -1;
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
    lv_obj_t *title = label_at(header, &st_big, 24, (HEADER_H - 32) / 2, 0, 0);
    lv_label_set_text(title, "MIXES");
    s.clock = label_at(header, &st_big, 160, (HEADER_H - 32) / 2, 0, 0);
    lv_obj_set_style_text_color(s.clock, lv_color_hex(C_DIM), 0);

    // AUTO REC: shown while it's on (steady), flashing while it records
    s.auto_rec = label_at(header, &st_box, 330, (HEADER_H - 36) / 2, 130, 36);
    lv_obj_set_style_bg_color(s.auto_rec, lv_color_hex(0xD8302C), 0);
    lv_obj_set_style_text_color(s.auto_rec, lv_color_hex(C_TEXT), 0);
    lv_label_set_text(s.auto_rec, "AUTO REC");
    lv_obj_set_hidden(s.auto_rec, true);
    s.rec_shown = -1;

    // top right: the DAW's timecode (where the playhead is), then one box per bucket
    const int32_t box_w = 40, box_gap = 6;
    const int32_t boxes_x = SCREEN_W - 24 - BUCKET_COUNT * box_w - (BUCKET_COUNT - 1) * box_gap;
    for (uint8_t b = 0; b < BUCKET_COUNT; b++)
    {
        s.box[b] = label_at(header, &st_box, boxes_x + b * (box_w + box_gap), (HEADER_H - 36) / 2, box_w, 36);
        lv_label_set_text_fmt(s.box[b], "%u", (unsigned)(b + 1U));
    }
    s.timecode = label_at(header, &st_big, boxes_x - 24 - 230, (HEADER_H - 32) / 2, 230, 34);
    lv_obj_set_style_text_align(s.timecode, LV_TEXT_ALIGN_RIGHT, 0);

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

    if (in.turns != 0 && s.mode == MODE_MASTER) // the master fader: the list stays where it is
    {
        master_fader_step(in.turns, control_ctrl_held());
        changed = true;
        in.turns = 0;
    }
    if (in.turns != 0)
    {
        if (s.count > 0U)
        {
            int32_t c = (int32_t)s.cursor + in.turns;
            if (c < 0) c = 0;
            if (c >= (int32_t)s.count) c = (int32_t)s.count - 1;
            s.cursor = (uint16_t)c;
        }
        if (s.mode != MODE_BROWSE && s.mode != MODE_CONFIRM_FORMAT) message("");
        if (s.mode != MODE_CONFIRM_FORMAT) s.mode = MODE_BROWSE; // moving on: nothing chosen
        changed = true;
    }
    for (uint8_t p = 0; p < in.knob_presses; p++)
    {
        if (s.mode == MODE_MASTER) { s.mode = MODE_BROWSE; message(""); }
        else if (s.mode == MODE_BROWSE && s.count > 0U && s.card == MIX_OK) s.mode = MODE_CHOSEN;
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

    // the DAW's timecode: where the playhead is
    daw_timecode_t tc;
    daw_control_timecode(&tc);
    char tc_text[24];
    if (!tc.valid) snprintf(tc_text, sizeof(tc_text), "--:--:--:--");
    else if (tc.mode == DAW_TIME_BEATS) snprintf(tc_text, sizeof(tc_text), "%u.%u.%u.%03u", tc.field[0], tc.field[1], tc.field[2], tc.field[3]);
    else snprintf(tc_text, sizeof(tc_text), "%02u:%02u:%02u:%02u", tc.field[0], tc.field[1], tc.field[2], tc.field[3]);
    if (strcmp(tc_text, s.tc_text) != 0)
    {
        memcpy(s.tc_text, tc_text, sizeof(tc_text));
        lv_label_set_text(s.timecode, tc_text);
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
        char shown[MIX_NAME_MAX + 1], t[MIX_NAME_MAX + 16];
        display_name(autosaved, shown, sizeof(shown));
        snprintf(t, sizeof(t), "Autosaved %s", shown);
        message(t);
        reread_list();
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
