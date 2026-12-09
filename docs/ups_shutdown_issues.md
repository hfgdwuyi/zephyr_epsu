# ePSU 关机/UPS 流程问题分析与修改方案

来源：`remain problems till 2026.12.03` 表（2026-12-09 调试结论）
基线：`stable/v0.2.10`（提交 `e16c3d2`）

---

## 0. 结论摘要

表格 12 条问题可归为 4 类，其中**影响最大的是第 11、12 条的 UPS 切换**：

| 类别 | 条目 | 本质 |
|---|---|---|
| **A. UPS 切换逻辑缺失/错误** | 11、12 | T3 只是"继续供电"，没有"主动关机序列"和"关完断电" |
| **B. 输出时序缺失** | 6、7、8 | 上电时序、错峰上电、无 Alive 反馈的兜底 |
| **C. 关机时序缺失** | 9、10 | 关机不等 Alive 全低就断电；缺 2×60s 超时 |
| **D. LED/信号语义** | 1、2、3、4、5 | 指示灯状态机、PPT 21/16/22 信号处理 |

**核心矛盾**：当前代码把 `Alive` 当成"是否给 PC 供电的输入条件"，
而规格要求 `Site_ON` 是**输出控制信号**、`Alive` 只是**反馈**。
这一条搞反，导致第 6、8、9、11、12 条全部错。

---

## 1. 逐条分析

### 第 1 条 · 网电源上电后开/关机 LED 短暂熄灭

**现象**：P24Vdc 控制电源上电后，开/关机 LED 应先开始闪烁，实际有一段是灭的。

**根因**（`sensor/indicator.c`）：
- 指示灯的 AOUT 默认值 0 mV；
- `indicatorInit()` 之后进入 `INDICATOR_BREATH`，呼吸从 `phase=0` 开始
  → 起始亮度 = 0 mV → 看起来"熄灭"；
- 状态机首次 tick 前（DIP 采样 1 s 确认窗口）没有任何输出，进一步拉长熄灭时间。

**修改**：
1. `indicatorInit()` 里立即把 `AOUT_PWR_ON_OFF` 写到 `INDICATOR_ON_MV`（先亮）；
2. 呼吸相位加偏置：`phase = k_uptime_get_32() + period/2`，让上电瞬间从峰值开始;
3. 状态机 `SYSTEM_CONFIRM_MS` 确认窗口期间就设 `INDICATOR_BREATH`（不等确认完成）。

---

### 第 2 条 · 开机/关机过程应为 2.0 Hz 快闪

**现象**：开机 20 s 内、关机直到 Alive 转低，LED 应 **2.0 Hz 快闪**，当前是呼吸/常亮。

**根因**：`indicator.c` 只有 3 种模式：`ON / OFF / BREATH(4 s)`，
`indicatorSetBreathFast()` 只用于"按键按住"期间（2 s 周期），**没有 2.0 Hz 闪烁模式**。

**修改**：
1. 新增 `INDICATOR_BLINK_2HZ`（500 ms 周期，250 ms 亮 / 250 ms 灭，
   用 `bspAoutWrite(AOUT_PWR_ON_OFF, on ? 1500 : 0)`）；
2. S1/S2 的状态输出里：
   - **T2 进入后的前 20 s**（或直到两路 Alive 都高）→ `BLINK_2HZ`；
   - **T4** 直到两路 Alive 都低 → `BLINK_2HZ`；
   - 稳定 T2 → `ON`；T0 → `BREATH`。

```
#define SM_POWERON_LED_MS   20000U   /* 开机快闪窗口 */
```

---

### 第 3/4/5 条 · 开关机信号 / 系统配置信号 / Pilot connect 信号处理

**现象**：对应 `PPT section 21 / 16 / 22`，表格只给了章节号，没有具体差异描述。

**现状**：
- 第 3 条相关：`sm_s1.c` / `sm_s2.c` 的 `SYSTEM_RESET` 上升沿处理、2 s 保持；
  按键 500 ms / 5 s 双阈值（`S1_ONOFF_MIN_MS` / `S1_ONOFF_RESET_MS`）。
- 第 4 条相关：DIP 配置**只在上下电/复位时锁存**，运行中改变不生效
  （`state_machine.c::stateMachineTick` + `isSoloConfigLatched()`）。
