# 需求优化建议（依据 2026.12.09 最新表 + PPT-16/21/22）

基线：`stable/v0.2.10`（`e16c3d2`）
说明：需求表第 1 条（LED 上电短暂熄灭）按要求不改；以下为第 2~14 条。

---

## 0. 先立三个"单一控制点"

现在 `Alive` 既当输入又当使能，`PC 插座`在 T0/T2/T3/T4 各写一遍，
导致第 6/9/11/12/14 条互相矛盾、改一处坏一处。建议先分层：

```
bsp (dout/ain/pwm)
   ↑
sm_pc_rail.c      PC 插座 + Site_ON 的唯一控制点
sm_fan.c          风扇 + 温度（新增）
sm_ups.c          T3 的 UPS 关机序列（S1/S2 共用，参数化）
   ↑
sm_s1.c / sm_s2.c  只负责状态迁移，不直接写 K9/K11/K13/DRV_*
```

**收益**：后面 5 条需求都只改这三个文件，S1/S2 行为不会分叉。

---

## 第 2 条 · 开关机过程 2.0 Hz 快闪

**现状**：`indicator.c` 只有 `ON / OFF / BREATH(4 s)`；
`indicatorSetBreathFast()` 只是把呼吸周期减半（≈0.5 Hz），且只用于按键按住期间。

**建议**：

```c
/* indicator.h */
typedef enum { INDICATOR_OFF, INDICATOR_ON, INDICATOR_BREATH,
               INDICATOR_BLINK_2HZ,    /* 500 ms：开机 20 s / 关机过程 */
               INDICATOR_BLINK_5HZ }   /* 200 ms：配置错误（PPT-16）*/
               indicatorMode_t;
```
- `BLINK_2HZ`：`250 ms` 亮（1500 mV）/ `250 ms` 灭（0 mV），方波，不做渐变；
- 用 `AOUT_PWR_ON_OFF`（PA5）输出，和呼吸共用同一路 DAC。

**接入点**：`sm_s1.c::s1OutputRun` 前 20 s、`s1OutputShutdown` 全程 → `BLINK_2HZ`。

---

## 第 3 条 · 开关机信号（PPT-21，数值全错）

**现状 vs 规格**：

| 项 | 规格 | 现状 |
|---|---|---|
| 开机 | **250 ms 按下即动作** | `S1_ONOFF_MIN_MS 500`，**松手**才动作 |
| 关机 | **250 ms 松手动作** | 500 ms 松手 |
| 复位 | **5.0 s 按住即动作** | 5 s **松手**才动作 |
| OFF 态 | 250 ms 先开机 → 5 s 复位 | 5 s 只复位 |

**建议**（`sm_s1.c` / `sm_s2.c` 同步改，建议抽到 `sm_key.c`）：

```c
#define SM_KEY_ON_MS     250U
#define SM_KEY_OFF_MS    250U
#define SM_KEY_RESET_MS 5000U

/* 每 1 ms tick：
 *  held = now - press_start
 *  1) held >= 5000 → 立刻复位（不等松手），清 armed
 *  2) 状态为 OFF(T0/T4/off) 且 held >= 250 → 立刻开机（不等松手），置 acted
 *  3) 释放沿 且 held >= 250 且 状态为 ON(T2/T3) 且 !acted → 关机
 */
```
**注意**：第 2 步"按下即开机"会让"按住 5 s 复位"变成
"先开机、再复位"，这正是 PPT-21(续) 的时序 ✓ —— 实现时不要因为 `acted` 而阻止 5 s 复位。

---

## 第 4 条 · 系统配置信号（PPT-16）

**需要三处检查，目前只有第一处（上电锁存）**：

| 时机 | 规格 | 现状 |
|---|---|---|
| 上电 | 非法组合（S1&S2 都使能/都不使能）→ **5.0 Hz 闪** | 有 error 状态，但用 **2 s 呼吸** ✗ |
| 开机时 | 跳线与运行分支不一致 → **5.0 Hz 闪** | ❌ 无 |
| 运行中 | **不检查** | ✅ 符合 |
| 关机时 | 不一致 → **通知 PC + 10 s 倒计时弹窗** | ❌ 无 |

**建议**：
1. error 状态指示从 `BREATH+fast` 改成 `INDICATOR_BLINK_5HZ`（一行改动）；
2. 新增 `smConfigCheckAtPowerOn()`：比较"上电锁存的 DIP"与"当前运行的 g_system"，
   不一致则拒绝进 T2、进 error 状态；
