/*!
 * @file sm_s1.c
 * @brief S1 state machine implementation (see sm_s1.h)
 *
 * Pin handling: each sub-state writes its own complete level via the BSP bitmap
 * API - no intermediate state table, no generic "apply" wrapper:
 *
 *   doutWrite(SM_RELAY_ALL, S1_STANDBY_RELAY);   // relays: listed on, the rest off
 *   doutWrite(SM_LED_ALL, ...);                  // panel LEDs: listed on, the rest off
 *   doutWrite(SM_DRV_ALL, ...);                  // status drivers: listed on, the rest off
 *
 * A state never "resets the whole group and then re-sets": relays it keeps
 * closed (e.g. K3/K10 in T0/T2/T4) are not dropped, only the ones it does not
 * need are explicitly written 0.
 * K2~K7 are AC relays; K8_1/K8_2/K9~K13 are efuses.
 *
 * WDI (PH9) belongs to the max6703a module and is never touched here.
 */
/*----------------------------------------------------------------------------*/

/* Zephyr */
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>

/* Application */
#include "indicator.h"       
#include "state_machine.h"   
#include "sm_s1.h"
#include "sm_timing.h"

/* State names (for logs in this file) */
static const char *s1StateName(smS1State_t st);

/* T4 sub-phase helper (defined below, used by s1EnterState) */
static void s1T4SetPhase(uint8_t ph);

/* ==================== Per-state relay sets ====================
 * The relays each state closes are listed explicitly here (md Relay sequence):
 *   K2~K7            = AC relays
 *   K8_1/K8_2/K9~K13 = efuse
 */
/* Standby loop (md T0). K9/K11 (IS_PC_ON) and K13 (APP_HOST_ON) are added
 * conditionally in s1OutputStandby. */
#define S1_STANDBY_RELAY      (K3 | K10)
/* Run (md T2). K4/K5 are not in the set; s1OutputRunTrolley drives them per trolley. */
#define S1_RUN_RELAY          (K3 | K6 | K7 | \
			       K8_1 | K9 | K10 | K11 | K12 | K13)
/* UPS mode (md T3: mains lost after power-on): base set K2,K10; K9/K11 and K13
 * are added conditionally in s1OutputUps. */
#define S1_UPS_RELAY       (K2 | K10)
/* Normal shutdown (md T4): base K3/K10; K9/K11 and K13 are conditional. */
#define S1_SHUTDOWN_RELAY     (K3 | K10)    /* T4: K3,K10; K13 off */

/* ==================== Internal state ==================== */

static smS1State_t s1_state = SM_S1_STANDBY;
static int64_t     s1_entry_ms;
static uint32_t    s1_prev_din;
static bool        s1_prev_valid;   /* first tick: no edge detection */
static int64_t     s1_t0_since_ms;  /* when T0 was entered (K3/K10 delay) */

/* On/off key (SYSTEM_ON_OFF1) - PPT-section 21:
 *   OFF->ON : 250 ms of press, acts WHILE PRESSED (does not wait for release)
 *   ON ->OFF: acts on RELEASE, if pressed >= 250 ms
 *   reset   : 5.0 s of continuous press, acts WHILE PRESSED
 *             (in the OFF state the 250 ms power-on happens first, then the
 *              5 s reset - the same press can do both, per PPT-21)
 * One press performs at most one on/off (acted). */
#define S1_ONOFF_ON_MS     SM_KEY_ON_MS     /* 250 ms, press-triggered   */
#define S1_ONOFF_OFF_MS    SM_KEY_OFF_MS    /* 250 ms, release-triggered */
#define S1_ONOFF_RESET_MS  SM_KEY_RESET_MS  /* 5.0 s, press-triggered    */

/* Software reset: all off, then T0/T1 after this hold time */
#define S1_SW_RESET_MS 1000      /* SW_RESET dwell time */

/* Hardware reset: hold after SYSTEM_RESET release, then T0 if mains OK */
#define S1_RESET_HOLD_MS 2000

/* Power-on window: the panel on/off LED blinks at 2.0 Hz for this long
 * (per requirement item 2 / PPT-section 21 "Default 20s"). */
#define S1_POWERON_BLINK_MS SM_POWERON_MS

/* No shutdown within 60 s after power-on in T2 (SW reset only) */
#define S1_RUN_NO_OFF_MS 60000

static bool    s1_onoff_pressed;      /* key currently pressed */
static int64_t s1_onoff_start_ms;     /* press start time */
static bool    s1_onoff_reset_fired;  /* 5 s reset already fired this press */
static bool    s1_onoff_acted;        /* already performed on/off this press */

/* K4/K5 follow trolley with a 10 ms step: 0=off, 1=K4 closed, 2=K4+K5 closed */
#define S1_K45_STEP_MS SM_PAC_STAGGER_MS   /* PAC1(K4) -> PAC2(K5) 错峰 2s */
static uint8_t s1_k45_state;
static int64_t s1_k45_ms;

/* NOTE: IS_PC_ON / APP_HOST_ON are feedback only. They are never used to
 * enable an outlet (that was the item 6 / 9 / 11 defect); the outlets are
 * driven by the power-on / shutdown sequences instead. */

static bool s1_t2_rep_valid;   /* T2 trolley report cache */
static bool s1_t2_rep_trolley;

/* Relay log: print the K set of the current state (only when it changes) */
static const struct { uint64_t bit; const char *name; } s1_k_tab[] = {
	{ K2, "K2" }, { K3, "K3" }, { K4, "K4" }, { K5, "K5" }, { K6, "K6" },
	{ K7, "K7" }, { K8_1, "K8_1" }, { K8_2, "K8_2" }, { K9, "K9" },
	{ K10, "K10" }, { K11, "K11" }, { K12, "K12" }, { K13, "K13" },
};

