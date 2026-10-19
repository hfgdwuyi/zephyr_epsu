/*
 * scheduler.c — periodic task scheduler (Zephyr implementation)
 *
 *  1 ms  : k_work_d   → bspDinUpdate()  (GPIO → bitmap)  [hb]
 *  1 ms  : k_work_d   → bspDoutUpdate() (bitmap → GPIO)  [hb]
 *  1 ms  : k_thread   → stateMachineTick()               [hb]
 *  50 ms : k_work_d   → bspAinPoll()                     [hb]  (raw ADC snapshot)
 *  5 ms  : k_work_d   → indicatorUpdate()              [hb]
 *  50 ms : k_thread   → sensor: filter + convert + multi-rate publish
 *  50 ms : k_thread   → wdt supervisor: sm+sys heartbeat → bspWtdgFeed()
 *  500ms : k_work_d   → max6703aFeed()
 *  500ms : k_thread   → change-triggered sensor print (temp>3°C, volt>3V)
 *  500ms : k_thread   → main.c: heartbeat (bspLedToggle)
 *  3000ms: k_work_d   → printk status
 *
 *  [hb] marks tasks that bump a heartbeat. The WDT supervisor feeds the
 *  internal WWDG only while BOTH the state-machine heartbeat and the
 *  system heartbeat advance — a stalled state machine or task chain
 *  leaves it unfed → WWDG reset.
 */

/* Zephyr */
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>

/* BSP */
#include "bsp_ain.h"
#include "bsp_dio.h"
#include "bsp_wtdg.h"

/* Application */
#include "scheduler.h"
#include "state_machine.h"
#include "sensor.h"
#include "terminal.h"
#include "uart_cmd.h"
#include "ac_meter.h"
#include "max6703a.h"
#include "indicator.h"

/* ========== Heartbeats + WDT supervisor ========== */

/* g_sm_heartbeat: bumped only by the state machine thread. It is the
 * primary liveness signal — the WDT supervisor will not feed unless this
 * advances, so a stalled state machine trips the watchdog even if other
 * workqueue tasks are still running.
 * g_sys_heartbeat: bumped by the other periodic [hb] tasks (DIN/DOUT/AIN/
 * AOUT), covering system-level scheduling health. */
static volatile uint32_t g_sm_heartbeat;
static volatile uint32_t g_sys_heartbeat;

static void smHbBump(void)  { g_sm_heartbeat++; }
static void sysHbBump(void) { g_sys_heartbeat++; }

/* ========== 1 ms core thread ========== */

#define SM_STACK_SZ  2048
#define SM_PRIO      2

static struct k_thread sm_thread;
K_THREAD_STACK_DEFINE(sm_stack, SM_STACK_SZ);

static void smThreadFn(void *p1, void *p2, void *p3)
{
	while (1) {
		stateMachineTick();
		smHbBump();
		k_sleep(K_MSEC(1));
	}
}

/* ========== WDT supervisor: feed only while system is alive ========== */

#define WDT_SUP_STACK_SZ  1024
#define WDT_SUP_PRIO      3

static struct k_thread wdt_sup_thread;
K_THREAD_STACK_DEFINE(wdt_sup_stack, WDT_SUP_STACK_SZ);

static void wdtSupThreadFn(void *p1, void *p2, void *p3)
{
	uint32_t last_sm  = 0;
	uint32_t last_sys = 0;

	while (1) {
		uint32_t sm  = g_sm_heartbeat;
		uint32_t sys = g_sys_heartbeat;

		/* Feed only while BOTH the state machine and the system heartbeat
		 * advanced since last check. A stalled state machine (or a stalled
		 * task chain) leaves the watchdog unfed → WWDG reset. */
		if (sm != last_sm && sys != last_sys) {
			bspWtdgFeed();
		}
		last_sm  = sm;
		last_sys = sys;

		k_sleep(K_MSEC(50));
	}
}

/* ========== 50 ms: ADC sampling ========== */

static void ainWorkFn(struct k_work *w)
{
	bspAinPoll();
	sysHbBump();
	k_work_schedule(k_work_delayable_from_work(w), K_MSEC(50));
}

static K_WORK_DELAYABLE_DEFINE(ain_work, ainWorkFn);

/* ========== 1 ms: DIN sampling ========== */

static void dinWorkFn(struct k_work *w)
{
	bspDinUpdate();
	sysHbBump();
	k_work_schedule(k_work_delayable_from_work(w), K_MSEC(1));
}

