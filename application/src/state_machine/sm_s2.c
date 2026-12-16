/*!
 * @file sm_s2.c
 * @brief S2 state machine implementation (see sm_s2.h)
 *
 * Per S1_MU_SYS_ctr_logic.md:
 *   section 5 "Solo with Trolley"       - sub-mode solo  (pj4 = 1)
 *   section 6 "Chassis SYS with Trolley" - sub-mode classic (pj4 = 0)
 *
 * Same skeleton as S1: T0~T4 + hardware/software reset; transitions by mains only;
 * on/off key: release after 500 ms..5 s = on/off, release after >= 5 s = SW reset.
 *
 * Trolley is followed in T2/T3 (LED_TROLLEY_CONNECTED / TROLLEY_ENABLE_DRV /
 * TRL_MU_*). Pin definitions come from state_machine.h, shared with S1.
 */
/*----------------------------------------------------------------------------*/

/* Zephyr */
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>

/* Application */
#include "indicator.h"
#include "state_machine.h"
#include "sm_s2.h"
#include "sm_timing.h"

#if defined(CONFIG_CIOS_ZHONG_S2_UPS_STANDBY)
#define S2_UPS_STANDBY 1   /* requirement row 12: keep running on UPS */
#else
#define S2_UPS_STANDBY 0   /* requirement row 14: automatic shutdown      */
#endif

/* State names (for logs in this file) */
static const char *s2StateName(smS2State_t st);

static void s2T4SetPhase(uint8_t ph);

/* ==================== Per-state relay sets (per the S2 md files) ==================== */

/* T0 standby loop; T1 (off / mains lost) closes everything instead */
#define S2_STANDBY_RELAY        (K3 | K10)
#define S2_SHUTDOWN_RELAY       (K3 | K10)    /* T4: K3,K10; K13 off */
/* T2 run (base set; the trolley-driven relay K5 is handled in
 * s2OutputRunTrolley):
 *   solo    : K3,K4,K6,K7,K8_1,K8_2,K9,K10,K11,K12,K13
 *   classic : K3,K4,K7,K8_1,K8_2,K9,K10,K11,K12,K13 (no K6) */
#define S2_RUN_RELAY_SOLO       (K3 | K4 | K6 | K7 | \
				 K8_1 | K8_2 | K9 | K10 | K11 | K12 | K13)
#define S2_RUN_RELAY_CHASSIS    (K3 | K4 | K7 | \
				 K8_1 | K8_2 | K9 | K10 | K11 | K12 | K13)
/* UPS mode (md T3: mains lost after power-on), base set; same for solo and
 * classic, and K5 follows the trolley */
#define S2_UPS_RELAY         (K2 | K8_1 | K8_2 | K9 | K10 | K11 | K12 | K13)

/* ==================== Internal state ==================== */

static smS2State_t s2_state = SM_S2_STANDBY;
static int64_t     s2_entry_ms;
static uint32_t    s2_prev_din;
static bool        s2_prev_valid;
static int64_t     s2_t0_since_ms;  /* when T0 was entered (K3/K10 delay) */    /* first tick: no edge detection */
static bool        s2_solo;          /* sub-mode: pj4 */

/* On/off key (SYSTEM_ON_OFF), same as S1:
 *   500 ms ~ 5 s released -> on/off; >= 5 s -> software reset */
/* PPT-section 21: power-on acts at 250 ms while pressed, power-off acts on
 * release after 250 ms, reset acts at 5.0 s while pressed. */
#define S2_ONOFF_ON_MS       SM_KEY_ON_MS
#define S2_ONOFF_OFF_MS      SM_KEY_OFF_MS
#define S2_ONOFF_RESET_MS    SM_KEY_RESET_MS
#define S2_POWERON_BLINK_MS  SM_POWERON_MS

/* Software reset: all off, then T0/T1 after this hold time */
#define S2_SW_RESET_MS 1000      /* SW_RESET dwell time */

static bool    s2_onoff_pressed;
static int64_t s2_onoff_start_ms;
static bool    s2_onoff_reset_fired;

static bool    s2_onoff_acted;

static bool s2_t2_rep_valid;   /* T2 trolley report cache */
static bool s2_t2_rep_trolley;

#define S2_RESET_HOLD_MS 2000


/* Relay log: print the K set of the current state (only when it changes) */
static const struct { uint64_t bit; const char *name; } s2_k_tab[] = {
	{ K2, "K2" }, { K3, "K3" }, { K4, "K4" }, { K5, "K5" }, { K6, "K6" },
	{ K7, "K7" }, { K8_1, "K8_1" }, { K8_2, "K8_2" }, { K9, "K9" },
	{ K10, "K10" }, { K11, "K11" }, { K12, "K12" }, { K13, "K13" },
};

static void s2RelayLog(const char *stage, uint64_t mask)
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

	for (size_t i = 0; i < ARRAY_SIZE(s2_k_tab); i++) {
		if ((mask & s2_k_tab[i].bit) != 0U) {
			off += (size_t)snprintk(buf + off, sizeof(buf) - off, "%s ",
						s2_k_tab[i].name);
			if (off >= sizeof(buf)) {
				break;
			}
		}
	}
	if (off == 0U) {
		snprintk(buf, sizeof(buf), "(none)");
	}

	printk("S2 %s relay: %s\n", stage, buf);
}

