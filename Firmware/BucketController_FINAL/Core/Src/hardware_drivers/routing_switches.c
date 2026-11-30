/**
  **********************************************************************************
  * ROUTING BOARD SWITCHES (74HC595 CHAIN) - DIGILOG CONSOLE (Bucket)
  **********************************************************************************
  * @file hardware_drivers/routing_switches.c
  * @brief See routing_switches.h. Uses shift_bit() and latch_out(false) from
  *        74hc595.c on the SHIFTREG pins, which shiftreg_init() in main.c sets up.
  **********************************************************************************
*/

#include "hardware_drivers/routing_switches.h"
#include "hardware_drivers/74hc595.h"
#include "CONFIG.h"
#include "main.h"
#include "FreeRTOS.h"
#include "semphr.h"
#include "console_state_bucket.h"
#include "control_integration/control_interface.h"
#include <stdbool.h>
#include <stdio.h>

// The two latch pins (main.h has the CubeMX labels; these are the fallbacks for an older .ioc)
#ifndef SHIFTREG_LAT_B1_Pin
#define SHIFTREG_LAT_B1_Pin       GPIO_PIN_0 // PA0: bucket 1's latch
#define SHIFTREG_LAT_B1_GPIO_Port GPIOA
#endif

#define CHAIN_BYTES (2 * CHANNELS) // 8 registers

// SR_OE_EXT on the routing board: PF9, labelled SHIFTREG_OE in CubeMX (main.h). The fallback is only
// for a main.h generated before the label existed.
#ifndef SHIFTREG_OE_Pin
#define SHIFTREG_OE_Pin       GPIO_PIN_9
#define SHIFTREG_OE_GPIO_Port GPIOF
#endif

/** Turns on the clock of whichever port the OE pin is on, so moving the pin in CubeMX needs no change here */
static void enable_port_clock (GPIO_TypeDef *port)
{
    if (port == GPIOA) __HAL_RCC_GPIOA_CLK_ENABLE();
    else if (port == GPIOB) __HAL_RCC_GPIOB_CLK_ENABLE();
    else if (port == GPIOC) __HAL_RCC_GPIOC_CLK_ENABLE();
    else if (port == GPIOD) __HAL_RCC_GPIOD_CLK_ENABLE();
    else if (port == GPIOE) __HAL_RCC_GPIOE_CLK_ENABLE();
    else if (port == GPIOF) __HAL_RCC_GPIOF_CLK_ENABLE();
    else if (port == GPIOG) __HAL_RCC_GPIOG_CLK_ENABLE();
}

static uint8_t s_image[CHAIN_BYTES];   // [2*ch] = first register, [2*ch+1] = second; bit 0 = QA
static volatile int8_t s_wiring = -1;   // as console_state_wiring(): -1 not set up yet, 1 bucket 1's, 0 the others' 
static StaticSemaphore_t s_lock_buffer;
static SemaphoreHandle_t s_lock;

/* 1: channel 1's registers are at the far end of the chain, as traced on the PCB (routing_switches.h),
   so channel 1 is sent first. 0: the original order, which put channel 1's bits on channel 4 and
   channel 4's on channel 1 (channel 4's mute muted channel 1). */
#define RS_CHANNEL_1_AT_FAR_END 1

/** Sends the image and latches it. The first bit sent ends up furthest down the chain. Within a
 *  channel the second register goes before the first, each from QH down to QA. */
static void send_chain (void)
{
    for (uint8_t i = 0; i < CHANNELS; i++)
    {
        const uint8_t channel = RS_CHANNEL_1_AT_FAR_END ? i : (uint8_t)(CHANNELS - 1U - i);
        const uint8_t registers[2] = {s_image[2 * channel + 1], s_image[2 * channel]}; // second, then first
        for (uint8_t r = 0; r < 2; r++)
        {
            for (int8_t bit = 7; bit >= 0; bit--)
            {
                shift_bit((registers[r] >> bit) & 1U);
            }
        }
    }
    latch_out(false);
}

