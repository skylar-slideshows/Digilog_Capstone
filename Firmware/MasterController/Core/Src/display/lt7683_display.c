/**
  **********************************************************************************
  * DISPLAY - DIGILOG CONSOLE (Master controller)
  **********************************************************************************
  * @file display/lt7683_display.c
  * @brief See lt7683_display.h.
  **********************************************************************************
*/

#include "display/lt7683_display.h"
#include "display/ui_mixes.h"
#include "display/ui_splash.h"
#include "LT768_Lib.h"
#include "lvgl.h"
#include "CONFIG.h"
#include "main.h"
#include "FreeRTOS.h"
#include "task.h"
#include "cmsis_os2.h"
#include <stdio.h>

extern TIM_HandleTypeDef htim1; // channel 3 (PC2, Disp_PWM) is the backlight

#define DISP_W LCD_XSIZE_TFT // 1024 (LT768_Lib.h)
#define DISP_H LCD_YSIZE_TFT // 600

// LVGL draws DISPLAY_DRAW_LINES lines at a time (CONFIG.h) into one buffer while the other goes to the LT7683
static uint16_t draw_buf[2][DISP_W * DISPLAY_DRAW_LINES] __attribute__((aligned(4)));
static lv_display_t *s_disp;

#if DISPLAY_STATS
static struct
{
    uint32_t strips, pixels;    // sent this second
    uint32_t draw_cyc, bus_cyc; // CPU cycles inside lv_timer_handler (drawing), and sending pixels
    volatile uint32_t bus_from; // when the strip in flight started
    TickType_t since;
} st;
#endif

static uint32_t     display_stack[1024]; // 4 KB: LVGL's software renderer (the SD card is the storage task's)
static StaticTask_t display_tcb;


/*=============================== LT7683 ================================*/

/** Backlight brightness, 0-100 %. The module's backlight follows BL_CONTROL (its J27 default). */
static void backlight (uint8_t percent)
{
    const uint32_t top = __HAL_TIM_GET_AUTORELOAD(&htim1) + 1U;
    __HAL_TIM_SET_COMPARE(&htim1, TIM_CHANNEL_3, (top * percent) / 100U);
    (void)HAL_TIM_PWM_Start(&htim1, TIM_CHANNEL_3);
}

static void lt7683_start (void)
{
    Parallel_Init(); // FMC timings for the LT7683
    LT768_Init();    // reset, PLL, SDRAM, panel timing (1024 x 600, RGB565)
    Display_ON();

    // show and draw on the same 1024 x 600 image at the start of the LT7683's SDRAM
    Select_Main_Window_16bpp();
    Main_Image_Start_Address(0);
    Main_Image_Width(DISP_W);
    Main_Window_Start_XY(0, 0);
    Canvas_Image_Start_address(0);
    Canvas_image_width(DISP_W);
    Active_Window_XY(0, 0);
    Active_Window_WH(DISP_W, DISP_H);

    LT768_DrawSquare_Fill(0, 0, DISP_W - 1, DISP_H - 1, Black); // clear, before the light comes on
    backlight(100);
}


/*=============================== LVGL ================================*/

static uint32_t tick_ms (void)
{
    return (uint32_t)xTaskGetTickCount(); // the FreeRTOS tick is 1 ms
}

/* A strip goes into the LT7683's frame memory as one stream of pixels after a memory-write command. The LT7683's
   WAIT line holds the FMC while its write FIFO is full, so there's no status read per pixel (the vendor's
   MPU16_16bpp_Memory_Write read the status before every pixel, which made the bus several times slower). */
#if DISPLAY_FLUSH_DMA
#define LCD_DMA        DMA1_Channel2    // memory to memory: the strip to the LT7683's data port
#define LCD_DMAMUX     DMAMUX1_Channel1 // DMA1 channel 2's request line (none: memory to memory)
#define LCD_DMA_IRQn   DMA1_Channel2_IRQn
#define LCD_DMA_FLAGS  (DMA_IFCR_CGIF2)

static volatile uint32_t s_dma_errors;

static void dma_setup (void)
{
    __HAL_RCC_DMAMUX1_CLK_ENABLE();
    __HAL_RCC_DMA1_CLK_ENABLE();
    LCD_DMAMUX->CCR = 0;          // request 0: memory to memory
    LCD_DMA->CCR = 0;
    LCD_DMA->CPAR = LCD_BASE1;    // the destination (DIR = 1: read memory, write "peripheral"), not incremented
    HAL_NVIC_SetPriority(LCD_DMA_IRQn, 6, 0); // touches no FreeRTOS calls
    HAL_NVIC_EnableIRQ(LCD_DMA_IRQn);
}

/** The strip is out: LVGL may use that buffer again */
void DMA1_Channel2_IRQHandler (void)
{
    if ((DMA1->ISR & DMA_ISR_TEIF2) != 0U) s_dma_errors++;
#if DISPLAY_STATS
    st.bus_cyc += DWT->CYCCNT - st.bus_from;
#endif
    DMA1->IFCR = LCD_DMA_FLAGS;
    LCD_DMA->CCR &= ~DMA_CCR_EN;
    lv_display_flush_ready(s_disp);
}
#endif