/* ==================== Per-state output functions ==================== */

/* Sub-mode LEDs: solo = S2_SYS + S2_SOLO_SYS, classic = S2_SYS only */
static uint64_t s2ModeLed(void)
{
	return LED_S2_SYS_ON | (s2_solo ? LED_S2_SOLO_SYS : 0ULL);
}

/* 24V check: print the reading (scaled mV + raw ADC) and return pass/fail */

/* T0 standby (md T0): K3,K10 + S2_SYS(+SOLO) LEDs + the mains-detect drivers;
 * the trolley signals follow the 2 s debounced trolley state. */
/* UPS -> AC 返回态：K3 通、K2 断、PDC 保持、PAC(K4~K7) 关 */
static uint8_t s2_k5_state;   /* 0 = open, 1 = waiting, 2 = closed */
static int64_t s2_k5_ms;

static void s2OutputUpsRet(uint32_t din)
{
	uint64_t led   = s2ModeLed() | LED_PWR24V_COND | LED_CP24V_ON |
			 LED_PAC230V_COND | LED_GRID_COND(din);
	uint64_t drv   = DRV_MAINS_CONNECTED_MCU | DRV_MAINS_CONNECTED_IS_PC;
	uint64_t relay = K3 | K10 | K8_1 | K8_2 | K9 | K11 | K12 | K13;

	/* 只在 K5 原本已经使能（序列状态 2）时保持，否则不开。
	 * 关机后（K5 已关）从 UPS 切回 AC 不能把 K5 再打开。 */
	if (isTrolleyConnectedDebounced() && s2_k5_state == 2U) {
		relay |= K5;
	}

	doutWrite(SM_RELAY_ALL, relay);
	s2RelayLog("T5", relay);
	doutWriteKeep(SM_LED_ALL, led, LED_TROLLEY_CONNECTED);
	doutWriteKeep(SM_DRV_ALL, drv,
		      DRV_TROLLEY_EN | DRV_TRL_MU_IS_PC | DRV_TRL_MU_MCU);
	indicatorSetMode(INDICATOR_BLINK_0HZ5);
	(void)din;
}

static void s2OutputStandby(uint32_t din)
{
	uint64_t led = s2ModeLed() | LED_PWR24V_COND | LED_CP24V_ON |
		       LED_PAC230V_COND;
	uint64_t drv = DRV_MAINS_CONNECTED_MCU | DRV_MAINS_CONNECTED_IS_PC;

	/* TC 的 1/4/5 三条与开关机无关：关机过程中也要保持 */
	if (isTrolleyConnectedDebounced()) {
				
	}

	/* TC-cable signals follow the (2 s debounced) trolley connection even in
	 * standby, per the S2 logic test sheets T0 and PPT-section 22. */
	/* S2 与开关机无关的三条：1(K01)、4(V367 LED)、5(TRL_MU MCU/ISPC)。
	 * 2(PAC2/K5) 和 3(AppHost_Site_ON) 只在开机状态输出。 */
	if (isTrolleyConnectedDebounced()) {
				
	}

	/* "PDM 上电后延时 10 s：K3 ON（UPS Charge）；K10 ON（Charge）" */
	/* 计时从"进入 T0"开始：上电和硬件复位后各延时 10 s */
	const uint64_t relay = ((k_uptime_get() - s2_t0_since_ms) >= (int64_t)SM_T0_RELAY_DELAY_MS)
			       ? (uint64_t)S2_STANDBY_RELAY : 0ULL;

	doutWrite(SM_RELAY_ALL, relay);
	s2RelayLog("T0", relay);
	doutWriteKeep(SM_LED_ALL, led, LED_TROLLEY_CONNECTED);
	doutWriteKeep(SM_DRV_ALL, drv,
			       DRV_TROLLEY_EN | DRV_TRL_MU_IS_PC | DRV_TRL_MU_MCU);
	indicatorSetMode(INDICATOR_BLINK_0HZ5);   /* T0 standby: 0.5 Hz */

	(void)din;
}

/* OFF_NO_MAINS (T1): close every relay / signal / efuse enable and wait for the
 * supply to drop (same semantics as S1, md section 8) */
static void s2OutputOffNoMains(void)
{
	doutWrite(SM_RELAY_ALL, 0);   /* all relays / efuse enables off */
	s2RelayLog("T1", 0);
	doutWriteKeep(SM_LED_ALL, 0, LED_TROLLEY_CONNECTED);
	doutWriteKeep(SM_DRV_ALL, 0, DRV_TROLLEY_EN | DRV_TRL_MU_IS_PC | DRV_TRL_MU_MCU);
	indicatorSetMode(INDICATOR_BLINK_5HZ);   /* T1: 5 Hz */
}

/* T2 outputs (LEDs + drivers): fixed part plus the trolley-conditional part. */
/* Trolley relay K5 (PAC2 / Trolley_PWR) is closed 2 s after the trolley is
 * confirmed connected, to stagger the inrush (requirement item 7). */
#define S2_K5_STEP_MS SM_PAC_STAGGER_MS


/* Requirement item 8: after power-on, if a PC does not return its Alive signal
 * within SM_ALIVE_ON_MS (20 s), cut that PC's outlet and drive its Site_ON low
 * (abnormal sequence 01 for IS_PC, 05 for APP_HOST). Latched until the state
 * changes. S2 outlets: IS_PC = K9|K11, APP_HOST = K5. */