- 第 5 条相关：Pilot contact = `DIN_TROLLEY_CONNECTED`，已做 2 s 去抖
  （`TROLLEY_DEBOUNCE_MS`）。

**需要补充规格**（否则只能猜）：
- PPT-21：Reset 信号是电平有效还是边沿？保持多久？是否要区分软复位/硬复位？
- PPT-16：系统配置信号（DIP）运行中变化时，是**忽略**还是**报警**还是**降级**？
- PPT-22：Pilot contact 断开时，Trolley 输出应**立即**关闭还是延时？

**建议**：这三条等 PPT 明确后逐条对齐，代码框架（去抖、锁存、阈值）已经具备，
大概率是**参数/时序**不符，不是结构问题。

---

### 第 6 条 · S1 下 ISPC_ALIVE 已 ON 时上电，PDC3/PDC6 立即带电 ★

**现象**：先有 `ISPC_ALIVE=ON`，再接入网电源 → PDC3/PDC6 直接输出。
正确做法：先加网电源，再让 Alive 变 ON 才正常。

**根因**（`sm_s1.c::s1OutputStandby`）：

```c
if (s1PcLatched(din))       { relay |= (K9 | K11); }   /* ← T0 就闭合 PC 插座 */
if (s1AppHostLatched(din))  { relay |= K13; }
```

**待机态 T0 直接用 Alive 输入去闭合 K9/K11/K13** —— 把"反馈"当成了"使能"。
只要 Alive 在上电瞬间是高，PC 插座立即得电。

**修改**：**T0 不再根据 Alive 闭合任何 PC 插座**：

```c
static void s1OutputStandby(uint32_t din)
{
    uint64_t relay = S1_STANDBY_RELAY;          /* 仅 K3 | K10 */
    uint64_t drv   = DRV_MAINS_CONNECTED_MCU | DRV_MAINS_CONNECTED_IS_PC;
    /* 不闭合 K9/K11/K13：PC 插座只在 T2/T3/T4 的时序里上电 */
    ...
}
```

`S2` 的 `s2OutputStandby` 同样检查（`sm_s2.c` 待机态是否也带 K9/K11/K13）。

---

### 第 7 条 · PAC1/PAC2 延时 2 s 上电，错开浪涌

**现象**：S1 的 PAC1+PAC2、S2 的 PAC2 应延时 2 s 上电，实际同时上电。

**现状**：`S1_RUN_RELAY` 一次性写入：

```c
#define S1_RUN_RELAY (K3 | K6 | K7 | K8_1 | K9 | K10 | K11 | K12 | K13)
```

`sm_s1.c::s1OutputRun` 每 tick 一次性 `doutWriteKeep(...)`，**没有任何错峰**。

**修改**：新增"上电序列"小状态机（S1/S2 共用），在 T2 进入后按阶段闭合：

| 阶段 | 时间 | 闭合 |
|---|---|---|
| 0 | 0 ms | 基础继电器（K3/K10/K8_1…） |
| 1 | 0 ms | **PAC1**（先上） |
| 2 | +2000 ms | **PAC2**（后上，错开浪涌） |

```c
/* 需要确认映射：PAC1/PAC2 分别对应哪几个 K */
#define S1_PAC1_RELAY   (K12)        /* 待确认 */
#define S1_PAC2_RELAY   (K6 | K7)    /* 待确认（Trolley/Chassis） */
#define SM_PAC_STAGGER_MS 2000U
```

> **需要你确认**：PAC1、PAC2 分别对应哪些继电器（K6/K7/K12/K4/K5）？
> 表格说明写的是 "Trolley 供电(PAC2); S1: Chassis (PAC1 和 PAC2)"，
> 但硬件上的实际映射我无法从代码推断。

---

### 第 8 条 · 上电后无 Alive 反馈 → 关 PC 电源 + Site_On 拉低 ★

**现象**：给 IS PC / AppHost PC 加电后，若没有 Alive 反馈，应关闭其电源，
同时把 `Site_On` 置低（abnormal sequence 01 & 05）。当前**完全没有这个兜底**。

**现状**：`s1OutputRun` 只是 `doutWriteKeep`，`s1PcLatched()` 只做"掉电锁存"，
**没有超时判定**。

**修改**：T2 增加"上电确认定时器"：

