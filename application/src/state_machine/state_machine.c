/*!
 * @file state_machine.c
 * @brief Top-level state machine - main-mode detection, dispatch, transition log
 *
 * Design:
 *   1. Main mode (+ the S2 solo sub-mode) is decided at power-on: the DIP
 *      pattern must hold SYSTEM_CONFIRM_MS (1s) to latch; a conflict latches the
 *      invalid error state. Once latched it is never re-evaluated while the unit
 *      is powered on (no runtime switching) - it is re-sampled only when the
 *      unit is shut down (enters T4), on SYSTEM_RESET, or after a power cycle.
 *   2. Invalid/conflicting DIP: enter no system and drive no output (safe state).
 *   2b. Trolley debounce: a valid level must hold TROLLEY_DEBOUNCE_MS (2s) to be
 *       treated as connected; an invalid level disconnects immediately.
 *   3. S1 system: fully delegated to sm_s1.c (T0~T4/RESET).
 *   4. S2 system: fully delegated to sm_s2.c (T0~T4/RESET).
 *   5. Only a "tick" API is exported: no query API, no host commands -
 *      state info is printed to the console on transitions.
 *      （STATEMACHINE: system -> … / S1: -> … / S2: -> …）
 *
 */
/*----------------------------------------------------------------------------*/

/* Zephyr */
#include <zephyr/kernel.h>
#include <zephyr/sys/reboot.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>

/* BSP */
#include "bsp_ain.h"    
#include "bsp_dio.h"    /* DOUT_LED_GRID_PWR_IN / DOUT_LED_UPS_IN */
#include "bsp_pwm.h"
#include "fan_ctrl.h"

/* Application */
#include "sensor.h"     /* sensorGetPhys() */
#include "indicator.h"  /* config-error / on-off-key indicator feedback */
#include "state_machine.h"
#include "sm_timing.h"
#include "ac_meter.h"
#include "sm_s1.h"
#include "sm_s2.h"
#include "terminal.h"   /* terminalIsQuiet(): silence logs during DFU */

/* ==================== Main mode (module-private) ==================== */

typedef enum {
	SYSTEM_NONE = 0,   /* invalid DIP: enter no system       */
	SYSTEM_S1,         /* S1 system                          */
	SYSTEM_S2,         /* S2 system (solo / classic)         */
} smSystem_t;

static smSystem_t g_system = SYSTEM_NONE;
static bool       g_system_locked;   /* true = main mode latched, no re-eval */

/* Pending main mode: a candidate DIP pattern is timed for SYSTEM_CONFIRM_MS */
static smSystem_t g_pending = SYSTEM_NONE;
static bool       g_pending_timing;
static int64_t    g_pending_ms;

/* Latched solo sub-mode (pj4): sampled with the main mode, never live-updated */
static bool g_solo;

/* SYSTEM_RESET edge detection: a reset re-arms the main-mode decision */
static bool g_prev_reset;

/* Previous sub-state: entering T4 (shutdown) re-arms the main-mode decision */
static int g_prev_state = -1;

/* Config-error SW reset: a >= 5 s on/off key hold (on release) re-arms the DIP
 * decision, matching the S1/S2 software-reset semantics. */
#define ERR_ONOFF_RESET_MS 5000

static bool    g_err_onoff_pressed;
static int64_t g_err_onoff_start_ms;
static bool    g_err_onoff_reset_armed;

static void configErrorOnOffTick(uint32_t din)
{
	if (!g_system_locked) {
		g_err_onoff_pressed     = false;
		g_err_onoff_reset_armed = false;
		return;
	}

	const bool    onoff = isOnOffActive(din);
	const int64_t now   = k_uptime_get();

	if (onoff && !g_err_onoff_pressed) {          /* low->high: pressed */
		g_err_onoff_pressed     = true;
		g_err_onoff_start_ms    = now;
		g_err_onoff_reset_armed = false;
	} else if (onoff && g_err_onoff_pressed) {
		/* PPT-section 21 reset behaviour: acts at 5.0 s while STILL PRESSED
		 * (the old code waited for the release), and only once per press. */
		if ((now - g_err_onoff_start_ms) >= ERR_ONOFF_RESET_MS &&
		    !g_err_onoff_reset_armed) {
			g_err_onoff_reset_armed = true;

			/* Software reset: unlock and re-sample the DIP pattern. */
			g_system_locked  = false;
			g_pending        = SYSTEM_NONE;
			g_pending_timing = false;
			g_prev_state     = -1;
			if (!terminalIsQuiet()) {
				printk("STATEMACHINE: config-error SW reset -> re-detect\n");
			}
		}
	} else if (!onoff && g_err_onoff_pressed) {   /* high->low: released */
		g_err_onoff_pressed = false;
	}
}

