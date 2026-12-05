/**
  **********************************************************************************
  * FADER PIN IDENTIFICATION - DIGILOG CONSOLE (Bucket controller)
  **********************************************************************************
  * @file fader_pin_test.c
  * @brief See fader_pin_test.h. Only built in when CONFIG.h FADER_PIN_TEST is 1.
  **********************************************************************************
*/

#include "hardware_drivers/fader_pin_test.h"
#include "CONFIG.h"

#if FADER_PIN_TEST
#include "main.h"
#include "stm32g4xx_hal.h"
#include "cmsis_os.h"
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

extern TIM_HandleTypeDef FADER0_A_TIM, FADER0_B_TIM, FADER1_A_TIM, FADER1_B_TIM;
extern TIM_HandleTypeDef FADER2_A_TIM, FADER2_B_TIM, FADER3_A_TIM, FADER3_B_TIM;

#define PWM_TICK_HZ 1000000U // timer counts at 1 MHz...
#define PWM_PERIOD  1000U    // ...so 1 kHz
#define PWM_ON      (PWM_PERIOD / 2U) // 50 %
#define STEP_MS     50U      // A pins change every step, B pins every 10, touch pins every 40

typedef struct
{
    TIM_HandleTypeDef *tim;
    uint32_t chan;
    GPIO_TypeDef *port;
    uint16_t pin;
} motor_pin_t;

typedef struct
{
    GPIO_TypeDef *port;
    uint16_t pin;
} plain_pin_t;

static const motor_pin_t A_PINS[4] = {
    {&FADER0_A_TIM, FADER0_A_CHAN, F0_MA_GPIO_Port, F0_MA_Pin},
    {&FADER1_A_TIM, FADER1_A_CHAN, F1_MA_GPIO_Port, F1_MA_Pin},
    {&FADER2_A_TIM, FADER2_A_CHAN, F2_MA_GPIO_Port, F2_MA_Pin},
    {&FADER3_A_TIM, FADER3_A_CHAN, F3_MA_GPIO_Port, F3_MA_Pin},
};
static const motor_pin_t B_PINS[4] = {
    {&FADER0_B_TIM, FADER0_B_CHAN, F0_MB_GPIO_Port, F0_MB_Pin},
    {&FADER1_B_TIM, FADER1_B_CHAN, F1_MB_GPIO_Port, F1_MB_Pin},
    {&FADER2_B_TIM, FADER2_B_CHAN, F2_MB_GPIO_Port, F2_MB_Pin},
    {&FADER3_B_TIM, FADER3_B_CHAN, F3_MB_GPIO_Port, F3_MB_Pin},
};
static const plain_pin_t POS_PINS[4] = {
    {F0_ADC_GPIO_Port, F0_ADC_Pin}, {F1_ADC_GPIO_Port, F1_ADC_Pin}, {F2_ADC_GPIO_Port, F2_ADC_Pin}, {F3_ADC_GPIO_Port, F3_ADC_Pin},
};
static const plain_pin_t TOUCH_PINS[4] = {
    {F0_TOUCH_GPIO_Port, F0_TOUCH_Pin}, {F1_TOUCH_GPIO_Port, F1_TOUCH_Pin}, {F2_TOUCH_GPIO_Port, F2_TOUCH_Pin}, {F3_TOUCH_GPIO_Port, F3_TOUCH_Pin},
};

/** "PA5": the port letter and pin number, for the log */
static void pin_name (GPIO_TypeDef *port, uint16_t pin, char out[6])
{
    const char letter = (char)('A' + ((uintptr_t)port - (uintptr_t)GPIOA) / ((uintptr_t)GPIOB - (uintptr_t)GPIOA));
    snprintf(out, 6, "P%c%u", letter, (unsigned)__builtin_ctz(pin));
}

static unsigned tim_number (const TIM_HandleTypeDef *t)
{
    return t->Instance == TIM2 ? 2U : t->Instance == TIM3 ? 3U : t->Instance == TIM4 ? 4U : t->Instance == TIM8 ? 8U : 0U;
}

static unsigned chan_number (uint32_t chan)
{
    return (unsigned)(chan / 4U + 1U); // TIM_CHANNEL_1 = 0x0, _2 = 0x4, _3 = 0x8, _4 = 0xC
}

/** The timer's input clock: TIM2-4 run from APB1 (twice PCLK1 when APB1 is divided), TIM8 from APB2 */
static uint32_t timer_clock (const TIM_HandleTypeDef *t)
{
    if (t->Instance == TIM8)
    {
        const uint32_t pclk2 = HAL_RCC_GetPCLK2Freq();
        return (RCC->CFGR & RCC_CFGR_PPRE2) == RCC_HCLK_DIV1 ? pclk2 : 2U * pclk2;
    }
    const uint32_t pclk1 = HAL_RCC_GetPCLK1Freq();
    return (RCC->CFGR & RCC_CFGR_PPRE1) == RCC_HCLK_DIV1 ? pclk1 : 2U * pclk1;
}

