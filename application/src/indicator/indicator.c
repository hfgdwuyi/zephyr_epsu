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
} indicatorWaveParam_t;

static indicatorMode_t indicator_mode = INDICATOR_BREATH;   /* boot default: breathing */
static bool           indicator_breath_fast;              /* on/off key held */

void indicatorSetMode(indicatorMode_t mode)
{
	indicator_mode = mode;

	/* Apply immediately so no stale value is left before the next update */
	if (mode == INDICATOR_ON) {
		/* PA5 现用于输出 AC 采样镜像，呼吸灯不再驱动该通道 */
	} else if (mode == INDICATOR_OFF) {
		/* 同上：PA5 由 ac_meter 占用 */
	}
}

indicatorMode_t indicatorGetMode(void)
{
	return indicator_mode;
}

void indicatorSetBreathFast(bool fast)
{
	indicator_breath_fast = fast;
}

/* Triangle breathing: 0 -> 1500 -> 0; phase from k_uptime_get_32() (no drift) */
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

	/* 同上：PA5 由 ac_meter 占用 */
}

void indicatorUpdate(void)
{
	if (indicator_mode == INDICATOR_MANUAL) {
		return;   /* MANUAL：由上层直接写 DAC（本工程 PA5 归 ac_meter）*/
	}

	/* While the on/off key is held: breathe at double frequency (key feedback) */
	if (indicator_breath_fast) {
		indicatorBreath((uint32_t)INDICATOR_PERIOD_MS / 2U);
		return;
	}

	switch (indicator_mode) {
	case INDICATOR_OFF:
		/* 同上：PA5 由 ac_meter 占用 */
		return;

	case INDICATOR_ON:
		/* PA5 现用于输出 AC 采样镜像，呼吸灯不再驱动该通道 */
		return;

	case INDICATOR_BREATH:
	default:
		indicatorBreath((uint32_t)INDICATOR_PERIOD_MS);
		return;
	}
}
