/**
  **********************************************************************************
  * FIRMWARE UPDATE OVER THE MASTER LINK - DIGILOG CONSOLE (Bucket controller)
  **********************************************************************************
  * @file fw_update.c
  * @brief See fw_update.h. Everything runs in the master link's task (commands, frames, fw_update_poll),
  *        except fw_update_boot_select(), which runs before anything else in main(), and fw_update_nmi().
  *        RAM: about 140 bytes. The flash, watchdog and clock are reached only through the port_* functions
  *        at the top (a PC test replaces them with a simulated flash).
  **********************************************************************************
*/

#include "fw_update.h"
#include "CONFIG.h"
#include <stdio.h>
#include <string.h>

#define FLASH_START   0x08000000UL
#define SPARE_ADDR    (FLASH_START + FW_BANK_BYTES) // the bank that isn't running, whichever it is physically
#define LAST_PAGE     (FW_BANK_BYTES / FW_PAGE_BYTES - 1UL)
#define REC_BASE      (FW_BANK_BYTES - FW_PAGE_BYTES) // the records, in a bank's last page (offsets from its start)
#define REC_INSTALLED (REC_BASE + 0x000UL)            // 1 slot: came by an update, so it starts on trial
#define REC_TRY       (REC_BASE + 0x040UL)            // TRY_SLOTS: a start-up on trial each
#define REC_OK        (REC_BASE + 0x100UL)            // OK_SLOTS: confirmed (any one)
#define TRY_SLOTS     8U
#define OK_SLOTS      4U
#define TAG_INSTALLED 0x494E5354UL // "INST"
#define TAG_TRY       0x54525931UL // "TRY1"
#define TAG_OK        0x434F4E46UL // "CONF"
#define SWITCH_DELAY_MS 150U   // "fw D" stays in the replies this long, so the master sees it, then the restart
#define ERASE_MAX_MS    250U   // a page takes about 22 ms (40 at most)
#define IDLE_MS         10000U // an update with no traffic for this long is abandoned
#define COPY_DWORDS     8U     // copying into bank 1: doublewords per pass (well under a millisecond)
#define TRIAL_MS        60000U // a trial not confirmed after this long restarts itself (its next try, or going back)
#define RAM_START       0x20000000UL
#define RAM_END         0x20020000UL

/* The marker: the master and the app find an image's version and build time in a .bin by FW_MAGIC.
   Only this one copy of the magic may be in the image (nothing else here spells it out). */
__attribute__((aligned(4))) const fw_info_t FW_INFO = {FW_MAGIC, FIRMWARE_VERSION, __DATE__, __TIME__};

static volatile bool s_reading; // reading flash that may hold a half-written doubleword: an ECC NMI is absorbed

/*=============================== FLASH, WATCHDOG, CLOCK (the port) ================================*/
#ifdef FW_UPDATE_HOST_TEST
#include "fw_update_host.h" // the PC test: a simulated flash, watchdog and clock
#define ECC_HITS sim_ecc_hits
bool fw_update_nmi (void) { return false; }
#else
#include "stm32g4xx_hal.h"
#include "FreeRTOS.h"
#include "task.h"

extern uint32_t _sidata, _sdata, _edata; // the linker's: where this image's initialised data ends it
static volatile uint32_t s_ecc_hits;
#define ECC_HITS s_ecc_hits

static uint32_t port_now_ms (void) { return (uint32_t)xTaskGetTickCount(); } // the tick is 1 ms
static uint8_t port_running_bank (void) { return (SYSCFG->MEMRMP & SYSCFG_MEMRMP_FB_MODE) ? 2U : 1U; }
static bool port_dual_bank (void) { return (FLASH->OPTR & FLASH_OPTR_DBANK) != 0U; }
static const uint8_t *port_mem (uint32_t addr) { return (const uint8_t *)addr; }
static uint32_t port_image_bytes (void)
{
    return ((uint32_t)&_sidata - FLASH_START) + ((uint32_t)&_edata - (uint32_t)&_sdata);
}

/* Registers, not the HAL: start-up writes records before HAL_Init() */
static void port_unlock (void)
{
    if ((FLASH->CR & FLASH_CR_LOCK) != 0U)
    {
        FLASH->KEYR = 0x45670123UL;
        FLASH->KEYR = 0xCDEF89ABUL;
    }
}
static void port_lock (void) { FLASH->CR |= FLASH_CR_LOCK; }

/** Starts erasing a page of the spare bank. The bank bit is the physical bank (ST's HAL treats it so: with
 *  the banks swapped, bank 1 is the one at 0x08040000), so the spare is bank 2 unless they're swapped. */
