/**
  **********************************************************************************
  * ALERTS - DIGILOG CONSOLE (Master controller)
  **********************************************************************************
  * @file FreeRTOS_apps/alerts.c
  * @brief See alerts.h. A small ring of texts behind a critical section.
  **********************************************************************************
*/

#include "FreeRTOS_apps/alerts.h"
#include "FreeRTOS.h"
#include "task.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static char s_text[ALERTS_MAX][ALERT_TEXT_MAX + 1];
static uint8_t s_first, s_count; // oldest waiting, how many

void alert_post (const char *fmt, ...)
{
    char t[ALERT_TEXT_MAX + 1];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(t, sizeof(t), fmt, ap);
    va_end(ap);
    printf("\r\nALERT: %s (any button under the screen to acknowledge)\n", t);

    taskENTER_CRITICAL();
    const uint8_t slot = (s_count < ALERTS_MAX) ? (uint8_t)((s_first + s_count) % ALERTS_MAX)
                                                : (uint8_t)((s_first + ALERTS_MAX - 1U) % ALERTS_MAX); // full: replaces the newest
    memcpy(s_text[slot], t, sizeof(t));
    if (s_count < ALERTS_MAX) s_count++;
    taskEXIT_CRITICAL();
}

bool alert_peek (char *out, size_t size, uint8_t *count)
{
    bool any;
    taskENTER_CRITICAL();
    any = s_count > 0U;
    if (count != NULL) *count = s_count;
    if (any && out != NULL && size > 0U)
    {
        strncpy(out, s_text[s_first], size - 1U);
        out[size - 1U] = '\0';
    }
    taskEXIT_CRITICAL();
    return any;
}

void alert_ack (void)
{
    taskENTER_CRITICAL();
    if (s_count > 0U)
    {
        s_first = (uint8_t)((s_first + 1U) % ALERTS_MAX);
        s_count--;
    }
    taskEXIT_CRITICAL();
}