static K_WORK_DELAYABLE_DEFINE(din_work, dinWorkFn);

/* ========== 1 ms: DOUT commit ========== */

static void doutWorkFn(struct k_work *w)
{
	bspDoutUpdate();
	sysHbBump();
	k_work_schedule(k_work_delayable_from_work(w), K_MSEC(1));
}

static K_WORK_DELAYABLE_DEFINE(dout_work, doutWorkFn);

/* ========== 50 ms: DAC output refresh ========== */

static void aoutWorkFn(struct k_work *w)
{
	indicatorUpdate();
	sysHbBump();
	/* 5 ms cadence for the PA5 ramp (smooth enough for the 4 s period). */
	k_work_schedule(k_work_delayable_from_work(w), K_MSEC(5));
}

static K_WORK_DELAYABLE_DEFINE(aout_work, aoutWorkFn);

/* ========== 500 ms: MAX6703A WDI feed ========== */

static void wdiWorkFn(struct k_work *w)
{
	max6703aFeed();
	k_work_schedule(k_work_delayable_from_work(w), K_MSEC(500));
}

static K_WORK_DELAYABLE_DEFINE(wdi_work, wdiWorkFn);

/* ========== 3000 ms: status log ==========
 * Periodic status printing was removed; use the host `info` command instead. */

static void statusWorkFn(struct k_work *w)
{
	/* PC2 电流采样：原始 ADC + 采样电压 + 换算电流（V = I×5.49×0.0183）*/
	uint32_t raw = 0, mv = 0, ma = 0;

	bspAinReadCurrent(&raw, &mv, &ma);
	printk("CUR PC2: adc=%u  V=%u.%03u V  I=%u.%03u A\r\n",
	       (unsigned)raw, (unsigned)(mv / 1000U), (unsigned)(mv % 1000U),
	       (unsigned)(ma / 1000U), (unsigned)(ma % 1000U));

	/* PSU 输出电压 pdc0..pdc7（pdc1=PC2 是电流采样，不在此列）：
	 * sensor 已按硬件换算好（24V 轨 op-amp ×10；其余 47k:4.7k 分压 ×11），
	 * sensorGetPhys() 单位 mV。这里同时给出原始 ADC 值，便于现场核对。*/
	{
		static const struct {
			uint8_t     ch;
			const char *nm;
		} pdc[] = {
			{ AIN_ADC_PDC0, "p0" }, { AIN_ADC_PDC2, "p2" },
			{ AIN_ADC_PDC3, "p3" }, { AIN_ADC_PDC4, "p4" },
			{ AIN_ADC_PDC5, "p5" }, { AIN_ADC_PDC6, "p6" },
			{ AIN_ADC_PDC7, "p7" }, { AIN_ADC_PDC0_ALT, "p0a" },
		};
		char line_v[160];
		char line_r[120];
		int  nv = 0;
		int  nr = 0;

		for (size_t i = 0; i < ARRAY_SIZE(pdc); i++) {
			const uint32_t mv_i = (uint32_t)sensorGetPhys(pdc[i].ch);

			if (nv < (int)sizeof(line_v)) {
				nv += snprintk(line_v + nv, sizeof(line_v) - (size_t)nv,
					       " %s=%u.%02u", pdc[i].nm,
					       (unsigned)(mv_i / 1000U),
					       (unsigned)((mv_i % 1000U) / 10U));
			}
			if (nr < (int)sizeof(line_r)) {
				nr += snprintk(line_r + nr, sizeof(line_r) - (size_t)nr,
					       " %s=%u", pdc[i].nm,
					       (unsigned)bspAinGetRawValue(pdc[i].ch));
			}
		}
		printk("PDC V  :%s V\r\n", line_v);
		printk("PDC raw:%s\r\n", line_r);
	}

	k_work_schedule(k_work_delayable_from_work(w), K_MSEC(3000));
}

static K_WORK_DELAYABLE_DEFINE(status_work, statusWorkFn);

/* NOTE: LED heartbeat is now in main.c — heartbeatStart() runs
 * as a dedicated k_thread for proper PWM/GPIO safety on STM32H7. */

/* ========== 50 ms: sensor processing thread ========== */

#define SENSOR_STACK_SZ  1024
#define SENSOR_PRIO      4

static struct k_thread sensor_thread;
K_THREAD_STACK_DEFINE(sensor_stack, SENSOR_STACK_SZ);

static void sensorThreadFn(void *p1, void *p2, void *p3)
{
	while (1) {
		sensorUpdate();
		k_sleep(K_MSEC(SENSOR_BASE_PERIOD_MS));
	}
}

