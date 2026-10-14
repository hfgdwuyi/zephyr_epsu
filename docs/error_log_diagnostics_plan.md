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

### 1.2 PDM（裸机 at_pdm，STM32F429 + CanFestival + LwIP）

> 由子代理对 `at_pdm` 全量普查（只读 + grep 验证）：结论均带 `文件:行`。

| 维度 | 现状（文件:行） | 评价 |
|---|---|---|
| 日志输出 | **GCC 构建下 `printf` 实际无输出** ✗：`Src/syscalls.c:12` 的 `_write()` 直接丢弃数据并返回 "已写 count"；只有 Keil 风格 `fputc`（`Src/app_uart.c:42`）生效；应用层仅 `Src/main.c:55` 一行 printf | **缺失（实证损坏）** |
| 日志通道 | USART1 @ **9600**（`Src/driver_uart.c:36`，PA9/PA10）；无 level / 无环形缓冲 / 无异步 / 无时间戳；协议栈日志宏 `CanFestival/driver/stm32/applicfg.h:63-83` 因 `DEBUG_*_CONSOLE_ON` 未定义而**全部展开为空**，且宏体本身写错（`printf(num,' ')`，一开就编译不过）| 缺失 |
| 错误码 | 仅 `Inc/app_can.h:45 NO_ERROR 0xF0`、`:46 COM_INVAL`；`core/data_type.h:22` 的 `BOOL_t` 是事实返回码但**语义不统一**（`lwip_comm.c:43-57` 分配失败反倒返回 TRUE）；**无统一 `ERR_xxx`/无分段** | 缺失 |
| **故障字（最有价值的部分）** | `Inc/app_can.h:195-217`(PFC 16bit)、`:254-278`(DCAC1 32bit)、`:302-325`(UPS 32bit)：按设备分段的**位域故障字 + 告警字**（如 `u8PFCBusVolPosOVP`/`u8OpRMSOCP`/`u8EEPErr`/`u8FanErr`/`u8CanErr`），并配 `:345-346`/`:362`/`:386` 的 `FaultId/WarnId` 数字上报 | **部分（可复用）** |
| 错误上报 | `Error_Handler()`（`Src/main.c:14-17`）＝**静默 while(1)**，**17 个调用点**（driver_uart/adc/wdog/i2c/spi/timer/can、app_adc、app_i2c…）；`HAL_CAN_ErrorCallback`(`Src/stm32f4xx_it.c:101`) 与 `HAL_UART_ErrorCallback`(`:192`) **均为空**；`canSend()` 丢弃发送结果、**恒返回成功**（`CanFestival/driver/stm32/stm32_canfestival.c:42-57`）| **缺失** |
| 致命错误 | `NMI/HardFault/MemManage/BusFault/UsageFault` 全是 `while(1)` 或空函数（`Src/stm32f4xx_it.c:59-66`）；`USE_FULL_ASSERT` 被注释（`Inc/stm32f4xx_hal_conf.h:192`）→ `assert_failed` 成死代码；**无 CFSR/HFSR/MMFAR/BFAR 解析、无 PC/LR/xPSR 捕获、无堆栈回溯** | 缺失 |
| **中断向量缺陷（严重）** | `Src/driver_can.c:46-54` 使能了 `CAN1_SCE/CAN2_RX0/CAN2_SCE`，但只实现了 `CAN1_RX0_IRQHandler`（`Src/stm32f4xx_it.c:82`）；其余在 `Src/startup_stm32f429xx.s:339/465/471` 仍是弱别名 `Default_Handler → b Infinite_Loop` ⇒ **CAN 总线错误/Bus-Off 一发生就死机，且现场无任何记录** | **严重缺陷** |
| 看门狗 | `Src/driver_wdog.c:13-23` IWDG（Prescaler=256, Reload=5000 ⇒ **≈40 s 超时**，对 1 ms 控制周期过长）；喂狗仅 `Src/main.c:59` 主循环一处；lwIP 重试循环（`main.c:40-43`）**不喂狗且无重试上限** ⇒ "复位—重试"死循环；WWDG 模块已打开但**零使用** | 部分 |
| 复位原因/快照 | **零命中**：不读 `RCC->CSR`、无备份寄存器/VBAT、无 `.noinit`（`ld/STM32F429NIHx_FLASH.ld:118` 的 `.ccm(NOLOAD)` 是内存池，不是快照区）⇒ 致命错误唯一外部表现是"周期性重启"，无据可查 | 缺失 |
| 诊断/自检 | **无上电自检汇总、无串口命令解析**（`Src/app_uart.c:21-40` 仅 8 字节回显）；无工厂测试入口（`Src/app_gpio.c:151` 的 `#ifdef _DEBUG` 强制吸合继电器，该宏未定义）；`Src/app_fmc.c:38-44` 的 SDRAM 自检**结果被丢弃**且从未被调度；`Src/app_i2c.c:53-56` 是唯一"自检→指示"闭环（成功=6/失败=0）；**LED 只有 0-9 循环计数，无错误码→闪烁语义** | 缺失 |
| 通信诊断 | CAN：**无 LEC/REC/TEC/Bus-Off 计数**（0 命中）、Filter Bank0 掩码全通（`driver_can.c:79-88`）、**CAN2_RX0 ISR 缺失却仍向 CAN2 发送**。以太网：`LWIP_STATS=0`（`lwipopts.h:88`）、`LWIP_DEBUG` 注释、`ethernetif.c:26` **链路恒为 UP**、PHY 速率**写死为 6**（`pds_peripheral_ksz8081.c:94-102`）、`lwip_localtime` 永不自增 ⇒ `sys_now()≡0`、`lwip_periodic_handle()` **从不调用**（TCP/ARP 定时全死）、`snmp_init()` 无自定义 MIB | 缺失 |
| 可观测性"写了但没接线" | `Src/scheduler.c:11-35` 只调度 `timerForCan/App_GPIO/App_UART` ⇒ **`App_ADC/App_SPI/App_I2C/App_FMC/App_CAN` 全部未被调用**；`module/GM_Malloc.h:29`(内存使用率)、`module/GM_Queue.h:45-47`(队列水位) 钩子零调用；`u8CanErrorFlag`/`TxCommand`/`UPSData` 定义即死（`Src/app_can.c:13/16/19`）| 缺失 |
| 参数/身份持久化 | **无 Flash/EEPROM 参数区**（`HAL_FLASH_MODULE_ENABLED` 打开但零使用）、CANopen `_storeODSubIndex` 不落盘、**0x1018 Identity 是写死假值**（`MySlave.c:322-335`）、无固件版本宏/构建时间戳/UID（唯一 UID 读取在 `lwip_comm.c:69`，仅用于拼 MAC）| 缺失 |
| **在线可观测（真正的亮点）** | **Producer Heartbeat 已注册且真实工作**：0x1017 = 1000 ms（`MySlave.c:315-320`，已注册 `:1065`）+ `lifegrd.c:298-325` / `:172-195`，每秒发 `0x700+NodeID`、数据字节 = `nodeState` | **完善** |

