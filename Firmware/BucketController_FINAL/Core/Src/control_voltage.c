/**
  **********************************************************************************
  * CONTROL VOLTAGE GENERATION ENGINE - DIGILOG CONSOLE
  **********************************************************************************
  * @file control_voltage.c
  * @brief See control_voltage.h.
  *
  * @author
  * @date
  * @version 1.0
  *
  * @attention
  *  Copyright (C) 2026
  *
  *  MIT License:
  *  Permission is hereby granted, free of charge, to any person obtaining a copy
  *  of this software and associated documentation files (the “Software”), to deal
  *  in the Software without restriction, including without limitation the rights
  *  to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies
  *  of the Software, and to permit persons to whom the Software is furnished to do so,
  *  subject to the following conditions:
  *
  *  The above copyright notice and this permission notice shall be included in all
  *  copies or substantial portions of the Software.
  *  THE SOFTWARE IS PROVIDED “AS IS”, WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED,
  *  INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A
  *  PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT
  *  HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF
  *  CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE
  *  OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
  **********************************************************************************
*/

#include "control_voltage.h"
#include "cv_mapping.h"
#include "control_integration/control_interface.h"
#include "hardware_drivers/i2c_driver.h"
#include "hardware_drivers/mcp4728_cache.h"
#include "hardware_drivers/routing_switches.h"
#include "FreeRTOS_apps/compressor.h"
#include "console_state_bucket.h"
#include "CONFIG.h"
#include "FreeRTOS.h"
#include "task.h"
#include <string.h>
#include <stdio.h>

static cv_state_t s_state[CHANNELS];          // mic pad hysteresis, per channel
static cv_params_t s_last[CHANNELS];          // what the codes were last worked out from
static bool s_have_last[CHANNELS];
static volatile float s_comp_extra_db[CHANNELS];
static volatile bool s_at_max[CHANNELS]; // the channel asks its output VCAs for more than they give

static cv_source_t source_of (channel_input_selection_t selection)
{
    switch (selection)
    {
        case MIC_INPUT: return CV_SOURCE_MIC;
        case HIZ_INPUT: return CV_SOURCE_HIZ;
        default:        return CV_SOURCE_LINE;
    }
}

static cv_eq_band_t band_of (const eq_band_control_t *band)
{
    return (cv_eq_band_t){
        .gain = cv_signed_to_p(band->gain),
        .freq = band->freq,
        .q = band->q,
        .bell = band->bell,
    };
}

/* Each channel's CV DACs: not on the channel's own I2C bus since the November 2026 remap (CONFIG.h) */
static I2C_TypeDef *const CV_DAC_BUS[CHANNELS] = {CV_DAC_BUS_CH1, CV_DAC_BUS_CH2, CV_DAC_BUS_CH3, CV_DAC_BUS_CH4};

void control_voltage_init (void)
{
    routing_switches_init();
    compressor_init(); // its DAC outputs up at 0 dB straight away
}

/** Whether any channel other than this one is soloed: on this bucket, or (as the master says) on another
 *  bucket, so a solo anywhere on the console leaves only the soloed channels in the mix. Read without the
 *  locks: each flag is one byte, and being a frame late doesn't matter. */
static bool other_channel_soloed (uint8_t channel)
{
    for (uint8_t other = 0; other < CHANNELS; other++)
    {
        if (other != channel && ((volatile const channel_controls *)&channel_control_vals[other])->solo) return true;
    }
    return console_state_remote_solo();
}

#if INPUT_GAIN_ALT_LOCAL
// console channel 02's input gain code for channel INPUT_GAIN_ALT_TO_LOCAL's 0x63 A: 0x8000 | code while it's
// wanted, 0 when not. Channel 2's I2C task sets it; the other channel's own task writes it into its own bus's
// cache (each bus's cache is only touched by its own task). One 16-bit store: atomic.
static volatile uint16_t s_ch02_gain;
#endif

