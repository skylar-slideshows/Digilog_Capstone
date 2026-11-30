/**
  **********************************************************************************
  * CONSOLE SELECTION AND SOLO - DIGILOG CONSOLE (Master controller)
  **********************************************************************************
  * @file mix/console_sel.h
  * @brief The selection (SEL) across every bucket, kept by the master, and what goes with it.
  *
  *        A SEL press on a bucket arrives as "selp <ch>":
  *          nothing held   that channel only; pressing the only selected channel deselects it
  *          CTRL held      that channel into or out of the selection
  *          SHIFT held     every channel from the last one pressed to this one
  *        Each bucket gets its part with %sel% (and again whenever it reconnects).
  *
  *        A knob turned on a selected channel, with other channels selected too: they all move
  *        by the same amount, each stopping at its own ends (console_sel_knob_moved).
  *
  *        A SOLO double tap arrives as "xsolo <ch>": every other channel's solo comes off.
  *        console_sel_remote_solo tells each bucket whether a channel on another bucket is
  *        soloed, so a solo anywhere leaves only the soloed channels in the mix.
  *
  *        Called from the bucket link task only.
  **********************************************************************************
*/

#ifndef CONSOLE_SEL_H
#define CONSOLE_SEL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/** SEL pressed on a console channel (0-based) */
void console_sel_press (uint16_t channel);

/** A bucket reported its own selection (its first selected channel, or -1 for none) */
void console_sel_bucket_reported (uint8_t bucket, int16_t selected);

/** A bucket reported a knob (ud id) of a console channel moving from before to after */
void console_sel_knob_moved (uint16_t channel, uint8_t id, uint16_t before, uint16_t after);

/** SOLO double tapped on a console channel: every other channel comes off solo */
void console_sel_exclusive_solo (uint16_t channel);

/** Whether a channel outside this bucket is soloed */
bool console_sel_remote_solo (uint8_t bucket);

/** "%sel 0:2%" (local channels) or "%sel -%": a bucket's part of the selection. Returns its length. */
int console_sel_frame (uint8_t bucket, char *out, size_t size);

/** The selection, bit per console channel */
uint32_t console_sel_mask (void);

#endif
