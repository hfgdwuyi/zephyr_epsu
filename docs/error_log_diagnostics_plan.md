# ePSU / PDM 错误日志与诊断能力 设计清单

> 范围：**PSU**（本仓库 `ciosZhong_ePSU`，Zephyr / STM32H745 M7）与 **PDM**（`/Users/mac/project/03_siemens/at_pdm`，裸机 / STM32F429 + CanFestival + LwIP）。
> 目的：把"错误消息 / 日志 / 诊断"从"临时 printk"提升为**可设计、可验收、可复用**的子系统，并明确两边各自要做什么、能互相借鉴什么。
> 版本：对应 PSU fw **0.4.0**（以太网 bring-up 收尾阶段）。

---

## 0. 约定

| 项 | 约定 |
|---|---|
| 错误码 | `uint32_t`，高 8 位 = 模块，低 24 位 = 具体错误；`0` = OK |
| 日志格式 | `[<t>][<level>][<module>] <msg> [k=v ...]`，单行 ≤ 120 字符 |
| 时间戳 | PSU：`k_uptime_get()`（ms）；PDM：HAL_GetTick()（ms）→ 统一用"上电毫秒" |
| 诊断接口 | PSU：串口命令 + CANopen 对象；PDM：串口命令；两者命令名尽量一致 |
| 命名 | 模块名小写、无分隔：`bsp/`、`can/`、`eth/`、`sm/`、`acm/`、`pwr/`、`store/` |
| 日志级别 | `OFF/ERR/WRN/INF/DBG`（与 Zephyr `LOG_*` 对齐）|

---

## 1. 现状盘点

### 1.1 PSU（Zephyr，本仓库）

| 维度 | 现状 | 评价 |
|---|---|---|
| 日志输出 | `printk()` 约 **184 处**；`LOG_*` 仅 **2 处**（`application/src/**`）| **部分**：无级别、无过滤、无速率限制、无时间戳前缀（Zephyr 自带 ms 前缀✅）|
| 日志通道 | 控制台 = `USART1`(PB14/PB15) @115200，`CONFIG_LOG=y` 但绝大部分绕过日志子系统 | **部分**：日志与命令行**共用**同一 UART，已实测会互相淹没 |
| 错误码 | **无统一错误码**；各驱动返回 `-ENODEV/-EINVAL/-1` + 一行 `printk`（见 `external/tmp75.c`、`external/is25lp064.c`）| **缺失** |
| 诊断命令 | **丰富**：`help/info/dout/doutall/getdout/dac/dacwv/pwm/pwmoff/getpwm/getdin/ain/temp/i2cscan/i2cread/can/netinfo/nettest/ethpin/ethloop/ethmmc/ethtoggle/phydump/eth10m/eth100m/refclk/phystrap/ethdata`（`application/src/terminal/uart_cmd.c`）| **完善（但含大量 bring-up 专用项）** |
| 状态计数器 API | `application/src/candriver/canopen_status.h`：心跳接收数、tx 尝试/完成/失败/拒绝、rx 帧数、模式/总线/波特率/引脚电平 | **完善**（可作为"计数器 API"范式推广）|
| CANopen 错误面 | 对象 **0x1001 error_register 已存在**（`objdic/objects.c:147`）、**心跳 0x1017 已存在**（`:177`）；**EMCY 只做了 consumer 桩**（`main/usr_301.c:99`，`CONFIG_EMCY_CONSUMER`）| **部分**：**EMCY 生产者（向总线报错）未实现** |
| 状态机 | `state_machine/`：有 **config-error** 概念 + 5 s 按键软件复位（`state_machine.c:66-104`）、`invalid dip` 分支；**无独立 fault 模块** | **部分** |
| 看门狗 | `bsp/bsp_wtdg.c`：**WWDG 窗口**模式（min/max window），由 `scheduler/scheduler.c:93` 每 50 ms 喂 | **完善**（窗口型，喂早了也会复位）|
| 复位原因 | **未记录**（搜 `RCC->RSR` / `reset_cause` / `__noinit` / `retained` 均无命中）| **缺失** |
| 致命错误钩子 | **无** `k_sys_fatal` / `LOG_PANIC` 定制；依赖 `RESET_ON_FATAL_ERROR` 静默复位（bring-up 期间实测过"复位但无任何日志"）| **缺失** |
| 故障快照/掉电保存 | **无**（SPI Flash `external/is25lp064.c` 已可用，但只用于参数）| **缺失** |
| 硬件可观测资源 | AIN 15 路（`bsp/bsp_ain.c`：12V、5V、3V3、PDC0..7、VIN、temp1/2）✅ `max6703a` 电压监控 ✅ `ac_meter`（真有效值+频率+AC 丢失）✅ `tmp75`（I2C 0x48）✅ PWM 2 路（风扇）✅ DIN/DOUT ✅ | **资源丰富，未被错误体系利用** |
| 指示灯 | `indicator/`（`indicatorSetMode/GetMode/SetBreathFast/Update`）+ `bsp_led` | **部分**：无"故障码闪烁"语义 |
| 版本 | `application/Kconfig.project`：`CIOS_ZHONG_FW_VERSION`（单一来源=0.4.0）、`CIOS_ZHONG_BOOT_VERSION`；横幅已含**构建时间** | **完善** |