```c
#define SM_ALIVE_TIMEOUT_MS 20000U    /* 待确认：与开机的 20 s 一致 */

/* 进入 T2 时记录 s1_poweron_ms = now
 * 每 tick：
 *   if (!isPcOn(din) && now - s1_poweron_ms > SM_ALIVE_TIMEOUT_MS) {
 *       关闭 IS_PC 插座：relay &= ~(K9 | K11);
 *       DRV_IS_PC_SITE = 0;              // Site_On 拉低
 *       记录异常：abnormal sequence 01
 *   }
 *   两路都超时 → 整体关机到 T4 → T1
 */
```

同理 AppHost（`K13` / `DRV_APP_HOST`，abnormal sequence 05）。

> **需要确认**：超时时间是否为 20 s？一路超时是**只关这一路**还是**全部关**？
> 表格写 "abnormal sequence 01 & 05"，看起来是两路分别判定。

---

### 第 9 条 · System power off 必须等两台电脑都关机后才断所有电源 ★★

**现象**：现在关机过程中过早切断电源，PC 还没关完就没电了。

**根因**（`sm_s1.c::s1OutputShutdown` + 转换逻辑）：

```c
if (s1PcLatched(din))      { relay |= (K9 | K11); }
if (s1AppHostLatched(din)) { relay |= K13; }
```

T4 **保持** PC 插座供电（依赖 `IS_PC_ON` 掉电锁存，见 `s1UpdateOdLatch`），
`SM_S1_SHUTDOWN` 的转换只有两个出口：

```c
case SM_S1_SHUTDOWN:
    if (!mains)      -> T1;          /* 市电丢了才走 */
    else if (onoff)  -> T2;          /* 再按一次才走 */
```

**没有任何"两路 Alive 都低 → 断电"的出口** → T4 会一直保持。

**修改**：

1. **关机起点**：进入 T4 时立即驱动 `DRV_IS_PC_SITE = 0`、`DRV_APP_HOST = 0`
   （Site_ON 拉低 = 通知两台 PC 关机）；
2. **两个 Alive 全部为低** → 转入 T1（全关、断 UPS 输入）：

```c
if (!isPcOn(din) && !isAppHostOn(din)) {
    s1EnterState(SM_S1_OFF_NO_MAINS, din);   /* 或新的 T5: 全断 */
}
```

3. **T4 期间 K9/K11/K13 保持闭合**（给 PC 供电直到它自己关完）—— 这点现在的
   `s1PcLatched` 逻辑方向是对的，但**不要用锁存**，应该用实时输入，
   否则 PC 掉电一瞬间被锁存后永远不断电。

---

### 第 10 条 · 若一台电脑始终不关，等 2×60 s 后强制关机 ★

**现状**：`S1_RUN_NO_OFF_MS 60000` 是"T2 上电后 60 s 内不允许关机"，**不是这个语义**。

**修改**：T4 增加硬超时：

```c
#define SM_SHUTDOWN_FORCE_MS (2U * 60U * 1000U)   /* 120 s */

if ((now - s1_entry_ms) >= SM_SHUTDOWN_FORCE_MS) {
    printk("S1 T4: shutdown timeout -> force off\n");
    s1EnterState(SM_S1_OFF_NO_MAINS, din);        /* 强制全关 */
}
```

> **需要确认**：是 2×60 s 还是"每台 60 s，两台串行共 120 s"？表格写的是
> "如果其中有一台电脑没有一直关闭，则等待 2x60s 后直接关机?" —— 末尾有问号，
> 说明这条本身还没定，需要产品确认。

---

### 第 11 条 · S1 UPS 切换与关机过程 ★★★（最严重）

**测试期望**：

```
(1) 配置 S1，切入网电源，ePSU 停机               → 正确
(2) 开机，检查输出电源 / site_ON / 输入 alive     → 正确
(3) 网电源断开，UPS 切入
    ISPC_site_ON 和 AppHost_Site_ON 需要低电平去关闭两个电脑
    （此时应自动执行关机动作）                    → ✗ 实际：两个 Site_ON 仍旧高
(4) 完成关机后，切断 UPS 输入                     → ✗ 实际：没有切断
(5) 错误处理：执行关机后 alive 一直没变低
                                                  → ✗ 实际：一直供电中 (abnormal sequence 03)
```

**根因**：`sm_s1.c::s1OutputUps` 把 T3 实现成"继续供电"：