static void port_erase_start (uint32_t page)
{
    FLASH->SR = FLASH_FLAG_SR_ERRORS | FLASH_SR_EOP; // write 1 to clear
    uint32_t cr = FLASH->CR & ~(FLASH_CR_PNB | FLASH_CR_BKER | FLASH_CR_PER | FLASH_CR_PG | FLASH_CR_MER1 | FLASH_CR_MER2);
    cr |= FLASH_CR_PER | ((page << FLASH_CR_PNB_Pos) & FLASH_CR_PNB);
    if (port_running_bank() == 1U) cr |= FLASH_CR_BKER;
    FLASH->CR = cr;
    FLASH->CR |= FLASH_CR_STRT;
}

/** 1: still erasing, 0: done, -1: the flash reported an error */
static int port_erase_poll (void)
{
    if ((FLASH->SR & FLASH_SR_BSY) != 0U) return 1;
    const uint32_t err = FLASH->SR & FLASH_FLAG_SR_ERRORS;
    FLASH->CR &= ~(FLASH_CR_PER | FLASH_CR_PNB | FLASH_CR_BKER);
    FLASH->SR = FLASH_FLAG_SR_ERRORS | FLASH_SR_EOP;
    return err != 0U ? -1 : 0;
}

/** One doubleword (the flash must be unlocked; the address 8-byte aligned and still blank) */
static bool port_program (uint32_t addr, uint64_t value)
{
    while ((FLASH->SR & FLASH_SR_BSY) != 0U) {}
    FLASH->SR = FLASH_FLAG_SR_ERRORS | FLASH_SR_EOP;
    FLASH->CR |= FLASH_CR_PG;
    *(volatile uint32_t *)addr = (uint32_t)value;
    __ISB();
    *(volatile uint32_t *)(addr + 4U) = (uint32_t)(value >> 32);
    while ((FLASH->SR & FLASH_SR_BSY) != 0U) {}
    const bool ok = (FLASH->SR & FLASH_FLAG_SR_ERRORS) == 0U;
    FLASH->SR = FLASH_FLAG_SR_ERRORS | FLASH_SR_EOP;
    FLASH->CR &= ~FLASH_CR_PG;
    return ok;
}

/** Reading back what was just written: nothing stale from the data cache */
static void port_caches_reset (void)
{
    FLASH->ACR &= ~FLASH_ACR_DCEN;
    FLASH->ACR |= FLASH_ACR_DCRST;
    FLASH->ACR &= ~FLASH_ACR_DCRST;
    FLASH->ACR |= FLASH_ACR_DCEN;
}

static void port_restart (void) { NVIC_SystemReset(); }

/** The independent watchdog, about 33 s, for an image on trial. Once started only a reset stops it. */
static void port_watchdog_start (void)
{
    DBGMCU->APB1FZR1 |= DBGMCU_APB1FZR1_DBG_IWDG_STOP; // it waits while a debugger has the core halted
    IWDG->KR = 0xCCCCU;                                // start (the LSI comes on)
    IWDG->KR = 0x5555U;                                // PR and RLR writable
    IWDG->PR = 6U;                                     // /256: 125 Hz from the 32 kHz LSI
    IWDG->RLR = 0xFFFU;                                // 4096 counts: about 33 s
    for (uint32_t i = 0; i < 2000000UL && IWDG->SR != 0U; i++) {}
    IWDG->KR = 0xAAAAU;
}
static void port_watchdog_feed (void) { IWDG->KR = 0xAAAAU; }

/** Runs from RAM: swaps which bank is at 0x08000000 and starts the image now there, as from a reset. Only
 *  called first thing in main(), before any interrupt or the SysTick is on, so none can come in between.
 *  (A watchdog started just before keeps running: it also guards the other image's own start-up code.) */
__attribute__((section(".RamFunc"), noinline, noreturn)) static void port_switch_banks_ram (void)
{
    __disable_irq();
    FLASH->ACR &= ~(FLASH_ACR_ICEN | FLASH_ACR_DCEN);
    FLASH->ACR |= FLASH_ACR_ICRST | FLASH_ACR_DCRST;
    FLASH->ACR &= ~(FLASH_ACR_ICRST | FLASH_ACR_DCRST);
    SYSCFG->MEMRMP ^= SYSCFG_MEMRMP_FB_MODE;
    __DSB();
    __ISB();
    FLASH->ACR |= FLASH_ACR_ICEN | FLASH_ACR_DCEN;
    const uint32_t *vectors = (const uint32_t *)FLASH_START;
    SCB->VTOR = FLASH_START;
    __DSB();
    __ISB();
    __set_MSP(vectors[0]);
    __enable_irq(); // as after a reset; nothing is enabled in the NVIC yet
    ((void (*)(void))vectors[1])();
    for (;;) {}
}
static void port_switch_banks (void)
{
    void (*volatile go)(void) = port_switch_banks_ram; // through a pointer: RAM is too far for a direct call
    go();
}