/** A motor timer to 1 kHz (once per timer, however many fader pins it drives) */
static void timer_to_1khz (TIM_HandleTypeDef *t)
{
    __HAL_TIM_DISABLE(t);
    t->Instance->PSC = timer_clock(t) / PWM_TICK_HZ - 1U;
    t->Instance->ARR = PWM_PERIOD - 1U;
    t->Init.Prescaler = t->Instance->PSC;
    t->Init.Period = PWM_PERIOD - 1U;
    t->Instance->EGR = TIM_EGR_UG; // load the new prescaler and period now
    __HAL_TIM_ENABLE(t);
}

static void motor_pin_setup (const motor_pin_t *m, const char *role)
{
    static TIM_HandleTypeDef *done[8];
    static uint8_t n_done;
    bool seen = false;
    for (uint8_t i = 0; i < n_done; i++) seen |= done[i] == m->tim;
    if (!seen && n_done < 8U)
    {
        timer_to_1khz(m->tim);
        done[n_done++] = m->tim;
    }
    __HAL_TIM_SET_COMPARE(m->tim, m->chan, 0U); // off until the task switches it on
    HAL_TIM_PWM_Start(m->tim, m->chan);
    char name[6];
    pin_name(m->port, m->pin, name);
    printf("    %-4s %-5s TIM%u CH%u  %s\r\n", role, name, tim_number(m->tim), chan_number(m->chan),
           role[3] == 'A' ? "1 kHz 50 %, on/off 10 times a second" : "1 kHz 50 %, on/off once a second");
}

static void plain_output (const plain_pin_t *p, GPIO_PinState level, const char *role, const char *what)
{
    GPIO_InitTypeDef g = {p->pin, GPIO_MODE_OUTPUT_PP, GPIO_NOPULL, GPIO_SPEED_FREQ_LOW, 0};
    HAL_GPIO_WritePin(p->port, p->pin, level);
    HAL_GPIO_Init(p->port, &g);
    HAL_GPIO_WritePin(p->port, p->pin, level);
    char name[6];
    pin_name(p->port, p->pin, name);
    printf("    %-6s %-5s %s\r\n", role, name, what);
}

static void pin_test_task (void *arg)
{
    (void)arg;
    TickType_t wake = xTaskGetTickCount();
    for (uint32_t step = 0;; step++)
    {
        const bool a_on = (step % 2U) == 0U;          // 50 ms on, 50 ms off
        const bool b_on = ((step / 10U) % 2U) == 0U;  // 500 ms on, 500 ms off
        const bool touch_high = ((step / 40U) % 2U) == 0U; // 2 s high, 2 s low
        for (uint8_t i = 0; i < 4U; i++)
        {
            __HAL_TIM_SET_COMPARE(A_PINS[i].tim, A_PINS[i].chan, a_on ? PWM_ON : 0U);
            __HAL_TIM_SET_COMPARE(B_PINS[i].tim, B_PINS[i].chan, b_on ? PWM_ON : 0U);
            HAL_GPIO_WritePin(TOUCH_PINS[i].port, TOUCH_PINS[i].pin, touch_high ? GPIO_PIN_SET : GPIO_PIN_RESET);
        }
        vTaskDelayUntil(&wake, pdMS_TO_TICKS(STEP_MS));
    }
}

void fader_pin_test_start (void)
{
    printf("\r\nFADER PIN TEST (CONFIG.h FADER_PIN_TEST 1): faders not used, their pins driven to find them:\r\n");
    static const char *const A_ROLE[4] = {"F0 A", "F1 A", "F2 A", "F3 A"}, *const B_ROLE[4] = {"F0 B", "F1 B", "F2 B", "F3 B"};
    static const char *const P_ROLE[4] = {"F0 POS", "F1 POS", "F2 POS", "F3 POS"}, *const T_ROLE[4] = {"F0 TCH", "F1 TCH", "F2 TCH", "F3 TCH"};
    for (uint8_t i = 0; i < 4U; i++) motor_pin_setup(&A_PINS[i], A_ROLE[i]);
    for (uint8_t i = 0; i < 4U; i++) motor_pin_setup(&B_PINS[i], B_ROLE[i]);
    for (uint8_t i = 0; i < 4U; i++) plain_output(&POS_PINS[i], GPIO_PIN_SET, P_ROLE[i], "always high (3.3 V)");
    for (uint8_t i = 0; i < 4U; i++) plain_output(&TOUCH_PINS[i], GPIO_PIN_SET, T_ROLE[i], "2 s high, 2 s low");
    const osThreadAttr_t attr = {.name = "fader_pin_test", .stack_size = 128 * 4, .priority = (osPriority_t)osPriorityBelowNormal};
    (void)osThreadNew(pin_test_task, NULL, &attr);
}
#endif
