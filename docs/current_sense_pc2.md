# 电流采样通道（pdc1..pdc7）实现记录

日期：2026-10-19　　基线：v0.3.0（CANopen，无以太网）

## 硬件关系（每路独立系数）

| 通道 | AIN 索引 | 引脚 | 采样关系 V = Iout × 系数 | 系数 (V/A) |
|---|---|---|---|---|
| **pdc1** | 12 | PC2 | `5.49 × 0.0183` | **0.100467** |
| **pdc2** | 9  | PB0 | `11 × 0.0183`   | **0.201300** |
| **pdc3** | 10 | PB1 | `3.63 × 0.0183` | **0.066429** |
| **pdc4** | 8  | PA0_C | `5.49 × 0.0183` | **0.100467** |
| **pdc5** | 3  | PF13 | `0.02 × 47`     | **0.940000** |
| **pdc6** | 2  | PF12 | `15 × 0.0279`   | **0.418500** |
| **pdc7** | 1  | PF11 | `47 × 0.0279`   | **1.311300** |

> **pdc0（PA6）/ pdc0_alt（PC3_C）是 24V 电压采样**，不属于电流通道。

## 软件实现

- **系数表**：`bspAinCurCh[]`（`bsp_ain.c`），单位 **µV/A**（= V/A × 1e6）
- **换算**（整数，无浮点）：
  ```
  mV    = raw × 3300 / 4095        （3.3 V 参考、12 bit）
  I(mA) = mV × 1e6 /  coefficient  （I = V / 系数）
  ```
- **周期日志**：每 **3 秒**打印 7 行（`statusWorkFn` → `bspAinPrintCurrents(true)`）
  ```
  CUR pdc1: adc=2  I=0.016 A
  CUR pdc2: adc=4  I=0.020 A
  CUR pdc3: adc=1  I=0.000 A
  CUR pdc4: adc=2  I=0.016 A
  CUR pdc5: adc=4  I=0.014 A
  CUR pdc6: adc=7  I=0.055 A
  CUR pdc7: adc=16 I=0.040 A
  ```
- **命令**：`cur`（打印 7 路电流）· `ain` / `ain raw`（全部 ADC 通道，电压/温度/Vrms）
- **旧接口**：`bspAinReadCurrent()` 已删除，统一用 `bspAinReadCurrentCh(ch, &raw, &ma)`

## 满量程参考（便于现场判断量程是否合理）

| 通道 | raw=4095 时电流 |
|---|---|
| pdc1 / pdc4 | 32.85 A |
| pdc2 | 16.39 A |
| pdc3 | 49.68 A |
| pdc5 | 3.51 A |
| pdc6 | 7.89 A |
| pdc7 | 2.52 A |
