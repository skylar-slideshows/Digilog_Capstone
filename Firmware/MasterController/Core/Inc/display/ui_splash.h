/**
  **********************************************************************************
  * START-UP SCREEN - DIGILOG CONSOLE (Master controller)
  **********************************************************************************
  * @file display/ui_splash.h
  * @brief The DIGILOG logo on black with the firmware version in the bottom-right corner, as the buckets
  *        show at start-up. It fades in (SPLASH_FADE_IN_MS), stays while the master first looks for the
  *        buckets - until each has answered or been given up (BUCKET_GIVE_UP_MS) - and at least
  *        SPLASH_MIN_MS from when it started, at most SPLASH_MAX_MS, then fades out (SPLASH_FADE_OUT_MS)
  *        and the mixes screen is there. The screen knob and buttons do nothing meanwhile.
  **********************************************************************************
*/

#ifndef UI_SPLASH_H
#define UI_SPLASH_H

#include <stdbool.h>

/** Puts it over everything on the active screen: call right after ui_mixes_create() */
void ui_splash_create (void);

/** Call every pass of the display loop instead of ui_mixes_update() while it returns true (fading, showing);
 *  false once it has gone */
bool ui_splash_update (void);

#endif /* UI_SPLASH_H */