static bool s2_alive_ispc_fault;
static bool s2_alive_apphost_fault;


static void s2OutputRunTrolley(uint32_t din)
{
	const bool trolley = isTrolleyConnectedDebounced();

	/* T2 trolley report: print only on change (runs every 1 ms) */
	if (!s2_t2_rep_valid || s2_t2_rep_trolley != trolley) {
		s2_t2_rep_valid   = true;
		s2_t2_rep_trolley = trolley;
		printk("S2 T2: trolley=%d\n", trolley);
	}
	uint64_t led = s2ModeLed() | LED_SYS_ON | LED_PWR24V_COND |
		       LED_CP24V_ON | LED_PAC230V_COND;
	/* md T2 (both sub-modes): MAINS_MCU/IS_PC + IS_PC/APP_HOST site drivers */
	uint64_t drv = DRV_MAINS_CONNECTED_MCU | DRV_MAINS_CONNECTED_IS_PC;

	/* Requirement item 8: a failed PC also gets its Site_ON driven low. */
	if (!s2_alive_ispc_fault) {
		drv |= DRV_IS_PC_SITE;
	}
	if (!s2_alive_apphost_fault) {
		drv |= DRV_APP_HOST;
	}

	if (trolley) {
			}

	doutWriteKeep(SM_LED_ALL, led, LED_TROLLEY_CONNECTED);
	doutWriteKeep(SM_DRV_ALL, drv,
			       DRV_TROLLEY_EN | DRV_TRL_MU_IS_PC | DRV_TRL_MU_MCU);

	/* Requirement item 8: cut the outlet of a PC that never answered. */
	if (s2_alive_ispc_fault) {
		smPendSet(K9 | K11, false);
	}
	if (s2_alive_apphost_fault) {
		smPendSet(K5, false);
	}

	/* Trolley relay K5 = PAC2 (Trolley_PWR): requirement item 7 asks for a
	 * 2 s delayed power-up to stagger the inrush. Called every 1 ms, so the
	 * sequence is driven here; an open (trolley lost) is immediate. */
	if (!trolley) {
		smPendSet(K5, false);
		s2_k5_state = 0U;
	} else if (s2_k5_state == 0U) {
		s2_k5_state = 1U;               /* confirmed -> start the delay window */
		s2_k5_ms    = k_uptime_get();
		printk("S2 T2: PAC2(K5) waiting %u ms\n", (unsigned)S2_K5_STEP_MS);
	} else if (s2_k5_state == 1U &&
		   (k_uptime_get() - s2_k5_ms) >= S2_K5_STEP_MS) {
		/* +2 s -> close PAC2, unless the APP_HOST never answered */
		smPendSet(K5, !s2_alive_apphost_fault);
		s2_k5_state = 2U;
		printk("S2 T2: PAC2(K5) ON (+%lld ms, apphost_fault=%d)\n",
		       k_uptime_get() - s2_k5_ms, (int)s2_alive_apphost_fault);
	}
}

/* RUN (md T2): enable the solo/chassis base set, disable the rest; the trolley
 * relay is driven by s2OutputRunTrolley. */
static void s2OutputRun(uint32_t din)
{
	/* K5 is the trolley relay and is driven by s2OutputRunTrolley */
	uint64_t relay = s2_solo ? S2_RUN_RELAY_SOLO : S2_RUN_RELAY_CHASSIS;

	/* sequence.txt T2 K列: 已供电时各 EFUSE / 其他 PAC 继电器延时 100 ms。
	 * 窗口内不动任何继电器（保持进入 T2 前的状态），否则会先被关断一次
	 * 再重新使能，现场就是"重复动作"。 */
	if (!(smRailsReady() && (k_uptime_get() - s2_entry_ms) < (int64_t)SM_EFUSE_STAGGER_MS)) {
		doutWriteKeep(SM_RELAY_ALL, relay, K5);
		s2RelayLog("T2", relay);
	}

	s2OutputRunTrolley(din);
	indicatorSetMode((k_uptime_get() - s2_entry_ms) < S2_POWERON_BLINK_MS
			 ? INDICATOR_BLINK_2HZ : INDICATOR_ON);
}

/* UPS mode (md T3: mains lost after power-on). Same for solo and classic:
 *   relays  K2, K8_1, K8_2, K9~K13, with K5 following the trolley
 *   LEDs    S2_SYS(+SOLO) / SYSTEM / PWR24 / CP24 / PAC230V (+ trolley)
 *   drivers none, except the trolley signals when connected - the
 *           MAINS_CONNECTED_MCU / MAINS_CONNECTED_IS_PC drivers are NOT
 *           enabled in UPS mode (T3); no IS_PC/APP_HOST site drivers either. */