bool fw_update_nmi (void)
{
    if (!s_reading || (FLASH->ECCR & FLASH_ECCR_ECCD) == 0U) return false;
    FLASH->ECCR |= FLASH_ECCR_ECCD; // written 1: cleared
    s_ecc_hits++;
    return true;
}
#endif

/*=============================== CRCs, STAMPS ================================*/

uint32_t fw_crc32 (uint32_t crc, const uint8_t *p, size_t n)
{
    static const uint32_t T[16] = {
        0x00000000UL, 0x1DB71064UL, 0x3B6E20C8UL, 0x26D930ACUL, 0x76DC4190UL, 0x6B6B51F4UL, 0x4DB26158UL, 0x5005713CUL,
        0xEDB88320UL, 0xF00F9344UL, 0xD6D6A3E8UL, 0xCB61B38CUL, 0x9B64C2B0UL, 0x86D3D2D4UL, 0xA00AE278UL, 0xBDBDF21CUL,
    };
    crc = ~crc;
    while (n--)
    {
        crc ^= *p++;
        crc = (crc >> 4) ^ T[crc & 15U];
        crc = (crc >> 4) ^ T[crc & 15U];
    }
    return ~crc;
}

uint16_t fw_crc16 (const uint8_t *p, size_t n)
{
    uint16_t c = 0xFFFFU;
    while (n--)
    {
        c ^= (uint16_t)((uint16_t)*p++ << 8);
        for (uint8_t i = 0; i < 8U; i++) c = (c & 0x8000U) ? (uint16_t)((c << 1) ^ 0x1021U) : (uint16_t)(c << 1);
    }
    return c;
}

static int two (const char *s) { return (s[0] < '0' || s[0] > '9' || s[1] < '0' || s[1] > '9') ? -1 : (s[0] - '0') * 10 + (s[1] - '0'); }