```c
if (s1PcLatched(din)) {
    relay |= (K9 | K11);
    drv   |= DRV_IS_PC_SITE;      /* ← 市电丢了反而把 Site_ON 拉高 */
}
if (s1AppHostLatched(din)) {
    relay |= K13;
    drv   |= DRV_APP_HOST;        /* ← 同上 */
}
indicatorSetMode(INDICATOR_ON);   /* 还显示"正常运行" */
```

**⇒ S1 的 T3 应该是"UPS 供电 + 主动关机序列"，不是"保持运行"。**

**修改（重写 `s1OutputUps`）**：

```c
/* T3 = UPS 供电 + 自动关机序列
 *   进入 T3 立刻：Site_ON 两路拉低（通知 PC 关机）
 *   保持：K2/K10 + PC 插座供电（K9/K11/K13），让 PC 有时间关机
 *   退出条件：
 *     - 两路 Alive 都低        → T1（全关，切断 UPS 输入）   ← (4)
 *     - 120 s 超时（Alive 未低）→ T1 并打印 abnormal sequence 03  ← (5)
 *     - 市电恢复              → T0（不自动恢复运行）
 */
static void s1OutputUps(uint32_t din)
{
    const bool trolley = isTrolleyConnectedDebounced();
    uint64_t relay = S1_UPS_RELAY;                /* K2 | K10 */
    uint64_t drv   = 0;                          /* ← 不要驱动 Site_ON */
    uint64_t led   = LED_UPS_IN | LED_S1_SYS_ON | LED_SYS_ON | ...;

    /* PC 插座继续供电，等 PC 自己关完 */
    relay |= (K9 | K11 | K13);

    if (trolley) { led |= LED_TROLLEY_CONNECTED; drv |= ...; }

    doutWrite(SM_RELAY_ALL, relay);
    doutWrite(SM_LED_ALL, led);
    doutWrite(SM_DRV_ALL, drv);                  /* Site_ON = 低 */
    indicatorSetMode(INDICATOR_BLINK_2HZ);       /* 关机过程 → 快闪 */
}

/* 转换（smS1Tick 的 case SM_S1_UPS）：
 *   if (!isPcOn(din) && !isAppHostOn(din))
 *        s1EnterState(SM_S1_OFF_NO_MAINS, din);      // 关完 → 断全部
 *   else if (now - s1_entry_ms >= SM_UPS_SHUTDOWN_TIMEOUT_MS)
 *        { printk("abnormal sequence 03\n");
 *          s1EnterState(SM_S1_OFF_NO_MAINS, din); }   // 超时强制
 *   else if (mains)
 *        s1EnterState(SM_S1_STANDBY, din);
 */
```

**注意**：`DRV_IS_PC_SITE` / `DRV_APP_HOST` 一旦进入 T3 必须为 0，
**不能**因为 `Alive` 还是高就重新拉高（现在的 `s1UpdateOdLatch` 逻辑会这样）。

---

### 第 12 条 · S2 solo（standby）下的 UPS 切换 ★★★

**测试期望**：

```
(1) 配置 S2，切入网电源，ePSU 停机    → 正确
(2) 开机，检查输出电源/site_ON/alive  → 正确
(3) 网电源断开，UPS 切入
    ISPC_site_ON 和 AppHost_Site_ON 信号需要维持高电平
    不进行关机动作                     → ✗ 实际：两个 Site_ON 变低，执行了关机
(4) ...                               → ✗ 实际：所有电源直接切断，没有关机动作
```

**根因**（`sm_s2.c::s2OutputUps`）：

```c
uint64_t drv = 0;   /* no MAINS_CONNECTED_* drivers in UPS mode (T3) */
...
doutWrite(SM_DRV_ALL, drv);      /* → DRV_IS_PC_SITE / DRV_APP_HOST = 0 */
```

**⇒ S2 solo 的 T3 里 Site_ON 被强制拉低**，与"standby 模式维持高电平"相反。

**修改**：按子模式区分：

```c
static void s2OutputUps(uint32_t din)
{
    uint64_t drv = 0;

    if (s2_solo) {
        /* solo = standby：PC 继续运行，Site_ON 保持高 */
        drv |= DRV_IS_PC_SITE | DRV_APP_HOST;
    } else {
        /* classic：与 S1 一致，Site_ON 拉低 → 主动关机 */
    }
    ...
}
```

并且 **solo 模式下的 T3 → 不允许自动进 T4**：
表格说 "不进行关机动作"，所以 solo 的 T3 只等市电恢复（→T2）或用户按键关机。

