/**
  **********************************************************************************
  * FADER PIN IDENTIFICATION - DIGILOG CONSOLE (Bucket controller)
  **********************************************************************************
  * @file fader_pin_test.h
  * @brief CONFIG.h FADER_PIN_TEST 1: with no faders connected, every fader pin gets its own signal so it can be
  *        found and labelled with a scope or a meter. The pins are the project's own (CubeMX labels F0-F3_MA,
  *        _MB, _ADC, _TOUCH in main.h; the motor timers and channels FADERn_A/B_TIM/CHAN in CONFIG.h):
  *          motor A pins  1 kHz PWM, 50 %, switched on and off 10 times a second (50 ms on, 50 ms off)
  *          motor B pins  1 kHz PWM, 50 %, switched on and off once a second (500 ms on, 500 ms off)
  *          position pins plain outputs, always high (3.3 V): the ADCs aren't used
  *          touch pins    plain outputs, 2 s high, 2 s low
  *        The fader driver's motor control and position/touch reading are bypassed (fader_driver.c), and the
  *        fader poller task isn't started (main.c). The start-up log lists every pin and its signal.
  **********************************************************************************
*/
#ifndef FADER_PIN_TEST_H
#define FADER_PIN_TEST_H

/** Called once from main() instead of the fader poller (FADER_PIN_TEST 1), after init_faders() */
void fader_pin_test_start (void);

#endif /* FADER_PIN_TEST_H */