/* Trolley debounce state */
static bool    g_trolley_conn;      /* debounced connected state */
static bool    g_trolley_timing;
static int64_t g_trolley_since;

/* Per tick: hold TROLLEY_DEBOUNCE_MS to connect; an invalid level disconnects now */
static void trolleyDebounce(uint32_t din)
{
	const bool raw = isTrolleyConnected(din);

	if (!raw) {
		g_trolley_conn   = false;
		g_trolley_timing = false;
		return;
	}
	if (g_trolley_conn) {
		return;   /* already connected, keep */
	}
	if (!g_trolley_timing) {
		g_trolley_timing = true;
		g_trolley_since  = k_uptime_get();
	} else if ((k_uptime_get() - g_trolley_since) >= TROLLEY_DEBOUNCE_MS) {
		g_trolley_conn = true;   /* valid for 2 s -> connected */
	}
}

bool isTrolleyConnectedDebounced(void)
{
	return g_trolley_conn;
}

bool isSoloConfigLatched(void)
{
	return g_solo;
}

static const char *systemName(smSystem_t sys)
{
	switch (sys) {
	case SYSTEM_S1: return "S1";
	case SYSTEM_S2: return "S2";
	default:        return "none (invalid dip)";
	}
}

/* Set when the DIP pattern no longer matches the running mode at shutdown;
 * sequence.txt T4: "不一致需强制 reset" (done after the outputs are cut). */
static bool g_cfg_mismatch;

bool smT0DelayDone;

uint64_t sm_pend_relay, sm_pend_led, sm_pend_drv;


/* ---- Digital input change log ----
 * 打印所有输入信号的边沿（含变高与变低），例如 Alive 掉下去也会打印。
 * 只在有变化时输出：DIN 0x.. +±bit 变化明细。 */
static void smDinLog(uint32_t din, const char *sys)
{
	static uint32_t prev;
	static bool     valid;

	struct { int bit; const char *name; } const tab[] = {
		{ DIN_GRID_MAIN_RELAY_STATUS, "grid_main_relay" },
		{ DIN_ME_BOX_ERROR,           "mains_ok"        },
		{ DIN_FAULT0, "fault0" }, { DIN_FAULT1, "fault1" },
		{ DIN_FAULT2, "fault2" }, { DIN_FAULT3, "fault3" },
		{ DIN_FAULT4, "fault4" }, { DIN_FAULT5, "fault5" },
		{ DIN_FAULT6, "fault6" }, { DIN_TEMP_ALERT, "temp_alert" },
		{ DIN_LED_PWR_24_ON,          "led_pwr_24_fb"   },
		{ DIN_SYSTEM_RESET,           "SYSTEM_RESET"    },
		{ DIN_S1_SYSTEM_CONFIG,       "S1_CFG"          },
		{ DIN_S2_SYSTEM_CONFIG,       "S2_CFG"          },
		{ DIN_SOLO_SYSTEM_CONFIG,     "SOLO_CFG"        },
		{ DIN_TROLLEY_CONNECTED,      "TROLLEY_CONN"    },
		{ DIN_APP_HOST_ON,            "APP_HOST_ALIVE"  },
		{ DIN_SMART_WHS_INDICATE,     "smart_whs"       },
		{ DIN_DRAWER_INDICATE,        "drawer"          },
		{ DIN_SMART_CTRL_WHS_SEARCH,  "smart_ctrl_whs"  },
		{ DIN_IS_PC_ON,               "IS_PC_ALIVE"     },
	};

	if (valid && din == prev) {
		return;
	}

	if (!valid) {
		valid = true;
		prev  = din;
		printk("%s DIN: 0x%08X (initial)\n", sys, din);
		return;
	}

	const uint32_t diff = din ^ prev;
	char buf[160];
	size_t off = 0;

	buf[0] = '\0';
	for (size_t i = 0; i < ARRAY_SIZE(tab); i++) {
		const uint32_t m = BIT((uint32_t)tab[i].bit);

		if ((diff & m) == 0U) {
			continue;
		}
		off += (size_t)snprintk(buf + off, sizeof(buf) - off, "%s%s ",
					((din & m) != 0U) ? "+" : "-", tab[i].name);
		if (off >= sizeof(buf)) {
			break;
		}
	}
	printk("%s DIN: 0x%08X (%s)\n", sys, din, buf);
	prev = din;
}

