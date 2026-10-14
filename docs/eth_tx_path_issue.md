# ePSU 以太网 TX 通路故障定位报告（fw 0.4.0 bring-up）

## 结论（一句话）

板上 **MCU → PHY 的 RMII 发送信号**（`PG11=TXEN`、`PG13=TXD0`、`PG12=TXD1`）
存在**断路或接错**；**接收方向完好**，MCU 与 PHY 的其他部分均已逐一验证正常。

## 现象

| 观察 | 结果 |
|---|---|
| PHY 链路 / 自协商 | 正常：`Link speed 100 Mb, full duplex`，对端在（`ANLPAR=0xCDE1`）|
| 板子收包 | 正常：能收到对端每一帧（ARP 请求、免费 ARP、组播），并可识别 `ARP request ... for 192.168.1.100` |
| 板子发包（软件看）| 正常：`ETH-LINKTEST: udp->192.168.1.10 ret=12 errno=0`，无任何 TX 报错 |
| 板子发包（线上看）| ❌ 对端 tcpdump **看不到任何源 MAC 为 `02:80:E1:1C:0E:D5` 的帧** |

## 关键判据（固件内置自测，无需仪器）

| 检查项 | 方法 | 结果 |
|---|---|---|
| MCU 引脚驱动能力 | PG11/PG13/PG12 配为 GPIO 推挽，推高/拉低后读回 IDR | ✅ `drive-hi->IDR=1`、`drive-lo->IDR=0` |
| 引脚复用 | 读 GPIOG `MODER` / `AFR[1]` | ✅ 11/12/13 均为 `AF11`（`AFRH=0x00BBB000`）|
| MAC 使能 | `AHB1ENR` / `MACCR` / `DMAMR` | ✅ 三个时钟门控全开、`TE=RE=1`、`SWR=0`、100M 全双工 |
| **MCU↔PHY 数据通路** | **PHY 内部环回（`BMCR.bit14`）：PHY 把 MAC 发来的 TXD/TX_EN 直接回送到 RXD/CRS** | ❌ **FAIL（收不到自己发出的帧）** |

其他已排除项：D-Cache 未开启（`CONFIG_DCACHE` 未设置）→ 无缓存一致性问题。

## 为什么"能收不能发"时链路看起来完全正常

PHY 在 `TX_EN` 为低时会**自行产生 idle 符号**，因此对端可以完成链路建立与自协商
（`link=1`、`ANLPAR` 有值）；但 PHY **永远不会把任何数据帧发到线上** ——
这正是"链路正常、ARP 有请求无应答、ping 不通"的根本原因。

## 需要硬件确认（断电，万用表蜂鸣档，对照原理图）

| MCU 侧 | PHY 侧 |
|---|---|
| **PG11** | TXEN |
| **PG13** | TXD0 |
| **PG12** | TXD1 |

- **任一不通** → 补焊 / 飞线
- **三根皆通** → 判定 **PHY 的 RMII 发送输入已损坏** → 更换 KSZ8081
  - 历史风险提示：bring-up 期间曾出现「50 MHz 振荡器与 PHY 的 REF_CLK 输出（100 MHz）
    在同一网络上同时对驱」的时段，存在打伤 PHY/振荡器的可能
- 也可用示波器对照：发包时 MCU 侧 PG11 有脉冲、PHY 侧 TXEN 无脉冲 → 即断线

## 修复后验证（无需修改任何代码）

1. 串口执行 `ethloop` → 期望输出 `ETH-LOOP-RESULT: OK`
2. 对端执行 `ping 192.168.1.100` → 应收到回包
3. 串口 `netinfo` → 应显示 `carrier=link-ok  ipv4=192.168.1.100`

## 附：本板 PHY 侧已知的非标点（固件已处理）

KSZ8081 上电 strap 默认进入 **factory mode**（`OMSO(0x16) bit15=1`），此时
REF_CLK 输出关闭；且该板 XI 为 **50 MHz**，`CTRL2.bit7=1` 时 REF_CLK 会输出
**100 MHz**（非 RMII 所需的 50 MHz）。固件已按 **方案 B** 处理：
外部 50 MHz 同时驱动 XI 与 PA1，`CTRL2.bit7=0`（REF_CLK 作输入），
并在每次开机清理 factory mode 与 loopback/掉电/隔离位。
