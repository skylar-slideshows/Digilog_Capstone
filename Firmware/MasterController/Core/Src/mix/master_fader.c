/**
  **********************************************************************************
  * MASTER FADER - DIGILOG CONSOLE (Master controller)
  **********************************************************************************
  * @file mix/master_fader.c
  * @brief See master_fader.h. The law is the bucket's cv_fader_db() (cv_mapping.c), kept the same here.
  **********************************************************************************
*/

#include "mix/master_fader.h"
#include "mix/mix_state.h"
#include <math.h>
#include <stdio.h>

static const uint16_t FADER_P[] = {65535, 57140, 44380, 32007, 23612, 18160, 12956, 8828, 5433, 2543};
static const float FADER_DB[] = {12.0f, 6.0f, 0.0f, -6.0f, -12.0f, -20.0f, -30.0f, -40.0f, -50.0f, -60.0f};
#define MARKS (sizeof(FADER_P) / sizeof(FADER_P[0]))

static volatile uint16_t s_p = MASTER_FADER_0DB_P;

float master_fader_db (uint16_t p)
{
    if (p == 0U) return -INFINITY;
    if (p < FADER_P[MARKS - 1]) return -60.0f - 40.0f * (float)(FADER_P[MARKS - 1] - p) / (float)FADER_P[MARKS - 1];
    for (uint8_t i = 1; i < MARKS; i++)
    {
        if (p >= FADER_P[i])
        {
            const float t = (float)(p - FADER_P[i]) / (float)(FADER_P[i - 1] - FADER_P[i]);
            return FADER_DB[i] + t * (FADER_DB[i - 1] - FADER_DB[i]);
        }
    }
    return FADER_DB[0];
}

uint16_t master_fader_p (float db)
{
    if (!(db > -100.0f)) return 0U;
    if (db >= FADER_DB[0]) return FADER_P[0];
    if (db < FADER_DB[MARKS - 1]) // below -60 dB: the straight part down to -100 dB at P 0
    {
        const float p = (float)FADER_P[MARKS - 1] * (1.0f - (FADER_DB[MARKS - 1] - db) / 40.0f);
        return (uint16_t)(p < 1.0f ? 1.0f : p + 0.5f);
    }
    for (uint8_t i = 1; i < MARKS; i++)
    {
        if (db >= FADER_DB[i])
        {
            const float t = (db - FADER_DB[i]) / (FADER_DB[i - 1] - FADER_DB[i]);
            return (uint16_t)((float)FADER_P[i] + t * (float)(FADER_P[i - 1] - FADER_P[i]) + 0.5f);
        }
    }
    return FADER_P[0];
}

uint16_t master_fader_get (void)
{
    return s_p;
}

void master_fader_set (uint16_t p)
{
    if (s_p == p) return;
    s_p = p;
    mix_state_changed(); // saved with the mix: autosave notices
}

void master_fader_step (int32_t clicks, bool fine)
{
    if (clicks == 0) return;
    const float step = fine ? MASTER_FADER_FINE_DB : MASTER_FADER_STEP_DB;
    const uint16_t p = s_p;
    float db = master_fader_db(p);
    if (isinf(db))
    {
        if (clicks < 0) return;                         // already fully down
        db = FADER_DB[MARKS - 1] - step;               // up from fully down: the first click lands on -60 dB
    }
    db = roundf(db / step) * step + (float)clicks * step; // onto the step's grid, then the clicks
    if (db < FADER_DB[MARKS - 1] - 0.001f) { master_fader_set(0U); return; } // below -60 dB: fully down
    if (db > FADER_DB[0]) db = FADER_DB[0];
    master_fader_set(master_fader_p(db));
}

void master_fader_text (uint16_t p, char *out, size_t size)
{
    const float db = master_fader_db(p);
    if (isinf(db)) { snprintf(out, size, "-inf"); return; }
    long tenths = lroundf(db * 10.0f);
    const char *sign = tenths > 0 ? "+" : (tenths < 0 ? "-" : "");
    if (tenths < 0) tenths = -tenths;
    snprintf(out, size, "%s%ld.%ld dB", sign, tenths / 10L, tenths % 10L);
}