/* ==================== State numbering ==================== */
/* Both state machines keep the same numbering for T0..T4 (see sm_s1.h/sm_s2.h),
 * so one test covers S1 and S2 alike. */
BUILD_ASSERT((int)SM_S1_STANDBY == (int)SM_S2_STANDBY &&
	     (int)SM_S1_RUN == (int)SM_S2_RUN &&
	     (int)SM_S1_UPS == (int)SM_S2_UPS &&
	     (int)SM_S1_SHUTDOWN == (int)SM_S2_SHUTDOWN,
	     "S1 and S2 state numbering must match");

/* ==================== Lifecycle ==================== */

void stateMachineInit(void)
{

	g_system = SYSTEM_NONE;
	g_system_locked = false;
	g_solo = false;
	g_prev_reset = false;
	g_prev_state = -1;

	printk("STATEMACHINE: init\n");
}

void stateMachineTick(void)
{
	/* 缓冲从"当前生效的位图"开始：本轮没有写到的位保持原值。
	 * 这样 T2 的 100 ms 错峰窗口"不写继电器"就真的保持上一状态，
	 * 不会像原来从 0 开始那样把继电器全清掉。 */
	{
		const uint64_t cur = bspDoutGetBitmap();

		sm_pend_relay = cur & SM_RELAY_ALL;
		sm_pend_led   = cur & SM_LED_ALL;
		sm_pend_drv   = cur & SM_DRV_ALL;
	}

	const uint32_t din = bspDinGetBitmap();   /* one input snapshot per tick */

	/* 指示灯模式变化单独打印一行（例如开机 20 s 后 2Hz -> 长亮） */
	{
		static int         prev_mode = -1;
		static const char *prev_name = "-";
		const int          mode = (int)indicatorGetMode();
		const char        *name = indicatorGetModeName();

		if (mode != prev_mode) {
			printk("SM ind=%s (was %s)\n", name, prev_name);
			prev_mode = mode;
			prev_name = name;
		}
	}

	/* 输入信号边沿日志：变高和变低都会打印（含 Alive 掉下去） */
	smDinLog(din, (g_system == SYSTEM_S2) ? "S2" : "S1");

	/* Main-mode decision (S1/S2 + solo):
	 *   - The DIP pattern is sampled once per power-on/reset and latched. While
	 *     the unit is powered on a DIP change keeps the current mode (no live
	 *     switch); a new pattern only takes effect after a reset / power cycle.
	 *   - A candidate must hold SYSTEM_CONFIRM_MS before it is latched. A
	 *     conflicting pattern (both active / both inactive / solo with S1)
	 *     latches the invalid error state.
	 *   - SYSTEM_RESET rising edge re-arms the decision, so a corrected DIP also
	 *     takes effect after a reset without a power cycle. */
	const bool cfg_s1   = (din & BIT(DIN_S1_SYSTEM_CONFIG))   != 0U;
	const bool cfg_s2   = (din & BIT(DIN_S2_SYSTEM_CONFIG))   != 0U;
	const bool cfg_solo = (din & BIT(DIN_SOLO_SYSTEM_CONFIG)) != 0U;
	const bool reset    = isResetActive(din);

	if (reset && !g_prev_reset && g_system_locked) {
		g_system_locked  = false;      /* reset -> re-sample the DIP pattern */
		g_pending        = SYSTEM_NONE;
		g_pending_timing = false;
		if (!terminalIsQuiet()) {
			printk("STATEMACHINE: reset -> re-detect\n");
		}
	}
	g_prev_reset = reset;

	if (!g_system_locked) {
		/* Decision:
		 *   s1 && !s2 && !solo -> S1
		 *   !s1 &&  s2         -> S2 (solo selects solo/classic inside S2)
		 *   anything else (both active / both inactive / s1 with solo) -> invalid
		 * NOTE: solo additionally vetoes S1 (avoids S1/solo coupling); if solo turns
		 *       active inside the 1 s window, 'want' becomes NONE and the timer restarts. */
		smSystem_t want;

		/* PPT-section 16 rules 1 / 2:
		 *   only S1 enabled -> S1 branch, the Solo/classic jumper is NEGLECTED
		 *   only S2 enabled -> S2 branch, solo/classic from pj4
		 *   both or neither -> invalid (5.0 Hz blink) */
		if (cfg_s1 && !cfg_s2) {
			want = SYSTEM_S1;
		} else if (!cfg_s1 && cfg_s2) {
			want = SYSTEM_S2;
		} else {
			want = SYSTEM_NONE;
		}

		if (want != g_pending || !g_pending_timing) {
			g_pending        = want;     /* new candidate: restart the 1 s timer */
			g_pending_timing = true;
			g_pending_ms     = k_uptime_get();
		} else if ((k_uptime_get() - g_pending_ms) >= SYSTEM_CONFIRM_MS) {
			const smSystem_t prev      = g_system;
			const bool       solo_prev = g_solo;

			g_system        = want;      /* held 1 s -> latch (NONE = error) */
			/* Solo only has meaning under S2 (PPT-16 rule 1: with S1 the
			 * solo/classic jumper is neglected); do not keep a stale value. */
			g_solo          = (want == SYSTEM_S2) ? cfg_solo : false;
			g_system_locked = true;

			/* Print the mode before entering the sub-state so the log order is
			 * "STATEMACHINE: system -> S1" then "S1: -> STANDBY ..." */
			if (!terminalIsQuiet()) {
				printk("STATEMACHINE: system -> %s\n", systemName(want));
			}

			/* Re-enter only when the configuration really changed: after a reset /
			 * shutdown that keeps the same mode, the sub-state machine keeps its
			 * own state and must not be restarted. */
			if (want != prev || (want == SYSTEM_S2 && cfg_solo != solo_prev)) {
				switch (want) {
				case SYSTEM_S1: smS1Enter(); break;
				case SYSTEM_S2: smS2Enter(); break;
				default:        break;   /* invalid DIP: latched error state */
				}
			}
		}
	}

	/* Trolley debounce (once per tick; sm_s1/sm_s2 read it via the API) */
	trolleyDebounce(din);

	int state = -1;   /* current sub-state of this tick */

	switch (g_system) {
	case SYSTEM_S1:
		state = (int)smS1Tick(din);
		break;

	case SYSTEM_S2:
		state = (int)smS2Tick(din);
		break;

	case SYSTEM_NONE:
		/* Invalid/conflicting DIP (latched) or decision not finished: drive
		 * nothing (safe state). */
		doutWrite(SM_RELAY_ALL, 0);
		doutWriteKeep(SM_LED_ALL, 0, LED_TROLLEY_CONNECTED);
		doutWriteKeep(SM_DRV_ALL, 0, DRV_TROLLEY_EN | DRV_TRL_MU_IS_PC | DRV_TRL_MU_MCU);

		/* A >= 5 s on/off hold is a software reset (re-samples the DIP). */
		configErrorOnOffTick(din);

		/* 配置错误时按开机键：LED 指示当前（错误）状态，并提示原因。 */
		{
			static bool prev_key;
			const bool  key = isOnOffActive(din);

			if (key && !prev_key) {
				printk("STATEMACHINE: config error, power-on ignored (fix DIP / hold 5 s to reset)\n");
			}
			prev_key = key;
		}

		if (g_system_locked) {
			/* Latched config error: 5.0 Hz blinking of the system ON/OFF
			 * LED (PPT-section 16 rules 3 / 4). Clearly distinct from the
			 * standby breathing. Only a reset / power cycle leaves this
			 * state. */
			indicatorSetMode(INDICATOR_BLINK_5HZ);
		}
		break;
	}

	/* ---- Fan control ----
	 * Requirement item 13: temperature driven (40 C on / 35 C off, fixed
	 * 50 % duty) and NOT tied to the on/off state any more. The power-on
	 * self test is started by fanCtrlInit(): both fans, 4 s, full speed. */
	fanCtrlUpdate();

	/* sequence.txt T4 + 配置异常: 输出已全部关断后再复位，避免中途断电 */
	if (g_cfg_mismatch && g_system_locked &&
	    ((g_system == SYSTEM_S1 && smS1T4Done()) ||
	     (g_system == SYSTEM_S2 && smS2T4Done()))) {
		printk("STATEMACHINE: force reset (config changed during shutdown)\n");
		k_msleep(20);
		sys_reboot(SYS_REBOOT_COLD);
	}

	/* ---- Grid/UPS indicators (PD2/PD3, global) ----
	 * 只看输入市电信号 ME_BOX_ERROR：
	 *   有市电 -> GRID 灯亮、UPS 灯灭
	 *   无市电 -> GRID 灯灭、UPS 灯亮
	 * 之前额外要求 24V(PA6) > 2.2V，24V 轨为 0 时会被误判成"没市电"，
	 * 导致 AC 模式下 UPS_IN 灯也亮。 */
	/* 按需求：GRID / UPS 两颗灯互补，且绑定 ME_BOX_ERROR：
	 *   ME_BOX 表示市电(AC) -> GRID 亮、UPS 灭
	 *   ME_BOX 表示 UPS      -> GRID 灭、UPS 亮
	 * 这两个位只在这里写（已从各状态的 LED 集合里移除），
	 * 否则两个写入者会打架导致爆闪。 */
	const bool mains_ok = isMainsOk(din);

	sm_pend_led = (sm_pend_led & ~LED_GRID_PWR_IN) | (mains_ok ? LED_GRID_PWR_IN : 0ULL);
	sm_pend_led = (sm_pend_led & ~LED_UPS_IN) | ((!mains_ok) ? LED_UPS_IN : 0ULL);

	/* 软件复位（按键 5 s）与硬件复位都必须让配置重新检测，
	 * 否则复位后 g_system 仍是旧值，开机时 smCfgUnchanged() 永远为 false。 */
	if ((state == (int)SM_S1_SW_RESET) || (state == (int)SM_S1_RESET)) {
		if (g_system_locked) {
			g_system_locked  = false;
			g_pending        = SYSTEM_NONE;
			g_pending_timing = false;
			printk("STATEMACHINE: reset -> re-detect config\n");
		}
	}

	/* 配置变化不再自动重采样：开机前发现 DIP 与锁存模式不一致时，
	 * smCfgUnchanged() 会拒绝开机，必须按 5 s 复位重新检测后才生效。 */

	/* NOTE: LED_PWR_24V_ON / LED_PAC230V_ON are driven only by the per-state
	 * LED set in sm_s1/sm_s2. Writing them here as well made the two writers
	 * fight every 1 ms tick, which the operator saw as a flickering
	 * ("爆闪") panel LED. */

	/* 配置变化（S1/S2 或 S2 的 solo/classic）：用 5 Hz 指示故障状态，
	 * 直到 5 s 复位重新检测后才恢复原指示。 */
	if (g_system_locked && !smCfgUnchanged(din)) {
		indicatorSetMode(INDICATOR_BLINK_5HZ);
	}

	/* ---- TC 直接控制信号：只跟小车连接状态有关，与开关机无关 ----
	 * 1) K01=trolley_enable_drv  4) V367 LED_TROLLEY_CONNECTED
	 * 5) TRL_MU_CONN_ISPC（以及 S2 的 TRL_MU_CONN_MCU）
	 * 在所有状态（含待机/关机/UPS/T1/复位/错误态）都按连接状态驱动。 */
	{
		const bool trl = isTrolleyConnectedDebounced();

		sm_pend_led = (sm_pend_led & ~LED_TROLLEY_CONNECTED) | (trl ? LED_TROLLEY_CONNECTED : 0ULL);
		sm_pend_drv = (sm_pend_drv & ~DRV_TROLLEY_EN) | (trl ? DRV_TROLLEY_EN : 0ULL);
		sm_pend_drv = (sm_pend_drv & ~DRV_TRL_MU_IS_PC) | (trl ? DRV_TRL_MU_IS_PC : 0ULL);
		sm_pend_drv = (sm_pend_drv & ~DRV_TRL_MU_MCU) | (((g_system == SYSTEM_S2) && trl) ? DRV_TRL_MU_MCU : 0ULL);
	}

	/* ---- IS_PC / APP_HOST indicators (PD7/PD12, global) ----
	 * 只有在开机（T2 运行）、UPS（T3）或关机过程（T4，PC 还在关）时才
	 * 跟随 Alive 输入点亮；待机/复位等状态下必须熄灭，否则上电后只要
	 * Alive 有效就会亮，看起来像已经开机。 */
	const bool pc_leds_live = (state == (int)SM_S1_RUN) ||
				  (state == (int)SM_S1_UPS) ||
				  (state == (int)SM_S1_SHUTDOWN);

	sm_pend_led = (sm_pend_led & ~LED_IS_PC_ON) | ((pc_leds_live && isPcOn(din)) ? LED_IS_PC_ON : 0ULL);
	sm_pend_led = (sm_pend_led & ~LED_APP_HOST_ON) | ((pc_leds_live && isAppHostOn(din)) ? LED_APP_HOST_ON : 0ULL);

	/* ---- Shutdown (T4) re-arms the DIP decision ----
	 * A DIP change while the unit is powered on must not switch the system;
	 * once it has been shut down the configuration is sampled again, so the next
	 * power-on uses the new pattern (or reports a config error). */
	const bool shutdown = (state == (int)SM_S1_SHUTDOWN) ||
			      (state == (int)SM_S2_SHUTDOWN);

	if (shutdown && g_prev_state != state && g_system_locked) {
		/* PPT-section 16 rule 6: at power-off the configuration jumpers are
		 * re-checked against the running SW branch. If they were changed
		 * while running, the system PC must be warned and offered the
		 * 10 s countdown dialog - that needs the PC link (Ethernet) and is
		 * not implemented yet, so it is only logged here. */
		const bool live_s1 = (din & BIT(DIN_S1_SYSTEM_CONFIG)) != 0U;
		const bool live_s2 = (din & BIT(DIN_S2_SYSTEM_CONFIG)) != 0U;
		const bool same    = ((g_system == SYSTEM_S1) && live_s1 && !live_s2) ||
				     ((g_system == SYSTEM_S2) && !live_s1 && live_s2);

		if (!same) {
			/* sequence.txt T4: "关机时需检测与开机时的系统配置是否一致，
			 * 不一致需强制 reset" - the reset is deferred until the
			 * shutdown has finished (all outputs already cut). */
			g_cfg_mismatch = true;
			if (!terminalIsQuiet()) {
				printk("STATEMACHINE: config jumpers changed while running "
				       "-> force PDM reset after shutdown\n");
			}
		} else {
			g_cfg_mismatch = false;
		}

		g_system_locked  = false;
		g_pending        = SYSTEM_NONE;
		g_pending_timing = false;
		if (!terminalIsQuiet()) {
			printk("STATEMACHINE: shutdown -> re-detect\n");
		}
	}
	g_prev_state = state;
	/* 统一提交：一个 tick 只写一次，三组一起刷到 GPIO */
	bspDoutWriteGroup(SM_RELAY_ALL, sm_pend_relay);
	bspDoutWriteGroup(SM_LED_ALL,   sm_pend_led);
	bspDoutWriteGroup(SM_DRV_ALL,   sm_pend_drv);

}

/*! true if the live DIP still matches the latched system mode */
bool smCfgUnchanged(uint32_t din)
{
	if (!g_system_locked) {
		return false;
	}
	const bool s1   = (din & BIT(DIN_S1_SYSTEM_CONFIG))   != 0U;
	const bool s2   = (din & BIT(DIN_S2_SYSTEM_CONFIG))   != 0U;
	const bool solo = (din & BIT(DIN_SOLO_SYSTEM_CONFIG)) != 0U;

	if (!(((g_system == SYSTEM_S1) && s1 && !s2) ||
	      ((g_system == SYSTEM_S2) && !s1 && s2))) {
		return false;
	}
	/* S2 的 solo/classic 也是配置的一部分：变了同样必须复位后才生效 */
	if (g_system == SYSTEM_S2 && solo != g_solo) {
		return false;
	}
	return true;
}