static void s2OutputUps(uint32_t din)
{
	const bool trolley = isTrolleyConnectedDebounced();
	uint64_t led = s2ModeLed() | LED_SYS_ON | LED_PWR24V_COND |
		       LED_CP24V_ON | LED_PAC230V_COND;
	uint64_t drv = 0;

	if (trolley) {
				
	}

#if S2_UPS_STANDBY
	/* Variant A - requirement row 12 (solo standby):
	 * keep running on UPS, both Site_ON stay HIGH, no shutdown action. */
	drv |= DRV_IS_PC_SITE | DRV_APP_HOST;

	/* K2(UPS DIS) 与 K3 互斥：市电在 -> K3，市电断 -> K2；PAC 在 T3 关闭 */
	const uint64_t ups_relay = (S2_UPS_RELAY & ~(uint64_t)K2) |
				   (isMainsOk(din) ? (uint64_t)K3 : (uint64_t)K2);
	doutWriteKeep(SM_RELAY_ALL, ups_relay, K5);
	s2RelayLog("T3", ups_relay);
	doutWriteKeep(SM_LED_ALL, led, LED_TROLLEY_CONNECTED);
	doutWriteKeep(SM_DRV_ALL, drv,
			       DRV_TROLLEY_EN | DRV_TRL_MU_IS_PC | DRV_TRL_MU_MCU);
	smPendSet(K5, trolley);
	indicatorSetMode(INDICATOR_ON);
#else
	/* Variant B - requirement row 14 (shutdown mode):
	 * Site_ON low, keep the PC outlets powered, cut all once both Alive are
	 * low or after SM_SHUTDOWN_MS. IS_PC outlet = K9|K11, APP_HOST = K5. */
	/* K5 只在"K5 原本已闭合且不是关机态进来的"时保持 */
const uint64_t relay = S2_UPS_RELAY |
	((s2_k5_state == 2U) ? (uint64_t)K5 : 0ULL);

	doutWrite(SM_RELAY_ALL, relay);
	s2RelayLog("T3", relay);
	doutWriteKeep(SM_LED_ALL, led, LED_TROLLEY_CONNECTED);
	doutWriteKeep(SM_DRV_ALL, drv,
			       DRV_TROLLEY_EN | DRV_TRL_MU_IS_PC | DRV_TRL_MU_MCU);
	indicatorSetMode(INDICATOR_BLINK_2HZ);
#endif

	(void)din;
}

/* SHUTDOWN (md T4): base K3,K10 plus dynamic bits
 *   IS_PC_ON    high -> K9 | K11 (DRV_IS_PC_SITE only in the running states)
 *   APP_HOST_ON high -> K5      (DRV_APP_HOST    only in the running states) */
/* SHUTDOWN (md T4): base K3,K10 (K13 off) plus dynamic bits (refreshed every ms)
 *   IS_PC_ON    high -> K9       (DRV_IS_PC_SITE is only on in the running states)
 *   APP_HOST_ON high -> K5 | K11 (DRV_APP_HOST    is only on in the running states)
 *   trolley LED/drivers are NOT driven in T4 (only in the powered-on T2/T3) */
enum {
	S2_T4_WAIT_ALIVE = 0,   /* AC + DC on, Site_ON low, wait for the PCs */
	S2_T4_AC_OFF,           /* both Alive low -> AC off at once           */
	S2_T4_DC_WAIT,          /* hold SM_DC_OFF_DELAY_MS                    */
	S2_T4_DC_OFF,           /* every DC output off                        */
};

/* sequence.txt T4: "K3 ON（UPS Charge）；K10 ON（PDC5 Charge）；其余 /"
 *  => K3/K10 在 T4 全程保持 ON（充电回路不能断）；
 *     只有 K8_1/K9/K11/K12/K13 等负载在 Alive 掉电 300 ms 后关断。 */
#define S2_T4_KEEP      (K3 | K10)
#define S2_T4_DC_RELAYS (K8_1 | K8_2 | K9 | K11 | K12 | K13)

static uint8_t s2_t4_phase;
/* T5 进来的来源：true = 从关机(T4)而来，false = 从开机(T2/T3)而来 */
static bool    s2_t5_from_off;
/* T3/T5 的 Alive 计时（进入 T3 时清零，避免跨次累计） */
static int64_t  s2_t3_hi_ms;
static int64_t  s2_t5_low_ms;
static int64_t  s2_t5_hi_ms;
/* true: 进入新状态时保留 K5 序列状态（UPS/UPS_RET 切换用） */
static bool    s2_keep_k5;
static int64_t s2_t4_phase_ms;
static bool    s2_t4_ispc_timedout;
static bool    s2_t4_apphost_timedout;

static void s2T4SetPhase(uint8_t ph)
{
	s2_t4_phase    = ph;
	s2_t4_phase_ms = k_uptime_get();
}

