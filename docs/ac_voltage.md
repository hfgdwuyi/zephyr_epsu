# 交流电压采样（AC meter）设计记录

日期：2026-10-19　　基线：v0.3.0（CANopen，无以太网）

## 1. 硬件路径

| 信号 | 引脚 | 说明 |
|---|---|---|
| 交流采样输入 | **PC2_C**（ADC3_INP0）| 采样电路：`Vadc = 1.65 V + Vin × 0.004773` |
| 过零比较器输出 | **PC14**（zero_en，数字输入）| TL3310 输出方波，**2 × 工频**（50 Hz → 100 Hz）|
| 采样镜像输出 | **PA5**（DAC1_OUT2，12 bit）| 输出 AC 采样的 ADC 结果，便于示波器观察；**呼吸灯不再占用该通道** |

## 2. 算法（ac_meter，1 kHz 线程）

```
每个 tick:
  1) raw = ADC(adc_vin)
  2) PA5 = raw × 3300 / 4095                       ← 采样镜像
  3) 过零: 记边沿时刻 → 周期 → 频率（接受 30–75 Hz）
  4) 滑窗: 窗口长度 = 一个完整周期（周期变化时重建）
       mean     = sum / N
       variance = sumsq / N − mean²                ← 自动扣除 1.65 V 直流偏置
       rms_ac   = isqrt(variance)                  ← 交流分量真有效值
       Vin_rms  = rms_ac × 20953 / 100
  5) 有效性: 超过 2×最大周期（≈66 ms）无过零 → 判"无交流"
```

## 3. 输出

### 每秒日志（直接打印计算结果）

```
AC: Vin=229.8 Vrms  f=50.0 Hz  edges=123
```

- `Vin`：交流电压有效值（整周期窗口真有效值，已自动扣除 1.65 V 直流偏置）
- `f`：由过零点测得的频率
- `edges`：**累计过零边沿数**（每 0.1 s 一个边沿属正常：50 Hz → 100 边沿/秒；不增长说明过零信号没进来）

> 不再提供 `ac` 命令；需要看原始 ADC / 过零边沿数时，可临时查 `ain raw`（含 adc_vin 通道）。
> PA5 仍持续输出采样镜像波形，可直接用示波器观察。

## 4. 排障指引（用 edges 判断）

| 现象 | 结论 |
|---|---|
| `edges=0` 且 `Vin=0` ✗ | **过零信号没进来** → 查 TL3310 供电/输出、PC14 是否有 100 Hz 方波 |
| `edges` 递增但 `Vin=0` ✗ | 过零正常，**ADC 通道有问题** → 查 PC2_C 采样电路/偏置电压（应≈1.65 V）|
| `edges` 递增且 `Vin` 合理 ✓ | 正常 |
| `Vin` 明显偏差 ✗ | 核对 `AC_METER_VIN_SCALE_MUL/DIV`（现为 20953/100）与硬件分压比 |

## 5. 相关代码

| 文件 | 内容 |
|---|---|
| `src/ac_meter/ac_meter.c/.h` | 采样、过零、RMS、PA5 镜像、每秒打印、`acMeterGetEdgeCount()` |
| `src/indicator/indicator.c` | **已停止驱动 PA5**（保留模式逻辑）|
| `src/terminal/uart_cmd.c` | `ac` 命令 |
| `src/scheduler/scheduler.c` | ac_meter 线程（1 kHz，优先级 4）|
