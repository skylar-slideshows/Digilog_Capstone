/**
  **********************************************************************************
  * CONSOLE SELECTION AND SOLO - DIGILOG CONSOLE (Master controller)
  **********************************************************************************
  * @file mix/console_sel.c
  * @brief See console_sel.h.
  **********************************************************************************
*/

#include "mix/console_sel.h"
#include "mix/mix_state.h"
#include "mix/automation.h"
#include "FreeRTOS_apps/bucket_link.h"
#include "FreeRTOS_apps/remote_cmd_handler.h"
#include "control_integration/control_interface.h"
#include "CONFIG.h"
#include <stdio.h>
#include <string.h>

#define SW_SOLO 4 // sw id of SOLO
#define SW_MUTE 5 // sw id of MUTE

_Static_assert(CONSOLE_CHANNELS <= 32, "the selection is one 32-bit mask");

static volatile uint32_t s_mask; // bit per console channel
static int16_t s_anchor = -1;    // the last channel pressed: SHIFT ranges start here

static uint32_t bucket_bits (uint8_t bucket)
{
    return ((1UL << CHANNELS_PER_BUCKET) - 1UL) << (bucket * CHANNELS_PER_BUCKET);
}

int console_sel_frame (uint8_t bucket, char *out, size_t size)
{
    if (out == NULL || size < 8U || bucket >= BUCKET_COUNT) return 0;
    const uint32_t mask = s_mask;
    int n = snprintf(out, size, "%%sel ");
    bool any = false;
    for (uint8_t local = 0; local < CHANNELS_PER_BUCKET; local++)
    {
        if (((mask >> (bucket * CHANNELS_PER_BUCKET + local)) & 1UL) == 0UL) continue;
        n += snprintf(out + n, size - (size_t)n, any ? ":%u" : "%u", (unsigned)local);
        any = true;
    }
    if (!any) n += snprintf(out + n, size - (size_t)n, "-");
    n += snprintf(out + n, size - (size_t)n, "%%");
    return (n > 0 && (size_t)n < size) ? n : 0;
}

/** The selection becomes mask: the mix state follows, and every bucket whose part changed is told */
static void apply (uint32_t mask)
{
    const uint32_t changed = mask ^ s_mask;
    s_mask = mask;
    if (changed == 0UL) return;
    for (uint16_t ch = 0; ch < CONSOLE_CHANNELS; ch++)
    {
        if ((changed >> ch) & 1UL) mix_state_set_select(ch, ((mask >> ch) & 1UL) != 0UL);
    }
    for (uint8_t b = 0; b < BUCKET_COUNT; b++)
    {
        if ((changed & bucket_bits(b)) == 0UL || !bucket_link_listening(b)) continue;
        char f[24];
        const int n = console_sel_frame(b, f, sizeof(f));
        if (n > 0) (void)bucket_link_send(b, f, (uint16_t)n);
    }
#if DEVELOPER_MODE
    printf("\r\nSelection:");
    if (mask == 0UL) printf(" none");
    for (uint16_t ch = 0; ch < CONSOLE_CHANNELS; ch++) if ((mask >> ch) & 1UL) printf(" %02u", (unsigned)(ch + 1U));
    printf("\n");
#endif
}

void console_sel_press (uint16_t channel)
{
    if (channel >= CONSOLE_CHANNELS) return;
    const uint32_t bit = 1UL << channel;
    uint32_t mask;
    if (control_ctrl_held()) // into or out of the selection
    {
        mask = s_mask ^ bit;
        s_anchor = (int16_t)channel;
    }
    else if (control_shift_held() && s_anchor >= 0) // the range from the last one pressed
    {
        const uint16_t lo = (uint16_t)s_anchor < channel ? (uint16_t)s_anchor : channel;
        const uint16_t hi = (uint16_t)s_anchor < channel ? channel : (uint16_t)s_anchor;
        mask = 0UL;
        for (uint16_t ch = lo; ch <= hi; ch++) mask |= 1UL << ch;
    }
    else // this one only; the only one selected, pressed again: none
    {
        mask = (s_mask == bit) ? 0UL : bit;
        s_anchor = (int16_t)channel;
    }
    apply(mask);
}

void console_sel_bucket_reported (uint8_t bucket, int16_t selected)
{
    if (bucket >= BUCKET_COUNT) return;
    uint32_t mask = s_mask & ~bucket_bits(bucket);
    if (selected >= 0 && selected / CHANNELS_PER_BUCKET == bucket && selected < CONSOLE_CHANNELS) mask |= 1UL << selected;
    // the mix state and the other buckets follow; the bucket itself already has it
    const uint32_t changed = mask ^ s_mask;
    s_mask = mask;
    for (uint16_t ch = 0; ch < CONSOLE_CHANNELS; ch++)
    {
        if ((changed >> ch) & 1UL) mix_state_set_select(ch, ((mask >> ch) & 1UL) != 0UL);
    }
}

/** Whether a change on this channel moves the other selected ones: they're selected and CTRL isn't held */
static bool links (uint16_t channel, uint32_t mask)
{
    if (channel >= CONSOLE_CHANNELS || ((mask >> channel) & 1UL) == 0UL) return false;
    if ((mask & ~(1UL << channel)) == 0UL) return false; // no other channel selected
    return !control_ctrl_held();                          // CTRL: only the one being changed
}

