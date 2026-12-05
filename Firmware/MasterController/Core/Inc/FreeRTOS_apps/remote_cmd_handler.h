/**
  **********************************************************************************
  * REMOTE COMMAND HANDLER - DIGILOG CONSOLE (Master controller)
  **********************************************************************************
  * @file FreeRTOS_apps/remote_cmd_handler.h
  * @brief The remote app's protocol over the master's USB serial port: the same %...% frames
  *        and "$ack ...^" replies the buckets use on their UART. Knob (ud) and switch (sw)
  *        commands are forwarded to the bucket that owns the channel, over the master SPI.
  **********************************************************************************
*/

#ifndef REMOTE_CMD_HANDLER_H
#define REMOTE_CMD_HANDLER_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define CMD_MAX 1024 // max command length bytes

// Framing characters (the same as the bucket's)
#define CMD_OPEN  '%'
#define CMD_CLOSE '%'
#define ACK_OPEN  '$'
#define ACK_CLOSE '^'

typedef enum
{
    CMD_CHNM = 0, // channel name
    CMD_UD,       // update control ID
    CMD_SW,       // update switch / routing
    CMD_SEL,      // channel select
    CMD_SETT,     // setting changed
    CMD_MD,       // mass data command
    CMD_TIME,     // the app's clock, "time YYYY-MM-DD HH:MM:SS": sets the master's (mix titles, file dates)
    CMD_FW,       // bucket firmware from the app onto the SD card (FreeRTOS_apps/bucket_fw.h); its own replies
    CMD_NAME,     // a name typed in the app, answering "$askname": "name <token> <name>" (display/ui_mixes.c)
    CMD_COUNT,
    CMD_UNKNOWN = 0xFF
} cmd_verb_t;

typedef struct
{
    uint32_t bytes;        // every byte received from the remote app
    uint32_t frames;       // complete %...% frames with a recognised verb (each one acknowledged)
    uint32_t unknown;      // complete frames whose verb was not recognised
    uint32_t ack_dropped;  // acknowledgements abandoned because the USB transmit buffer was full
    uint32_t queue_full;   // ud/sw commands not taken (and so not acknowledged: the app resends)
    uint32_t relayed;      // ud/sw commands sent to a bucket
    uint32_t relay_failed; // ud/sw commands not sent: channel missing or out of range, or SPI error
} remote_cmd_stats_t;


/**
 ----------------------------------------------------------------------------------
  @brief PUBLIC remote_cmd_init : void -> void
  Creates the relay task. Call once before the scheduler starts, after bucket_spi_init().
  Receiving needs no setup: TinyUSB calls tud_cdc_rx_cb() when the remote app sends.
  A second call does nothing.
 ----------------------------------------------------------------------------------
*/
void remote_cmd_init (void);

/** Asks the remote app for a name: "$askname <token> <kind> <current>^", kind "new" (a new mix), "mix" or
 *  "version". It answers "%name <token> <name>%" (nothing if cancelled). */
void remote_ask_name (uint32_t token, const char *kind, const char *current);

/** The app's latest answer, once: true with its token and the name as typed */
bool remote_name_take (uint32_t *token, char *name, size_t size);

/** The remote app has the USB serial port open */
bool remote_app_connected (void);


/**
 ----------------------------------------------------------------------------------
  @brief PUBLIC remote_cmd_counts : stats -> void
  Copies the diagnostic counters, for debugging.
 ----------------------------------------------------------------------------------
*/
void remote_cmd_counts (remote_cmd_stats_t *out);

/**
 ----------------------------------------------------------------------------------
  @brief PUBLIC remote_report : text, length -> void
  A message for the app, framed as the app expects ("$ud 3 25 40000^"): queued for the USB
  task, which writes it. Dropped while the app doesn't have the port open, or if the queue
  is full. Call from one task only (the bucket link's).
 ----------------------------------------------------------------------------------
*/
void remote_report (const char *text, uint16_t len);

/**
 ----------------------------------------------------------------------------------
  @brief PUBLIC remote_cmd_usb_service : void -> void
  Writes the queued reports to the app. The USB task calls it after every tud_task_ext().
 ----------------------------------------------------------------------------------
*/
void remote_cmd_usb_service (void);

#endif // REMOTE_CMD_HANDLER_H