### 1.2 PDM（裸机，`at_pdm`）

| 维度 | 现状（首轮普查） | 评价 |
|---|---|---|
| 工程形态 | Keil/CubeMX + HAL + LwIP + CanFestival；`Src/` `Inc/` `Drivers/` `core/` `module/` | — |
| 错误处理风格 | **CubeMX 式 `Error_Handler()`** 遍布驱动初始化（`driver_adc.c:44`、`driver_uart.c:45`、`driver_wdog.c:21`、`driver_can.c:76/92/97`、`app_adc.c:41/44` …）→ 典型实现是**关中断死循环** | **差**：现场无输出、无复位、无记录 |
| 错误码 | 仅零星定义：`app_can.h:45 NO_ERROR 0xF0`；`app_gpio.h:54 STATUS_ME_BOX_ERROR`（读 IO）| **缺失** |
| 日志 | 首轮未发现统一封装（待子代理普查确认；预期为直接 `printf`）| **待定** |
| 看门狗 | `Src/driver_wdog.c`（IWDG/WWDG）| **部分**：有驱动，喂狗点与超时待核 |
| 诊断/自检模块 | 未发现独立模块（`Src/` 无 self/diag/test/fault/monitor 命名文件）| **缺失** |
| 以太网/PHY | `Src/pds_peripheral_ksz8081.c`（**只配引脚**）、`Src/pds_soc_ethernet.c`（MAC 初始化 + `ETH_Init(PHY_ADDR=0)`，PHY 标准寄存器由 ST `core/stm32f4x7_eth.c` 的 `ETH_Init` 配置）| **可用**：是"能通"的黄金参考（同 PHY 时钟拓扑）|
| CANopen | CanFestival；`p301` 风格对象命名（与 PSU 同源）| **可对齐** |

> PDM 深度普查（日志封装/错误码/EMCY/复位原因/自检）由子代理并行进行，结果将并入 §1.2 与 §4。

### 1.3 差距矩阵（PSU）

| 能力 | PSU 现状 | 目标 |
|---|---|---|
| 统一错误码 | ✗ | 分段错误码 + 字符串表 |
| 日志分级/过滤/限速 | ✗ | `ERR/WRN/INF/DBG` + 速率限制 + 环形缓冲 |
| 命令行与日志互不淹没 | ✗（实测被淹没）| 命令行优先级 + 日志限速 + 命令回显保证 |
| UART 通道健康 | ✗（实测 ORE 后 RX 中断被关→"哑掉"）| 通道自愈 + 错误计数 |
| 复位原因记录 | ✗ | `RCC->RSR` + retained RAM |
| 故障快照（掉电保存）| ✗ | SPI Flash 故障日志（环形，≥32 条）|
| Fatal/Assert 钩子 | ✗ | 打印现场 + 存快照 + 复位 |
| 故障检测/锁存/恢复 | ✗（仅 config-error）| fault 模块（表驱动、去抖、锁存、可恢复）|
| EMCY 上报 | ✗（仅 consumer 桩）| EMCY 生产者 + 0x1001/0x1014 |
| 计数器可观测 | 部分（CAN 侧完善，电源侧无）| 全模块计数器 + `stats` 命令 |
| 诊断命令归口 | ✗（bring-up 与量产命令混在一起）| 分级：`diag`/`debug` 子命令 + 编译开关 |
| 指示灯故障语义 | 部分 | 故障码闪烁 + 分级 |

---

## 2. 目标架构

### 2.1 错误码体系

```c
/* 高 8 位=模块，低 24 位=错误 */
#define ERR_MOD_BSP     0x01
#define ERR_MOD_PWR     0x02   /* 电源轨/电压监控 */
#define ERR_MOD_TEMP    0x03
#define ERR_MOD_AC      0x04   /* 交流输入 */
#define ERR_MOD_FAN     0x05
#define ERR_MOD_CAN     0x06
#define ERR_MOD_ETH     0x07
#define ERR_MOD_STORE   0x08   /* SPI Flash/参数 */
#define ERR_MOD_SM      0x09   /* 状态机 */
#define ERR_MOD_MCU     0x0A   /* 时钟/看门狗/堆栈 */
#define ERR(code)       ((ERR_MOD_##x) << 24 | (code))
```