static void s1RelayLog(const char *stage, uint64_t mask)
{
	static uint64_t prev;
	static bool     valid;
	char buf[96];
	size_t off = 0;

	if (valid && mask == prev) {
		return;   /* unchanged -> do not print */
	}
	valid = true;
	prev  = mask;

	for (size_t i = 0; i < ARRAY_SIZE(s1_k_tab); i++) {
		if ((mask & s1_k_tab[i].bit) != 0U) {
			off += (size_t)snprintk(buf + off, sizeof(buf) - off, "%s ",
						s1_k_tab[i].name);
			if (off >= sizeof(buf)) {
				break;
			}
		}
	}
	if (off == 0U) {
		snprintk(buf, sizeof(buf), "(none)");
	}

	printk("S1 %s relay: %s\n", stage, buf);
}

/* ==================== Per-state output functions ==================== */

/* 24V check: print the reading (scaled mV + raw ADC) and return pass/fail */

/* STANDBY (md T0; identically the "UPS mode, mains restored" result of md
 * section 7, because mains restore leads here):
 *   relays  K3,K10 + K9/K11 (IS_PC_ON) + K13 (APP_HOST_ON)
 *   LEDs    GRID / S1_SYS_ON / PWR24 / CP24 / PAC230V (+ trolley)
 *   drivers MAINS_CONNECTED_MCU/IS_PC (+ trolley); the IS_PC/APP_HOST "site"
 *           drivers themselves are only enabled from T2/T3 on */
/* UPS -> AC 返回态：K3 通、K2 断、PDC 保持、PAC(K4~K7) 关 */
static void s1OutputUpsRet(uint32_t din)
{
	uint64_t led   = LED_PWR24V_COND | LED_CP24V_ON | LED_PAC230V_COND |
			 LED_GRID_COND(din) | LED_S1_SYS_ON;
	uint64_t drv   = DRV_MAINS_CONNECTED_MCU | DRV_MAINS_CONNECTED_IS_PC;
	uint64_t relay = K3 | K10 | K8_1 | K9 | K11 | K12 | K13;

	doutWrite(SM_RELAY_ALL, relay);
	s1RelayLog("T5", relay);
	doutWriteKeep(SM_LED_ALL, led, LED_TROLLEY_CONNECTED);
	doutWriteKeep(SM_DRV_ALL, drv,
			       DRV_TROLLEY_EN | DRV_TRL_MU_IS_PC | DRV_TRL_MU_MCU);
	indicatorSetMode(INDICATOR_BLINK_0HZ5);
	(void)din;
}

static void s1OutputStandby(uint32_t din)
{
	const bool trolley = isTrolleyConnectedDebounced();
	/* T0: only K3|K10. PC outlets (K9/K11 = PDC3/PDC6, K13 = PDC4) are NOT
	 * closed here - the Alive inputs are feedback, not an enable (requirement
	 * item 6: with ISPC_ALIVE already ON, PDC3/PDC6 must stay off until the
	 * proper power-on sequence runs). */
	/* "PDM 上电后延时 10 s：K3 ON（UPS Charge）；K10 ON（Charge）"
	 * 计时从"进入 T0"开始，因此上电和硬件复位后各延时 10 s。 */
	uint64_t relay = ((k_uptime_get() - s1_t0_since_ms) >= (int64_t)SM_T0_RELAY_DELAY_MS)
			 ? S1_STANDBY_RELAY : 0ULL;         /* K3 | K10 */
	uint64_t led   = LED_S1_SYS_ON | LED_PWR24V_COND |
			 LED_CP24V_ON | LED_PAC230V_COND;
	uint64_t drv   = DRV_MAINS_CONNECTED_MCU | DRV_MAINS_CONNECTED_IS_PC;

	/* TC-cable signals in standby: "S1逻辑功能测试.md" T0 lists the trolley
	 * LED/drivers as enabled (2 s debounced) even while not powered on, and
	 * PPT-section 22 groups K01/PH1 with the direct-controlled signals. */
	/* TC 六信号：1(K01)、4(V367 LED)、5(TRL_MU_ISPC) 与开关机无关，
	 * 待机也直接输出；2(PAC2/K5 是 S2)、3(AppHost_Site_ON 是 S2)、
	 * 6(PAC1/PAC2) 只在开机状态输出。 */
	if (trolley) {
				
	}

	doutWrite(SM_RELAY_ALL, relay);
	s1RelayLog("T0", relay);
	doutWriteKeep(SM_LED_ALL, led, LED_TROLLEY_CONNECTED);
	doutWriteKeep(SM_DRV_ALL, drv,
			       DRV_TROLLEY_EN | DRV_TRL_MU_IS_PC | DRV_TRL_MU_MCU);
	indicatorSetMode(INDICATOR_BLINK_0HZ5);   /* T0 standby: 0.5 Hz */

	(void)din;
}

/* OFF_NO_MAINS (md T1; md section 8 says the UPS-mode power-off closes every
 * relay / signal / efuse enable and then waits for the supply to drop) */
static void s1OutputOffNoMains(void)
{
	doutWrite(SM_RELAY_ALL, 0);   /* all relays / efuse enables off */
	s1RelayLog("T1", 0);
	doutWriteKeep(SM_LED_ALL, 0, LED_TROLLEY_CONNECTED);
	doutWriteKeep(SM_DRV_ALL, 0, DRV_TROLLEY_EN | DRV_TRL_MU_IS_PC | DRV_TRL_MU_MCU);
	indicatorSetMode(INDICATOR_BLINK_5HZ);   /* T1: 5 Hz */
}