void console_sel_knob_moved (uint16_t channel, uint8_t id, uint16_t before, uint16_t after, uint32_t when)
{
    const uint32_t mask = s_mask;
    if (id >= MIX_KNOBS || !links(channel, mask)) return;
    const int32_t delta = (int32_t)after - (int32_t)before;
    if (delta == 0) return;
    for (uint16_t ch = 0; ch < CONSOLE_CHANNELS; ch++)
    {
        if (ch == channel || ((mask >> ch) & 1UL) == 0UL) continue;
        const int32_t was = automation_lane_now(ch, id); // where it is now (at the playhead while recording)
        int32_t v = was + delta;
        if (v < 0) v = 0;          // each stops at its own ends
        if (v > 65535) v = 65535;
        if (v == was) continue;
        // recorded as a move at the same time as the one turned, or else a change to the mix
        if (!automation_record(ch, id, (uint16_t)v, when, AUTOMATION_REPORT_LATENCY_MS)) mix_state_set_knob(ch, id, (uint16_t)v);
        const uint8_t bucket = (uint8_t)(ch / CHANNELS_PER_BUCKET);
        char cmd[32];
        int n;
        if (bucket_link_listening(bucket))
        {
            n = snprintf(cmd, sizeof(cmd), "%%ud %u %u %u%%", (unsigned)(ch % CHANNELS_PER_BUCKET), (unsigned)id, (unsigned)v);
            if (n > 0 && (size_t)n < sizeof(cmd)) (void)bucket_link_send(bucket, cmd, (uint16_t)n);
        }
        n = snprintf(cmd, sizeof(cmd), "$ud %u %u %u^", (unsigned)ch, (unsigned)id, (unsigned)v); // the app follows
        if (n > 0 && (size_t)n < sizeof(cmd)) remote_report(cmd, (uint16_t)n);
    }
}

void console_sel_switch_changed (uint16_t channel, uint8_t id, uint8_t before, uint8_t after, uint32_t when)
{
    const uint32_t mask = s_mask;
    if (id >= MIX_SWITCHES || id == SW_SOLO || id == SW_MUTE || before == after || !links(channel, mask)) return;
    for (uint16_t ch = 0; ch < CONSOLE_CHANNELS; ch++)
    {
        if (ch == channel || ((mask >> ch) & 1UL) == 0UL) continue;
        const uint8_t lane = AUTO_LANE_SW(id);
        if (automation_lane_now(ch, lane) == after) continue;
        if (!automation_record(ch, lane, after, when, AUTOMATION_REPORT_LATENCY_MS)) mix_state_set_switch(ch, id, after);
        const uint8_t bucket = (uint8_t)(ch / CHANNELS_PER_BUCKET);
        const unsigned local = ch % CHANNELS_PER_BUCKET;
        char cmd[32], value[3];
        // the input type as two binary digits ("00" line, "01" mic, "10" hi-z), the others "0"/"1"
        if (id == 0U) snprintf(value, sizeof(value), "%u%u", (unsigned)(after >> 1), (unsigned)(after & 1U));
        else snprintf(value, sizeof(value), "%u", (unsigned)(after != 0U));
        int n;
        if (bucket_link_listening(bucket))
        {
            n = snprintf(cmd, sizeof(cmd), "%%sw %u %u %s%%", local, (unsigned)id, value);
            if (n > 0 && (size_t)n < sizeof(cmd)) (void)bucket_link_send(bucket, cmd, (uint16_t)n);
        }
        n = snprintf(cmd, sizeof(cmd), "$sw %u %u %s^", (unsigned)ch, (unsigned)id, value);
        if (n > 0 && (size_t)n < sizeof(cmd)) remote_report(cmd, (uint16_t)n);
    }
}

void console_sel_exclusive_solo (uint16_t channel)
{
    if (channel >= CONSOLE_CHANNELS) return;
    const uint8_t own = (uint8_t)(channel / CHANNELS_PER_BUCKET);
    for (uint16_t ch = 0; ch < CONSOLE_CHANNELS; ch++)
    {
        if (ch == channel || mix_state_switch(ch, SW_SOLO) == 0U) continue;
        mix_state_set_switch(ch, SW_SOLO, 0U);
        const uint8_t bucket = (uint8_t)(ch / CHANNELS_PER_BUCKET);
        char cmd[32];
        int n;
        if (bucket != own && bucket_link_listening(bucket)) // its own bucket has already done its channels
        {
            n = snprintf(cmd, sizeof(cmd), "%%sw %u %u 0%%", (unsigned)(ch % CHANNELS_PER_BUCKET), (unsigned)SW_SOLO);
            if (n > 0 && (size_t)n < sizeof(cmd)) (void)bucket_link_send(bucket, cmd, (uint16_t)n);
        }
        n = snprintf(cmd, sizeof(cmd), "$sw %u %u 0^", (unsigned)ch, (unsigned)SW_SOLO);
        if (n > 0 && (size_t)n < sizeof(cmd)) remote_report(cmd, (uint16_t)n);
    }
    mix_state_set_switch(channel, SW_SOLO, 1U); // the bucket soloed it (its report follows)
}

bool console_sel_remote_solo (uint8_t bucket)
{
    for (uint16_t ch = 0; ch < CONSOLE_CHANNELS; ch++)
    {
        if (ch / CHANNELS_PER_BUCKET == bucket) continue;
        if (mix_state_switch(ch, SW_SOLO) != 0U) return true;
    }
    return false;
}

uint32_t console_sel_mask (void)
{
    return s_mask;
}
