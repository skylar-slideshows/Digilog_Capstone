/**
  **********************************************************************************
  * MASTER FADER - DIGILOG CONSOLE (Master controller)
  **********************************************************************************
  * @file mix/master_fader.h
  * @brief There is no VCA on the master: the master fader's dB go onto every channel's main output VCAs in the
  *        buckets ("%mf <P>%" in every window; cv_mapping.c on the bucket). So whatever the channels' faders and
  *        their automation do, the master fader moves all of them up or down together. Nothing else changes:
  *        not the sends, not the compressor's gain-reduction CVs, not the stored fader values or automation.
  *
  *        Its position is a channel fader's P (0-65535, the same law: 0 dB at 44380, +12 dB at the top,
  *        P 0 = fully down, which takes every channel off the mix). The encoder by the screen sets it while the
  *        MASTER soft key is on (ui_mixes.c): 0.5 dB a click, 0.1 dB with CTRL held. It's saved with the mix
  *        ("master": { "knobs": { "master_fader": P } }) and is not automated.
  **********************************************************************************
*/

#ifndef MASTER_FADER_H
#define MASTER_FADER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MASTER_FADER_0DB_P   44380U // as a channel fader
#define MASTER_FADER_STEP_DB 0.5f   // a click of the encoder...
#define MASTER_FADER_FINE_DB 0.1f   // ...with CTRL held

/** The position (P) */
uint16_t master_fader_get (void);

/** Sets the position; a change counts as a change to the mix (autosave) */
void master_fader_set (uint16_t p);

/** Encoder clicks (negative: down). Steps in dB from where it is, onto the step's grid; below -60 dB is fully down,
 *  and up from fully down starts at -60 dB. */
void master_fader_step (int32_t clicks, bool fine);

/** dB of a position, as a channel fader (-INFINITY at P 0) */
float master_fader_db (uint16_t p);

/** The position for a level in dB (the law turned round); at or below -100 dB: P 0 */
uint16_t master_fader_p (float db);

/** "+3.0 dB", "0.0 dB", "-12.5 dB", "-inf" */
void master_fader_text (uint16_t p, char *out, size_t size);

#endif /* MASTER_FADER_H */