**(4) 的问题**：如果 UPS 电量耗尽/电压跌到阈值，应该执行"关机动作"而不是直接断电。
需要在 T3 里加一个 UPS 低压判定（`AIN_ADC_*`）→ 走 T4 关机序列。
**需要确认**：solo 模式下 UPS 低压时的期望行为。

---

## 2. 需要确认的规格（阻塞项）

| # | 问题 | 影响条目 |
|---|---|---|
| 1 | **PAC1 / PAC2 对应哪些继电器？** | 7 |
| 2 | 上电无 Alive 的超时时间（20 s?），一路超时是只关该路还是全部关？ | 8 |
| 3 | 关机等待 Alive 的超时：2×60 s 还是每台 60 s 并行？（表里有问号） | 10 |
| 4 | S2 classic 的 UPS 切换行为是"关机"还是"维持"？ | 12 |
| 5 | solo 模式 UPS 低压时的行为 | 12(4) |
| 6 | PPT-21 / 16 / 22 的具体时序要求 | 3、4、5 |

---

## 3. 建议的实施顺序

| 阶段 | 内容 | 理由 |
|---|---|---|
| **P0** | 第 11、12 条（T3 UPS 序列） | 安全相关：市电丢了不关机会损坏 PC / 数据 |
| **P0** | 第 6 条（T0 不闭合 PC 插座） | 上电即带电，有硬件风险 |
| **P1** | 第 9、10 条（关机等 Alive + 超时） | 与 P0 同属关机序列，一起改 |
| **P1** | 第 8 条（无 Alive 兜底） | 异常处理 |
| **P2** | 第 7 条（PAC 错峰） | 浪涌，非功能性 |
| **P2** | 第 1、2 条（LED 语义 + 2 Hz 快闪） | 人机界面 |
| **P3** | 第 3、4、5 条 | 等 PPT 规格 |

### 建议的代码结构改动

现在 T3/T4 的"输出"和"转换"逻辑分散在两个文件里、且
"PC 插座是否供电"这一判断在 T0/T3/T4 各写了一遍（`s1UpdateOdLatch` / `s1PcLatched`），
**这就是 6/9/11 条错误的根源**。

建议抽出两个共用小模块：

```
application/src/state_machine/sm_pc_rail.c   /* PC 插座 + Site_ON 的单一控制点 */
    - smPcRailStandby()      待机：全部关闭
    - smPcRailPowerOn()      上电序列（含 PAC 错峰、Alive 超时）
    - smPcRailRun()          运行：跟随 Alive
    - smPcRailShutdownStart() Site_ON 拉低，保持插座供电
    - smPcRailShutdownDone()  两路 Alive 均低 → true
```

```
application/src/state_machine/sm_ups.c       /* T3 共用关机序列 */
    - 进入：Site_ON 拉低
    - 退出：两路 Alive 低 / 120 s 超时 / 市电恢复
    - S1、S2-classic 走关机；S2-solo 走维持
```

这样第 6/9/11/12 条只需改一处，且 S1/S2 行为不会分叉。

---

## 4. 验证方法（对应表格的检验项）

| 检验项 | 操作 | 期望 |
|---|---|---|
| 11(3) | S1 + 开机 + U盘电源断开 | 两路 Site_ON **低**，PC 开始关机，LED 2 Hz 快闪 |
| 11(4) | 等两台 PC Alive 都低 | 所有继电器断开，含 UPS 输入 |
| 11(5) | 拔掉 Alive 线模拟 PC 不响应 | 120 s 后强制全关，日志 `abnormal sequence 03` |
| 12(3) | S2-solo + 开机 + 断市电 | 两路 Site_ON **保持高**，PC 不停机 |
| 12(4) | S2-solo UPS 低压 | 走关机序列（待确认） |
| 6 | 先把 Alive 置高，再上电 | PDC3/PDC6 **不得电**，直到开机流程 |
| 7 | 开机抓 PAC1/PAC2 | 相差 2 s |
| 8 | 上电后不给 Alive | 20 s 后该路插座断电，Site_ON 低 |
| 9 | 关机 | 断电发生在两台 Alive 都低**之后** |
| 10 | 故意留一台不关 | 120 s 后强制断电 |

以上用例建议直接补进 `tools/` 的串口脚本（用 `dout`/`getdin` 命令可观测）。
