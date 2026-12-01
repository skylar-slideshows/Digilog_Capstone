/**
  **********************************************************************************
  * BUCKET LINK - DIGILOG CONSOLE (Master controller)
  **********************************************************************************
  * @file FreeRTOS_apps/bucket_link.h
  * @brief The master's end of the link to every bucket controller. One task owns the master
  *        SPI and gives each bucket a window every BUCKET_POLL_MS: a full-duplex exchange of
  *        BUCKET_XCHG_BYTES, commands out and the bucket's packet back in.
  *
  * Out on MOSI (master -> bucket), framed as %...%, 0xFF after the last one:
  *   %ack <seq>%            the last report packet taken from this bucket (0: none yet)
  *   %st <flags>%           every window: bit 0 CTRL held on the master, bit 1 a channel on another
  *                          bucket is soloed (the bucket lets them lapse without the link)
  *   %base <n>%             which console channels it holds: n = 1, 5, 9, 13 ... for CS_Bucket0, 1, 2, 3 ...
  *   %sel <a:b|->%          its part of the console's selection (mix/console_sel.c)
  *   %chnm <ch> <name>%     channel names the app has set (local channel 0-3)
  *   %mf <P>%               the master fader: on change, after a hello, and every 250 ms
  *   %dump%                 report everything again (the app has just connected)
  *   %ud ...% %sw ...%      the app's commands (and linked moves, cleared solos), renumbered to the
  *                          bucket's local channel 0-3
  *
  * Back on MISO (bucket -> master): $<seq>:<report>;<report>...#<xx>^ then zeros, xx the XOR of
  * the bytes between $ and #. Every window a bucket answers with one of:
  *   $0:hi <chips>#xx^      hello: it's on but doesn't know its channels -> the master sends %base%
  *                          (and the names, and the selection) in its next window. <chips>: 8 hex
  *                          digits, which of its 32 I2C chips answered at start-up; any missing go
  *                          up as an alert on the screen (alerts.c)
  *   $0:#xx^                keep-alive: nothing to report
  *   $<1-99>:<reports>#xx^  panel changes, CONSOLE channel numbers, sent again every
  *                          window until acknowledged; repeats are dropped by seq. Every
  *                          report (ud, sw, sel) goes into the mix state (mix/mix_state.c);
  *                          "selp <ch>" (SEL pressed) and "xsolo <ch>" (SOLO double tapped) go
  *                          to mix/console_sel.c
  * A bucket that has answered is checked every BUCKET_PING_MS; not answering then, and again
  * BUCKET_PING_RETRY_MS later, puts an alert on the screen.
  * So a bucket that starts late, or restarts, is found within one window of saying hello, and
  * an unplugged one is still asked every BUCKET_RETRY_MS.
  **********************************************************************************
*/

#ifndef BUCKET_LINK_H
#define BUCKET_LINK_H

#include <stdbool.h>
#include <stdint.h>
#include "CONFIG.h" // CHANNEL_NAME_MAX

/** How a bucket is doing, for the screen */
typedef enum
{
    BUCKET_ASKING = 0, //!< since start-up nothing valid yet, still trying (yellow)
    BUCKET_CONNECTING, //!< it said hello; its channel numbers are on the way (yellow)
    BUCKET_PRESENT,    //!< answering, knows its channels (green)
    BUCKET_LOST,       //!< was answering, quiet for BUCKET_LOST_MS (yellow)
    BUCKET_GONE,       //!< nothing for BUCKET_GIVE_UP_MS: taken as unplugged for now (red), still asked
} bucket_status_t;

/** Starts the link task. Call before the scheduler starts, after bucket_spi_init(). */
void bucket_link_start (void);

/** A bucket's status (any task) */
bucket_status_t bucket_link_status (uint8_t bucket);

/** Queues a whole command, "%ud 1 25 40000%" (local channel), for a bucket's next windows. False if its
 *  queue is full. Safe from any task. */
bool bucket_link_send (uint8_t bucket, const char *frame, uint16_t len);

/** As bucket_link_send, but waits (up to timeout_ms) for room in the bucket's queue */
bool bucket_link_send_wait (uint8_t bucket, const char *frame, uint16_t len, uint32_t timeout_ms);

/** True while a bucket is there to take commands (present, connecting, or briefly quiet). Commands for
 *  one that isn't (never answered, or taken as unplugged) are skipped rather than queued. */
bool bucket_link_listening (uint8_t bucket);

/** Remembers a channel's name (console channel 0-based) and sends it to its bucket; sent again whenever
 *  that bucket says hello. */
void bucket_link_name (uint16_t channel, const char *name);

/** A channel's name as last set ("" for none) (any task) */
void bucket_link_name_get (uint16_t channel, char out[CHANNEL_NAME_MAX + 1]);

/** A bucket's firmware version and build stamp, from its hello (false: it didn't say: before v1.08, or not heard) */
bool bucket_link_firmware (uint8_t bucket, char version[12], uint32_t *stamp);

/** Bit per console channel (0-based) whose bucket says it asks its output VCAs for more gain than they give:
 *  fader, its compressor OUTPUT and the master fader together past the top (the master fader flashes red) */
uint32_t bucket_link_at_max (void);

/** Asks every bucket to report everything again (the app has connected) */
void bucket_link_dump_all (void);

/** Counts for debugging */
typedef struct
{
    uint32_t windows; //!< exchanges with this bucket
    uint32_t packets; //!< valid packets received (any kind)
    uint32_t reports; //!< new report packets taken
    uint32_t repeats; //!< report packets seen again (already taken)
    uint32_t bad;     //!< something that started like a packet but didn't check out
    uint32_t hellos;  //!< hello packets
} bucket_link_stats_t;

void bucket_link_counts (uint8_t bucket, bucket_link_stats_t *out);

#endif
