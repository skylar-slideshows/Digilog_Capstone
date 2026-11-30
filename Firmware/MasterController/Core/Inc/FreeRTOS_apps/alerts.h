/**
  **********************************************************************************
  * ALERTS - DIGILOG CONSOLE (Master controller)
  **********************************************************************************
  * @file FreeRTOS_apps/alerts.h
  * @brief Messages that stay on the master's screen until the user acknowledges them with any
  *        of the buttons under the screen (B0-B3): a bucket's I2C chips not answering at its
  *        start-up, a bucket that stopped answering. The oldest is shown first; each is also
  *        written to the log UART the moment it's posted. Any task.
  **********************************************************************************
*/

#ifndef ALERTS_H
#define ALERTS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ALERT_TEXT_MAX 200 // characters in one alert
#define ALERTS_MAX     8   // waiting at once; a ninth replaces the newest

/** Adds an alert (printf-style) */
void alert_post (const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/** The oldest alert waiting, copied to out; false if there's none. count (if given): how many are waiting. */
bool alert_peek (char *out, size_t size, uint8_t *count);

/** The oldest alert has been acknowledged: drop it */
void alert_ack (void);

#endif
