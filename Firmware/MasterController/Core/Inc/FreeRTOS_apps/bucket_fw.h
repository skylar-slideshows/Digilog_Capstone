/**
  **********************************************************************************
  * BUCKET FIRMWARE - DIGILOG CONSOLE (Master controller)
  **********************************************************************************
  * @file FreeRTOS_apps/bucket_fw.h
  * @brief New bucket firmware: received from the remote app over USB onto the SD card, and sent to the
  *        buckets over the bucket link, one bucket at a time (the bucket's side: its fw_update.h).
  *
  * From the app (remote_cmd_handler.c hands every "fw ..." command to bucket_fw_command, in its relay
  * task; the replies go back as "$fw ...^"):
  *   fw open <size> <crc32>   start receiving into BUCKET.TMP              -> "$fw ok 0^"
  *   fw d <offset> <base64>   the next part (up to 512 bytes)               -> "$fw ack <next offset>^"
  *   fw close                 all sent: checked (size, CRC-32, a bucket image's marker), then kept as BUCKET.BIN
  *                                                                         -> "$fw done <version>|<date>|<time>^"
  *   fw abort                 drop it                                      -> "$fw ok 0^"
  *   fw info                  what's on the card  -> "$fw have <version>|<date>|<time>|<size>^" or "$fw none^"
  *   Anything wrong: "$fw err <why>^". A part at the wrong offset just gets the right one back in its "ack".
  *
  * To the buckets (started from the mixes screen, ui_mixes.c): for each bucket in turn "%fwb%", the image
  * in binary frames (9 windows in 10; the tenth is an ordinary one, so acknowledgements, flags and the
  * master fader keep flowing), "%fwe%", then it restarts into the new firmware and says hello with the
  * new build stamp. The image comes off the card through a 512-byte ring, refilled by the display task.
  *
  * RAM: one FatFs file object (shared by both directions, never used by both at once) and the ring:
  * about 1.2 KB in all.
  **********************************************************************************
*/

#ifndef BUCKET_FW_H
#define BUCKET_FW_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define BUCKET_FW_FILE "BUCKET.BIN"
#define BUCKET_FW_TEMP "BUCKET.TMP"

typedef struct
{
    bool ok;
    const char *why;  //!< when not ok
    uint32_t size, crc;
    uint32_t stamp;   //!< build date and time, sortable (as the buckets' hellos)
    char version[12], date[12], time[12];
} bucket_fw_info_t;

/** A command from the app ("fw ..." without the %...%): may decode its base64 in place. Relay task. */
void bucket_fw_command (char *frame);

/** Reads BUCKET.BIN: size, CRC-32, and the version and build time inside it. Display task. */
bool bucket_fw_check (bucket_fw_info_t *out);

/** Counts the files received from the app (the mixes screen says so when it changes); out: the last one */
uint32_t bucket_fw_received (bucket_fw_info_t *out);

/** Updates the buckets in mask (bit 0 = bucket 1), in order, from BUCKET.BIN. Display task. */
bool bucket_fw_start (uint8_t mask);

/** Abandons the update: the bucket being updated keeps its old firmware */
void bucket_fw_cancel (void);

/** The display task, every pass: refills the ring, timeouts, on to the next bucket */
void bucket_fw_service (void);

typedef enum
{
    BUCKET_FW_IDLE = 0,
    BUCKET_FW_BEGIN,   //!< asking it to start
    BUCKET_FW_ERASE,   //!< it's erasing its other flash bank
    BUCKET_FW_SEND,    //!< the image going over
    BUCKET_FW_END,     //!< it's checking what it got
    BUCKET_FW_RESTART, //!< it's restarting into the new firmware
} bucket_fw_phase_t;

typedef struct
{
    bucket_fw_phase_t phase;
    int8_t bucket;              //!< 0-3, the one being updated (-1: none)
    uint32_t sent, size;        //!< how much of the image it has
    uint8_t todo, ok, failed;   //!< bucket masks: still to do, updated, failed
    char why[4][12];            //!< why each failed
    bool finished;              //!< a run has ended since bucket_fw_start
} bucket_fw_progress_t;

void bucket_fw_progress (bucket_fw_progress_t *out);
bool bucket_fw_busy (void);

/* The bucket link's task */
/** Fills or adds to a bucket's window. True: tx is a whole binary frame, to send as it is. */
bool bucket_fw_window (uint8_t bucket, uint8_t *tx, uint16_t *n, uint16_t room);
/** A bucket's "fw ..." status packet (body without "$0:" and "#xx^") */
void bucket_fw_reply (uint8_t bucket, const char *body, const char *end);
/** A bucket said hello with this build stamp (0: an older one that doesn't say) */
void bucket_fw_hello (uint8_t bucket, uint32_t stamp);
/** It's being updated or restarting into new firmware: going quiet isn't a fault */
bool bucket_fw_expected_quiet (uint8_t bucket);

/** Shared with the bucket's firmware (fw_update.c) */
uint32_t bucket_fw_crc32 (uint32_t crc, const uint8_t *p, size_t n);
uint16_t bucket_fw_crc16 (const uint8_t *p, size_t n);
uint32_t bucket_fw_stamp_of (const char *date, const char *time);

#endif /* BUCKET_FW_H */
