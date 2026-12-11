/*!
 * @file fan_ctrl.c
 * @brief Fan control - implementation (see fan_ctrl.h)
 */
/*----------------------------------------------------------------------------*/

/* Zephyr */
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>

/* BSP */
#include "bsp_pwm.h"
#include "bsp_dio.h"

/* Application */
#include "sensor.h"
#include "fan_ctrl.h"

/* Requirement item 13 */
#define FAN_ON_X10       400    /* any temp  >= 40.0 C -> both run  */
#define FAN_OFF_X10      350    /* both temp <= 35.0 C -> both stop */
#define FAN_DUTY_PCT      50    /* fixed duty (not RPM)            */
#define FAN_SELFTEST_MS 5000    /* both fans full speed for 5 s    */

typedef enum {
	FAN_ST_SELFTEST = 0,
	FAN_ST_IDLE,
	FAN_ST_RUN,
} fanState_t;

static fanState_t fan_state;
static int64_t    fan_state_ms;
static int16_t    fan_t1 = INT16_MIN;
static int16_t    fan_t2 = INT16_MIN;

static void fanSetAll(bool on, uint32_t duty_pct)
{
	for (uint8_t i = 0U; i < bspPwmGetCount(); i++) {
		if (on) {
			bspPwmSetDutyCycle(i, duty_pct);
			bspPwmStart(i);
		} else {
			bspPwmStop(i);
		}
	}
}

static void fanEnter(fanState_t st)
{
	fan_state    = st;
	fan_state_ms = k_uptime_get();

	switch (st) {
	case FAN_ST_SELFTEST:
		/* Full speed, ignoring the configured duty (requirement note) */
		fanSetAll(true, 100U);
		printk("FAN: self test 100%% for %u ms\n", (unsigned)FAN_SELFTEST_MS);
		break;

	case FAN_ST_RUN:
		fanSetAll(true, FAN_DUTY_PCT);
		printk("FAN: run %u%%\n", (unsigned)FAN_DUTY_PCT);
		break;

	case FAN_ST_IDLE:
	default:
		fanSetAll(false, 0U);
		printk("FAN: stop\n");
		break;
	}
}

void fanCtrlInit(void)
{
	fanEnter(FAN_ST_SELFTEST);
}

void fanCtrlUpdate(void)
{
	const int16_t t1 = sensorTempGet1();
	const int16_t t2 = sensorTempGet2();
	/* A failed NTC returns INT16_MIN: treat it as "not hot" so one broken
	 * sensor cannot keep both fans spinning forever. */
	const bool hot1 = (t1 != INT16_MIN) && (t1 >= FAN_ON_X10);
	const bool hot2 = (t2 != INT16_MIN) && (t2 >= FAN_ON_X10);
	const bool cold1 = (t1 != INT16_MIN) && (t1 <= FAN_OFF_X10);
	const bool cold2 = (t2 != INT16_MIN) && (t2 <= FAN_OFF_X10);

	if (t1 != fan_t1 || t2 != fan_t2) {
		fan_t1 = t1;
		fan_t2 = t2;
	}

	switch (fan_state) {
	case FAN_ST_SELFTEST:
		if ((k_uptime_get() - fan_state_ms) >= (int64_t)FAN_SELFTEST_MS) {
			/* Self test done: continue or stop by temperature */
			fanEnter((hot1 || hot2) ? FAN_ST_RUN : FAN_ST_IDLE);
		}
		break;

	case FAN_ST_IDLE:
		if (hot1 || hot2) {
			fanEnter(FAN_ST_RUN);
		}
		break;

	case FAN_ST_RUN:
		/* Only stop when BOTH are at or below the lower threshold */
		if (cold1 && cold2) {
			fanEnter(FAN_ST_IDLE);
		}
		break;

	default:
		fanEnter(FAN_ST_IDLE);
		break;
	}
}

int16_t fanCtrlGetTemp1(void) { return fan_t1; }
int16_t fanCtrlGetTemp2(void) { return fan_t2; }
bool    fanCtrlIsRunning(void) { return fan_state != FAN_ST_IDLE || fan_state == FAN_ST_SELFTEST; }
