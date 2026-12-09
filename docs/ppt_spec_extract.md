# PPT 16 / 21 / 22 规格提取（ePSU-Baukasten）

来源：桌面截图 `16.jpg`、`21.jpg`、`21_1.jpg`、`22.jpg`
（Siemens Healthineers ePSU Baukasten 项目 PPT）

---

## PPT-16 · System ON/OFF and Configuration

### 原文要点

1. **S1 enable & S2 disable** → PDM 启动后跑 **S1 SW 分支**，
   Solo/classic 配置**忽略**。
2. **S1 disable & S2 enable** → PDM 启动后跑 **S2 SW 分支**；
   若 Solo/classic 配置跳线存在 → **solo 模式**，否则 **classic 模式**。
3. **S1、S2 同时 enable，或都不 enable** → ePSU 用 **5.0 Hz LED 闪烁**
   （系统 ON/OFF 开关上的 LED）报错；Solo/classic 忽略。
   **不向系统 PC 发错误消息**（此时 PC 处于 OFF，通信未建立）。
4. **开机时**，PDM 必须检查"系统配置跳线"与"当前运行的 SW 分支"是否一致：
   - 一致 → 正常开机
   - 不一致 → **5.0 Hz LED 闪烁**报错；不向 PC 发消息（PC 处于 OFF）
5. **运行过程中不检查**系统配置跳线。
6. **关机时**，PDM 也要先检查跳线是否与 SW 分支一致：
   - 一致 → 正常关机
   - 不一致 → **向系统 PC 发错误消息**，弹窗让用户选择：

```
Warning!
System configuration jumpers have been changed !
Countdown: 10s

[ Shutdown system and then Reset PDM ]   ← 倒计时到 0 的默认动作
[ Shutdown system and then Reset PDM by unplugging Mains power ]
```

> **Note**：若用户选择"shutdown 后拔市电重启 PDM"，但关机后**直接重新开机**
> （而没有重启 PDM）→ ePSU 用 **5.0 Hz LED 闪烁**报错。

### 关键数值

| 项 | 值 |
|---|---|
| 配置错误指示 | **5.0 Hz LED 闪烁**（200 ms 周期）|
| 关机时配置不一致 | 弹窗 + **10 s 倒计时** |
| 运行中检查跳线 | **不需要** |

---

## PPT-21 · System ON/OFF behavior（正常开关机）

### 原文

1. **System ON signal** 在**按下时间等于 250 ms** 时激活（**OFF→ON 状态，按下即动作，不等松手**）。
2. **System OFF signal** 在**松手时刻**激活，前提是按下时间 **≥ 250 ms**（ON→OFF 状态）。

### 时序要点

```
System state:  ON ────────────┐              ┌──────────── ON
                              └── OFF ───────┘
Button:        |T<250ms| (无效)
               |←≥250ms→|  → 开机（在 250ms 处动作）
                              |←≥250ms→| → 关机（在松手处动作）

开机后默认 20 s（Default 20s）→ 之后 System start to shut down 窗口
```

| 项 | 值 |
|---|---|
| 开机阈值 | **250 ms，按下即触发** |
| 关机阈值 | **250 ms，松手触发** |
| 开机默认时长 | **20 s** |

---

## PPT-21(续) · Reset behavior（复位行为）

### 原文

1. **OFF 状态**下：按下 **250 ms** 后 System ON 生效；
   若按键**继续按住**，**5.0 s 后 PDM 复位**。
2. **ON 状态**下：按下时间**等于 5.0 s** 时 **PDM 复位**（按住即复位，不等松手）。

### 时序要点

```
OFF 状态：按下 ──250ms──► 开机 ──5.0s──► PDM reset   （同一次按住）
ON  状态：按下 ─────────────5.0s─────────► PDM reset
```

| 项 | 值 |
|---|---|
| 复位按住时间 | **5.0 s（按住即复位）** |
| OFF 状态下的顺序 | 250 ms 先开机 → 继续按到 5.0 s 再复位 |

---

## PPT-22 · TC 电缆相关的控制

### 6 个与 TC cable 连接相关的信号

| # | 信号 | 归属 | 类别 |
|---|---|---|---|
| **1** | **K01 for X-ray Lamp** | S2 | 🟡 **与开关机无关，直接控制** |
| **2** | **PAC2 (Trolley_PWR)** | S2 | 🟡 **与开关机无关，直接控制** |
| **3** | **AppHost_Site_ON** | S2 | 🟡 **与开关机无关，直接控制** |
| 4 | **LED 指示灯 → V367 (LED_TROLLEY_CONNECTED)** | S1 & S2 | 开机态才输出；关机态保持不输出 |
| 5 | **TRLY&MU CONN MCU**（S2）/ **TRLY&MU CONN ISPC**（S1&S2）| S1 & S2 | 开机态才输出；关机态保持不输出 |
| 6 | **PAC1 (X-gen AC PWR) & PAC2 (MainUnit_PWR)** | **S1** | 开机态才输出；关机态保持不输出 |

### 原文结论

> "黄色 3 条与开关机无关，直接控制；
> 另外 3 条在开机状态下才输出；在关机状态下保持不变，也即保持不输出。"

### **PAC1 / PAC2 的语义（重要）**

| 模式 | PAC1 | PAC2 |
|---|---|---|
| **S1** | **X-gen AC PWR** | **MainUnit_PWR** |
| **S2** | — | **Trolley_PWR** |