3. 关机时检查：当前无以太网，**先只做本地指示（5 Hz 闪）+ 串口日志**，
   把"通知 PC / 10 s 倒计时"留到以太网通了再做（记为 TODO）。

---

## 第 5 条 · Pilot connect（PPT-22）

**现状**：`DIN_TROLLEY_CONNECTED` 2 s 去抖 ✓；TC 相关输出**只在 T2/T3 驱动** ✗。

**规格**：TC 的 6 个信号分两类（详见 `ppt_spec_extract.md`）：

| 类 | 信号 | 要求 |
|---|---|---|
| 🟡 直接控制 | **K01=PH1 `trolley_enable_drv`**、**S2 PAC2=K5**、**S2 AppHost_Site_ON=PJ12** | **与开关机无关**，跟随 TC 连接 |
| 开机才输出 | LED V367、TRLY&MU CONN MCU/ISPC、**S1 PAC1/PAC2 = K4/K5** | 关机态保持不输出 |

**建议**：
1. 新增 `smTcSignals()`（独立于状态机状态），在每个 tick 里按
   `isTrolleyConnectedDebounced()` 直接驱动 🟡 三条 + 去抖延时；
2. 把 🟡 三条从 `s1OutputRunTrolley()` / `s2Output*` 里移出去（避免被状态覆盖）；
3. 断电时的关断仍可"立即"，但**不要**在 T0/T4 里把 🟡 清掉。

> **冲突待确认**：`S1逻辑功能测试.md` 说 PAC1/PAC2(K4/K5) 由 TROLLEY 2 s 延时门控；
> PPT-22 说它们是"开机状态才输出"。两者冲突，需产品确认（影响第 7 条）。

---

## 第 6 条 · S1 待机时 PDC3/PDC6 直接带电 ★

**已定位**：`pin_config.xlsx` Sheet2 → **PDC3=K9，PDC6=K11**；
`s1OutputStandby()` 在 T0 就 `relay |= (K9 | K11)`。

**建议**：

```c
static void s1OutputStandby(uint32_t /*din*/)
{
    /* T0 只闭合 K3|K10；不驱动任何 PC 插座，也不因 Alive 高而闭合 */
    doutWrite(SM_RELAY_ALL, S1_STANDBY_RELAY);
    doutWrite(SM_LED_ALL, LED_GRID_PWR_IN | LED_S1_SYS_ON | LED_PWR24V_ON |
                          LED_CP24V_ON | LED_PAC230V_ON);
    doutWrite(SM_DRV_ALL, DRV_MAINS_CONNECTED_MCU | DRV_MAINS_CONNECTED_IS_PC);
    indicatorSetMode(INDICATOR_BREATH);
}
```
同时删掉 `s1UpdateOdLatch/s1PcLatched/s1AppHostLatched` 这套"Alive 当使能"的逻辑，
改为只在 `sm_pc_rail.c` 里用 Alive 做**反馈**（见第 8 条）。

---

## 第 7 条 · PAC1/PAC2 延时 2 s 上电

**映射**：**PAC1=K4，PAC2=K5**；现状 `S1_K45_STEP_MS = 10`，且**只在 trolley 连接时才闭合**。

**建议**：

```c
#define SM_PAC_STAGGER_MS 2000U

/* 上电序列（T2 进入时启动）：
 *   t=0     : K4 (PAC1) 闭合
 *   t=2000  : K5 (PAC2) 闭合
 * 关断：立即（同时断开，避免 PC/负载悬空）
 */
static void s1OutputRunPac(void)
{
    const int64_t dt = k_uptime_get() - s1_entry_ms;
    bool k4 = true;
    bool k5 = (dt >= SM_PAC_STAGGER_MS);
    bspDoutSetBitmap(K4, k4);
    bspDoutSetBitmap(K5, k5);
}
```
**并把 K4/K5 的使能条件从"trolley"改为"T2 + 上电序列"**（依据 PPT-22 第 6 条）。

---

## 第 8 条 · 无 Alive 反馈 → 关 PC 插座 + Site_ON 拉低

**现状**：无任何超时判定。

**建议**（`sm_pc_rail.c`）：