/* ========== 500 ms: terminal print thread ========== */

#define TERM_STACK_SZ  1024
#define TERM_PRIO      5

static struct k_thread term_thread;
K_THREAD_STACK_DEFINE(term_stack, TERM_STACK_SZ);

static void termThreadFn(void *p1, void *p2, void *p3)
{
	while (1) {
		terminalUpdate();
		k_sleep(K_MSEC(TERMINAL_BASE_PERIOD_MS));
	}
}

/* ========== 10 ms: UART host command polling ==========
 * uartCmdPoll() must run at a high cadence: at 115200 baud a DFU data
 * line (~1 KB) arrives every ~90 ms. A 500 ms cadence lets the RX ring
 * buffer overflow and corrupt lines mid-transfer, so host commands are
 * serviced here on a dedicated 10 ms thread, decoupled from the slow
 * terminal print thread. */

#define CMD_STACK_SZ  1024
#define CMD_PRIO      5
#define CMD_POLL_MS   10

static struct k_thread cmd_thread;
K_THREAD_STACK_DEFINE(cmd_stack, CMD_STACK_SZ);

static void cmdThreadFn(void *p1, void *p2, void *p3)
{
	while (1) {
		uartCmdPoll();
		k_sleep(K_MSEC(CMD_POLL_MS));
	}
}

/* ========== 1 ms: AC mains meter (adc_vin + zero_en) ========== */

#define AC_METER_STACK_SZ  1024
#define AC_METER_PRIO      4

static struct k_thread ac_meter_thread;
K_THREAD_STACK_DEFINE(ac_meter_stack, AC_METER_STACK_SZ);

static void acMeterThreadFn(void *p1, void *p2, void *p3)
{
	while (1) {
		acMeterUpdate();
		k_sleep(K_USEC(AC_METER_BASE_PERIOD_US));
	}
}

/* ========== Start all periodic tasks ========== */

void schedulerStart(void)
{
	/* 1 ms state machine thread */
	k_thread_create(&sm_thread, sm_stack,
			K_THREAD_STACK_SIZEOF(sm_stack),
			smThreadFn, NULL, NULL, NULL,
			SM_PRIO, 0, K_NO_WAIT);

	/* WDT supervisor thread — feeds WWDG only while heartbeat advances */
	k_thread_create(&wdt_sup_thread, wdt_sup_stack,
			K_THREAD_STACK_SIZEOF(wdt_sup_stack),
			wdtSupThreadFn, NULL, NULL, NULL,
			WDT_SUP_PRIO, 0, K_NO_WAIT);

	/* Sensor thread — filters/converts AIN raw snapshot, publishes
	 * physical values at per-quantity rates (multi-rate decimation). */
	k_thread_create(&sensor_thread, sensor_stack,
			K_THREAD_STACK_SIZEOF(sensor_stack),
			sensorThreadFn, NULL, NULL, NULL,
			SENSOR_PRIO, 0, K_NO_WAIT);

	/* Terminal thread — change-triggered sensor value print */
	k_thread_create(&term_thread, term_stack,
			K_THREAD_STACK_SIZEOF(term_stack),
			termThreadFn, NULL, NULL, NULL,
			TERM_PRIO, 0, K_NO_WAIT);

	/* UART host command thread — 10 ms cadence (see cmdThreadFn above) */
	k_thread_create(&cmd_thread, cmd_stack,
			K_THREAD_STACK_SIZEOF(cmd_stack),
			cmdThreadFn, NULL, NULL, NULL,
			CMD_PRIO, 0, K_NO_WAIT);

	/* AC mains meter thread — samples adc_vin at ~1 kHz, RMS over one
	 * mains period sized by the zero_en edge timing. */
	k_thread_create(&ac_meter_thread, ac_meter_stack,
			K_THREAD_STACK_SIZEOF(ac_meter_stack),
			acMeterThreadFn, NULL, NULL, NULL,
			AC_METER_PRIO, 0, K_NO_WAIT);

	/* Periodic work items — each self-reschedules */
	k_work_schedule(&din_work,    K_MSEC(1));
	k_work_schedule(&dout_work,   K_MSEC(1));
	k_work_schedule(&ain_work,    K_MSEC(50));
	k_work_schedule(&aout_work,   K_MSEC(50));
	k_work_schedule(&wdi_work,    K_MSEC(500));
	k_work_schedule(&status_work, K_MSEC(3000));
}