**⇒ 之前"PAC1/PAC2 对应哪些继电器"的疑问，至少语义已明确：
S1 的 PAC1 = X-gen（X 光机 AC），PAC2 = MainUnit（主单元）。**

---

## 与当前代码的差距对照

### A. 开关机按键（对照 `sm_s1.c` / `sm_s2.c`）

| 项 | 规格 | 当前实现 | 差距 |
|---|---|---|---|
| 开机阈值 | **250 ms，按下即动作** | `S1_ONOFF_MIN_MS = 500`，**松手才动作** | ❌ 阈值+动作时机都错 |
| 关机阈值 | **250 ms，松手动作** | 500 ms，松手动作 | ❌ 阈值错 |
| 复位 | **5.0 s 按住即复位** | 5 s **松手后**复位 | ❌ 动作时机错 |
| OFF 态先开机再复位 | 250 ms 开机 → 5.0 s 复位 | 5 s 时只复位，不开机 | ❌ 逻辑不符 |

**需要改 `sm_s1.c` 的按键状态机（`sm_s2.c` 同构，需同步改）**：

```c
#define SM_KEY_ON_MS      250U    /* 开机：按下即动作 */
#define SM_KEY_OFF_MS     250U    /* 关机：松手动作 */
#define SM_KEY_RESET_MS  5000U    /* 复位：按住即动作 */

/* 行为：
 * - 按下到达 250 ms 且当前为 OFF/T0/T4 → 立即开机
 * - 按住到达 5000 ms → 立即复位（不管之前是否已开机）
 * - 松手且按住 >= 250 ms 且当前为 ON/T2 → 关机
 */
```

### B. 配置错误指示（对照 `state_machine.c` + `indicator.c`）

| 项 | 规格 | 当前实现 | 差距 |
|---|---|---|---|
| 配置错误 | **5.0 Hz 闪烁** | `INDICATOR_BREATH` + `indicatorSetBreathFast(true)`（2 s 呼吸，≈0.5 Hz）| ❌ 完全不同 |
| 开关机过程 | **2.0 Hz 快闪**（表格第 2 条）| 无此模式 | ❌ 缺 |
| 运行中检查跳线 | **不需要** | 已锁存，不检查 ✓ | ✅ 符合 |
| 关机时检查跳线 | **要检查 + 弹窗 10 s** | **没有关机时检查** | ❌ 缺 |

**需要给 `indicator.c` 增加两种模式**：

```c
INDICATOR_BLINK_2HZ,   /* 500 ms 周期：开关机过程 */
INDICATOR_BLINK_5HZ,   /* 200 ms 周期：配置错误 */
```

### C. 开机时的配置一致性检查（对照 `state_machine.c`）

| 项 | 规格 | 当前实现 | 差距 |
|---|---|---|---|
| 开机检查跳线一致性 | 要检查 | 只有 DIP 上电锁存，**没有"与运行分支一致性"检查** | ❌ 缺 |
| 不一致 → 5 Hz 闪 | 要 | 只有非法 DIP 才进 error | ⚠️ 部分 |
| 关机时不一致 → 通知 PC | 要 | **完全没有** | ❌ 缺（依赖 PC 通信，当前无以太网）|

### D. TC 电缆信号（对照 `sm_s1.c` / `sm_s2.c`）

| 信号 | 规格 | 当前实现 | 差距 |
|---|---|---|---|
| **S2 K01 (X-ray Lamp)** | **与开关机无关，直接控制** | 待确认（K 映射）| ❌ 需查 |
| **S2 PAC2 (Trolley_PWR)** | **与开关机无关，直接控制** | S2 只有 T2/T3 才驱动 trolley | ❌ **关机态不输出，违反规格** |
| **S2 AppHost_Site_ON** | **与开关机无关，直接控制** | 只在运行态驱动 | ❌ 同上 |
| **S1&S2 LED_TROLLEY_CONNECTED** | 开机态才输出 | T2/T3 驱动 ✓ | ✅ 符合 |
| **TRLY&MU CONN MCU/ISPC** | 开机态才输出 | T2/T3 驱动 ✓ | ✅ 符合 |
| **S1 PAC1/PAC2 (X-gen/MainUnit)** | 开机态才输出 | T2 里 K12 等 | ⚠️ 需确认 K 映射 |

**⇒ S2 的 3 条黄色信号必须改成"跟随 TC 电缆连接状态直接输出"，
不受状态机开关机状态影响** —— 这与当前"只在 T2/T3 驱动 trolley"的实现冲突。

---

## 待确认（仍需你或硬件确认）

| # | 问题 | 影响 |
|---|---|---|
| 1 | **K01 (X-ray Lamp)** 对应哪个 DOUT？ | TC 信号 #1 |
| 2 | **S2 PAC2 (Trolley_PWR)** 对应 K4/K5 还是 K6/K7？ | TC 信号 #2、第 7 条错峰 |
| 3 | **S1 PAC1 (X-gen)** / **PAC2 (MainUnit)** 对应哪些 K？（K12 = PAC230V？）| TC 信号 #6、第 7 条 |
| 4 | **AppHost_Site_ON** 在 S2 直接控制时，是否连 relay（K13）一起？还是只驱动 DRV？ | TC 信号 #3 |
| 5 | 关机时"配置不一致 → 通知 PC"依赖 PC 通信，当前无以太网，是否先只做 LED 指示？ | PPT-16 #6 |
| 6 | **2.0 Hz**（开关机过程）与 **5.0 Hz**（配置错误）是否都要？表格第 2 条说 2.0 Hz，PPT-16 说 5.0 Hz | 指示灯 |