void routing_switches_init (void)
{
    if (s_lock == NULL)
    {
        s_lock = xSemaphoreCreateMutexStatic(&s_lock_buffer);
    }

    // Outputs off (OE high) while a safe state goes in. Set up here as well as by CubeMX, so it works
    // either way. Set PF9's initial output level to High in CubeMX so they're also off from power-up until now.
    enable_port_clock(SHIFTREG_OE_GPIO_Port);
    HAL_GPIO_WritePin(SHIFTREG_OE_GPIO_Port, SHIFTREG_OE_Pin, GPIO_PIN_SET);
    GPIO_InitTypeDef oe = {0};
    oe.Pin = SHIFTREG_OE_Pin;
    oe.Mode = GPIO_MODE_OUTPUT_PP;
    oe.Pull = GPIO_NOPULL;
    oe.Speed = GPIO_SPEED_FREQ_LOW;
    HAL_GPIO_Init(SHIFTREG_OE_GPIO_Port, &oe);

    for (uint8_t i = 0; i < CHAIN_BYTES; i++) s_image[i] = 0;
    // The outputs stay off until this bucket knows which latch it has (routing_switches_wiring)
}

/** A pin as a plain input (high impedance), or as a push-pull output starting low */
static void pin_mode (GPIO_TypeDef *port, uint16_t pin, bool output)
{
    enable_port_clock(port);
    if (output) HAL_GPIO_WritePin(port, pin, GPIO_PIN_RESET);
    GPIO_InitTypeDef g = {0};
    g.Pin = pin;
    g.Mode = output ? GPIO_MODE_OUTPUT_PP : GPIO_MODE_INPUT;
    g.Pull = GPIO_NOPULL;
    g.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
    HAL_GPIO_Init(port, &g);
}

void routing_switches_wiring (void)
{
    const int8_t wiring = console_state_wiring();
    if (wiring < 0 || wiring == s_wiring || s_lock == NULL) return;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (wiring != s_wiring) // another task may have just done it
    {
        if (wiring == 1)
        {
            // bucket 1: latch on PA0; PC5 is fader 1's touch sensor, so it lets go
            pin_mode(SHIFTREG_LAT_GPIO_Port, SHIFTREG_LAT_Pin, false);
            pin_mode(SHIFTREG_LAT_B1_GPIO_Port, SHIFTREG_LAT_B1_Pin, true);
            shiftreg_set_latch(SHIFTREG_LAT_B1_GPIO_Port, SHIFTREG_LAT_B1_Pin);
        }
        else
        {
            // buckets 2-4: latch on PC5; PA0 lets go
            pin_mode(SHIFTREG_LAT_B1_GPIO_Port, SHIFTREG_LAT_B1_Pin, false);
            pin_mode(SHIFTREG_LAT_GPIO_Port, SHIFTREG_LAT_Pin, true);
            shiftreg_set_latch(SHIFTREG_LAT_GPIO_Port, SHIFTREG_LAT_Pin);
        }
        fader_control_f1_touch_pc5(wiring == 1); // fader 1's touch moves with it
        s_wiring = wiring;
        send_chain();                                                              // the switches as they are now
        HAL_GPIO_WritePin(SHIFTREG_OE_GPIO_Port, SHIFTREG_OE_Pin, GPIO_PIN_RESET); // outputs on
#if DEVELOPER_MODE
        printf("\r\nRouting board: latch on %s\n", wiring == 1 ? "PA0 (bucket 1 wiring; PC5 is fader 1 touch)" : "PC5");
#endif
    }
    xSemaphoreGive(s_lock);
}

void routing_switches_set (uint8_t channel, uint16_t bits)
{
    if (channel >= CHANNELS || s_lock == NULL) return;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    const uint8_t first = (uint8_t)(bits & 0xFFU), second = (uint8_t)(bits >> 8);
    if (s_image[2 * channel] != first || s_image[2 * channel + 1] != second)
    {
        s_image[2 * channel] = first;
        s_image[2 * channel + 1] = second;
        if (s_wiring >= 0) send_chain(); // (before the latch is set up, routing_switches_wiring sends it all)
    }
    xSemaphoreGive(s_lock);
}

uint16_t routing_switches_get (uint8_t channel)
{
    if (channel >= CHANNELS) return 0;
    return (uint16_t)(s_image[2 * channel] | (s_image[2 * channel + 1] << 8));
}
