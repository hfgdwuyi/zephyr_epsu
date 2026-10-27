/* KSZ8081 PHY 上电 strap 修复（以太网 bring-up 用）
 *
 * 背景：本板 KSZ8081RND 上电后 OMSO(0x16) 的 factory-mode 位 = 1。该状态下
 * PHY 不在 REF_CLK 引脚输出 50MHz，H7 的 ETH MAC 拿不到 RMII 参考时钟，
 * DMA 软复位(DMAMR.SWR)永远等不到完成 → HAL_ETH_Init 返回 HAL_ERROR。
 *
 * Zephyr 的 KSZ8081 专用驱动遇到 factory mode 会直接返回 -ETIMEDOUT（它清
 * factory mode 的代码在另一个函数里，走不到），于是 PHY 设备 not ready、eth
 * 驱动连链路回调都不挂。因此这里用通用 PHY 驱动 + 本模块自行修正：
 *   OMSO  : 清 factory mode / NAND tree，强制 RMII
 *   CTRL2 : REF_CLK_SEL = 1 → REF_CLK 输出 50MHz
 *
 * 执行时机：SYS_INIT POST_KERNEL 57 —— MDIO 驱动(50) 之后、ETH MAC(60) 之前。*/
#ifndef BSP_ETH_PHY_H_
#define BSP_ETH_PHY_H_

/* 打印并修正 KSZ8081 的 strap 覆盖寄存器；返回 0 表示流程走完（不保证硬件一定好）*/
int bspEthPhyFixup(void);
void bspEthPhyNormalize(void);

/* 只重新清 factory mode + 选 REF_CLK（不复位、不重启自协商），幂等。
 * 用途：通用 PHY 驱动在 MAC 之后初始化时会复位 PHY，复位会把 OMSO 恢复成
 * strap 默认值（factory mode）→ REF_CLK 停摆 → MAC 的 DMA 卡死。
 * 因此在所有设备初始化完成后再补一次。*/
int bspEthPhyRefix(void);

/* 立即发一个 UDP 包给 ETH_LINKTEST_PEER（触发 ARP 广播），返回 sendto 结果。
 * 供串口 nettest 命令按需调用，便于与 Mac 侧 tcpdump 精确对齐。*/
int bspEthLinkTestOnce(void);

/* 让某根 ETH TX 引脚输出 0.5Hz 慢方波，便于在 PHY 一侧用万用表验证通断
 * （MCU 为 BGA 无法探测时使用）。pin: 0=PG11(TXEN) 1=PG13(TXD0) 2=PG12(TXD1)。
 * 传入非法值即停止并恢复 AF11。*/
void bspEthTxToggle(uint8_t pin);

/* 立即启动一次 PHY 内部环回自测（结果打印 ETH-LOOP-RESULT: OK/FAIL）*/
void bspEthPhyLoopbackTestStart(void);

/* 发一批广播 UDP 并对比 MAC 的 MMC 发送计数，判断 MAC 是否真的把帧发了出去 */
void bspEthMmcTxTest(void);
void bspEthMmcRxReport(void);
void bspEthSetPromisc(bool on);
void bspEthRxPinSample(uint32_t ms);
void bspEthLoopbackRxPinTest(uint32_t ms);
void bspEthLoopbackRxPinTestStart(uint32_t ms);
void bspEthAnalogLoopbackTest(uint32_t ms);

/* MAC 内部环回自测（绕开 PHY，判断 MAC 发出的数据是否正确）*/
void bspEthMacLoopbackSelfTest(void);

/* 强行驱动 RMII 发送总线（TX_EN 常高, TXD0/TXD1 1Hz），用对端链路判断 PHY 数据通路 */
void bspEthTxDriveData(unsigned int enable);

/* 只软复位 PHY 回到 strap 默认值、不写任何寄存器（对比参考工程做法；重启恢复）*/
void bspEthPhyToStrapDefault(void);

/* 运行时切换 REF_CLK 方向（CTRL2.bit7）：1=输出(2xXI=100MHz，仅诊断用)，0=安全默认 */
void bspEthRefClkOut(unsigned int enable);

/* 打印 PHY 全部寄存器 0x00-0x1F（与手册逐条对照）*/
void bspEthPhyDumpAll(void);

/* 只广播 10BASE-T 并重启自协商 / 恢复 10-100 全能力（判断是否仅 100M 发送通路坏）*/
void bspEthForce10M(void);
void bspEthForce100M(void);

/* 打印当前 PHY 关键寄存器（供 netinfo 等诊断使用）*/
void bspEthPhyDump(const char *tag);

#endif /* BSP_ETH_PHY_H_ */