- 每个错误码配 **`const char *errStr(uint32_t)`**（字符串表，放 Flash）。
- 映射规则：`ERR_MOD_CAN` → CANopen **0x1001** 位 + **EMCY**（0x1014）+ SDO abort code；其余 → EMCY 制造商特定错误码（0x2000 段）。
- PDM 采用**同一分段**（`NO_ERROR` 保留兼容）。

### 2.2 日志体系

| 项 | 设计 |
|---|---|
| API | `LOGE/W/I/D(mod, fmt, ...)`（PSU 直接包装 `LOG_*`；PDM 用轻量宏 + `printf` 重定向）|
| 级别 | 运行时可用 `loglevel <mod> <level>` 调整（掉电保存）|
| 格式 | `[12345][E][eth] phy not ready, rc=-19`（上电毫秒 + 级别 + 模块）|
| 限速 | 每模块 ≥10 ms 最小间隔 + 每模块每秒上限（防"日志洪水淹没命令行"这一 bring-up 教训）|
| 缓冲 | 环形缓冲 8 KB；`ERR/WRN` **不得丢弃**（满则覆盖 `DBG`）|
| 旁路 | 命令行输出**不经过**日志子系统（保证回显/结果不被淹没）；提供 `logoff` 一键静默 |
| 时间 | 上电毫秒；若可用 RTC 则加"绝对时间（可选）"|

### 2.3 故障处理框架（PSU 优先，PDM 借鉴）

```
检测(采样/回调) → 去抖(N 次/ms) → 判定 → 动作(降级/关断/告警) → 锁存/恢复 → 上报/记录
```

- **故障表**（表驱动，一处定义字段：ID、名称、级别(警告/降级/关断)、检测源、阈值、去抖、锁存策略、恢复条件、EMCY 码、LED 模式）。
- **级别**：`WARN`（继续运行，记录）、`DEGRADE`（限功率/关部分输出）、`SHUTDOWN`（关断 + 锁存 + 需复位/按键清除）。
- **锁存**：关断类锁存于 retained RAM（`__noinit`），重启后仍上报；清除方式：`faultclear` 命令 / 按键长按 / CANopen 0x1010 保存后清除。
- **上报**：`ERR/WRN` 日志 + 计数器 + LED 模式 + CANopen EMCY（若总线可用）+ Fl​ash 故障记录。

### 2.4 可观测性

| 项 | 内容 |
|---|---|
| 计数器 | 每模块 `rx/tx/err/drop/timeout`，`stats [mod]` 命令输出；CAN 侧沿用现有 `canopenGet*` 风格 |
| 复位原因 | 上电首次打印：`RST: POR/BOR/IWDG/WWDG/SFTRST/PIN/LPWR` + 是否来自 fault 快照 |
| 故障日志 | SPI Flash 环形 ≥32 条：`{uptime, code, ctx[8], 快照(电压/温度/状态)}`；`faultlog` 命令回读 |
| 运行快照 | 上电/关断时保存：各路电压、温度、AC、DOUT、状态机状态、固件版本 |
| Fatal 钩子 | `k_sys_fatal` + HardFault：打印 PC/LR/xPSR + 关键寄存器 → 存快照 → 复位（开发版可留在原地）|

### 2.5 诊断命令接口（分级）

| 级别 | 命令 | 说明 |
|---|---|---|
| 量产常驻 | `info`、`stats`、`faultlog`、`faultclear`、`can`、`netinfo`、`loglevel`、`reboot` | 现场可用 |
| 调试模式（`debug on`）| `ain/dout/dac/pwm/temp/i2cscan/i2cread/getdac/getpwm/getdin` | 需显式开启 |
| Bring-up 专用（编译开关，默认关）| `ethpin/ethtoggle/ethdata/ethloop/ethmmc/phydump/refclk/phystrap` | 仅排障固件包含 |

---

## 3. 详细任务清单

> 优先级：**P0**=0.4.x 必须（稳定可诊断）；**P1**=0.5.0（故障模块 + 记录）；**P2**=后续（工具/自动化）。

### P0（稳定与可观测基础）