/* Requirement item 8: after power-on, if a PC does not return its Alive signal
 * within SM_ALIVE_ON_MS (20 s), cut that PC's outlet and drive its Site_ON low
 * (abnormal sequence 01 for IS_PC, 05 for APP_HOST). Latched until the state
 * changes, so a late Alive cannot re-energize the outlet. */
static bool s1_alive_ispc_fault;
static bool s1_alive_apphost_fault;


/* T2 outputs (LEDs + drivers): fixed part plus the trolley-conditional part
 * (md T2 note). Called every tick to keep following the trolley. */
static void s1OutputRunTrolley(uint32_t din)
{
	const bool trolley = isTrolleyConnectedDebounced();

	/* T2 trolley report: print only on change (this runs every 1 ms) */
	if (!s1_t2_rep_valid || s1_t2_rep_trolley != trolley) {
		s1_t2_rep_valid   = true;
		s1_t2_rep_trolley = trolley;
		printk("S1 T2: trolley=%d\n", trolley);
	}
	uint64_t led = LED_S1_SYS_ON | LED_SYS_ON | LED_PWR24V_COND | LED_CP24V_ON | LED_PAC230V_COND;
	uint64_t drv = DRV_MAINS_CONNECTED_MCU | DRV_MAINS_CONNECTED_IS_PC;

	/* Requirement item 8: a failed PC also gets its Site_ON driven low. */
	if (!s1_alive_ispc_fault) {
		drv |= DRV_IS_PC_SITE;
	}
	/* sequence.txt 原表注：S1 没有 DRV_APP_HOST_SITE_ON 这个信号，不使能。 */

	if (trolley) {
				   /* MCU 路不使能 */
	}
	else{
		led &= ~LED_TROLLEY_CONNECTED;
	}

	doutWriteKeep(SM_LED_ALL, led, LED_TROLLEY_CONNECTED);
	doutWriteKeep(SM_DRV_ALL, drv,
			       DRV_TROLLEY_EN | DRV_TRL_MU_IS_PC | DRV_TRL_MU_MCU);

	/* K4/K5 follow trolley (K4 first, K5 10 ms later; open immediately on loss).
	 * They are not part of S1_RUN_RELAY and are driven here. */
	if (!trolley) {
		smPendSet(K4 | K5, false);   /* not connected -> open K4/K5 */
		s1_k45_state = 0U;
		return;
	}


	/* sequence.txt: "K4、K5 最后使能，延时 3 s 输出" - K4 与 K5 **各自**
	 * 都延时 3 s（相对其它继电器），两者同时闭合，不是 K4→K5 再错开。 */
	if (s1_k45_state == 0U) {
		s1_k45_state = 1U;
		s1_k45_ms = k_uptime_get();
		printk("S1 T2: PAC1(K4)/PAC2(K5) waiting %u ms\n",
		       (unsigned)S1_K45_STEP_MS);
	} else if (s1_k45_state == 1U &&
		   (k_uptime_get() - s1_k45_ms) >= S1_K45_STEP_MS) {
		smPendSet(K4 | K5, true);
		s1_k45_state = 2U;
		printk("S1 T2: PAC1(K4)+PAC2(K5) ON (+%lld ms)\n",
		       k_uptime_get() - s1_k45_ms);
	}
}

/* RUN (md T2): enable S1_RUN_RELAY, disable the rest (K2/K4/K5 handled by
 * s1OutputRunTrolley). */
static void s1OutputRun(uint32_t din)
{
	/* sequence.txt T2 K列: 若 PDM24V/230VAC 已供电，各 EFUSE 延时 100 ms、
	 * 其他 PAC 继电器延时 100 ms（K4/K5 由下面的 trolley 序列延时 3 s）；
	 * 若还没供电则直接使能。用 24 V 采样作为"已供电"判据。 */
	const bool     rails_ready = smRailsReady();
	uint64_t       relay       = S1_RUN_RELAY;

	if (s1_alive_ispc_fault) {
		relay &= ~(K9 | K11);          /* abnormal 01: IS_PC outlet off */
	}
	if (s1_alive_apphost_fault) {
		relay &= ~K13;                 /* abnormal 05: APP_HOST outlet off */
	}

	if (rails_ready && (k_uptime_get() - s1_entry_ms) < (int64_t)SM_EFUSE_STAGGER_MS) {
		/* 100 ms 错峰窗口：这一个 tick 里**任何继电器都不动**，
		 * 保持进入 T2 之前的状态（待机时的 K3/K10，或关机时就已
		 * 保持着的负载）。若在这里写一个新的集合，那些继电器就会
		 * 被关断一次再重新使能，现场听到的就是"重复动作"。 */
	} else {
		doutWriteKeep(SM_RELAY_ALL, relay, K4 | K5);
		s1RelayLog("T2", relay);
	}
	s1OutputRunTrolley(din);
	/* Power-on process: 2.0 Hz blink for the first 20 s (requirement item 2),
	 * then solid on. */
	indicatorSetMode((k_uptime_get() - s1_entry_ms) < S1_POWERON_BLINK_MS
			 ? INDICATOR_BLINK_2HZ : INDICATOR_ON);
}

/* UPS mode (md T3: mains lost after power-on). Base S1_UPS_RELAY (K2,K10) plus
 * the conditional outputs (same one-way latch as T0/T4):
 *   IS_PC_ON    high -> K9 | K11 + DRV_IS_PC_SITE ; low -> all three off
 *   APP_HOST_ON high -> K13      (S1 无 APP_HOST_SITE_ON); low -> off
 * LED_SYSTEM_ON is enabled in T3 as well (same as T2). */