**两个会主动恶化可靠性的实证缺陷**

1. `Src/main.c:61` 在**主循环里**重复调用 `lwip_comm_init()` ⇒ `PDS_soc_malloc_eth_memory()` 反复分配以太网描述符/缓冲**而不释放** ⇒ 内存池必然耗尽、以太网越跑越坏，且**无任何计数/日志**。
2. `Src/pds_soc_ethernet.c:85-113` 的错误返回分支**未给 `frame.descriptor` 赋值**，而 `lwip/lwip-1.4.1/src/netif/ethernetif.c:83` 无条件执行 `frame.descriptor->Status = ...` ⇒ **解引用 NULL → HardFault（而 HardFault 又是静默 while(1)）**。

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

### 4.1 PDM 里可直接照抄的"现成半成品"（成本极低）

| 件 | 位置 | 复用方式 |
|---|---|---|
| **CANopen EMCY 全套接线** | `CanFestival/inc/data.h:328-340`（`error_register→&obj1001`、`error_cobid→&obj1014`、`error_number/first_element→obj1003`）、`emcy.c:106-236`、`states.c:146`（进入 Pre-op 自动 `emergencyInit`）、`config.h:68-70`（`EMCY_MAX_ERRORS=8`）| PSU 补 EMCY 时**照抄这套 CO_Data 接线 + 把 0x1003/0x1014 注册进对象字典**，再在故障点调 `EMCY_setError()/EMCY_errorRecovered()`，**不需要改协议栈** |
| **Producer Heartbeat** | `MySlave.c:315-320` + `lifegrd.c:298-325/172-195` | 保持并在文档中固化心跳周期与主站超时门限 |
| **"位域故障字 + 数字 FaultId"双通道故障建模** | `Inc/app_can.h:195-217/254-278/302-325` + `:345-346/362/386` | 比单一错误码更适合做故障树、分级告警、**首出记忆**（PSU 建议两者并存）|
| **干接点去抖计数器 → 稳定状态字** | `Src/app_gpio.c:68-147` + `Inc/app_gpio.h:57-75`（10/50 次阈值 → `ControlBoardStatus`）| 极廉价的"输入侧可观测性"，PSU 多路干接点可直接照搬 |
| **"自检 → 人机可见指示"闭环** | `Src/app_i2c.c:53-56` → `u8StatusLed` → `Src/app_gpio.c:188-204`（数码管）| 扩展为**诊断码显示表**（错误码→闪烁/数码管模式），正是 PDM 最缺的一环 |
| **1 ms 中断派生多级软件时基** | `Src/stm32f4xx_it.c:106-139` + `Inc/msp_timer.h:27-60`（1ms/10ms/100ms/1s）| 天然的"任务按期运行"喂狗点挂载结构（每个 flag 消费处设一个喂狗位）|