uint32_t fw_stamp_of (const char *date, const char *time)
{
    static const char MONTHS[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
    int month = -1;
    for (int i = 0; i < 12; i++) if (strncmp(date, &MONTHS[3 * i], 3) == 0) month = i;
    const int day = date[4] == ' ' ? two((const char[]){'0', date[5]}) : two(&date[4]);
    const int y_hi = two(&date[7]), y_lo = two(&date[9]);
    const int hh = two(&time[0]), mm = two(&time[3]), ss = two(&time[6]);
    if (month < 0 || day < 1 || day > 31 || y_hi != 20 || y_lo < 0 || hh < 0 || hh > 23 || mm < 0 || mm > 59 || ss < 0 || ss > 59 ||
        date[3] != ' ' || date[6] != ' ' || time[2] != ':' || time[5] != ':') return 0;
    return (((((uint32_t)y_lo * 12U + (uint32_t)month) * 31U + (uint32_t)(day - 1)) * 24U + (uint32_t)hh) * 60U + (uint32_t)mm) * 60U + (uint32_t)ss + 1U;
}

/*=============================== IMAGES AND THEIR RECORDS ================================*/

/** Reading flash that may hold a half-written doubleword: watch_end says whether all of it read cleanly */
static uint32_t watch_begin (void) { s_reading = true; return ECC_HITS; }
static bool watch_end (uint32_t at) { s_reading = false; return ECC_HITS == at; }

static uint64_t read64 (uint32_t addr)
{
    uint64_t v;
    memcpy(&v, port_mem(addr), sizeof(v));
    return v;
}

/** A doubleword, and whether it read cleanly */
static bool read64_ok (uint32_t addr, uint64_t *v)
{
    const uint32_t w = watch_begin();
    *v = read64(addr);
    return watch_end(w);
}

/** An image starts with a stack pointer in RAM and a reset handler (Thumb) inside the image limit */
static bool vectors_ok (uint32_t sp, uint32_t pc)
{
    return sp >= RAM_START && sp <= RAM_END && (sp & 3U) == 0U && (pc & 1U) != 0U && pc >= FLASH_START && pc < FLASH_START + FW_IMAGE_MAX;
}

/** Finds an image's marker (4-byte aligned) in [base, base + bytes) */
static const fw_info_t *find_info (uint32_t base, uint32_t bytes)
{
    uint32_t magic[4];
    memcpy(magic, FW_INFO.magic, sizeof(magic));
    for (uint32_t off = 0; off + sizeof(fw_info_t) <= bytes; off += 4U)
    {
        const uint32_t *w = (const uint32_t *)port_mem(base + off);
        if (w[0] == magic[0] && w[1] == magic[1] && w[2] == magic[2] && w[3] == magic[3]) return (const fw_info_t *)w;
    }
    return NULL;
}

typedef struct
{
    bool valid;         //!< starts like an image, has a marker, and read cleanly
    uint32_t stamp;
    const fw_info_t *info;
    bool installed;     //!< came by an update
    bool confirmed;     //!< ...and has proven itself
    uint8_t tries;      //!< start-ups on trial so far (a slot that can't be read counts as one)
    int8_t free_try, free_ok;
} image_t;

static image_t image_at (uint32_t base)
{
    image_t im = {false, 0, NULL, false, false, 0, -1, -1};
    const uint32_t w = watch_begin();
    const uint64_t v = read64(base);
    if (vectors_ok((uint32_t)v, (uint32_t)(v >> 32)))
    {
        im.info = find_info(base, FW_IMAGE_MAX);
        if (im.info != NULL) im.stamp = fw_stamp_of(im.info->date, im.info->time);
    }
    im.valid = watch_end(w) && im.stamp != 0U; // a half-written word on the way: not usable
    if (!im.valid) return im;
    uint64_t r;
    im.installed = read64_ok(base + REC_INSTALLED, &r) && r == (((uint64_t)im.stamp << 32) | TAG_INSTALLED);
    for (uint8_t k = 0; k < TRY_SLOTS; k++)
    {
        const bool clean = read64_ok(base + REC_TRY + 8UL * k, &r);
        if (clean && r == ~0ULL) { if (im.free_try < 0) im.free_try = (int8_t)k; }
        else im.tries++;
    }
    for (uint8_t k = 0; k < OK_SLOTS; k++)
    {
        const bool clean = read64_ok(base + REC_OK + 8UL * k, &r);
        if (clean && r == (((uint64_t)im.stamp << 32) | TAG_OK)) im.confirmed = true;
        else if (clean && r == ~0ULL && im.free_ok < 0) im.free_ok = (int8_t)k;
    }
    return im;
}

static bool on_trial (const image_t *im) { return im->valid && im->installed && !im->confirmed; }
static bool may_run (const image_t *im) { return im->valid && (!on_trial(im) || im->tries < FW_MAX_TRIES); }

/** One record (its slot must be blank) */
static bool record (uint32_t addr, uint32_t stamp, uint32_t tag)
{
    port_unlock();
    const bool ok = port_program(addr, ((uint64_t)stamp << 32) | tag);
    port_lock();
    port_caches_reset();
    return ok;
}

/** This image's build stamp: its own marker (the PC test's running image is the simulated one at 0x08000000) */
uint32_t fw_update_stamp (void)
{
#ifdef FW_UPDATE_HOST_TEST
    return image_at(FLASH_START).stamp;
#else
    return fw_stamp_of(FW_INFO.date, FW_INFO.time);
#endif
}

/*=============================== START-UP ================================*/

typedef enum { BOOT_UNKNOWN = 0, BOOT_SINGLE, BOOT_BANK1, BOOT_SWITCHED } boot_t;
static boot_t s_boot;
static bool s_trial;          // this image is on trial: confirmed once the master answers it
static bool s_watchdog;       // the watchdog runs: fed every pass of the link task
static uint8_t s_try;         // which try this start-up is (on trial)
static uint32_t s_trial_from;  // when the link task first ran on trial

void fw_update_boot_select (void)
{
#ifndef FW_UPDATE_HOST_TEST
    RCC->APB2ENR |= RCC_APB2ENR_SYSCFGEN; // SYSCFG (the bank mapping): HAL_MspInit hasn't run yet
    (void)RCC->APB2ENR;
#endif
    if (!port_dual_bank()) { s_boot = BOOT_SINGLE; return; }
    if (port_running_bank() == 2U) // bank 1's image started this one just now: the choice is made
    {
        const image_t me = image_at(FLASH_START);
        s_trial = on_trial(&me);
        s_watchdog = s_trial; // bank 1 started it before starting this image
        s_try = me.tries;
        s_boot = BOOT_SWITCHED;
        return;
    }
    // physical bank 1 at 0x08000000, as after every reset: this image decides
    const image_t a = image_at(FLASH_START), b = image_at(SPARE_ADDR);
    const bool a_ok = may_run(&a), b_ok = may_run(&b);
    bool go_b = b_ok && (!a_ok || b.stamp > a.stamp);         // the newest that may run (bank 1 on a tie)
    if (!a_ok && !b_ok) go_b = b.valid && (!a.valid || b.stamp > a.stamp); // none may: still the newest that starts
    if (go_b)
    {
        if (b_ok && on_trial(&b) && b.free_try >= 0)
        {
            (void)record(SPARE_ADDR + REC_TRY + 8UL * (uint32_t)b.free_try, b.stamp, TAG_TRY); // count this try first
            port_watchdog_start(); // also guards bank 2's own start-up code
        }
        port_switch_banks(); // never returns on the chip
        return;              // (the PC test)
    }
    s_boot = BOOT_BANK1;
    if (a_ok && on_trial(&a) && a.free_try >= 0) // a trial in bank 1 (an earlier version could put one there)
    {
        (void)record(FLASH_START + REC_TRY + 8UL * (uint32_t)a.free_try, a.stamp, TAG_TRY);
        port_watchdog_start();
        s_watchdog = true;
        s_trial = true;
        s_try = (uint8_t)(a.tries + 1U);
    }
}

void fw_update_print_boot (void)
{
    printf("\r\nFirmware %s, built %s %s, running from flash bank %u (%lu of the %lu bytes an update over the link may have)\r\n",
           FW_INFO.version, FW_INFO.date, FW_INFO.time, (unsigned)port_running_bank(), (unsigned long)port_image_bytes(),
           (unsigned long)FW_IMAGE_MAX);
    if (s_boot == BOOT_SINGLE)
    {
        printf("    The flash is in single-bank mode (option DBANK off): updates over the link are off\r\n");
        return;
    }
    if (s_trial) printf("    On trial (start-up %u of %u): kept once the master answers it, else the previous firmware comes back\r\n",
                        (unsigned)s_try, (unsigned)FW_MAX_TRIES);
    const image_t other = image_at(SPARE_ADDR);
    if (other.valid)
        printf("    The other bank holds %.11s built %.11s %.8s%s\r\n", other.info->version, other.info->date, other.info->time,
               on_trial(&other) ? (may_run(&other) ? " (on trial)" : " (didn't prove itself: not started again)") : "");
    else printf("    The other bank holds no firmware\r\n");
    if (port_image_bytes() > FW_IMAGE_MAX) printf("    This image is too big for updates over the link (a Debug build? Release fits)\r\n");
}

/*=============================== UPDATES, COPIES, CLEAN-UPS ================================*/

typedef enum { JOB_NONE = 0, JOB_UPDATE, JOB_PROMOTE, JOB_CLEAN } job_t;
typedef enum { ST_IDLE = 0, ST_TRY1, ST_TRY2, ST_ERASE, ST_RECEIVE, ST_COPY, ST_DONE, ST_FAILED } state_t;

static struct
{
    job_t job;           // an update from the master, this image copying itself into bank 1, or blanking bank 2
    state_t st;
    uint32_t size, crc;
    uint32_t next;       // the next offset expected (update) or copied (copy)
    uint32_t page, pages;
    uint32_t since;      // when the current erase or the restart wait began
    uint32_t last_rx;    // when the master last sent anything for the update
    uint8_t first[8];    // the image's first doubleword: written last
    const char *why;     // ST_FAILED
    uint32_t bad_frames; // CRC-16 wrong (resent by the master)
} s;
static bool s_copy_tried, s_clean_tried; // once per start-up each

static void fail (const char *why)
{
    s.why = why;
    port_lock();
    printf("\r\nFirmware %s: failed (%s)\r\n", s.job == JOB_UPDATE ? "update" : s.job == JOB_PROMOTE ? "copy into bank 1" : "clean-up", why);
    if (s.job == JOB_UPDATE) s.st = ST_FAILED; // the master hears why, then abandons it
    else { s.st = ST_IDLE; s.job = JOB_NONE; }
}

/** A page (as mapped now) is blank; a word that can't be read counts as not blank */
static bool page_blank (uint32_t addr)
{
    const uint32_t w = watch_begin();
    bool blank = true;
    for (uint32_t i = 0; i < FW_PAGE_BYTES && blank; i += 4U) blank = *(const uint32_t *)port_mem(addr + i) == 0xFFFFFFFFUL;
    return watch_end(w) && blank;
}

/** Erasing in the spare bank: first its last page, which no image uses - erase it, write a test word, erase
 *  again and check it's gone - so the erase is proven to reach the spare bank before any other page is touched */
static void start_erase (uint32_t pages)
{
    port_unlock();
    s.pages = pages;
    s.page = 0;
    port_erase_start(LAST_PAGE);
    s.since = port_now_ms();
    s.st = ST_TRY1;
}

/** The erase in progress: true when it's finished well (false: still busy, or failed) */
static bool erase_done (void)
{
    const int r = port_erase_poll();
    if (r > 0)
    {
        if ((uint32_t)(port_now_ms() - s.since) > ERASE_MAX_MS) fail("erase");
        return false;
    }
    if (r < 0) { fail("erase"); return false; }
    return true;
}

/** Clean-up: on to the next page of bank 2 that isn't blank (false: none left) */
static bool next_dirty_page (void)
{
    while (s.page < LAST_PAGE && page_blank(SPARE_ADDR + s.page * FW_PAGE_BYTES)) s.page++;
    if (s.page >= LAST_PAGE) return false;
    port_erase_start(s.page);
    s.since = port_now_ms();
    return true;
}

/** All erased: on to what the erase was for */
static void erased (void)
{
    port_caches_reset();
    if (s.job == JOB_UPDATE) { s.next = 0; s.st = ST_RECEIVE; return; }
    if (s.job == JOB_PROMOTE)
    {
        memcpy(s.first, port_mem(FLASH_START), sizeof(s.first));
        s.next = 8U; // the first doubleword goes last
        s.st = ST_COPY;
        return;
    }
    port_lock();
    printf("\r\nFirmware: bank 2 blanked\r\n");
    s.st = ST_IDLE;
    s.job = JOB_NONE;
}

bool fw_update_begin (uint32_t size, uint32_t crc32)
{
    s.last_rx = port_now_ms();
    if (s.job == JOB_UPDATE && s.st != ST_IDLE && s.st != ST_FAILED && s.size == size && s.crc == crc32) return true; // said again
    fw_update_abort(); // whatever was in hand (a clean-up, say)
    s.job = JOB_UPDATE;
    s.size = size;
    s.crc = crc32;
    s.bad_frames = 0;
    s.last_rx = port_now_ms();
    if (!port_dual_bank()) { fail("dbank"); return false; }
    if (port_running_bank() != 1U) { fail("settle"); return false; } // still settling the last update into bank 1
    if (port_image_bytes() > FW_IMAGE_MAX) { fail("big"); return false; } // this image reaches into the last page
    if (size < 1024U || size > FW_IMAGE_MAX) { fail("size"); return false; }
    start_erase((size + FW_PAGE_BYTES - 1U) / FW_PAGE_BYTES);
    printf("\r\nFirmware update: %lu bytes coming, erasing bank 2 (%lu pages)\r\n", (unsigned long)size, (unsigned long)s.pages);
    return true;
}

/** Copying this image (running from bank 2) into bank 1, then restarting there */
static void start_copy (void)
{
    s_copy_tried = true;
    const uint32_t bytes = port_image_bytes();
    if (bytes > FW_IMAGE_MAX) return;
    s.job = JOB_PROMOTE;
    s.size = (bytes + 7U) & ~7UL;
    start_erase((s.size + FW_PAGE_BYTES - 1U) / FW_PAGE_BYTES);
    printf("\r\nFirmware: copying this firmware into bank 1, then restarting there\r\n");
}

/** Blanking bank 2 while running from bank 1 (unless it holds a newer image that may still run) */
static void start_clean (void)
{
    s_clean_tried = true;
    const image_t other = image_at(SPARE_ADDR);
    if (may_run(&other) && other.stamp > fw_update_stamp()) return; // (not expected: start-up would have run it)
    s.page = 0;
    while (s.page < LAST_PAGE + 1U && page_blank(SPARE_ADDR + s.page * FW_PAGE_BYTES)) s.page++;
    if (s.page > LAST_PAGE) return; // already blank
    s.job = JOB_CLEAN;
    start_erase(0);
}

void fw_update_poll (bool master_ok)
{
    if (s_watchdog) port_watchdog_feed();
    const uint32_t now = port_now_ms();

    // a trial proves itself: it runs and the master answers it, so the next update can reach it
    if (s_trial && master_ok)
    {
        const image_t me = image_at(FLASH_START);
        if (me.valid && me.free_ok >= 0) (void)record(FLASH_START + REC_OK + 8UL * (uint32_t)me.free_ok, me.stamp, TAG_OK);
        s_trial = false;
        printf("\r\nFirmware %s confirmed: it starts and the master answers it\r\n", FW_INFO.version);
    }

    // a trial the master hasn't answered for a minute: the next try (after FW_MAX_TRIES, the previous firmware)
    if (s_trial)
    {
        if (s_trial_from == 0U) s_trial_from = now | 1U;
        else if ((uint32_t)(now - s_trial_from) > TRIAL_MS)
        {
            printf("\r\nFirmware %s: on trial and the master hasn't answered for %u s: restarting\r\n", FW_INFO.version, (unsigned)(TRIAL_MS / 1000U));
            port_restart();
        }
    }

    // an update with nothing from the master for a while: the master may have restarted
    if (s.job == JOB_UPDATE && s.st != ST_IDLE && s.st != ST_DONE && (uint32_t)(now - s.last_rx) > IDLE_MS)
    {
        printf("\r\nFirmware update: nothing from the master for %u s\r\n", (unsigned)(IDLE_MS / 1000U));
        fw_update_abort();
    }

    switch (s.st)
    {
        case ST_TRY1:
            if (!erase_done()) return;
            port_caches_reset(); // start-up read the spare bank: nothing of it may still be cached
            if (!page_blank(SPARE_ADDR + LAST_PAGE * FW_PAGE_BYTES)) { fail("bank"); return; }
            if (!port_program(SPARE_ADDR + FW_BANK_BYTES - 8U, 0x0123456789ABCDEFULL)) { fail("bank"); return; }
            port_erase_start(LAST_PAGE);
            s.since = now;
            s.st = ST_TRY2;
            return;
        case ST_TRY2:
            if (!erase_done()) return;
            port_caches_reset();
            if (!page_blank(SPARE_ADDR + LAST_PAGE * FW_PAGE_BYTES)) { fail("bank"); return; } // didn't reach the spare
            s.st = ST_ERASE;
            if (s.job == JOB_CLEAN) { if (!next_dirty_page()) erased(); return; }
            if (s.pages == 0U) { erased(); return; }
            port_erase_start(0);
            s.since = now;
            return;
        case ST_ERASE:
            if (!erase_done()) return;
            s.page++;
            if (s.job == JOB_CLEAN) { if (!next_dirty_page()) erased(); return; }
            if (s.page < s.pages)
            {
                port_erase_start(s.page);
                s.since = now;
                return;
            }
            erased();
            return;
        case ST_COPY:
            for (uint32_t i = 0; i < COPY_DWORDS && s.next < s.size; i++, s.next += 8U)
            {
                if (!port_program(SPARE_ADDR + s.next, read64(FLASH_START + s.next))) { fail("prog"); return; }
            }
            if (s.next < s.size) return;
            port_caches_reset();
            if (fw_crc32(0, port_mem(FLASH_START + 8U), s.size - 8U) != fw_crc32(0, port_mem(SPARE_ADDR + 8U), s.size - 8U))
            {
                fail("copy");
                return;
            }
            {
                uint64_t v;
                memcpy(&v, s.first, sizeof(v));
                if (!port_program(SPARE_ADDR, v)) { fail("prog"); return; }
            }
            port_caches_reset();
            if (memcmp(port_mem(SPARE_ADDR), s.first, sizeof(s.first)) != 0) { fail("prog"); return; }
            printf("\r\nFirmware: copied into bank 1\r\n");
            s.since = now;
            s.st = ST_DONE;
            return;
        case ST_DONE:
            if ((uint32_t)(now - s.since) >= SWITCH_DELAY_MS)
            {
                printf("\r\nFirmware: restarting\r\n");
                port_lock();
                port_restart();
            }
            return;
        default:
            break;
    }

    // with nothing else going on and the master answering: settle into bank 1, or blank bank 2
    if (s.st == ST_IDLE && master_ok && !s_trial)
    {
        if (port_running_bank() == 2U) { if (!s_copy_tried) start_copy(); }
        else if (!s_clean_tried) start_clean();
    }
}

void fw_update_frame (const uint8_t f[FW_FRAME_BYTES])
{
    if (s.job != JOB_UPDATE || f[0] != FW_FRAME_MARK) return;
    s.last_rx = port_now_ms();
    if (s.st != ST_RECEIVE) return;
    if (fw_crc16(f, 62U) != (uint16_t)(f[62] | ((uint16_t)f[63] << 8))) { s.bad_frames++; return; }
    const uint32_t off = (uint32_t)f[1] | ((uint32_t)f[2] << 8) | ((uint32_t)f[3] << 16);
    const uint32_t len = f[4];
    if (off != s.next || len == 0U || len > FW_FRAME_DATA || off + len > s.size) return; // a repeat, or ahead: the master resends
    for (uint32_t i = 0; i < len; i += 8U)
    {
        uint8_t dw[8];
        memset(dw, 0xFF, sizeof(dw));
        memcpy(dw, &f[5 + i], (len - i) < 8U ? (len - i) : 8U);
        if (off + i == 0U)
        {
            memcpy(s.first, dw, sizeof(dw)); // the stack pointer and reset vector: last of all
            continue;
        }
        uint64_t v;
        memcpy(&v, dw, sizeof(v));
        if (!port_program(SPARE_ADDR + off + i, v)) { fail("prog"); return; }
    }
    s.next += len;
}

void fw_update_end (void)
{
    s.last_rx = port_now_ms();
    if (s.job != JOB_UPDATE || s.st != ST_RECEIVE || s.next != s.size) return; // not all there yet (or done): asked again
    port_caches_reset();
    uint32_t crc = fw_crc32(0, s.first, sizeof(s.first));
    crc = fw_crc32(crc, port_mem(SPARE_ADDR + 8U), s.size - 8U);
    if (crc != s.crc) { fail("crc"); return; }
    uint32_t sp, pc;
    memcpy(&sp, &s.first[0], 4);
    memcpy(&pc, &s.first[4], 4);
    const fw_info_t *info = find_info(SPARE_ADDR, s.size);
    if (!vectors_ok(sp, pc) || info == NULL) { fail("image"); return; } // not a bucket image
    const uint32_t stamp = fw_stamp_of(info->date, info->time);
    if (stamp == 0U || stamp <= fw_update_stamp()) { fail("old"); return; } // not newer: start-up would keep this one
    // "installed" first (it starts on trial), then the first doubleword: from now on it can start
    if (!port_program(SPARE_ADDR + REC_INSTALLED, ((uint64_t)stamp << 32) | TAG_INSTALLED)) { fail("prog"); return; }
    uint64_t v;
    memcpy(&v, s.first, sizeof(v));
    if (!port_program(SPARE_ADDR, v)) { fail("prog"); return; }
    port_caches_reset();
    if (memcmp(port_mem(SPARE_ADDR), s.first, sizeof(s.first)) != 0) { fail("prog"); return; }
    printf("\r\nFirmware update: %.11s (built %.11s %.8s) checked and installed (%lu frames resent); it starts on trial\r\n",
           info->version, info->date, info->time, (unsigned long)s.bad_frames);
    s.since = port_now_ms();
    s.st = ST_DONE;
}

void fw_update_abort (void)
{
    if (s.st == ST_IDLE) { s.job = JOB_NONE; return; }
    if (s.st == ST_TRY1 || s.st == ST_TRY2 || s.st == ST_ERASE)
    {
        const uint32_t t0 = port_now_ms();
        while (port_erase_poll() > 0 && (uint32_t)(port_now_ms() - t0) < ERASE_MAX_MS) {} // let the page in hand finish
    }
    port_lock();
    if (s.st != ST_FAILED && s.job == JOB_UPDATE) printf("\r\nFirmware update: abandoned (this firmware carries on)\r\n");
    if (s.job == JOB_PROMOTE) s_copy_tried = false; // try again later
    s.st = ST_IDLE;
    s.job = JOB_NONE;
}

bool fw_update_active (void)
{
    return s.job == JOB_UPDATE && s.st != ST_IDLE;
}

int fw_update_status (char *out, size_t size)
{
    switch (s.st)
    {
        case ST_TRY1:
        case ST_TRY2:
        case ST_ERASE:   return snprintf(out, size, "fw E %lu", (unsigned long)(s.pages > s.page ? s.pages - s.page : 0U));
        case ST_RECEIVE: return snprintf(out, size, "fw R %lX", (unsigned long)s.next);
        case ST_DONE:    return snprintf(out, size, "fw D");
        case ST_FAILED:  return snprintf(out, size, "fw F %s", s.why);
        default:         return snprintf(out, size, "fw I");
    }
}

#ifdef FW_UPDATE_HOST_TEST
void fw_update_host_reset (void)
{
    memset(&s, 0, sizeof(s));
    s_trial = s_watchdog = s_copy_tried = s_clean_tried = false;
    s_boot = BOOT_UNKNOWN;
    s_try = 0;
    s_trial_from = 0;
    s_reading = false;
}
bool fw_update_reading (void) { return s_reading; }
#endif