/* T3 sub-sequence (sequence.txt):
 *   running-on-UPS : K2|K10 only, Site_ON stays HIGH, LED 2 Hz;
 *                    a power-off command or 15 min without one starts the
 *                    shutdown sub-sequence.
 *   shutdown       : Site_ON low, keep the DC rails for the PCs, then
 *                    both Alive low -> 300 ms -> cut K8_1/K9/K11/K12/K13;
 *                    Alive still high after 120 s -> force.
 */
enum { S1_T3_RUN = 0, S1_T3_WAIT_ALIVE, S1_T3_DC_WAIT, S1_T3_DONE };

static uint8_t s1_t3_phase;
static int64_t s1_t3_phase_ms;

static void s1OutputUps(uint32_t din)
{
	const bool    trolley = isTrolleyConnectedDebounced();
	const bool    ispc    = isPcOn(din);
	const bool    apphost = isAppHostOn(din);
	const int64_t now     = k_uptime_get();
	uint64_t relay;
	uint64_t led = LED_UPS_IN | LED_S1_SYS_ON | LED_SYS_ON | LED_PWR24V_COND |
		       LED_CP24V_ON | LED_PAC230V_COND;
	uint64_t drv = 0;

	/* Start the shutdown sub-sequence on a power-off command, or after 15 min
	 * without one (sequence.txt T3). */
	if (s1_t3_phase == S1_T3_RUN) {
		if ((now - s1_entry_ms) >= (int64_t)SM_UPS_AUTO_OFF_MS) {
			printk("S1 T3: 15 min without a shutdown command -> auto off\n");
			s1_t3_phase    = S1_T3_WAIT_ALIVE;
			s1_t3_phase_ms = now;
		} else {
			/* UPS 运行中：DC 输出保持（与 T2 相同），另加 K2（UPS DIS）。
			 * DC 只有在 Alive 无效后才允许关闭。 */
			/* T3(UPS)：PAC(K4~K7) 与 K3 都要断开，只保留
			 * K2(UPS DIS) + DC 使能(K8_1/K9/K10/K11/K12/K13)。
			 * 市电恢复只把 K2 断掉，仍在 T3、不重新初始化。 */
			/* K2(UPS DIS) 与 K3(充电) 互斥：市电在时只给 K3，
			 * 市电断时只给 K2。PAC(K4~K7) 在 T3 始终断开。 */
			relay = (K8_1 | K9 | K10 | K11 | K12 | K13) |
				(isMainsOk(din) ? (uint64_t)K3 : (uint64_t)K2);
			drv  |= DRV_IS_PC_SITE;   /* S1 无 APP_HOST_SITE_ON */
			if (trolley) {
								   /* MCU 路不使能 */
			}
			doutWrite(SM_RELAY_ALL, relay);
			s1RelayLog("T3", relay);
			doutWriteKeep(SM_LED_ALL, led, LED_TROLLEY_CONNECTED);
			doutWriteKeep(SM_DRV_ALL, drv,
			       DRV_TROLLEY_EN | DRV_TRL_MU_IS_PC | DRV_TRL_MU_MCU);
			indicatorSetMode(INDICATOR_BLINK_2HZ);
			return;
		}
	}

	/* ---- shutdown sub-sequence ---- */
	if (s1_t3_phase == S1_T3_WAIT_ALIVE) {
		if (!ispc && !apphost) {
			s1_t3_phase    = S1_T3_DC_WAIT;
			s1_t3_phase_ms = now;
		} else if ((now - s1_t3_phase_ms) >= (int64_t)SM_SHUTDOWN_MS) {
			printk("S1 T3: abnormal sequence 03 - 120 s, force off\n");
			s1_t3_phase    = S1_T3_DC_WAIT;
			s1_t3_phase_ms = now;
		}
	}

	if (s1_t3_phase == S1_T3_DC_WAIT && (now - s1_t3_phase_ms) >= (int64_t)SM_DC_OFF_DELAY_MS) {
		s1_t3_phase = S1_T3_DONE;
	}

	/* WAIT_ALIVE / DC_WAIT: keep the UPS rail (K2) and the charge output (K10)
	 * plus the loads the PCs still need; DONE cuts everything, including the
	 * UPS input ("完成关机后，切断UPS输入"). */
	if (s1_t3_phase == S1_T3_DONE) {
		relay = 0ULL;
	} else {
		relay = S1_UPS_RELAY | K8_1 | K9 | K11 | K12 | K13;
	}

	if (trolley && s1_t3_phase == S1_T3_DONE) {
		led &= ~LED_TROLLEY_CONNECTED;
	}

	doutWrite(SM_RELAY_ALL, relay);
	s1RelayLog("T3", relay);
	doutWriteKeep(SM_LED_ALL, led, LED_TROLLEY_CONNECTED);
	doutWriteKeep(SM_DRV_ALL, drv,
			       DRV_TROLLEY_EN | DRV_TRL_MU_IS_PC | DRV_TRL_MU_MCU);              /* Site_ON low during shutdown */
	indicatorSetMode(INDICATOR_BLINK_2HZ);
}

/* ---- T4 shutdown phases (requirement items 9 / 10) ----
 *   AC_OFF    : AC relays open at once ("交流可以预先关闭"), PC outlets stay on
 *   WAIT_ALIVE: wait for both Alive low; per PC 60 s, hard cap 120 s
 *   DC_WAIT   : both low -> hold 100 ms ("等 100ms 延迟后")
 *   DC_OFF    : open every DC output (K8_1,K8_2,K9..K13)
 */