| # | 任务 | 设计要点 | 涉及文件 | 验收 |
|---|---|---|---|---|
| P0-1 | **日志分级与限速** | `LOGE/W/I/D`；每模块限速；`loglevel` 命令 | `application/src/**`（替换 `printk`）、`prj.conf` | 满负载下命令行可正常交互；日志速率可观测 |
| P0-2 | **命令行与日志解耦** | 命令输出走专用直写通道；提供 `logoff` | `terminal/uart_cmd.c` | 打开全部 DBG 仍能敲命令并看到回显 |
| P0-3 | **UART 通道自愈** | 每 10 ms 读错误(清 ORE) + 重挂 RX；`CMDRX` 计数器（**已实现**）| `terminal/uart_cmd.c` | 连续键入 N 次不"哑掉"；`错误` 计数可见 |
| P0-4 | **命令行容错** | CR/LF/CRLF、去空白、大小写不敏感（**已实现**）| `terminal/uart_cmd.c` | CR-only / 大小写混写均可执行 |
| P0-5 | **复位原因记录** | 启动读 `RCC->RSR`，打印并清标志；写入 retained RAM | 新增 `bsp/bsp_reset.c` | 四种复位源实测可区分 |
| P0-6 | **Fatal/Assert 钩子** | 打印现场 + 存快照（retained）+ 复位 | 新增 `bsp/bsp_fatal.c` | 人为除零/空指针可看到现场与复位原因 |
| P0-7 | **统一错误码 + 字符串表** | §2.1 | 新增 `include/errors.h`、`errors.c` | 所有驱动返回统一码；`errStr()` 覆盖 100% |
| P0-8 | **诊断命令归口** | §2.5 三级；bring-up 命令加编译开关 | `terminal/uart_cmd.c`、`Kconfig.project` | 量产固件体积/命令表符合预期 |
| P0-9 | **计数器 API 推广** | 依 `canopen_status.h` 范式，为 bsp/pwr/temp/ac/store/eth 各加计数器 + `stats` | 各模块 + `terminal` | `stats` 一次打印全部模块计数 |

### P1（故障框架与记录）

| # | 任务 | 设计要点 | 验收 |
|---|---|---|---|
| P1-1 | **fault 模块（表驱动）** | §2.3；含去抖/锁存/恢复 | 注入欠压/过温/AC 丢失，动作与指示灯符合故障表 |
| P1-2 | **Flash 故障日志** | 环形 ≥32 条 + 快照；`faultlog` 回读 | 掉电重启后记录仍在；可导出 |
| P1-3 | **CANopen EMCY 生产者** | 0x1014/0x1001/0x1015；与 fault 表联动 | 注入故障后总线上能收到 EMCY；`candump` 可见 |
| P1-4 | **0x1010/0x1011 保存/恢复** | 参数与故障配置持久化 | 掉电重启参数一致 |
| P1-5 | **指示灯故障语义** | 故障码分组闪烁（如 3 短 1 长）| 遮住串口也能读出主要故障 |
| P1-6 | **降级策略落地** | 过温降功率、风扇失效降额、AC 丢失有序关断 | 各策略可复现 |

### P2（工具与自动化）

| # | 任务 | 说明 |
|---|---|---|
| P2-1 | **`psu_diag.py` 主机工具** | 串口自动跑自检、导出 `faultlog`、生成报告（含 eth 自测）|
| P2-2 | **以太网自测常态开关** | `ethloop/ethmmc` 由命令改为"上电可选自检"，量产默认关 |
| P2-3 | **故障注入模式** | `faultinject <id>` 用于验证故障表（仅排障固件）|
| P2-4 | **PDM↔PSU 诊断命令对齐** | 同名命令、同格式输出（见 §4）|

---

## 4. PSU ↔ PDM 复用与对齐

| 能力 | 建议 | 理由 |
|---|---|---|
| 错误码分段 | PDM 直接采用 §2.1（保留其 `NO_ERROR=0xF0` 兼容）| 同一产品线、同一上位机工具 |
| 日志接口 | PDM 增加 `LOGE/W/I/D` 轻量宏（`printf` → UART DMA/环形缓冲）| 现在只有 `Error_Handler()` 死循环，无现场 |
| `Error_Handler` 治理 | 改为"记录错误码 + 存快照 + 复位（可配置停留）"，禁止死循环 | 死循环会让看门狗超时复位且**没有任何线索** |
| 诊断命令表 | 两边命令名与输出格式统一（`info/stats/faultlog/can/netinfo`）| 上位机脚本可复用 |
| PHY/以太网诊断 | PDM 移植 PSU 的 `netinfo/phydump/ethloop/ethmmc` 思路（HAL 版）| 这次 bring-up 证明这些自测极有价值 |
| 看门狗 | PSU 的 WWDG 窗口 + 单点喂狗（scheduler）做法移植到 PDM | 避免多处喂狗掩盖卡死 |
| 版本/构建标识 | 横幅打印 `App vX.Y.Z (build <date> <time>)`（PSU 已做）| 现场确认版本零歧义 |
| CANopen 对象 | 0x1001/0x1010/0x1011/0x1014/0x1017 命名与语义对齐 | CanFestival 同源，改造成本低 |