static void s2OutputShutdown(uint32_t din)
{
	const bool     ispc       = isPcOn(din);
	const bool     apphost    = isAppHostOn(din);
	const int64_t  now        = k_uptime_get();
	const int64_t  t4_elapsed = now - s2_entry_ms;
	uint64_t relay;
	uint64_t led = LED_PWR24V_COND | LED_CP24V_ON | LED_PAC230V_COND;
	uint64_t drv = DRV_MAINS_CONNECTED_MCU | DRV_MAINS_CONNECTED_IS_PC;

	switch (s2_t4_phase) {
	case S2_T4_WAIT_ALIVE:
		/* Requirement item 9: AC and DC stay on until both PCs are done. */
		relay = S2_T4_KEEP | S2_T4_DC_RELAYS;

		if (ispc && !s2_t4_ispc_timedout && t4_elapsed >= (int64_t)SM_ALIVE_OFF_MS) {
			s2_t4_ispc_timedout = true;
			printk("S2 T4: IS_PC Alive still high after 60 s\n");
		}
		if (apphost && !s2_t4_apphost_timedout &&
		    t4_elapsed >= (int64_t)SM_ALIVE_OFF_MS) {
			s2_t4_apphost_timedout = true;
			printk("S2 T4: APP_HOST Alive still high after 60 s\n");
		}
		if (!ispc && !apphost) {
			s2T4SetPhase(S2_T4_AC_OFF);
		} else if (t4_elapsed >= (int64_t)SM_SHUTDOWN_MS) {
			printk("S2 T4: abnormal sequence 03 - 120 s, force off\n");
			s2T4SetPhase(S2_T4_AC_OFF);
		}
		break;

	case S2_T4_AC_OFF:
		relay = S2_T4_KEEP | S2_T4_DC_RELAYS;
		s2T4SetPhase(S2_T4_DC_WAIT);
		break;

	case S2_T4_DC_WAIT:
		relay = S2_T4_KEEP | S2_T4_DC_RELAYS;
		if (now - s2_t4_phase_ms >= (int64_t)SM_DC_OFF_DELAY_MS) {
			s2T4SetPhase(S2_T4_DC_OFF);
		}
		break;

	case S2_T4_DC_OFF:
	default:
		/* 负载已切断，但 K3/K10（充电）保持，直到再次开机或市电丢失 */
		relay = S2_T4_KEEP;
		break;
	}

	doutWrite(SM_RELAY_ALL, relay);
	s2RelayLog("T4", relay);
	doutWriteKeep(SM_LED_ALL, led, LED_TROLLEY_CONNECTED);
	doutWriteKeep(SM_DRV_ALL, drv,
			       DRV_TROLLEY_EN | DRV_TRL_MU_IS_PC | DRV_TRL_MU_MCU);
	/* Requirement item 2: after a key-triggered shutdown, both Alive low ->
	 * 2.0 Hz blink; otherwise keep breathing while waiting for the PCs. */
	/* T4: 2 Hz while waiting for Alive, 0.5 Hz once they are low */
	/* 用相位而不是实时 Alive 决定：负载切断（DC_OFF）后固定 0.5 Hz，
	 * 之前用 !ispc && !apphost，Alive 抖动会让模式在 0.5/2 Hz 之间反复跳。 */
	/* 关机后指示灯 2 Hz 持续 20 s，之后转为 0.5 Hz */
	/* 关机后指示灯：Alive 仍有效 -> 2 Hz；Alive 都无效 -> 0.5 Hz；
	 * 另外即使 Alive 一直有效，20 s 后也转 0.5 Hz。 */
	indicatorSetMode(((!ispc && !apphost) ||
			  (t4_elapsed >= (int64_t)S2_POWERON_BLINK_MS))
			 ? INDICATOR_BLINK_0HZ5 : INDICATOR_BLINK_2HZ);
}

/* Software reset: turn everything off (all relays, LEDs, drivers) */
static void s2OutputSwReset(void)
{
	doutWrite(SM_RELAY_ALL, 0);   /* all relays off */
	s2RelayLog("SW_RESET", 0);
	doutWriteKeep(SM_LED_ALL, 0, LED_TROLLEY_CONNECTED);
	doutWriteKeep(SM_DRV_ALL, 0, DRV_TROLLEY_EN | DRV_TRL_MU_IS_PC | DRV_TRL_MU_MCU);
	indicatorSetMode(INDICATOR_BLINK_5HZ);   /* hardware reset: 5 Hz */
}

static void s2OutputReset(void)
{
	doutWrite(SM_RELAY_ALL, 0);
	s2RelayLog("RESET", 0);
	doutWriteKeep(SM_LED_ALL, 0, LED_TROLLEY_CONNECTED);
	doutWriteKeep(SM_DRV_ALL, 0, DRV_TROLLEY_EN | DRV_TRL_MU_IS_PC | DRV_TRL_MU_MCU);
	indicatorSetMode(INDICATOR_OFF);
}

/* Write a state's own outputs (also called every 1 ms from smS2Tick: idempotent) */
static void s2Output(smS2State_t st, uint32_t din)
{
	switch (st) {
	case SM_S2_STANDBY:      s2OutputStandby(din);   break;
	case SM_S2_OFF_NO_MAINS: s2OutputOffNoMains();   break;
	case SM_S2_RUN:          s2OutputRun(din);       break;
	case SM_S2_UPS:       s2OutputUps(din);     break;
	case SM_S2_SHUTDOWN:     s2OutputShutdown(din);  break;
	case SM_S2_RESET:        s2OutputReset();        break;
	case SM_S2_SW_RESET:     s2OutputSwReset();     break;
	case SM_S2_UPS_RET:      s2OutputUpsRet(din);    break;
	default:                                         break;
	}
}

/* ==================== State transitions ==================== */