enum {
	S1_T4_WAIT_ALIVE = 0,   /* AC + DC stay on, Site_ON low, wait for the PCs */
	S1_T4_AC_OFF,           /* both Alive low -> open the AC relays at once   */
	S1_T4_DC_WAIT,          /* hold SM_DC_OFF_DELAY_MS with AC already off    */
	S1_T4_DC_OFF,           /* open every DC output                           */
};

/* sequence.txt T4: "K3 ON（UPS Charge）；K10 ON（PDC5 Charge）；其余 /"
 *  => K3/K10 在 T4 全程保持 ON（充电回路不能断）；
 *     只有 K8_1/K9/K11/K12/K13 等负载在 Alive 掉电 300 ms 后关断。 */
#define S1_T4_KEEP      (K3 | K10)
#define S1_T4_DC_RELAYS (K8_1 | K9 | K11 | K12 | K13)

static uint8_t s1_t4_phase;
/* T5 来源：true = 从关机(T4)来 */
static bool    s1_t5_from_off;
static int64_t s1_t4_phase_ms;
static bool    s1_t4_ispc_timedout;
static bool    s1_t4_apphost_timedout;

static void s1T4SetPhase(uint8_t ph)
{
	s1_t4_phase    = ph;
	s1_t4_phase_ms = k_uptime_get();
}

static void s1OutputShutdown(uint32_t din)
{
	const bool     ispc     = isPcOn(din);
	const bool     apphost  = isAppHostOn(din);
	const int64_t  now      = k_uptime_get();
	const int64_t  t4_elapsed = now - s1_entry_ms;
	uint64_t relay;
	uint64_t led = LED_PWR24V_COND | LED_CP24V_ON | LED_PAC230V_COND;
	uint64_t drv = DRV_MAINS_CONNECTED_MCU | DRV_MAINS_CONNECTED_IS_PC;  /* Site_ON low */

	/* TC 的 1/4/5 三条与开关机无关：关机过程中也要保持 */
	if (isTrolleyConnectedDebounced()) {
				
	}

	switch (s1_t4_phase) {
	case S1_T4_WAIT_ALIVE:
		/* Requirement item 9 (2026-12-10): AC and DC stay on while the PCs
		 * shut down; Site_ON is already low. */
		relay = S1_T4_KEEP | S1_T4_DC_RELAYS;

		if (ispc && !s1_t4_ispc_timedout &&
		    t4_elapsed >= (int64_t)SM_ALIVE_OFF_MS) {
			s1_t4_ispc_timedout = true;
			printk("S1 T4: IS_PC Alive still high after 60 s\n");
		}
		if (apphost && !s1_t4_apphost_timedout &&
		    t4_elapsed >= (int64_t)SM_ALIVE_OFF_MS) {
			s1_t4_apphost_timedout = true;
			printk("S1 T4: APP_HOST Alive still high after 60 s\n");
		}
		if (!ispc && !apphost) {
			s1T4SetPhase(S1_T4_AC_OFF);   /* both done -> AC off at once */
		} else if (t4_elapsed >= (int64_t)SM_SHUTDOWN_MS) {
			printk("S1 T4: abnormal sequence 03 - 120 s, force off\n");
			s1T4SetPhase(S1_T4_AC_OFF);
		}
		break;

	case S1_T4_AC_OFF:
		relay = S1_T4_KEEP | S1_T4_DC_RELAYS;               /* AC opened, DC still on */
		s1T4SetPhase(S1_T4_DC_WAIT);
		break;

	case S1_T4_DC_WAIT:
		relay = S1_T4_KEEP | S1_T4_DC_RELAYS;
		if (now - s1_t4_phase_ms >= (int64_t)SM_DC_OFF_DELAY_MS) {
			s1T4SetPhase(S1_T4_DC_OFF);
		}
		break;

	case S1_T4_DC_OFF:
	default:
		/* 负载已切断，但 K3/K10（充电）保持，直到再次开机或市电丢失 */
		relay = S1_T4_KEEP;
		break;
	}

	doutWrite(SM_RELAY_ALL, relay);
	s1RelayLog("T4", relay);
	doutWriteKeep(SM_LED_ALL, led, LED_TROLLEY_CONNECTED);
	doutWriteKeep(SM_DRV_ALL, drv,
			       DRV_TROLLEY_EN | DRV_TRL_MU_IS_PC | DRV_TRL_MU_MCU);
	/* Requirement item 2: after a key-triggered shutdown, both Alive low ->
	 * 2.0 Hz blink; otherwise keep breathing while waiting for the PCs. */
	/* sequence.txt T4: 2 Hz while waiting for Alive; after Alive drops the
	 * outputs are cut and the LED returns to 0.5 Hz. */
	/* 用相位而不是实时 Alive 决定：负载切断（DC_OFF）后固定 0.5 Hz，
	 * 之前用 !ispc && !apphost，Alive 抖动会让模式在 0.5/2 Hz 之间反复跳。 */
	/* 关机后指示灯 2 Hz 持续 20 s，之后转为 0.5 Hz */
	/* 关机后指示灯：Alive 仍有效 -> 2 Hz；Alive 都无效 -> 0.5 Hz；
	 * 另外即使 Alive 一直有效，20 s 后也转 0.5 Hz。 */
	indicatorSetMode(((!ispc && !apphost) ||
			  (t4_elapsed >= (int64_t)S1_POWERON_BLINK_MS))
			 ? INDICATOR_BLINK_0HZ5 : INDICATOR_BLINK_2HZ);
}

