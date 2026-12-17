/*!
 * @file sm_timing.h
 * @brief Shared timing constants for the UPS / shutdown sequences
 *
 * Values are taken from the "remain problems till 2026.12.03" sheet
 * (2026-12-09 revision) and PPT-section 16/21/22. Requirement references are
 * given per constant so the spec can be traced.
 */
/*----------------------------------------------------------------------------*/
#ifndef SM_TIMING_H
#define SM_TIMING_H

/* ---- Configuration re-check (standby) ---- */
#define SM_CFG_RECHECK_MS   200U   /* DIP must differ stably this long */

/* ---- T0 standby: K3/K10 close 10 s after PDM power-up ---- */
#define SM_T0_RELAY_DELAY_MS 10000U

/* ---- On/off key (sequence.txt, 源表第48-49行) ----
 *   OFF -> ON : System ON activated after 250 ms of press (acts while pressed)
 *   ON  -> OFF: System OFF activated on release, if pressed >= 250 ms
 *   reset     : PDM reset at 5.0 s of continuous press (acts while pressed);
 *               in the OFF state the 250 ms power-on happens first. */
#define SM_KEY_ON_MS        250U   /* > 0.25 s -> power ON immediately, no release */
#define SM_KEY_OFF_MS       500U
#define SM_KEY_RESET_MS    5000U   /* > 5 s software reset (acts on release) */

/* ---- Power-on process (requirement item 2, PPT-21 "Default 20s") ---- */
#define SM_POWERON_MS      20000U   /* 2.0 Hz LED blink window after power-on */

/* ---- Alive feedback (requirement item 8) ----
 * No explicit value in the sheet; defined as the end of the 20 s power-on
 * window: Alive must be high by then, otherwise the outlet is cut and
 * Site_ON is driven low (abnormal sequence 01 / 05). */
#define SM_ALIVE_ON_MS     SM_POWERON_MS

/* ---- Shutdown (requirement items 9 / 10 / 11) ---- */
#define SM_ALIVE_OFF_MS    60000U   /* per PC: Alive must go low within 60 s */
#define SM_SHUTDOWN_MS    120000U   /* total: 120 s, then force DC off
                                     * (item 11(5): "则 120s 以后直接关机") */
#define SM_DC_OFF_DELAY_MS   300U   /* item 9 (2026-12-10 update): the AC side may
                                     * be cut first, but the DC outputs are all cut
                                     * 300 ms AFTER both Alive signals are low */

/* ---- T3 UPS standby (sequence.txt) ----
 * "如果没有关机操作，等待 15min 自动关机" */
#define SM_UPS_AUTO_OFF_MS 900000U   /* 15 min */

/* ---- TypeC PD (requirement item 11(4) / 14(5)) ----
 * The sheet writes "切断UPS输入；(TypeC PD充电设置10min)" - i.e. "PD charge
 * setting = 10 min" is the PARAMETER NAME, and its current value is 0 min
 * (confirmed 2026-12-10). With 0 there is no grace period: the PD port is cut
 * together with every other output in the DC_OFF phase, so no extra timer is
 * needed here. Kept as a single constant in case the parameter is ever set to
 * a non-zero value. */
#define SM_PD_GRACE_MS         0U   /* 0 = cut the PD port with everything else */

/* ---- Power-up staggering inside T2 (sequence.txt K column) ----
 * "已供电时：各 EFUSE 延时 100 ms，K4/K5 最后使能延时 3 s，
 *  其他 PAC 继电器延时 100 ms；未供电则直接使能" */
#define SM_EFUSE_STAGGER_MS  100U
#define SM_PAC_OTHER_MS      100U
#define SM_PAC_STAGGER_MS   3000U   /* K4->K5 / S2 K5: +3 s */

#endif /* SM_TIMING_H */
