/**
  **********************************************************************************
  * CHANNEL DISPLAYS - DIGILOG CONSOLE (Bucket)
  **********************************************************************************
  * @file FreeRTOS_apps/channel_display.h
  * @brief Task that keeps each channel's screen showing that channel's state, laid out
  *        as in the index.html mockup (ui/channel_screen.h). It checks the control values
  *        about 30 times a second and redraws only the parts that changed.
  **********************************************************************************
*/

#ifndef CHANNEL_DISPLAY_H
#define CHANNEL_DISPLAY_H

/**
 * Starts the channel display task. Call in main.c USER CODE BEGIN RTOS_THREADS, after
 * displays_init() and init_control_interface() have run.
 */
#include <stdbool.h>
#include <stdint.h>

void init_channel_display (void);

/** True once every screen has drawn its first full frame (after the start-up screen) */
bool channel_display_ready (void);

/** "NO EQ / on this channel" on a channel's screen for a moment (EQ pressed on a bucket without EQ). Any task. */
void channel_display_no_eq_notice (uint8_t channel);

#endif