/* Software reset: turn everything off (all relays, LEDs, drivers) */
static void s1OutputSwReset(void)
{
	doutWrite(SM_RELAY_ALL, 0);   /* all relays off */
	s1RelayLog("SW_RESET", 0);
	doutWriteKeep(SM_LED_ALL, 0, LED_TROLLEY_CONNECTED);
	doutWriteKeep(SM_DRV_ALL, 0, DRV_TROLLEY_EN | DRV_TRL_MU_IS_PC | DRV_TRL_MU_MCU);
	indicatorSetMode(INDICATOR_OFF);
}

static void s1OutputReset(void)
{
	doutWrite(SM_RELAY_ALL, 0);
	s1RelayLog("RESET", 0);
	doutWriteKeep(SM_LED_ALL, 0, LED_TROLLEY_CONNECTED);
	doutWriteKeep(SM_DRV_ALL, 0, DRV_TROLLEY_EN | DRV_TRL_MU_IS_PC | DRV_TRL_MU_MCU);
	indicatorSetMode(INDICATOR_BLINK_5HZ);   /* hardware reset: 5 Hz */
}

/* Write a state's own outputs (also called every 1 ms from smS1Tick: idempotent) */
static void s1Output(smS1State_t st, uint32_t din)
{
	switch (st) {
	case SM_S1_STANDBY:      s1OutputStandby(din);   break;
	case SM_S1_OFF_NO_MAINS: s1OutputOffNoMains();   break;
	case SM_S1_RUN:          s1OutputRun(din);       break;
	case SM_S1_UPS:       s1OutputUps(din);     break;
	case SM_S1_SHUTDOWN:     s1OutputShutdown(din);  break;
	case SM_S1_RESET:        s1OutputReset();        break;
	case SM_S1_SW_RESET:     s1OutputSwReset();     break;
	case SM_S1_UPS_RET:      s1OutputUpsRet(din);    break;
	default:                 						 break;
	}
}

/* ==================== State transitions ==================== */

static void s1EnterState(smS1State_t st, uint32_t din)
{
	s1_state    = st;
	s1_entry_ms = k_uptime_get();
	s1_k45_state      = 0U;   /* restart the K4/K5 sequence */
	s1_alive_ispc_fault    = false;
	s1_alive_apphost_fault = false;
	if (st == SM_S1_STANDBY) {
		/* 只有上电/复位后的第一次进待机才重新等 10 s；
		 * S2 solo<->classic 切换只是重进状态机，K3/K10 不能掉。 */
		if (!smT0DelayDone) {
			smT0DelayDone = true;
			s1_t0_since_ms = k_uptime_get();
		} else {
			s1_t0_since_ms = k_uptime_get() - (int64_t)SM_T0_RELAY_DELAY_MS;
		}
	}

	printk("S1: -> %s\n", s1StateName(st));

	s1_t2_rep_valid = false;   /* new state: invalidate the T2 trolley report */
	s1T4SetPhase(S1_T4_WAIT_ALIVE);
	/* 进入 T3(UPS) 立即开始关机子序列：
	 *   Site_ON 拉低 -> Alive 变低则 300 ms 后断负载；
	 *   Alive 一直有效则 120 s 强制关机。 */
	s1_t3_phase    = (st == SM_S1_UPS) ? S1_T3_WAIT_ALIVE : S1_T3_RUN;
	s1_t3_phase_ms = k_uptime_get();   /* T4 sub-sequence restart (harmless in other states) */
	s1_t4_ispc_timedout    = false;
	s1_t4_apphost_timedout = false;

	/* Write once on entry: RESET returns early in the tick and would never reach
	 * the per-tick s1Output; other states just apply 1 ms earlier (idempotent). */
	s1Output(st, din);
}



/* ---- Full output log: every output group of the current state ----
 * 状态变化或任一输出/指示灯模式改变时打印一行，供上位机还原完整输出状态：
 *   S1 RUN (T2) out: r=0x.. l=0x.. d=0x.. ind=BLINK_2Hz
 */
static void s1OutLog(smS1State_t st)
{
	static uint64_t pr, pl, pd;
	static int      pm = -1;
	static bool     valid;

	const uint64_t all = bspDoutGetBitmap();
	const uint64_t r   = all & SM_RELAY_ALL;
	const uint64_t l   = all & SM_LED_ALL;
	const uint64_t d   = all & SM_DRV_ALL;
	const int      m   = (int)indicatorGetMode();

	if (valid && r == pr && l == pl && d == pd && m == pm) {
		return;
	}
	valid = true;
	pr = r; pl = l; pd = d; pm = m;

	printk("S1 %s out: r=0x%016llX l=0x%016llX d=0x%016llX ind=%s\n",
	       s1StateName(st), (unsigned long long)r, (unsigned long long)l,
	       (unsigned long long)d, indicatorGetModeName());
}

/* ==================== Public API ==================== */

static const char *s1StateName(smS1State_t st)
{
	switch (st) {
	case SM_S1_STANDBY:      return "STANDBY (T0)";
	case SM_S1_OFF_NO_MAINS: return "OFF_NO_MAINS (T1)";
	case SM_S1_RUN:          return "RUN (T2)";
	case SM_S1_UPS:       return "UPS (T3)";
	case SM_S1_SHUTDOWN:     return "SHUTDOWN (T4)";
	case SM_S1_RESET:        return "RESET (hardware)";
	case SM_S1_SW_RESET:     return "SW_RESET (software)";
	case SM_S1_UPS_RET:      return "UPS_RETURN (T5)";
	default:                 return "?";
	}
}