```c
#define SM_ALIVE_TIMEOUT_MS 20000U   /* 待确认 */

typedef struct {
    bool    on_cmd;        /* 已下发的供电命令 */
    int64_t on_cmd_ms;
    bool    alive_ok;
    bool    fault;         /* abnormal sequence 01/05 */
} sm_pc_rail_t;

/* 每 tick：
 *  if (on_cmd && !alive_ok && now - on_cmd_ms > TIMEOUT) {
 *      fault = true;
 *      k9 = k11 = false;          // IS_PC 插座断电
 *      drv_is_pc_site = false;    // Site_ON 拉低
 *      printk("abnormal sequence 01\n");
 *  }
 */
```
**AppHost 同理（K13 / DRV_APP_HOST → abnormal sequence 05）**。

**待确认**：超时是否 20 s（表里写"开机默认 20 s"）？一路超时是只关该路还是全关？

---

## 第 9 条 · 关机必须等两台电脑都关完才断电源（需求已更新 ★）

**最新文字**（黄色高亮行）：

> 两个 Alive 信号全部为低电平后，再关闭与电脑相关的电源。
> **交流可以预先关闭，直流要等到两个电脑关闭后（等 100 ms 延迟后），直流电源输出全部关闭。**

**⇒ 关机顺序应为**：

```
① 交流（PAC/AC 侧）可以立即关闭            ← 与现状"一起关"不同
② 两个 Alive 全低 → 延时 100 ms
③ 关闭所有直流输出（PDC1~PDC7、CP24V 等）
```

**建议**：T4 拆成三个子阶段，用一个小的 `phase` 变量：

```c
enum { T4_AC_OFF, T4_WAIT_ALIVE, T4_DC_OFF };
/* AC_OFF   : 断 K2/K4/K5/K6/K7 等交流继电器，PC 插座保持
 * WAIT     : 等 !isPcOn && !isAppHostOn，超时 120 s
 * DC_OFF   : 再等 100 ms → 断 K8_1/K8_2/K9~K13
 */
```

---

## 第 10 条 · 一台电脑不关 → 2×60 s 后强制关机

**建议**：`T4_WAIT_ALIVE` 阶段加硬超时：

```c
#define SM_SHUTDOWN_FORCE_MS (2U * 60U * 1000U)
if (now - t4_enter_ms >= SM_SHUTDOWN_FORCE_MS) {
    printk("abnormal sequence 03: force DC off\n");
    phase = T4_DC_OFF;
}
```
**仍待产品确认**：2×60 s 并行还是每台 60 s 串行？（表里带问号）

---

## 第 11 条 · S1 UPS 切换与关机过程 ★★★

**需求（含新增）**：

```
(3) 网电源断开、UPS 切入 → ISPC_site_ON / AppHost_Site_ON 拉低 → 自动关机
(4) 完成关机后切断 UPS 输入（TypeC PD 充电设置 10 min）
(5) 错误处理：执行关机后 Alive 一直不低 → 120 s 后强制（abnormal sequence 03）
```

**现状**：`s1OutputUps()` 在市电丢失后**反而把 Site_ON 拉高**并保持供电，
且 `SM_S1_UPS` 只有"市电恢复→T0"和"按键→T1"两个出口。

**建议**：把 T3 重写成"UPS 供电 + 关机序列"：

```c
/* 进入 T3 立即：
 *   Site_ON 两路 = 0
 *   LED = BLINK_2HZ
 *   保持 K2|K10 + PC 插座(K9|K11|K13) 供电
 * 出口：
 *   两路 Alive 全低          → T4_DC_OFF 阶段 → 全断（含 UPS 输入）
 *   120 s 超时               → 同上 + abnormal sequence 03
 *   市电恢复                 → T0（不自动回到 T2）
 */
```
**TypeC PD 10 min**：切断 UPS 输入后，PD 口保持 10 min 再关（或按
`tps25762` 的关断命令），需要单独一个 `sm_pd_grace` 定时器。

---

## 第 12 / 14 条 · S2 的 UPS 行为（**已被第 14 条取代**）

**第 14 条新备注（红字）**：

> **"禁止为 S2 做两个版本，一个是网电源切断进入关机模式，另一个是进入 standby 模式"**

**⇒ 结论：S2 只保留一种行为 —— 市电断开即进入关机模式（与 S1 一致）**，
不再区分 solo/classic 的 standby 维持。