static void s2EnterState(smS2State_t st, uint32_t din)
{
	s2_state    = st;
	s2_entry_ms = k_uptime_get();

	printk("S2: -> %s\n", s2StateName(st));

	if (st == SM_S2_UPS) {
		s2_t3_hi_ms = 0;          /* 每次进 UPS 重新计 120 s ✓ */
	}
	if (st == SM_S2_UPS_RET) {
		s2_t5_low_ms = 0;
		s2_t5_hi_ms  = 0;
	}
	if (!s2_keep_k5 || st == SM_S2_SHUTDOWN) {
		s2_k5_state = 0U;  /* restart the PAC2 stagger；关机时也清 */
	}
	s2_keep_k5 = false;
	/* T4 相位必须在进入新状态时复位，否则上一次关机停在 DC_OFF，
	 * 下次进 T4 会立刻把负载关掉（Alive 还是高电平也照关）。 */
	s2T4SetPhase(S2_T4_WAIT_ALIVE);
	s2_alive_ispc_fault    = false;
	s2_alive_apphost_fault = false;
	if (st == SM_S2_STANDBY) {
		/* 只有上电/复位后的第一次进待机才重新等 10 s；
		 * S2 solo<->classic 切换只是重进状态机，K3/K10 不能掉。 */
		if (!smT0DelayDone) {
			smT0DelayDone = true;
			s2_t0_since_ms = k_uptime_get();
		} else {
			s2_t0_since_ms = k_uptime_get() - (int64_t)SM_T0_RELAY_DELAY_MS;
		}
	}
	s2_t2_rep_valid = false;   /* new state: invalidate the T2 trolley report */

	s2Output(st, din);
}



/* ---- Full output log: every output group of the current state ----
 * 状态变化或任一输出/指示灯模式改变时打印一行，供上位机还原完整输出状态：
 *   S2 RUN (T2) out: r=0x.. l=0x.. d=0x.. ind=BLINK_2Hz
 */
static void s2OutLog(smS2State_t st)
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

	printk("S2 %s out: r=0x%016llX l=0x%016llX d=0x%016llX ind=%s\n",
	       s2StateName(st), (unsigned long long)r, (unsigned long long)l,
	       (unsigned long long)d, indicatorGetModeName());
}

/* ==================== Public API ==================== */

static const char *s2StateName(smS2State_t st)
{
	switch (st) {
	case SM_S2_STANDBY:      return "STANDBY (T0)";
	case SM_S2_OFF_NO_MAINS: return "OFF_NO_MAINS (T1)";
	case SM_S2_RUN:          return "RUN (T2)";
	case SM_S2_UPS:       return "UPS (T3)";
	case SM_S2_SHUTDOWN:     return "SHUTDOWN (T4)";
	case SM_S2_RESET:        return "RESET (hardware)";
	case SM_S2_SW_RESET:     return "SW_RESET (software)";
	case SM_S2_UPS_RET:      return "UPS_RETURN (T5)";
	default:                 return "?";
	}
}

void smS2Enter(void)
{
	const uint32_t din = bspDinGetBitmap();

	s2_prev_valid = false;
	s2_prev_din   = 0;
	s2_onoff_pressed     = false;
	s2_onoff_start_ms    = 0;
	s2_onoff_reset_fired = false;
	s2_onoff_acted       = false;

	/* Sub-mode (pj4): latched by the top-level state machine together with the
	 * main mode; it is not followed live (see state_machine.c). */
	s2_solo = isSoloConfigLatched();
	printk("S2: mode -> %s\n", s2_solo ? "solo" : "classic");

	/* Enter the correct initial state directly: mains OK -> T0, else T1 */
	s2EnterState(isMainsOk(din) ? SM_S2_STANDBY : SM_S2_OFF_NO_MAINS, din);
}

