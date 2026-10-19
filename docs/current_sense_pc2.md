# PC2 电流采样（当前版本修改记录）

日期：2026-10-19　　基线：v0.3.0（CANopen，无以太网）

## 硬件对应关系

| 项 | 值 |
|---|---|
| 采样引脚 | **PC2** |
| ADC 资源 | **ADC3_INP12**（`app.overlay` 的 `io-channels` 索引 **12**，逻辑名 `AIN_ADC_PDC1`）|
| 分流电阻 | **0.0183 Ω** |
| 放大倍数 | **5.49** |
| 传递关系 | **V(采样电压) = I(电流) × 5.49 × 0.0183** |
| 反算 | **I(A) = V / 0.100467**（≈ 9.9535 A/V）|

## 软件实现

- **周期日志**：`application/src/scheduler/scheduler.c` 的 `statusWorkFn()`，**每 3 秒**打印**全部 ADC 通道**
  （原始 ADC + 换算值，PC2 这一路打印电流，单位 A）：
  ```
  --- ADC (all channels) ---
  AIN[ 0] adc_12v       23.590 V  raw=3021
  ...
  AIN[12] adc_pdc1       0.015 A  raw=2
  ...
  ```
- **实现位置**：`bspAinPrintAll(bool with_raw)`（`bsp_ain.c`），命令 `ain [raw]` 与周期日志共用
- **手动命令**：`cur`（单路快速读数）与 `ain [raw]`（全部通道）
- **共用 API**：`bspAinReadCurrent(&raw, &mv, &ma)`（`bsp_ain.c`）—— 公式只维护一处
- 换算：整数运算，无浮点（Zephyr printk 不带 %f）
  - `0.1mV = raw × 33000 / 4095`（3.3 V 参考、12 bit）
  - `I(mA) = 0.1mV × 0.99535`（即 `raw` 到 mA 的整数换算）
- 输出示例：
  ```
  CUR PC2: adc=2  I=0.015 A
  ```

## 典型点校验

| 原始 ADC | 采样电压 | 换算电流 | 校核（V/0.100467）|
|---|---|---|---|
| 4095 | 3.300 V | 32.847 A | 32.85 A ✓ |
| 1000 | 0.805 V | 8.01 A | 8.01 A ✓ |

## 假设与注意

1. **VREF = 3.3 V**（若实际基准不同，按比例修正 `CUR_VREF_MV_X10`）。
2. **采样信号直接进 ADC，不经过分压**（若硬件有分压，需要再乘分压比）。
3. 读取用 `bspAinGetRawValue()` 的原始值，**不使用** `sensorGetPhys()`（后者按 47k:4.7k 分压换算，不适用本通道）。