/** LVGL finished a strip: write it into the LT7683's frame memory */
static void flush_cb (lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    const uint16_t x = (uint16_t)area->x1, y = (uint16_t)area->y1;
    const uint16_t w = (uint16_t)(area->x2 - area->x1 + 1);
    const uint16_t h = (uint16_t)(area->y2 - area->y1 + 1);
    const uint32_t n = (uint32_t)w * h; // at most 1024 x DISPLAY_DRAW_LINES: within one DMA transfer
    Check_Mem_WR_FIFO_Empty(); // the last strip is all in before the window moves
    Graphic_Mode();
    Active_Window_XY(x, y);
    Active_Window_WH(w, h);
    Goto_Pixel_XY(x, y);
    LCD_CmdWrite(0x04); // memory write: the pixels follow
#if DISPLAY_STATS
    st.strips++;
    st.pixels += n;
    st.bus_from = DWT->CYCCNT;
#endif
#if DISPLAY_FLUSH_DMA
    (void)disp;
    LCD_DMA->CCR = 0;
    DMA1->IFCR = LCD_DMA_FLAGS;
    LCD_DMA->CMAR = (uint32_t)px_map;
    LCD_DMA->CNDTR = n;
    LCD_DMA->CCR = DMA_CCR_MEM2MEM | DMA_CCR_DIR | DMA_CCR_MINC | DMA_CCR_PSIZE_0 | DMA_CCR_MSIZE_0 | DMA_CCR_PL_0 |
                   DMA_CCR_TCIE | DMA_CCR_TEIE | DMA_CCR_EN; // 16-bit both sides; done: DMA1_Channel2_IRQHandler
#else
    volatile uint16_t *const port = (volatile uint16_t *)LCD_BASE1;
    const uint16_t *p = (const uint16_t *)px_map;
    uint32_t left = n;
    for (; left >= 8U; left -= 8U, p += 8)
    {
        *port = p[0]; *port = p[1]; *port = p[2]; *port = p[3];
        *port = p[4]; *port = p[5]; *port = p[6]; *port = p[7];
    }
    while (left--) *port = *p++;
#if DISPLAY_STATS
    st.bus_cyc += DWT->CYCCNT - st.bus_from;
#endif
    lv_display_flush_ready(disp);
#endif
}

static void lvgl_start (void)
{
    lv_init();
    lv_tick_set_cb(tick_ms);

#if DISPLAY_FLUSH_DMA
    dma_setup();
#endif
    s_disp = lv_display_create(DISP_W, DISP_H);
    lv_display_set_color_format(s_disp, LV_COLOR_FORMAT_RGB565);
    lv_display_set_buffers(s_disp, draw_buf[0], draw_buf[1], sizeof(draw_buf[0]), LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(s_disp, flush_cb);

    ui_mixes_create(); // the mixes on the SD card (mounts it)
    ui_splash_create(); // over it: the DIGILOG logo while the master first looks for the buckets
}


/*=============================== TASK ================================*/

static void display_task (void *argument)
{
    (void)argument;

#if DISPLAY_STATS
    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk; // the cycle counter (the I2C driver may have started it already)
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
#endif
    lt7683_start();
    lvgl_start();
    printf("\r\nDisplay: LT7683 set up, LVGL running\n");

    for (;;)
    {
        if (!ui_splash_update())            // the start-up logo first (it takes the knob and buttons meanwhile)
        {
            ui_mixes_update();              // the screen knob and buttons, the card, the clock, the buckets
        }
#if DISPLAY_STATS
        const uint32_t t0 = DWT->CYCCNT;
#endif
        uint32_t wait = lv_timer_handler(); // draws whatever changed; says when it next needs to run
#if DISPLAY_STATS
        st.draw_cyc += DWT->CYCCNT - t0;
        const TickType_t now = xTaskGetTickCount();
        if ((TickType_t)(now - st.since) >= pdMS_TO_TICKS(1000))
        {
            if (st.pixels != 0U)
            {
                const uint32_t per_ms = SystemCoreClock / 1000U;
                const uint32_t mpx10 = st.bus_cyc ? (uint32_t)((uint64_t)st.pixels * SystemCoreClock / st.bus_cyc / 100000U) : 0U;
                printf("\r\nDisplay: %lu px in %lu strips; LVGL busy %lu ms, sending %lu ms (%lu.%lu Mpx/s)\r\n",
                       (unsigned long)st.pixels, (unsigned long)st.strips, (unsigned long)(st.draw_cyc / per_ms),
                       (unsigned long)(st.bus_cyc / per_ms), (unsigned long)(mpx10 / 10U), (unsigned long)(mpx10 % 10U));
            }
            st.strips = st.pixels = st.draw_cyc = st.bus_cyc = 0;
            st.since = now;
        }
#endif
        if (wait < 5U) wait = 5U;
        if (wait > 20U) wait = 20U;         // the knob and buttons are read at least this often
        vTaskDelay(pdMS_TO_TICKS(wait));
    }
}

void display_start (void)
{
    static const osThreadAttr_t attr = {
        .name = "display",
        .stack_mem = display_stack,
        .stack_size = sizeof(display_stack),
        .cb_mem = &display_tcb,
        .cb_size = sizeof(display_tcb),
        .priority = osPriorityLow, // below the knobs, LEDs, USB: it only gets the time they leave
    };
    if (osThreadNew(display_task, NULL, &attr) == NULL)
    {
        printf("\r\nDisplay task FAILED to start\n");
    }
}
