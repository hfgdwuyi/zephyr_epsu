/*!
 * @file indicator.c
 * @brief Status indicator (DAC1_OUT2 / PA5) - implementation (see indicator.h)
 */
/*----------------------------------------------------------------------------*/

/* Zephyr */
#include <zephyr/kernel.h>

/* BSP */
#include "bsp_aout.h"

/* Application */
#include "indicator.h"

/* Breathing waveform parameters */
typedef enum {
	INDICATOR_ON_MV     = 1500,   /* on level / breathing peak (mV) */
	INDICATOR_PERIOD_MS = 4000,   /* breathing period */
	INDICATOR_HALF_MS   = 2000,   /* half period: fade in / out, 2 s each */
	INDICATOR_BLINK05_MS = 2000,  /* 0.5 Hz -> 1 s on / 1 s off         */
	INDICATOR_BLINK2_MS = 500,    /* 2.0 Hz -> 250 ms on / 250 ms off */
	INDICATOR_BLINK5_MS = 200,    /* 5.0 Hz -> 100 ms on / 100 ms off */
} indicatorWaveParam_t;

static indicatorMode_t indicator_mode = INDICATOR_BREATH;   /* boot default: breathing */
static bool           indicator_breath_fast;              /* on/off key held */

void indicatorSetMode(indicatorMode_t mode)
{
	indicator_mode = mode;

	/* Apply immediately so no stale value is left before the next update */
	if (mode == INDICATOR_ON) {
		bspAoutWrite(AOUT_PWR_ON_OFF, (int16_t)INDICATOR_ON_MV);
	} else if (mode == INDICATOR_OFF) {
		bspAoutWrite(AOUT_PWR_ON_OFF, 0);
	}
}

indicatorMode_t indicatorGetMode(void)
{
	return indicator_mode;
}

const char *indicatorGetModeName(void)
{
	switch (indicator_mode) {
	case INDICATOR_OFF:        return "OFF";
	case INDICATOR_BREATH:     return "BREATH_4s";
	case INDICATOR_ON:         return "ON";
	case INDICATOR_MANUAL:     return "MANUAL";
	case INDICATOR_BLINK_0HZ5: return "BLINK_0.5Hz";
	case INDICATOR_BLINK_2HZ:  return "BLINK_2Hz";
	case INDICATOR_BLINK_5HZ:  return "BLINK_5Hz";
	default:                   return "?";
	}
}

void indicatorSetBreathFast(bool fast)
{
	indicator_breath_fast = fast;
}

/* Declared before use: every indication (including the "blink" modes) is now
 * driven by the triangle waveform. */
static void indicatorBreath(uint32_t period_ms);

/* The 0.5 / 2 / 5 Hz indications keep their periods but use the triangle
 * waveform, so the panel LED fades up/down instead of switching on/off. */
static void indicatorBlink(uint32_t period_ms)
{
	indicatorBreath(period_ms);
}

static void indicatorBreath(uint32_t period_ms)
{
	const uint32_t half = period_ms / 2U;
	const uint32_t phase = k_uptime_get_32() % period_ms;
	int32_t mv;

	if (phase < half) {
		mv = ((int32_t)INDICATOR_ON_MV * (int32_t)phase) / (int32_t)half;
	} else {
		mv = ((int32_t)INDICATOR_ON_MV * (int32_t)(period_ms - phase)) / (int32_t)half;
	}

	bspAoutWrite(AOUT_PWR_ON_OFF, (int16_t)mv);
}

void indicatorUpdate(void)
{
	if (indicator_mode == INDICATOR_MANUAL) {
		return;   /* driven by bspAoutWrite() directly */
	}

	/* While the on/off key is held: 2 Hz square wave (key feedback) */
	if (indicator_breath_fast) {
		indicatorBlink((uint32_t)INDICATOR_BLINK2_MS);
		return;
	}

	switch (indicator_mode) {
	case INDICATOR_OFF:
		bspAoutWrite(AOUT_PWR_ON_OFF, 0);
		return;

	case INDICATOR_ON:
		bspAoutWrite(AOUT_PWR_ON_OFF, (int16_t)INDICATOR_ON_MV);
		return;

	case INDICATOR_BLINK_0HZ5:
		indicatorBlink((uint32_t)INDICATOR_BLINK05_MS);
		return;

	case INDICATOR_BLINK_2HZ:
		indicatorBlink((uint32_t)INDICATOR_BLINK2_MS);
		return;

	case INDICATOR_BLINK_5HZ:
		indicatorBlink((uint32_t)INDICATOR_BLINK5_MS);
		return;

	case INDICATOR_BREATH:
	default:
		indicatorBreath((uint32_t)INDICATOR_PERIOD_MS);
		return;
	}
}
