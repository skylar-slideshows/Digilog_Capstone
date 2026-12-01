/**
  **********************************************************************************
  * FIRMWARE UPDATE OVER THE MASTER LINK - DIGILOG CONSOLE (Bucket controller)
  **********************************************************************************
  * @file fw_update.h
  * @brief New firmware from the master, written into flash bank 2 while the bucket keeps working, tried,
  *        and kept only once it has proven itself; otherwise the bucket goes back to what it had.
  *
  * The STM32G474's 512 KB of flash is two 256 KB banks. After any reset, physical bank 1 is at 0x08000000 and
  * its image runs first: fw_update_boot_select(), first thing in main(), decides which image runs and
  * switches the bank mapping itself (SYSCFG FB_MODE) if it's bank 2's. The chip's own BFB2 boot switch, read
  * protection, write protection and the other option bytes are never touched, so ST-Link always works.
  *
  * Steady state: the running image in bank 1, bank 2 blank (like any single-image chip, so ST-Link flashing
  * behaves normally). An update:
  *   1. goes into bank 2 (updates are refused while running from bank 2), checked by CRC-32; an "installed"
  *      record goes into bank 2's last page, then the image's first 8 bytes - only now can it start;
  *   2. the bucket restarts; bank 1's image (the old, proven one) sees a newer image on trial in bank 2,
  *      counts a try in bank 2's last page, starts the 32 s hardware watchdog, and starts it;
  *   3. the new image keeps the watchdog fed and, once the master has answered it (so it can take the next
  *      update), writes a "confirmed" record; then it copies itself into bank 1 and restarts there;
  *   4. running from bank 1 with the master answering, it blanks bank 2.
  * If the new image crashes or hangs (even before main()), the watchdog restarts the bucket; after
  * FW_MAX_TRIES unconfirmed tries bank 1's old image is kept. Power cuts at any step leave something that
  * starts: an image can't start until its first 8 bytes are written, which happens last.
  *
  * A power cut while a flash doubleword is being written can leave it with a bad ECC; reading it raises an
  * NMI. While this code reads flash that may hold such a word, fw_update_nmi() (called from NMI_Handler)
  * absorbs it and that image counts as unusable. (Elsewhere the NMI still stops the chip, as before.)
  *
  * Over the link (the master's side: bucket_link.c, bucket_fw.c):
  *   %fwb <size> <crc32>%   begin (decimal): bank 2's erase is checked, then it's erased ("fw E")
  *   binary data frames     one window each, see FW_FRAME_*: written in order ("fw R <next>")
  *   %fwe%                  that was all: checked, installed ("fw D"), and the bucket restarts into it
  *   %fwx%                  abandon it
  * With no update traffic for 10 s, an update is abandoned on its own (the master may have restarted).
  * While an update is on, every reply is a seq-0 status packet "$0:fw <state>#xx^" (fw_update_status).
  *
  * The last page of each bank (never part of an image: images are limited to FW_IMAGE_MAX) holds records,
  * each one doubleword: (build stamp << 32) | tag, so a record only counts for the image it was written for.
  **********************************************************************************
*/

#ifndef FW_UPDATE_H
#define FW_UPDATE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define FW_BANK_BYTES  (256UL * 1024UL)
#define FW_PAGE_BYTES  2048UL
#define FW_IMAGE_MAX   (FW_BANK_BYTES - FW_PAGE_BYTES) // 254 KB: a bank's last page holds the records
#define FW_MAX_TRIES   3U                               // unconfirmed start-ups before going back

/* A binary data frame is one whole window (LINK_XCHG_BYTES), from the master:
 *   [0] FW_FRAME_MARK (never the first byte of a text window: those are '%' or 0xFF padding)
 *   [1..3] offset in the image, little endian   [4] data length (1-56)   [5..60] data
 *   [61] 0   [62..63] CRC-16/CCITT (0x1021, from 0xFFFF) of bytes 0-61, little endian */
#define FW_FRAME_BYTES 64U
#define FW_FRAME_MARK  0xFEU
#define FW_FRAME_DATA  56U // a multiple of 8: every frame fills whole flash doublewords

/** The marker every image carries (the master and the app find it in a .bin by its magic) */
typedef struct
{
    char magic[16];  //!< FW_MAGIC, no terminating zero
    char version[12];
    char date[12];   //!< __DATE__, "Dec  1 2026"
    char time[12];   //!< __TIME__, "02:30:15"
} fw_info_t;
#define FW_MAGIC "DGLG-BKT-FW-INFO"

/** Call first thing in main(), before HAL_Init(): may start the other bank's image (never returns then) */
void fw_update_boot_select (void);

/** Prints where it's running from, whether it's on trial, and what the other bank holds (log UART needed) */
void fw_update_print_boot (void);

/** This image's build date and time as one sortable number (also in the hello) */
uint32_t fw_update_stamp (void);

bool fw_update_begin (uint32_t size, uint32_t crc32); // %fwb%
void fw_update_frame (const uint8_t frame[FW_FRAME_BYTES]);
void fw_update_end (void);   // %fwe%
void fw_update_abort (void); // %fwx%

/** The link task, every pass (1 ms): feeds the watchdog on a trial, steps erases and copies, confirms a trial
 *  once master_ok (the master has given this bucket its channels), then copies it into bank 1, and blanks
 *  bank 2 when running from bank 1. */
void fw_update_poll (bool master_ok);

/** An update from the master is on: replies are fw_update_status() packets */
bool fw_update_active (void);

/** "fw E 12" (pages left to erase), "fw R 1A2B8" (next offset, hex), "fw D", "fw F <why>" */
int fw_update_status (char *out, size_t size);

/** From NMI_Handler, first: true if it was a flash ECC error while this code was reading (handled: return) */
bool fw_update_nmi (void);

/** CRC-32 (the zlib/IEEE one) and CRC-16/CCITT, also used by the master */
uint32_t fw_crc32 (uint32_t crc, const uint8_t *p, size_t n);
uint16_t fw_crc16 (const uint8_t *p, size_t n);

/** "Dec  1 2026" + "02:30:15" -> seconds-ish since 2000, sortable (0 if it can't be read) */
uint32_t fw_stamp_of (const char *date, const char *time);

#ifdef FW_UPDATE_HOST_TEST
void fw_update_host_reset (void); // the PC test: a reset forgets RAM
bool fw_update_reading (void);    // the PC test: an ECC error now would be absorbed
#endif

#endif /* FW_UPDATE_H */