---

## 5. bring-up 诊断命令的收敛计划

| 命令 | 处置 | 理由 |
|---|---|---|
| `netinfo`、`can`、`info`、`help` | **保留（量产）** | 现场必备 |
| `phydump`、`ethloop`、`ethmmc` | **保留（调试模式）** | 网络类故障一次定位 |
| `ethpin`、`ethtoggle`、`ethdata`、`refclk`、`phystrap` | **编译开关，默认关** | 会抢引脚/改 PHY 寄存器，仅 bring-up |
| `ain/i2cscan/i2cread/dout/dac/pwm` | **移入 `debug on` 后** | 避免现场误操作输出 |
| `nettest` | 保留（调试模式）| 与 tcpdump 对齐时间，排障有效 |

**本次 bring-up 沉淀的"设计教训"（应写进编码规范）：**
1. **日志洪水会淹没命令行与自测输出** → 必须分级 + 限速 + 命令行旁路（P0-1/P0-2）。
2. **UART 过载(ORE)会让驱动关闭 RX 中断** → 控制台"哑掉" → 需通道自愈 + 错误计数（P0-3）。
3. **行结束符只认 LF** 会让部分终端"完全无法输入" → 必须 CR/LF/CRLF + 去空白 + 大小写容错（P0-4）。
4. **自测不得跑在系统工作队列**（曾饿死看门狗导致复位）→ 独立线程 + 周期喂狗 + 可关闭开关。
5. **自测结果要持久化并周期性复述**（否则被日志冲掉，白测）。
6. **任何会输出时钟/总线的寄存器操作都要在日志里标注"安全/危险"**（曾误设 REF_CLK 输出使能，可能与芯片损伤相关）。
7. **自测应尽量不依赖外部仪器**：能自证的就自证（环回、硬件计数器、IDR 回读）。

---

## 6. 交付物与里程碑

| 里程碑 | 内容 | 交付物 |
|---|---|---|
| M1（0.4.x）| P0-1..P0-9 | 日志分级/限速、通道自愈、复位原因、Fatal 钩子、错误码、命令分级、计数器 + `stats` |
| M2（0.5.0）| P1-1..P1-6 | fault 模块 + 故障表、Flash 故障日志、EMCY 生产者、0x1010/0x1011、指示灯语义、降级策略 |
| M3（0.6.0）| P2-1..P2-4 | `psu_diag.py`、上电自检开关、故障注入、PDM 对齐 |
| 文档 | 本文档 + `docs/canopen.md` + `docs/error_handling.md`（拆分为：错误码表、故障表、日志规范、诊断命令手册）| — |

---

## 附录 A：PSU 现有诊断命令（自动生成于 `terminal/uart_cmd.c` 帮助文本）

```
help / info
dout <idx> <0|1> | doutall <hex64> | getdout
dac <mv> | dacwv <0|1> | getdac
pwm <ch> <duty> | pwmoff <ch> | getpwm
getdin | ain [raw] | temp | i2cscan [bus] | i2cread <bus> <a> [reg] [len]
can [bus1|bus2|normal|loopback|listen|baud <rate>]
netinfo | nettest
ethpin <1|0|af> | ethloop | ethmmc | ethtoggle <0|1|2|off>
phydump | eth10m | eth100m | refclk <0|1> | phystrap | ethdata <0|1>
```

## 附录 B：可用的硬件可观测资源（PSU）

| 资源 | 对象 | 用途 |
|---|---|---|
| ADC 15 路 | 12V / 5V / 3V3 / PDC0..7 / VIN / temp1 / temp2 | 电压轨与板温监控（故障表输入）|
| `max6703a` | 电压监控器 | 电源异常快速检测 |
| `ac_meter` | 市电真有效值 + 频率 + AC 存在 | 掉电/超范围 |
| `tmp75` | I2C 温度 | 过温 |
| PWM ×2 | 风扇 | 调速/失效判定（**建议加转速反馈**）|
| DIN/DOUT | 干接点/继电器 | 状态与联锁 |
| SPI Flash `is25lp064` | 参数 | **建议扩展为故障日志存储** |
| CAN ×2 / ETH | 双通道 / RMII | 通信状态与诊断上报 |
| WWDG | 窗口看门狗 | 卡死检测（已有）|
