/**
 * main.c — cios-zhong PSU controller entry point
 */

/* Zephyr */
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/dfu/mcuboot.h>

/* BSP */
#include "bsp_board.h"
#include "bsp_led.h"
#include "bsp_wtdg.h"

/* Application */
#include "scheduler.h"
#include "state_machine.h"
#include "ac_meter.h"
#include "max6703a.h"
#include "tmp75.h"
#include "fan_ctrl.h"

/* ---- Heartbeat LED: k_timer（不再用线程，彻底与应用解耦） ---- */

#define HEARTBEAT_PERIOD_MS 200

static void heartbeatTimerFn(struct k_timer *timer)
{
	bspLedToggle(SYSTEM_OK_LED_NUM);
}

K_TIMER_DEFINE(heartbeatTimer, heartbeatTimerFn, NULL);

static void heartbeatStart(void)
{
	k_timer_start(&heartbeatTimer, K_MSEC(HEARTBEAT_PERIOD_MS),
		      K_MSEC(HEARTBEAT_PERIOD_MS));
}

/* ========== main() ========== */

int main(void)
{
	/* MCUboot confirm: mark the running image as OK so it is not reverted. */
	if (!boot_is_img_confirmed()) {
		boot_write_img_confirmed();
		printk("MCUboot: image confirmed\n");
	}

	bspBoardInit();
	stateMachineInit();
	bspWtdgInit();

	bspWtdgFeed();

	max6703aInit();
	acMeterInit();
	
	bspWtdgFeed();

	tmp75Init();     
	bspWtdgFeed();

	fanCtrlInit();

	heartbeatStart();

	/* ---- PSU periodic scheduler ---- */
	schedulerStart();

	return 0;
}