**建议**：
1. **删除** `s2OutputUps()` 里"classic/solo 分别处理"的分支，**统一走 `sm_ups.c` 的关机序列**；
2. **删除** 第 12 条描述的 standby 维持逻辑（`drv |= DRV_IS_PC_SITE | DRV_APP_HOST` 那套）；
3. `s2_solo` 只影响 **LED 指示**（`LED_S2_SOLO_SYS`）和**继电器集合**，不影响 UPS 关机流程。

> 这一条和第 12 条**直接冲突**，请确认以第 14 条为准（我按第 14 条实现）。

---

## 第 13 条 · 风扇控制（全新功能）

**需求（可读部分）**：

1. 两路风扇温度通过 **Ethernet 上报**给 PC（温度 1/2）；
2. **任一**温度上升到上限（如 **40 °C**）→ **两个风扇都运行**；
3. **两个**温度都下降到下限（如 **35 °C**）→ **两个风扇都停止**；
4. **固定 50 % PWM** 转速；
5. （红字删除：ethernet 可设转速/温度点）
6. （红字删除）
7. **PDM 初始化完成后，两个风扇全速运行 3~5 s 自检**，
   然后按两个环境温度决定继续运行还是停止；
8. （红字删除：温度传感器 1/2 通过 ADC1…）

**现状**：只有 `bsp_pwm` 的 `FAN_PWM1`(PJ6/TIM8_CH2) / `FAN_PWM2`(PD15/TIM4_CH4)
和手动 `pwm <ch> <duty>` 命令，**没有任何自动控制**。
温度已有 `AIN_ADC_TEMP1`(PA3) / `AIN_ADC_TEMP2`(PA4)，另有 `DIN_TEMP_ALERT`(PB12)。

**建议**：新增 `application/src/fan/fan_ctrl.c`

```c
#define FAN_T_ON_C    40      /* 任一 >= 40 °C → 两块都开 */
#define FAN_T_OFF_C   35      /* 两块都 <= 35 °C → 都停 */
#define FAN_DUTY_PCT  50      /* 固定 50% */
#define FAN_SELFTEST_MS 4000  /* 上电自检 3~5 s，全速 */

状态机：
  INIT_SELFTEST : 两路 100% 4 s → 进 IDLE
  IDLE          : 两路 0%；若 T1|T2 >= 40 → RUN
  RUN           : 两路 50%；若 T1<=35 && T2<=35 → IDLE
```
- **滞回**用 40/35 两个阈值实现，避免在阈值附近抖动 ✓
- 自检期间**忽略**温度（需求明确"可以全速运行，不考虑配置的 PWM 速度"）
- 温度上报：等以太网通了加进 `sm_telemetry`；现在先用串口 `fan` 命令暴露：
  `fan` / `fan on <pct>` / `fan off` / `fan status`

**待确认**：
- 50 % 是**占空比还是转速**？PWM 风扇通常有最小占空比，需硬件确认；
- 上限/下限是 **40/35 °C 固定**还是可配置？
- 风扇**堵转/故障检测**是否需要（`DIN_TEMP_ALERT` 是温度告警还是风扇告警？）

---

## 实施顺序建议

| 阶段 | 条目 | 理由 |
|---|---|---|
| **P0** | 6、11、14（+9 的三阶段关断） | 安全：市电丢失不关机会损坏 PC |
| **P1** | 9、10、8 | 与 P0 同属关机序列 |
| **P1** | 3、4（按键数值 + 5 Hz 闪） | 交互，改动小、收益明显 |
| **P2** | 2、5、7 | LED 快闪、TC 直接控制、PAC 错峰 |
| **P2** | 13（风扇） | 全新模块，可独立开发 |
| **P3** | 4 的"关机通知 PC + 10 s 弹窗" | 依赖以太网 |

## 仍待确认（阻塞项）

| # | 问题 | 影响 |
|---|---|---|
| 1 | PAC1/PAC2（K4/K5）是 TROLLEY 门控还是"开机态输出"？ | 5、7 |
| 2 | 无 Alive 超时是否 20 s？一路超时只关该路还是全关？ | 8 |
| 3 | 关机等待 Alive 超时：2×60 s 并行还是每台 60 s？ | 10 |
| 4 | **第 12 条 vs 第 14 条冲突**：S2 是否只保留"关机模式"？ | 12/14 |
| 5 | 风扇 50 % 是占空比还是转速？上下限是否可配置？ | 13 |
| 6 | TypeC PD 10 min 保温的触发点（断 UPS 输入后开始计时？） | 11 |