### 4.2 PDM 待修复清单（按严重度）

| 级别 | 项 | 影响 |
|---|---|---|
| **P0** | 补齐 `CAN1_SCE/CAN2_RX0/CAN2_SCE` 的 IRQHandler（否则总线错误即死机）| 现场"随机死机"的根因之一 |
| **P0** | 修复 `Src/syscalls.c:12` `_write()`（或统一改用 `fputc` 重定向）| 现在**所有 printf 全部丢失**，等于没有日志 |
| **P0** | `Error_Handler()` 改为"记录错误码 + 存快照 + 复位"（禁止死循环）| 17 个调用点目前都是"静默卡死" |
| **P0** | `main.c:61` 主循环移除 `lwip_comm_init()` | 内存池泄漏、越跑越坏 |
| **P0** | `pds_soc_ethernet.c` 错误路径补 `frame.descriptor` | NULL 解引用 → HardFault |
| **P1** | 复位原因（`RCC->CSR`）+ 备份寄存器/`.noinit` 故障快照 | 让"重启"变成可复盘 |
| **P1** | Fault/NMI/各 Fault Handler 打印 CFSR/HFSR/PC/LR | 现场可定位 |
| **P1** | `canSend()` 返回真实结果 + CAN 错误计数（LEC/REC/TEC/Bus-Off）| 通信故障可观测 |
| **P1** | 注册 0x1003/0x1014 + 应用调用 `EMCY_setError` | 故障上总线 |
| **P1** | 参数/身份持久化（Flash 参数区 + CRC + 版本宏 + UID）| 现场确认"哪一版/SN/参数" |
| **P2** | 调度器接入 `App_ADC/App_SPI/App_I2C/App_FMC/App_CAN` | 已写好的采集/自检代码目前**全部静默失效** |
| **P2** | `LWIP_STATS/LWIP_DEBUG` 打开、`ethernetif` 链路状态改为真实读 PHY | 网络诊断 |
| **P2** | `lwip_localtime` 自增 + 调用 `lwip_periodic_handle()` | TCP/ARP 定时目前完全不运行 |
| **P2** | 数码管/LED 诊断码显示表 | 无串口也能读故障 |

---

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