void control_voltage_update (uint8_t channel)
{
    if (channel >= CHANNELS) return;
#if INPUT_GAIN_ALT_LOCAL
    if (channel == INPUT_GAIN_ALT_TO_LOCAL - 1U) // channel 02's input gain onto this channel's 0x63 A (marks it only if changed)
    {
        const uint16_t g = s_ch02_gain;
        if ((g & 0x8000U) != 0U) mcp4728_cache_write(CV_DAC_BUS[channel], INPUT_GAIN_ALT_ADDR, INPUT_GAIN_ALT_OUTPUT, (mcp4728_output_value_t)(g & 0x0FFFU));
    }
#endif
    routing_switches_wiring(); // the routing latch pin depends on which bucket this is (once known)
    const bool other_soloed = other_channel_soloed(channel);

    // copy what's needed while holding the channel's lock, then do the maths without it. Zeroed first so
    // the padding is known and the whole struct can be compared with the last one.
    cv_params_t params;
    memset(&params, 0, sizeof(params));
    xSemaphoreTake(channel_control_mutexes[channel], portMAX_DELAY);
    const channel_controls *v = &channel_control_vals[channel];
    params.source = source_of(v->input_type_selection);
    params.input_gain = v->input_gain;
    params.lf = band_of(&v->lf_control);
    params.lmf = band_of(&v->lmf_control);
    params.hmf = band_of(&v->hmf_control);
    params.hf = band_of(&v->hf_control);
    for (uint8_t send = 0; send < 4; send++) params.aux_level[send] = v->send_controls[send].gain;
    params.aux_pan[0] = cv_signed_to_p(v->send_controls[0].pan);
    params.aux_pan[1] = cv_signed_to_p(v->send_controls[1].pan);
    params.fader = cv_signed_to_p(v->output_gain);
    params.pan = cv_signed_to_p(v->output_pan);
    params.phantom = v->phantom_48v;
    params.phase = v->phase_flip;
    params.hpf = v->high_pass_filter;
    params.insert = v->ins;
    params.insert_pre = v->pre_fader;
    params.muted = v->muted;
    params.soloed = v->solo;
    params.other_soloed = other_soloed; // solo takes the other channels off the mix without setting their mute
    params.eq_off = v->eq_off;
    params.sends_off = v->sends_off;
    params.comp_output = v->comp_control.out_gain;
    params.comp_off = v->comp_off;
    const comp_control_t comp = v->comp_control;
    xSemaphoreGive(channel_control_mutexes[channel]);
    params.master_fader = console_state_master_fader();
#if INPUT_GAIN_ALT_LOCAL || INPUT_GAIN_ALT_BUCKETS
    // the input gain also on the old gain-reduction output (CONFIG.h): console channel 02 (bucket 1 from the
    // master, or solo mode), and every channel of the buckets in INPUT_GAIN_ALT_BUCKETS once the master says so
    const uint8_t bucket = console_bucket(); // 0-3 as the master assigned it, 0xFF not yet
    const bool ch02 = INPUT_GAIN_ALT_LOCAL != 0U && channel == INPUT_GAIN_ALT_LOCAL - 1U && console_state_wiring() == 1;
    const bool whole_bucket = console_state_from_master() && bucket < 4U && ((INPUT_GAIN_ALT_BUCKETS >> bucket) & 1U) != 0U;
    params.input_gain_alt = ch02 || whole_bucket;
#endif

#if COMP_LOOP_ENABLED
    compressor_set_knobs(channel, &comp, params.comp_off); // cheap when nothing changed
#else
    (void)comp; // the compressor's loop isn't started (CONFIG.h): its outputs just hold 0 dB, nothing to update
#endif

    // the maths runs only when something changed; this is called every I2C frame
    if (s_have_last[channel] && memcmp(&params, &s_last[channel], sizeof(params)) == 0) return;
    s_last[channel] = params;
    s_have_last[channel] = true;

    cv_result_t result;
    cv_compute(&params, &s_state[channel], &result);
#if COMP_LOOP_ENABLED
    compressor_set_extra_gain(channel, result.comp_extra_db); // what the main VCA CVs couldn't reach
#endif

    I2C_TypeDef *bus = CV_DAC_BUS[channel]; // written here, sent by that bus's own I2C task
    for (uint8_t cv = 0; cv < CV_COUNT; cv++)
    {
        // only marks a DAC for rewriting when a value changed
        mcp4728_cache_write(bus, CV_DAC_SLOTS[cv].addr, CV_DAC_SLOTS[cv].output, result.code[cv]);
    }
#if INPUT_GAIN_ALT_LOCAL || INPUT_GAIN_ALT_BUCKETS
    if (whole_bucket) // buckets 3-4: the same input gain code on this channel's own old gain-reduction output (0x63 A)
    {
        mcp4728_cache_write(bus, INPUT_GAIN_ALT_ADDR, INPUT_GAIN_ALT_OUTPUT, result.code[CV_INPUT_GAIN]);
    }
#endif
#if INPUT_GAIN_ALT_LOCAL
    if (channel == INPUT_GAIN_ALT_LOCAL - 1U) // channel 02 on bucket 1: to channel 1's 0x63 A (its task writes it)
    {
        s_ch02_gain = ch02 ? (uint16_t)(0x8000U | (result.code[CV_INPUT_GAIN] & 0x0FFFU)) : 0U;
    }
#endif
    s_at_max[channel] = result.at_max;
#if DEVELOPER_MODE
    // every routing-board switch the channel sets, printed whenever any of them changes: shows that the EQ
    // cut lines (LF_CUT, HF_CUT, LMF_CUT, HMF_CUT) go on as a gain knob is turned below 0 dB
    const uint16_t was = routing_switches_get(channel);
    if (was != result.switches)
    {
        static const char *const NAMES[16] = {"PRE", "PAD", "HPF", "PHASE", "HIZ", "LINE", "MIC", "P48",
                                              "LF_CUT", "LF_BELL", "HF_CUT", "HF_BELL", "LMF_CUT", "HMF_CUT", "INSERT", "MIX"};
        const uint16_t changed = (uint16_t)(was ^ result.switches);
        printf("\r\nCH%u switches 0x%04X:", (unsigned)(channel + 1U), (unsigned)result.switches);
        for (uint8_t b = 0; b < 16U; b++)
        {
            if ((changed >> b) & 1U) printf(" %s%s", ((result.switches >> b) & 1U) ? "+" : "-", NAMES[b]);
        }
        printf("\n");
        if ((changed & RS_MIX_ON) != 0U) // what takes a channel off the mix bus
        {
            printf("  mix: muted %d, fader P %u, soloed %d, other channels soloed %d%d%d%d\n", params.muted,
                   (unsigned)params.fader, params.soloed, channel_control_vals[0].solo, channel_control_vals[1].solo,
                   channel_control_vals[2].solo, channel_control_vals[3].solo);
        }
    }
#endif
    routing_switches_set(channel, result.switches); // only sends when a bit changed
    s_comp_extra_db[channel] = result.comp_extra_db;
}

uint8_t control_voltage_at_max (void)
{
    uint8_t mask = 0;
    for (uint8_t ch = 0; ch < CHANNELS; ch++) if (s_at_max[ch]) mask |= (uint8_t)(1U << ch);
    return mask;
}

float control_voltage_comp_extra_db (uint8_t channel)
{
    return channel < CHANNELS ? s_comp_extra_db[channel] : 0.0f;
}
