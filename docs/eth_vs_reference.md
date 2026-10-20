# 以太网软件设计对比：本工程 v0.4.x vs 参考工程（feature/http）

参考工程在 **NUCLEO-H745ZI-Q 评估板**上实测 **ping / HTTP 均正常**（本次已复现在本机环境，IP 192.168.1.99）。
本工程 PSU 板（KSZ8081）此前排查结论为"能收不能发"。以下是**软件设计层面**的对比。

## 1. 结论先说

| 结论 | 说明 |
|---|---|
| ✅ **H745 侧（MAC + RMII + Zephyr 驱动）是通的** | 评估板用同一颗 MCU、同样的 RMII 接法、同样的 Zephyr 驱动，链路/收发正常 |
| ✅ **Kconfig 层面没有"我们缺了某关键项"** | 两边都是 `NET_IPV4 + NET_L2_ETHERNET + ETH_STM32_HAL(V2)`，实际差异见 §2 |
| ⚠️ **PHY 驱动选型不同** | 参考板 LAN8742 → 用 `ethernet-phy` 通用驱动；本工程 KSZ8081 **有专用驱动**却改用了通用驱动 |
| ✅ **KSZ8081 专用驱动解开了一个争议点** | 见 §3：`REF_CLK_SEL` 的含义在驱动里有明确定义 |

## 2. Kconfig 差异（参考 vs 本工程 v0.4.0）

| 配置 | 参考工程 | 本工程 | 建议 |
|---|---|---|---|
| `NET_CONNECTION_MANAGER` | **y** | n | **建议采用**：自动随 carrier 上下调 iface，省掉手写链路监视 |
| `NET_CONTEXT_NET_PKT_POOL` | **y** | n | 建议采用（每 context 独立 pkt 池）|
| `NET_BUF_TX_COUNT` / `RX_COUNT` | **128** | 32 | 建议 128（本工程 32 对 ping 够用，但突发容易丢）|
| `NET_MAX_CONTEXTS` | 32 | 10 | 按需 |
| `NET_SHELL` + `NET_STATISTICS_USER_API` | **y** | n | **强烈建议**：`net iface` / `net stats` 能直接看到链路状态与 RX/TX 错误计数，排查效率远高于自定义命令 |
| `NET_CONFIG_AUTO_INIT` | 默认 y | **n** | 本工程因早期看门狗复现改成了 n + 手动加地址；若时钟/链路正常，**建议改回 y** |
| `PHY_LOG_LEVEL_INF` | — | y | 本工程加了很多 ETH 日志；建议只保留必要级别，避免 printk 影响实时性（此前心跳灯问题即与此相关）|

## 3. PHY 驱动：本工程应改用 KSZ8081 专用驱动

Zephyr 自带 `CONFIG_PHY_MICROCHIP_KSZ8081`（`drivers/ethernet/phy/phy_microchip_ksz8081.c`）。

### 3.1 专用驱动做了什么（对应我们手写的 fixup）

```c
static int phy_mc_ksz8081_static_cfg(dev) {
    /* 1) 清 factory mode + NAND tree */
    omso &= ~FACTORY_MODE_MASK & ~NAND_TREE_MASK;
    /* 2) 按 interface-type 强制 RMII */
    omso |= RMII_OVERRIDE_MASK;  omso &= ~MII_OVERRIDE_MASK;
    /* 3) 按 interface-type 决定 REF_CLK_SEL（关键！）*/
    if (phy_iface == KSZ8081_RMII)         ctrl2 |=  REF_CLK_SEL;   // 1
    else                                    ctrl2 &= ~REF_CLK_SEL;  // 0
}
```

**DT 属性定义（`microchip,ksz8081.yaml`）**：

| `microchip,interface-type` | `CTRL2.REF_CLK_SEL`（bit7）| 含义 |
|---|---|---|
| `"mii"` | 0 | MII |
| **`"rmii"`** | **1** | **REF_CLK 作为输出**（PHY 由 25 MHz 晶振产生 50 MHz 给 MAC）|
| **`"rmii-25MHz"`** | **0** | **REF_CLK 不作为输出**（外部时钟模式）|

> **这就是之前争论的答案**：`REF_CLK_SEL=0` 是**驱动明确支持的正常模式**（`rmii-25MHz`），
> 不是"非法配置"。本板（50 MHz 送 XI、REF_CLK 悬空）用的正是这一档 —— 与驱动行为一致。

### 3.2 本工程当时的取舍（以及问题）

- 曾用 KSZ8081 专用驱动，但遇到 **factory mode 导致 `-ETIMEDOUT`** → 改成通用 `ethernet-phy` + 手写 MDIO fixup。
- 建议**回归专用驱动**：把 fixup 保留为"驱动初始化之前"的兜底（或直接去掉，交给驱动的 `static_cfg`），
  因为专用驱动还带有链接状态机、ANEG 流程、ICS 中断、reset-gpios 等完整逻辑，维护性远好于手写。

## 4. 启动/链路策略差异

| 环节 | 参考工程 | 本工程 v0.4.0 |
|---|---|---|
| iface 上线 | `NET_CONNECTION_MANAGER` 自动 | 手写：carrier 就绪后 `net_if_up()` + 补加静态地址 |
| 链路监视 | 内核 PHY 状态机 | 自写 2 秒轮询 + printk（即后来导致调度问题的部分）|
| 静态 IP | `NET_CONFIG_MY_IPV4_ADDR` + AUTO_INIT | 同左，但 `AUTO_INIT=n` + 手动设置 |

**建议**：恢复以太网时按"参考工程的路子"——`CONNECTION_MANAGER=y` + `AUTO_INIT=y` + 专用 PHY 驱动 +
`NET_SHELL`，把手写的链路监视/自测代码全部去掉（那些代码当初是为定位"能收不能发"临时加的）。

## 5. 参考工程不能说明的部分

| 项 | 原因 |
|---|---|
| KSZ8081 的 TX 通不通 | 评估板是 **LAN8742**，PHY 不同，无法证明 KSZ8081 侧 |
| 本板的 MDI/变压器 | 只能在 PSU 板上验证 |

⇒ **参考工程证明了 MCU 侧无问题**；PSU 板的"能收不能发"仍需在 KSZ8081/板级侧定位
（换 PHY 批次、MDI 走线、PHY 焊接）。