smS2State_t smS2Tick(uint32_t din)
{
	const int64_t now        = k_uptime_get();
	const bool    mains      = isMainsOk(din);
	const bool    reset      = isResetActive(din);
	const bool    onoff      = isOnOffActive(din);
	const bool    onoff_prev = isOnOffActive(s2_prev_din);

	bool reset_rise  = reset && !isResetActive(s2_prev_din);
	bool onoff_on    = false;   /* OFF -> ON : 250 ms, acts while pressed */
	bool onoff_off   = false;   /* ON  -> OFF: acts on release, >= 250 ms */
	bool onoff_long  = false;   /* >= 5 s    : software reset, while pressed */

	/* ---- On/off key timing (sequence.txt 源表第48-49行) ----
	 * < 0.5 s invalid; 0.5..5 s valid on/off; > 5 s software reset.
	 * Both act on RELEASE (both edges must be seen). */
	if (!s2_prev_valid) {
		reset_rise = false;
		s2_onoff_pressed  = onoff;
		s2_onoff_start_ms = onoff ? now : 0;
		s2_onoff_acted    = false;
		s2_prev_valid = true;
	} else if (onoff && !onoff_prev) {
		s2_onoff_pressed  = true;
		s2_onoff_start_ms = now;
		s2_onoff_acted    = false;
	} else if (onoff) {                             /* still held */
		/* 按键有效 > 0.25 s 立即开机，不需要松手（只在关机态生效；
		 * 本次按压已用于开机，松手时不会再触发一次关机）。 */
		const int64_t held = now - s2_onoff_start_ms;

		if (!s2_onoff_acted && held >= (int64_t)S2_ONOFF_ON_MS &&
		    (s2_state == SM_S2_STANDBY ||
		     s2_state == SM_S2_SHUTDOWN ||
		     s2_state == SM_S2_UPS_RET ||
		     s2_state == SM_S2_OFF_NO_MAINS)) {
			onoff_on       = true;
			s2_onoff_acted = true;
		}
	} else if (!onoff && onoff_prev) {              /* released */
		const int64_t held = now - s2_onoff_start_ms;

		s2_onoff_pressed = false;
		if (held >= (int64_t)S2_ONOFF_RESET_MS) {
			onoff_long = true;
		} else if (held >= (int64_t)S2_ONOFF_ON_MS && !s2_onoff_acted) {
			/* 关机仍然要松手才动作 */
			onoff_off = true;
		}
	}

	/* ---- Sub-mode (pj4) is latched with the main mode: no live update here ---- */

	/* ---- 1) Hardware reset first: SYSTEM_RESET rising edge -> full re-init ---- */
	if (reset_rise) {
		s2_onoff_pressed     = false;
		s2_onoff_reset_fired = false;
		s2_onoff_acted       = false;
		s2EnterState(SM_S2_RESET, din);
		s2_prev_din = din;
	s2OutLog(s2_state);
		return s2_state;
	}

	/* ---- 2) RESET state: 2 s after release, T0 if mains OK, else stay off ---- */
	if (s2_state == SM_S2_RESET) {
		if (!reset && (now - s2_entry_ms) >= S2_RESET_HOLD_MS) {
			s2EnterState(mains ? SM_S2_STANDBY : SM_S2_OFF_NO_MAINS, din);
		}
		s2_prev_din = din;
	s2OutLog(s2_state);
		return s2_state;
	}

	/* ---- 3) Software reset: key released after >= 5 s (any state) ----
	 * Enter SW_RESET: all outputs off, then T0/T1. */
	if (onoff_long) {
		s2EnterState(SM_S2_SW_RESET, din);
		s2_prev_din = din;
	s2OutLog(s2_state);
		return s2_state;
	}

	/* ---- 4) SW_RESET state: wait SW_RESET_MS, then T0/T1 by mains ---- */
	if (s2_state == SM_S2_SW_RESET) {
		if ((now - s2_entry_ms) >= S2_SW_RESET_MS) {
			s2EnterState(mains ? SM_S2_STANDBY : SM_S2_OFF_NO_MAINS, din);
		}
		s2_prev_din = din;
	s2OutLog(s2_state);
		return s2_state;
	}


	/* ---- Transitions (mains only) ---- */
	switch (s2_state) {

	case SM_S2_STANDBY:   /* T0 standby */
		if (!mains) {
			s2EnterState(SM_S2_OFF_NO_MAINS, din);
		} else if (onoff_on) {
			if (!smCfgUnchanged(din)) {
				printk("S2: config changed since power-up -> power-on refused, hold 5 s to reset\n");
				break;
			}
			s2_onoff_acted = true;
			s2_keep_k5 = true;
		s2EnterState(SM_S2_RUN, din);
		}
		break;

	case SM_S2_OFF_NO_MAINS:   /* T1 off, mains lost */
		if (mains) {
			s2EnterState(SM_S2_STANDBY, din);
		}
		break;

	case SM_S2_RUN:   /* T2 running */
		if (!mains) {
			s2_t5_from_off = false;
			s2_keep_k5 = true;
		s2EnterState(SM_S2_UPS, din);    /* mains lost -> T3 */
		} else if (onoff_off && !s2_onoff_acted && !smCfgUnchanged(din)) {
			printk("S2: config changed -> power-off ignored, hold 5 s to reset\n");
		} else if (onoff_off && !s2_onoff_acted) {
			s2_onoff_acted = true;              /* this press already acted */
			s2EnterState(SM_S2_SHUTDOWN, din);  /* 24V OK -> shutdown */
		}
		break;

	case SM_S2_UPS:   /* T3 UPS mode (sequence.txt) */
		/* 市电恢复：直接回开机状态(T2)，K2 断、K3 通，其余保持 */
		if (isMainsOk(din)) {
			/* UPS -> AC：进 T5(UPS_RETURN)，PAC 保持关闭、PDC 跟随 Alive；
			 * 保留 PAC2(K5) 的序列状态，避免 K5 被重新走 3 s 延时 */
			{
				const uint8_t k5s = s2_k5_state;
				const int64_t k5m = s2_k5_ms;

				s2_keep_k5 = true;
		s2EnterState(SM_S2_UPS_RET, din);
				s2_k5_state = k5s;
				s2_k5_ms    = k5m;
			}
			break;
		}

		/* 两路 Alive 都变低 -> 300 ms 后进入关机状态，关闭所有输出 */
		{
			static int64_t low_since;
			const bool both_low = !isPcOn(din) && !isAppHostOn(din);

			if (both_low) {
				if (low_since == 0) {
					low_since = now;
				} else if ((now - low_since) >= (int64_t)SM_DC_OFF_DELAY_MS) {
					printk("S2 T3: both Alive low +300 ms -> shutdown, all outputs off\n");
					low_since = 0;
					s2EnterState(SM_S2_OFF_NO_MAINS, din);
					break;
				}
			} else {
				low_since = 0;
			}
		}

		/* Alive 一直有效：120 s 后强制关 PDC（与 S1 的 T5 逻辑一致） */
		{
	
			if (isPcOn(din) || isAppHostOn(din)) {
				if (s2_t3_hi_ms == 0) {
					s2_t3_hi_ms = now;
				} else if ((now - s2_t3_hi_ms) >= (int64_t)SM_SHUTDOWN_MS) {
					printk("S2 T3: Alive still valid after 120 s -> force off\n");
					s2_t3_hi_ms = 0;
					s2EnterState(SM_S2_OFF_NO_MAINS, din);
					break;
				}
			} else {
				s2_t3_hi_ms = 0;
			}
		}

		/* "如果没有关机操作，等待 15min 自动关机" */
		if ((now - s2_entry_ms) >= (int64_t)SM_UPS_AUTO_OFF_MS) {
			printk("S2 T3: 15 min without a shutdown command -> all off\n");
			s2EnterState(SM_S2_OFF_NO_MAINS, din);
		}
		/* 市电恢复 -> 回到 T2（本表"下一状态 T1 或 T2"）*/
		/* 市电恢复：不跳回 T2，仅由下方继电器逻辑切换 K2/K3 */
		break;

	case SM_S2_UPS_RET:   /* T5: UPS 返回态 */
	{
		static bool logged;
		if (!logged) {
			logged = true;
			printk("S2 T5: from_off=%d k5_state=%u\n",
			       (int)s2_t5_from_off, (unsigned)s2_k5_state);
		}


		/* 300ms 关 PDC / 120s 强制关，只对「关机来源」的 T5 生效；
		 * 开机来源的 T5 由下面 Alive 有效 -> 回 RUN。 */
		if (s2_t5_from_off) {
		if (!isPcOn(din) && !isAppHostOn(din)) {
			if (s2_t5_low_ms == 0) {
				s2_t5_low_ms = now;
			} else if ((now - s2_t5_low_ms) >= (int64_t)SM_DC_OFF_DELAY_MS) {
				printk("S2 T5: both Alive invalid +300 ms -> PDC off\n");
				s2_t5_low_ms = 0;
				s2EnterState(SM_S2_STANDBY, din);
				logged = false;
				break;
			}
		} else {
			s2_t5_low_ms = 0;
		}

		if (isPcOn(din) || isAppHostOn(din)) {
			if (s2_t5_hi_ms == 0) {
				s2_t5_hi_ms = now;
			} else if ((now - s2_t5_hi_ms) >= (int64_t)SM_SHUTDOWN_MS) {
				printk("S2 T5: Alive still valid after 120 s -> force PDC off\n");
				s2_t5_hi_ms = 0;
				s2EnterState(SM_S2_STANDBY, din);
				break;
			}
		} else {
			s2_t5_hi_ms = 0;
		}
		}

		if (!mains) {
			/* 关机/待机来源的 T5 再掉市电：直接全关（T1），
			 * 不进 UPS、不使能 K2。 */
			if (s2_t5_from_off) {
				s2EnterState(SM_S2_OFF_NO_MAINS, din);
			} else {
				s2_keep_k5 = true;
				s2EnterState(SM_S2_UPS, din);
			}
		} else if (!s2_t5_from_off && (onoff_on || isPcOn(din) || isAppHostOn(din))) {
			/* 只有「开机态进来的 T5」才允许回到开机状态 T2 */
			const uint8_t k5s = s2_k5_state;
			const int64_t k5m = s2_k5_ms;

			s2_keep_k5 = true;
		s2EnterState(SM_S2_RUN, din);
			s2_k5_state = k5s;
			s2_k5_ms    = k5m;
		} else if (onoff_on) {
			/* 关机态进来的 T5：按键仍应能开机 */
			s2_keep_k5 = false;
			s2_k5_state = 0U;
			s2EnterState(SM_S2_RUN, din);
		}
		break;
	}

	case SM_S2_SHUTDOWN:   /* T4 three-phase shutdown (items 9/10) */
		if (!mains) {
			/* T4 关机中掉市电：切到 UPS(T3) 继续等 Alive，
			 * Alive 一直有效 -> 120 s 强制；变低 -> 300 ms 关机 */
			/* Alive 都无效 -> 直接进 T1（全关），不进 UPS */
			if (!isPcOn(din) && !isAppHostOn(din)) {
				s2EnterState(SM_S2_OFF_NO_MAINS, din);
			} else {
				s2_t5_from_off = true;   /* 来源=关机态 */
				s2_keep_k5 = false;
				s2_k5_state = 0U;
				s2EnterState(SM_S2_UPS, din);
			}
		} else if (onoff_on) {
			if (!smCfgUnchanged(din)) {
				printk("S2: config changed since power-up -> power-on refused, hold 5 s to reset\n");
				break;
			}
			s2_keep_k5 = true;
		s2EnterState(SM_S2_RUN, din);
		}
		break;

	default:
		break;
	}

	/* Re-apply the current state's outputs every 1 ms (idempotent). */
	s2Output(s2_state, din);

	/* While the on/off key is held: indicator breathes at double frequency */
	indicatorSetBreathFast(onoff);

	/* Global indicators: PD10 = S2 system; PD5 = solo.
	 * The trolley LED (PD6) is driven per-state (only in T2/T3 now). */
	smPendSet(BIT64(DOUT_LED_S2_SYS_ON), true);
	smPendSet(BIT64(DOUT_LED_S2_SOLO_SYS), s2_solo);

	s2_prev_din = din;
	s2OutLog(s2_state);
	return s2_state;
}

bool smS2T4Done(void)
{
	return (s2_state == SM_S2_SHUTDOWN) &&
	       (s2_t4_phase == S2_T4_DC_OFF);
}