void smS1Enter(void)
{
	s1_prev_valid = false;      /* first tick records inputs without edges */
	s1_prev_din   = 0;
	s1_onoff_pressed     = false;
	s1_onoff_start_ms    = 0;
	s1_onoff_reset_fired = false;
	s1_onoff_acted       = false;

	/* Enter the correct initial sub-state directly: mains OK -> T0, else T1. */
	const uint32_t din = bspDinGetBitmap();

	s1EnterState(isMainsOk(din) ? SM_S1_STANDBY : SM_S1_OFF_NO_MAINS, din);
}

smS1State_t smS1Tick(uint32_t din)
{
	const int64_t now        = k_uptime_get();
	const bool    mains      = isMainsOk(din);
	const bool    onoff      = isOnOffActive(din);
	const bool    onoff_prev = isOnOffActive(s1_prev_din);
	const bool    reset      = isResetActive(din);
	const bool    reset_prev = isResetActive(s1_prev_din);

	bool reset_rise  = reset && !reset_prev;
	bool onoff_on    = false;   /* OFF -> ON : 250 ms, acts while pressed  */
	bool onoff_off   = false;   /* ON  -> OFF: release after >= 250 ms     */
	bool onoff_long  = false;   /* >= 5 s    : software reset, while pressed */

	/* ---- On/off key timing (sequence.txt 源表第48-49行) ----
	 * < 0.5 s                    -> invalid
	 * 0.5 s .. 5 s               -> valid on/off, acts on RELEASE
	 * > 5 s                      -> software reset, acts on RELEASE
	 * "必须检测到信号上升、下降沿才触发" -> both edges, i.e. act on release. */
	if (!s1_prev_valid) {
		reset_rise = false;
		s1_onoff_pressed = onoff;
		s1_onoff_start_ms = onoff ? now : 0;
		s1_onoff_acted = false;
		s1_prev_valid = true;
	} else if (onoff && !onoff_prev) {              /* low->high: pressed */
		s1_onoff_pressed  = true;
		s1_onoff_start_ms = now;
		s1_onoff_acted    = false;
	} else if (onoff) {                             /* still held */
		/* 按键有效 > 0.25 s 立即开机，不需要松手（只在关机态生效；
		 * 本次按压已用于开机，松手时不会再触发一次关机）。 */
		const int64_t held = now - s1_onoff_start_ms;

		if (!s1_onoff_acted && held >= (int64_t)S1_ONOFF_ON_MS &&
		    (s1_state == SM_S1_STANDBY ||
		     s1_state == SM_S1_SHUTDOWN ||
		     s1_state == SM_S1_OFF_NO_MAINS ||
		     s1_state == SM_S1_UPS_RET)) {
			onoff_on          = true;
			s1_onoff_acted = true;
		}
	} else if (!onoff && onoff_prev) {              /* high->low: released */
		const int64_t held = now - s1_onoff_start_ms;

		s1_onoff_pressed = false;
		if (held >= (int64_t)S1_ONOFF_RESET_MS) {
			onoff_long = true;                  /* > 5 s: software reset */
		} else if (held >= (int64_t)S1_ONOFF_ON_MS && !s1_onoff_acted) {
			/* 关机仍然要松手才动作 */
			onoff_off = true;
		}
	}

	/* Transitions are driven by mains (ME_BOX_ERROR) only. */

	/* ---- 1) Hardware reset first: SYSTEM_RESET rising edge -> full re-init ---- */
	if (reset_rise) {
		s1_onoff_pressed     = false;
		s1_onoff_reset_fired = false;
		s1_onoff_acted       = false;
		s1EnterState(SM_S1_RESET, din);
		s1_prev_din = din;
	s1OutLog(s1_state);
		return s1_state;
	}

	/* ---- 2) RESET state: 2 s after release, T0 if mains OK, else stay off ---- */
	if (s1_state == SM_S1_RESET) {
		if (!reset && (now - s1_entry_ms) >= S1_RESET_HOLD_MS) {
			s1EnterState(mains ? SM_S1_STANDBY : SM_S1_OFF_NO_MAINS, din);
		}
		s1_prev_din = din;
	s1OutLog(s1_state);
		return s1_state;
	}

	/* ---- 3) Software reset: key released after >= 5 s (any state) ----
	 * Enter SW_RESET: all outputs off, then T0/T1. */
	if (onoff_long) {
		s1EnterState(SM_S1_SW_RESET, din);
		s1_prev_din = din;
	s1OutLog(s1_state);
		return s1_state;
	}

	/* ---- 4) SW_RESET state: wait SW_RESET_MS, then T0/T1 by mains ---- */
	if (s1_state == SM_S1_SW_RESET) {
		if ((now - s1_entry_ms) >= S1_SW_RESET_MS) {
			s1EnterState(mains ? SM_S1_STANDBY : SM_S1_OFF_NO_MAINS, din);
		}
		s1_prev_din = din;
	s1OutLog(s1_state);
		return s1_state;
	}


	/* ---- Transitions ---- */
	switch (s1_state) {

	case SM_S1_STANDBY:   /* T0 standby */
		if (!mains) {
			s1EnterState(SM_S1_OFF_NO_MAINS, din);   /* 待机掉电 -> T1 全关 ✓ */
		} else if (onoff_on) {
			if (!smCfgUnchanged(din)) {
				printk("S1: config changed since power-up -> power-on refused, hold 5 s to reset\n");
				break;
			}
			s1_onoff_acted = true;
			s1EnterState(SM_S1_RUN, din);
		}
		break;

	case SM_S1_OFF_NO_MAINS:   /* T1 off, mains lost */
		if (mains) {
			s1EnterState(SM_S1_STANDBY, din);        /* mains restored -> T0 */
		}
		break;

	case SM_S1_RUN:   /* T2 running */
		if (!mains) {
			s1_t5_from_off = false;
			s1EnterState(SM_S1_UPS, din);         /* mains lost -> T3 */
		} else if (onoff_off && !s1_onoff_acted && !smCfgUnchanged(din)) {
			printk("S1: config changed -> power-off ignored, hold 5 s to reset\n");
		} else if (onoff_off && !s1_onoff_acted) {
			s1_onoff_acted = true;                   /* this press already acted */
			s1EnterState(SM_S1_SHUTDOWN, din);       /* 24V OK -> shutdown */
		}
		break;

	case SM_S1_UPS:   /* T3 = UPS standby + shutdown sub-sequence (sequence.txt) */
		/* 市电恢复：只关 K2、使能 K3，其余输出按待机(T0)状态；
		 * 不重新等 10 s 充电延时。 */
		if (isMainsOk(din)) {
			/* 市电恢复：只把 K2 断掉、K3 使能；PDC(DC) 不能关，所以回 RUN
			 * (T2) 而不是 T0，并保留 K4/K5 的序列状态。 */
			s1EnterState(SM_S1_UPS_RET, din);
			break;
		}

		/* RUN phase: keep the PCs alive on UPS; a power-off command (or the
		 * 15 min timeout handled in s1OutputUps) starts the shutdown
		 * sub-sequence. Mains coming back does NOT change the state.
		 * The WAIT_ALIVE / DC_WAIT / DONE phases are advanced in
		 * s1OutputUps(); only DONE leaves this state. */
		if (s1_t3_phase == S1_T3_RUN) {
			if (onoff_off && !s1_onoff_acted) {
				s1_onoff_acted = true;
				printk("S1 T3: shutdown command -> Site_ON low\n");
				s1_t3_phase    = S1_T3_WAIT_ALIVE;
				s1_t3_phase_ms = now;
			}
		} else if (s1_t3_phase == S1_T3_DONE) {
			printk("S1 T3: shutdown done -> all off (UPS input cut)\n");
			s1EnterState(SM_S1_OFF_NO_MAINS, din);
		}
		break;

	case SM_S1_UPS_RET:   /* T5: UPS 返回态 */
		/* 从 UPS 切回 AC 后检查 Alive：两路都没有则延时 300 ms 关闭所有 PDC */
		{
			static int64_t t5_low_ms;

			if (!isPcOn(din) && !isAppHostOn(din)) {
				if (t5_low_ms == 0) {
					t5_low_ms = now;
				} else if ((now - t5_low_ms) >= (int64_t)SM_DC_OFF_DELAY_MS) {
					printk("S1 T5: UPS->AC, both Alive invalid +300 ms -> PDC off\n");
					t5_low_ms = 0;
					s1EnterState(SM_S1_STANDBY, din);
					break;
				}
			} else {
				t5_low_ms = 0;
			}

			/* Alive 一直有效：120 s 后强制关闭 PDC */
			static int64_t t5_hi_ms;

			if (isPcOn(din) || isAppHostOn(din)) {
				if (t5_hi_ms == 0) {
					t5_hi_ms = now;
				} else if ((now - t5_hi_ms) >= (int64_t)SM_SHUTDOWN_MS) {
					printk("S1 T5: Alive still valid after 120 s -> force PDC off\n");
					t5_hi_ms = 0;
					s1EnterState(SM_S1_STANDBY, din);
					break;
				}
			} else {
				t5_hi_ms = 0;
			}
		}
		if (!mains) {
			/* 关机/待机来源的 T5 再掉市电：直接全关(T1)，不使能 K2 */
			s1EnterState(s1_t5_from_off ? SM_S1_OFF_NO_MAINS : SM_S1_UPS, din);
		} else if (onoff_on) {
			/* T5 下不允许直接开机：进 T2 会把 PAC(K4~K7) 使能，
			 * 而 UPS 返回态要求 PAC 保持关闭，只有 PDC 跟随 Alive。 */
			printk("S1 T5: PAC must stay off, power-on ignored (Alive to off PDC)\n");
		}
		break;

	case SM_S1_SHUTDOWN:   /* T4 normal shutdown, three-phase (items 9/10) */
		if (!mains) {
			/* T4 关机中掉市电 -> UPS(T3)：沿用 Alive 120s / 300ms 逻辑 */
			/* Alive 都无效 -> 直接进 T1（全关），不进 UPS */
			if (!isPcOn(din) && !isAppHostOn(din)) {
				s1EnterState(SM_S1_OFF_NO_MAINS, din);
			} else {
				s1_t5_from_off = true;
				s1EnterState(SM_S1_UPS, din);
			}
		} else if (onoff_on) {
			if (!smCfgUnchanged(din)) {
				printk("S1: config changed since power-up -> power-on refused, hold 5 s to reset\n");
				break;
			}
			s1EnterState(SM_S1_RUN, din);
		}
		break;

	default:
		break;
	}

	/* Re-apply the current state's outputs every 1 ms (idempotent): trolley,
	 * K4/K5 progression and the T4 IS_PC/APP_HOST bits all follow here. */
	s1Output(s1_state, din);

	/* While the on/off key is held: indicator breathes at double frequency */
	indicatorSetBreathFast(onoff);

	/* Global indicators: PD9 = S1 system (always on in S1).
	 * The trolley LED (PD6) is driven per-state (only in T2/T3 now). */
	smPendSet(BIT64(DOUT_LED_S1_SYS_ON), true);

	s1_prev_din = din;
	s1OutLog(s1_state);
	return s1_state;
}

bool smS1T4Done(void)
{
	return (s1_state == SM_S1_SHUTDOWN) &&
	       (s1_t4_phase == S1_T4_DC_OFF);
}
