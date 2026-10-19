# TPS25762-Q1（Type-C PD）通讯排查记录

日期：2026-10-19　　固件：v0.4.1 基线（ETH 已关闭）
数据来源：TI《TPS25762-Q1 数据手册》SLVSGL9B、《TPS257xx-Q1 系统遥测》ZHDA100A

## 1. 硬件现状

| 项 | 现状 | 结论 |
|---|---|---|
| MCU 侧总线 | **I2C3：SCL=PH7，SDA=PH8**，400 kHz，上拉已实测 **3.3 V** | ✅ 总线正常 |
| TPS 目标口 | **pin25 = GPIO2/I2C_SCL2、pin26 = GPIO3/I2C_SDA2**（手册称"目标 I2C"）| 需配置才暴露 |
| TPS 控制口 | **pin3 = I2C_SCL1、pin4 = I2C_SDA1**，外接 **@0x50 配置 EEPROM**（由外部设备写入）| 芯片启动时读配置 |
| TVSP（pin22）| **10 Ω + 两个电容（阻尼网络）**，**无 RTVSP 电阻** | 电平≈0 V ⇒ **TVSP 索引 0** |
| 索引 0 含义 | **Boot Mode = EEPROM**，**I2C 逻辑 3.3 V**，目标地址 **0x22 / 0x26** | ✅ 电平/地址匹配 |
| PD 功能 | 上电后 Type-C **正常工作，有 5 V 输出** | ✅ 功率级/状态机正常 |

## 2. 实测结果

```
scan i2c1:  ACK 0x48 / 0x52 / 0x53        ← MCU 的 I2C 子系统正常
scan i2c3:  total 0 device(s)             ← TPS 目标口不应答
i2cread 3 0x22/0x23/0x26/0x27 → rc=-5     ← 地址阶段即 NACK
```

⇒ **ACK 发生在地址阶段**，说明不是寄存器格式问题，而是 **I2C2 目标口没有被芯片暴露**。

## 3. 根因（手册依据）

- 引脚表：`GPIO2 (I2C_SCL2)` = *"Multifunction pin. GPIO; **or** target I2C Clock Input"*
- §8.3.11：*"**Depending upon application configuration**, the TPS25762-Q1 **may expose** target port, I2C2"*
- 默认应用配置（Table 8-7）中**没有任何 I2C2/GPIO2 条目** ⇒ 默认不暴露目标口

⇒ **根因：EEPROM 里的应用配置未启用 I2C2 目标口（host interface），pin25/26 保持 GPIO。**

## 4. 解决路径

### 方案 ①（推荐）：改 EEPROM 配置
1. 用 TI GUI 打开现有配置，找到 **Host Interface / I2C2 / GPIO 配置**，把 **GPIO2/GPIO3 设为 I2C2**，目标地址保持 **0x22 / 0x26**；
2. 重新写入 @0x50 EEPROM；
3. **断电再上电**（boot 配置仅在上电瞬间读取，热复位无效）；
4. 验证：`i2cscan` 应出现 0x22/0x23 → `tps` 读取遥测。

### 方案 ②（备选）：改 RTVSP + 固件下发配置
- 加 **RTVSP = 13.0 kΩ（1%）+ 由 LDO_5V 控制的三极管** → TVSP 索引 5 = **External HUB/MCU + 3.3 V**；
- 由 MCU 通过 host interface 下发配置（工作量大，且配置下发前 PD 不工作）。

### 待确认
- **PH7/PH8 是否确实接 pin25/26**（若接在 pin3/4 则成为 EEPROM 总线上的从机，永不 ACK）。

## 5. 软件现状（已就绪，等硬件配置）

| 文件 | 内容 |
|---|---|
| `application/src/external/tps25762.c/.h` | 驱动：探测 0x22→0x23→0x26→0x27；读 STATUS(0x1A) 遥测块（字节 6..12）并换算 |
| `application/src/terminal/uart_cmd.c` | 新增 `tps` 命令：打印地址、原始字节、DEVICE_INFO/CUSTOM_ID、DCDC1/VIN/VBUS/VNTC |
| 换算系数 | DCDC1V 10 mV/LSB（低 12 位）· DCDC1I 25 mA/LSB · VIN 80 mV/LSB · VBUS 98 mV/LSB · VBUS 电流 23 mA/LSB · VNTC 14 mV/LSB

配置到位后 `tps` 即可读出工作电压/电流，无需改代码。
