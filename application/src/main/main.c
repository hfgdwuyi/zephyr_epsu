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

/* 极早期喂外部看门狗（MAX6703A WDI=PH9）。
 * QSPI/ETH 等驱动的 SYS_INIT 早于 main，可能耗时超过看门狗窗口，
 * 因此这里在 PRE_KERNEL_1 阶段就直接操作 GPIOH 翻转 WDI。*/
static int earlyWdiFeed(void)
{
	volatile uint32_t *rcc_ahb4 = (volatile uint32_t *)0x580244E0UL;
	volatile uint32_t *gpioph_moder = (volatile uint32_t *)0x58021C00UL;
	volatile uint32_t *gpioph_bsrr = (volatile uint32_t *)0x58021C18UL;

	*rcc_ahb4 |= (1u << 7);                     /* GPIOH 时钟 */
	*gpioph_moder = (*gpioph_moder & ~(3u << 18)) | (1u << 18);  /* PH9 输出 */
	*gpioph_bsrr = (1u << 9);                   /* 置高 */
	for (volatile int i = 0; i < 1000; i++) { }
	*gpioph_bsrr = (1u << 25);                  /* 置低 */
	return 0;
}

SYS_INIT(earlyWdiFeed, PRE_KERNEL_1, 0);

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
