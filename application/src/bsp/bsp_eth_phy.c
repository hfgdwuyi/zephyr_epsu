/* KSZ8081 PHY strap 修正（必须在 ETH MAC 初始化之前跑）
 *
 * 背景：本板 KSZ8081RND 上电后 OMSO(0x16) 的 factory-mode 位 = 1。该状态下 PHY
 * 不在 REF_CLK 引脚输出 50MHz，H7 的 ETH MAC 拿不到 RMII 参考时钟，DMA 软复位
 * (DMAMR.SWR) 永远完不成 → HAL_ETH_Init 返回 HAL_ERROR。
 *
 * 为什么不用 Zephyr 的 mdio/PHY 设备：
 *   mdio 是 MAC 的子节点，Zephyr 构建期强制"子节点不得早于父节点初始化"，因此
 *   无法让 PHY 配置排在 MAC 初始化之前；而 KSZ8081 专用驱动遇到 factory mode
 *   会直接 -ETIMEDOUT 退出、导致 PHY 设备 not ready（eth 驱动连链路回调都不挂）。
 * 所以这里在 POST_KERNEL 59（MAC 的 60 之前），自己把 MDIO 通路搭起来（使能
 * ETH1MAC 时钟 + 配 MDIO 引脚 + 设分频），用 STM32 HAL 的 PHY 寄存器接口直接
 * 读写，把 OMSO/CTRL2 修好。MAC 驱动 60 初始化时就能正常起时钟。*/

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>

#include <zephyr/net/net_if.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/socket.h>

#include <stm32h7xx_hal.h>
#include <stm32h7xx_ll_gpio.h>

#include "bsp_eth_phy.h"
#include "bsp_wtdg.h"
#include "bsp_dio.h"
#include "max6703a.h"
#include "uart_cmd.h"

#define PHY_ADDR 0x00

#define REG_BMCR   0x00u /* 基本控制：bit15=软复位, bit12=自协商使能, bit9=重启自协商 */
#define REG_BMSR   0x01u /* 基本状态：bit2 = link up */
#define REG_PHYID1 0x02u
#define REG_PHYID2 0x03u
#define REG_OMSO   0x16u /* Operation Mode Strap Override */
#define REG_CTRL2  0x1Fu /* bit7 = REF_CLK_SEL */
#define REG_ANAR   0x04u /* 自协商广播能力 */
#define REG_ANLPAR 0x05u /* 对方（Link Partner）能力：全 0 表示没收到任何链路脉冲 */

#define BMCR_RESET         BIT(15)
#define BMCR_ANENABLE      BIT(12)
#define BMCR_ANRESTART     BIT(9)

#define OMSO_FACTORY_MODE  BIT(15)
#define OMSO_NAND_TREE     BIT(5)
#define OMSO_RMII_OVERRIDE BIT(1)
#define OMSO_MII_OVERRIDE  BIT(0)

#define CTRL2_REF_CLK_SEL  BIT(7)

/* REF_CLK 模式：1 = 置位 CTRL2.bit7（PHY 输出 REF_CLK），0 = 清位（REF_CLK 作输入）。
 *
 * 本板硬件 = 方案 B：一颗 50MHz 有源振荡器同时驱动 PHY 的 XI 和 H7 的 PA1
 * （RMII 参考时钟），所以 PHY 的 REF_CLK 必须不输出 —— 本宏 = 0。
 *
 * 为什么必须为 0（实测，2026-10-14）：
 *   板载 XI 为 50MHz 时置 1，PHY 会在 REF_CLK 上输出 100MHz（= XI 倍频；数据手册
 *   的默认设计是 25MHz 晶振输入 → REF_CLK 输出 50MHz），而 H7 的 RMII 要求 50MHz；
 *   更关键的是方案 B 下 PA1 网络已由振荡器驱动，置 1 会变成两个输出对打（波形畸变、
 *   器件发热、PHY 链路检测异常）。置 0 后 REF_CLK 为输入，PA1 只由振荡器驱动，
 *   即数据手册的 50MHz 时钟模式。
 *
 * 若将来改回方案 A（XI 换 25MHz 晶振、由 PHY 输出 REF_CLK 给 PA1），把本宏改 1。*/
#define PHY_REFCLK_SEL 0

/* 只用到 Instance（MDIO 寄存器在 MAC 寄存器块里），不需要完整 HAL 初始化 */
static ETH_HandleTypeDef hethMdio;

static int phyRd(uint8_t reg, uint16_t *val)
{
	uint32_t v = 0;

	if (HAL_ETH_ReadPHYRegister(&hethMdio, PHY_ADDR, reg, &v) != HAL_OK) {
		return -EIO;
	}
	*val = (uint16_t)v;
	return 0;
}

static int phyWr(uint8_t reg, uint16_t val)
{
	return (HAL_ETH_WritePHYRegister(&hethMdio, PHY_ADDR, reg, val) == HAL_OK) ? 0 : -EIO;
}

void bspEthPhyDump(const char *tag)
{
	uint16_t id1 = 0, id2 = 0, bmcr = 0, bmsr = 0, omso = 0, ctrl2 = 0;

	(void)phyRd(REG_PHYID1, &id1);
	(void)phyRd(REG_PHYID2, &id2);
	(void)phyRd(REG_BMCR, &bmcr);
	(void)phyRd(REG_BMSR, &bmsr);
	(void)phyRd(REG_OMSO, &omso);
	(void)phyRd(REG_CTRL2, &ctrl2);

	printk("ETH-PHY[%s]: ID=0x%04X%04X BMCR=0x%04X BMSR=0x%04X link=%u\r\n",
	       tag, id1, id2, bmcr, bmsr, (bmsr >> 2) & 1u);
	unsigned int refclk_out = (ctrl2 >> 7) & 1u;

	printk("            OMSO=0x%04X (factory=%u rmii=%u) CTRL2=0x%04X (refclk_sel=%u %s)\r\n",
	       omso, (omso >> 15) & 1u, (omso >> 1) & 1u, ctrl2, refclk_out,
	       refclk_out ? "<- 危险: PHY 正驱动 REF_CLK(2xXI=100MHz)!" :
			    "(未输出; 手册定义 REF_CLK 为输出脚，保持悬空，切勿灌入 50MHz)");
}

/* MAC 初始化之前，自己把 MDIO 通路搭起来（eth 驱动的 pinctrl/时钟此时还没跑）*/
static void mdioBringUp(void)
{
	/* MDIO 寄存器在 ETH1MAC 里，先开它的时钟 */
	__HAL_RCC_ETH1MAC_CLK_ENABLE();

	/* PA2 = ETH_MDIO, PC1 = ETH_MDC（AF11）。eth 驱动稍后会用自己的 pinctrl
	 * 再配一遍，配置相同、幂等。*/
	LL_GPIO_SetPinMode(GPIOA, LL_GPIO_PIN_2, LL_GPIO_MODE_ALTERNATE);
	LL_GPIO_SetAFPin_0_7(GPIOA, LL_GPIO_PIN_2, LL_GPIO_AF_11);
	LL_GPIO_SetPinSpeed(GPIOA, LL_GPIO_PIN_2, LL_GPIO_SPEED_FREQ_VERY_HIGH);
	LL_GPIO_SetPinOutputType(GPIOA, LL_GPIO_PIN_2, LL_GPIO_OUTPUT_PUSHPULL);
	LL_GPIO_SetPinPull(GPIOA, LL_GPIO_PIN_2, LL_GPIO_PULL_NO);

	LL_GPIO_SetPinMode(GPIOC, LL_GPIO_PIN_1, LL_GPIO_MODE_ALTERNATE);
	LL_GPIO_SetAFPin_0_7(GPIOC, LL_GPIO_PIN_1, LL_GPIO_AF_11);
	LL_GPIO_SetPinSpeed(GPIOC, LL_GPIO_PIN_1, LL_GPIO_SPEED_FREQ_VERY_HIGH);
	LL_GPIO_SetPinOutputType(GPIOC, LL_GPIO_PIN_1, LL_GPIO_OUTPUT_PUSHPULL);
	LL_GPIO_SetPinPull(GPIOC, LL_GPIO_PIN_1, LL_GPIO_PULL_NO);

	hethMdio.Instance = (ETH_TypeDef *)DT_REG_ADDR(DT_NODELABEL(mac));
	HAL_ETH_SetMDIOClockRange(&hethMdio);

	printk("ETH-PHY: MDIO up (HCLK=%u Hz, MACMDIOAR=0x%08X)\r\n",
	       (unsigned int)HAL_RCC_GetHCLKFreq(),
	       (unsigned int)hethMdio.Instance->MACMDIOAR);
}

/* ---- 开机自动：ETH TX 三个引脚(GP11/TX_EN, PG13/TXD0, PG12/TXD1)的 GPIO 自检 ----
 * 在 eth 驱动(60)配置 pinctrl 之前，把引脚当普通推挽输出推高/拉低，然后读回
 * IDR（引脚真实电平）：
 *   推高→IDR=1 且 推低→IDR=0  → 引脚驱动正常（问题在到 PHY 的连线或更后面）
 *   推高→IDR=0 或 推低→IDR=1  → 引脚被外部拉偏/短路（硬件问题）
 * 这样做无需串口敲命令，结果直接出现在启动日志里。*/
static void txPinsSelfTest(void)
{
	static const uint8_t pin_no[] = { 11, 13, 12 };
	static const char *const pin_name[] = { "TX_EN/PG11", "TXD0/PG13", "TXD1/PG12" };

	/* 此时 eth 驱动的 pinctrl 还没跑，GPIOG 时钟需要自己开 */
	__HAL_RCC_GPIOG_CLK_ENABLE();

	for (size_t i = 0; i < ARRAY_SIZE(pin_no); i++) {
		uint32_t mask = BIT(pin_no[i]);
		unsigned int idr_hi, idr_lo;

		LL_GPIO_SetPinMode(GPIOG, mask, LL_GPIO_MODE_OUTPUT);
		LL_GPIO_SetPinOutputType(GPIOG, mask, LL_GPIO_OUTPUT_PUSHPULL);
		LL_GPIO_SetPinSpeed(GPIOG, mask, LL_GPIO_SPEED_FREQ_LOW);
		LL_GPIO_SetPinPull(GPIOG, mask, LL_GPIO_PULL_NO);

		LL_GPIO_SetOutputPin(GPIOG, mask);
		k_busy_wait(50);
		idr_hi = (unsigned int)((GPIOG->IDR >> pin_no[i]) & 1u);

		LL_GPIO_ResetOutputPin(GPIOG, mask);
		k_busy_wait(50);
		idr_lo = (unsigned int)((GPIOG->IDR >> pin_no[i]) & 1u);

		printk("ETHPIN %-10s drive-hi->IDR=%u drive-lo->IDR=%u  %s\r\n",
		       pin_name[i], idr_hi, idr_lo,
		       (idr_hi == 1u && idr_lo == 0u) ? "OK(引脚驱动正常)"
						      : "<- 引脚被外部拉偏/短路!");
	}

	printk("ETHPIN GPIOG: MODER=0x%08X ODR=0x%08X IDR=0x%08X AFR[1]=0x%08X\r\n",
	       (unsigned int)GPIOG->MODER, (unsigned int)GPIOG->ODR,
	       (unsigned int)GPIOG->IDR, (unsigned int)GPIOG->AFR[1]);
}

/* 归一化 PHY 的 CTRL2(0x1F)：
 * 清掉 "Disable Transmitter"(bit3)、"Remote Loopback"(bit2)、bit1。
 * 这几个位被诊断命令(ethloop/refclk/ethdata)置上后，PHY 会既不收也不发，
 * 表现为"链路正常但 RX/TX 都收不到任何帧、三根 RMII 接收线恒低"。
 * 注意：bit7(REF_CLK_SEL) 必须保持原值，不能一起清。*/
void bspEthPhyNormalize(void)
{
	uint16_t ctrl2 = 0;

	(void)phyRd(0x1F, &ctrl2);
	if (ctrl2 & (BIT(3) | BIT(2) | BIT(1))) {
		(void)phyWr(0x1F, (uint16_t)(ctrl2 & ~(BIT(3) | BIT(2) | BIT(1))));
		k_msleep(10);
		(void)phyRd(0x1F, &ctrl2);
	}
	printk("ETH-PHY: CTRL2=0x%04X (TX_DIS=%u REMOTE_LOOP=%u REF_CLK_SEL=%u)\r\n",
	       ctrl2, (unsigned)((ctrl2 >> 3) & 1u), (unsigned)((ctrl2 >> 2) & 1u),
	       (unsigned)((ctrl2 >> 7) & 1u));
}

int bspEthPhyFixup(void)
{
	uint16_t id1 = 0, id2 = 0, omso = 0, ctrl2 = 0, bmcr = 0, omsoRst = 0;

	/* STM32H7 的 ETH PHY 接口选择（SYSCFG_PMCR.EPIS_SEL）：本板是 RMII，必须显式设置。
	 * 依据：HAL 定义 SYSCFG_ETH_MII=0 / SYSCFG_ETH_RMII=EPIS_SEL_2(bit23)；
	 * 参考工程在初始化前显式 REG_BIT_SET(SYSCFG->PMC,23)；而 Zephyr 驱动与 HAL_Init
	 * 都不会设置它 => 若停在默认 0(MII)，MAC 会按 MII 时序工作（RMII 板子上收可侥幸、
	 * 发必然出不去）。这里先打印实际值，再强制设为 RMII。*/
	printk("ETH-SYSCFG: PMCR=0x%08X EPIS_SEL=%u %s\r\n",
	       (unsigned int)SYSCFG->PMCR, (unsigned int)((SYSCFG->PMCR >> 21) & 7u),
	       (((SYSCFG->PMCR >> 21) & 7u) == 4u) ? "(已是 RMII)" : "<- 不是 RMII！");
	HAL_SYSCFG_ETHInterfaceSelect(SYSCFG_ETH_RMII);
	printk("ETH-SYSCFG: 已设为 RMII, PMCR=0x%08X EPIS_SEL=%u\r\n",
	       (unsigned int)SYSCFG->PMCR, (unsigned int)((SYSCFG->PMCR >> 21) & 7u));

	txPinsSelfTest();   /* 自动做一次 ETH TX 引脚自检（开机日志里给结论）*/

	mdioBringUp();

	if (phyRd(REG_PHYID1, &id1) != 0 || phyRd(REG_PHYID2, &id2) != 0) {
		printk("ETH-PHY: MDIO 读不到 PHY，跳过 strap 修正\r\n");
		return -EIO;
	}

	bspEthPhyDump("before");

	/* 0) 清除 loopback(bit14) / 掉电(bit11) / 隔离(bit10)：
	 * 环回自测若在恢复前被复位打断，PHY 会一直停在环回（PHY 寄存器不受 MCU 复位
	 * 影响），表现为"链路正常但一个包都发不出去"。这里开机无条件清掉。*/
	if (phyRd(REG_BMCR, &bmcr) == 0) {
		uint16_t fixed = (uint16_t)(bmcr & ~(BIT(14) | BIT(11) | BIT(10)));

		if (fixed != bmcr) {
			printk("ETH-PHY: 清除 PHY loopback/掉电/隔离位 (BMCR 0x%04X -> 0x%04X)\r\n",
			       bmcr, fixed);
			(void)phyWr(REG_BMCR, fixed);
			bmcr = fixed;
		}
	}

	/* 1) 退出 factory mode / 关 NAND tree，把接口强制为 RMII */
	if (phyRd(REG_OMSO, &omso) == 0) {
		uint16_t want = (uint16_t)((omso & ~(OMSO_FACTORY_MODE | OMSO_NAND_TREE |
						     OMSO_MII_OVERRIDE)) | OMSO_RMII_OVERRIDE);

		if (want != omso) {
			(void)phyWr(REG_OMSO, want);
		}
	}

	/* 2) 软复位一次，并观察复位后 factory mode 是否回来 —— 这决定"通用 PHY
	 * 驱动稍后自己复位 PHY"会不会把我们的修正冲掉。*/
	(void)phyWr(REG_BMCR, BMCR_RESET);
	for (int i = 0; i < 50; i++) {
		k_msleep(10);
		if (phyRd(REG_BMCR, &bmcr) == 0 && !(bmcr & BMCR_RESET)) {
			break;
		}
	}
	if (phyRd(REG_OMSO, &omsoRst) == 0) {
		printk("ETH-PHY: OMSO after reset = 0x%04X (factory=%u) %s\r\n",
		       omsoRst, (omsoRst >> 15) & 1u,
		       (omsoRst & OMSO_FACTORY_MODE) ? "<- 复位会恢复 factory mode!" : "<- 复位不影响");
	}

	/* 3) 复位后重新清一遍（若复位恢复了 strap，这里必须再清）*/
	if (phyRd(REG_OMSO, &omso) == 0) {
		uint16_t want = (uint16_t)((omso & ~(OMSO_FACTORY_MODE | OMSO_NAND_TREE |
						     OMSO_MII_OVERRIDE)) | OMSO_RMII_OVERRIDE);

		if (want != omso) {
			(void)phyWr(REG_OMSO, want);
		}
	}

	/* 4) REF_CLK 模式选择（H7 RMII 需要 50MHz，见 PHY_REFCLK_SEL 说明）*/
	if (phyRd(REG_CTRL2, &ctrl2) == 0) {
		uint16_t want = PHY_REFCLK_SEL ? (uint16_t)(ctrl2 | CTRL2_REF_CLK_SEL)
					       : (uint16_t)(ctrl2 & ~CTRL2_REF_CLK_SEL);

		if (want != ctrl2) {
			(void)phyWr(REG_CTRL2, want);
		}
	}

	/* 5) 使能并重启自协商 */
	if (phyRd(REG_BMCR, &bmcr) == 0) {
		(void)phyWr(REG_BMCR, (uint16_t)((bmcr & ~BMCR_RESET) |
						 BMCR_ANENABLE | BMCR_ANRESTART));
	}

	bspEthPhyDump("after");
	return 0;
}

/* POST_KERNEL 59：早于 ETH MAC 的 60，且不受 mdio 子节点依赖约束 */
/* 只把静态 IPv4 地址挂到接口上（不等待链路、不阻塞、不打循环日志）。
 * 接口 up/down 交给 CONFIG_NET_CONNECTION_MANAGER 随 carrier 处理；
 * 这样既避免 net_config 的阻塞等待（曾导致看门狗复位循环），
 * 也能保证链路建立后地址立即生效。*/
static int ethDefaultIpInit(void)
{
	struct net_if *iface = net_if_get_default();
	struct in_addr addr;

	if (iface == NULL) {
		return 0;
	}

	struct in_addr my_addr;

	if (net_addr_pton(AF_INET, CONFIG_NET_CONFIG_MY_IPV4_ADDR, &my_addr) == 0) {
		struct net_if_addr *ifaddr = net_if_ipv4_addr_add(iface, &my_addr, NET_ADDR_MANUAL, 0);

		if (ifaddr != NULL) {
			printk("ETH: static IPv4 %s added\r\n", CONFIG_NET_CONFIG_MY_IPV4_ADDR);
		}
	}
#ifdef CONFIG_NET_CONFIG_MY_IPV4_NETMASK
	if (net_addr_pton(AF_INET, CONFIG_NET_CONFIG_MY_IPV4_NETMASK, &addr) == 0) {
		net_if_ipv4_set_netmask_by_addr(iface, &my_addr, &addr);
	}
#endif
	/* 尝试拉起接口（此阶段可能因 PHY 未就绪而失败，忽略即可；
	 * 以太网驱动的链路回调会在 carrier 就绪后再次处理）。*/
	(void)net_if_up(iface);
	return 0;
}

SYS_INIT(ethDefaultIpInit, APPLICATION, 90);

SYS_INIT(bspEthPhyFixup, POST_KERNEL, 59);

int bspEthPhyRefix(void)
{
	uint16_t omso = 0, ctrl2 = 0;
	bool changed = false;

	if (hethMdio.Instance == NULL) {
		mdioBringUp();
	}

	if (phyRd(REG_OMSO, &omso) == 0 &&
	    (omso & (OMSO_FACTORY_MODE | OMSO_NAND_TREE))) {
		(void)phyWr(REG_OMSO, (uint16_t)((omso & ~(OMSO_FACTORY_MODE | OMSO_NAND_TREE |
							   OMSO_MII_OVERRIDE)) | OMSO_RMII_OVERRIDE));
		changed = true;
	}

	if (phyRd(REG_CTRL2, &ctrl2) == 0) {
		uint16_t want = PHY_REFCLK_SEL ? (uint16_t)(ctrl2 | CTRL2_REF_CLK_SEL)
					       : (uint16_t)(ctrl2 & ~CTRL2_REF_CLK_SEL);

		if (want != ctrl2) {
			(void)phyWr(REG_CTRL2, want);
			changed = true;
		}
	}

	if (changed) {
		/* 重写 OMSO/CTRL2 会打断 PHY 正在进行的自协商（上一版实测：不重启则
		 * 通用 PHY 驱动报 auto-negotiate timeout），所以这里重新拉起一次。*/
		uint16_t bmcr = 0;

		if (phyRd(REG_BMCR, &bmcr) == 0) {
			(void)phyWr(REG_BMCR, (uint16_t)((bmcr & ~BMCR_RESET) |
							 BMCR_ANENABLE | BMCR_ANRESTART));
		}
		printk("ETH-PHY: refix done, autoneg restarted\r\n");
		bspEthPhyDump("refix");
	}

	/* 无论是否改动，都清一次 CTRL2 里可能残留的 TX_DIS/REMOTE_LOOP。
	 * 这两个位一旦为 1，PHY 既不收也不发，但链路/BMSR 看起来完全正常。*/
	bspEthPhyNormalize();

	return 0;
}

/* POST_KERNEL 61：所有设备（含 60 的 eth 与通用 PHY 驱动）初始化之后 */
SYS_INIT(bspEthPhyRefix, POST_KERNEL, 61);

/* ---- 板子主动链路自测 ----
 * 对 ETH_LINKTEST_PEER 发一个 UDP 包：内核会先发 ARP 请求（广播），
 * 于是**在 Mac 侧 tcpdump 就能单独判定整条链路**：
 *   ① 看到板子发的 "who-has 192.168.1.10"      → 板子 TX 正常 ✓
 *   ② 看到 Mac 回的 ARP reply                   → 对端正常 ✓
 *   ③ 随后看到板子发的 UDP 帧（源 02:80:e1:1c:0e:d5）→ 板子 RX 收到 ARP 应答 ✓
 * 三步齐全 = 二层双向完全正常，问题只会出在 ARP 应答/ICMP 这类上层逻辑。*/
static volatile bool txWaveRunning = true;   /* ethtoggle 命令会置 false，停止循环波形 */

/* ---- 开机自动依次输出三个 ETH TX 引脚的方波（MCU 为 BGA 探不到 MCU 引脚时）----
 * 依次在 TX_EN/PG11、TXD0/PG13、TXD1/PG12 上输出 1Hz 方波各 8 秒（日志标明当前是
 * 哪个脚），在 **PHY 一侧** 用万用表量对应管脚：跟着 0/3.3V 跳 = 该网络通；
 * 纹丝不动 = 断线/虚焊。全部结束后恢复 AF11，以太网恢复正常工作。
 * bring-up 结束可把宏置 0（或用手动命令 ethtoggle）。*/
#define ETH_TXPIN_WAVE_ON_BOOT 0   /* 三根 TX 线已用波形验证通过 */

K_THREAD_STACK_DEFINE(txWaveStack, 1536);
static struct k_thread txWaveThread;

static void txWaveThreadFn(void *a, void *b, void *c)
{
	static const uint8_t pins[3] = { 11, 13, 12 };
	static const char *const names[3] = { "TX_EN/PG11", "TXD0/PG13", "TXD1/PG12" };

	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);

	k_msleep(5000);                       /* 等启动日志打完再开始 */
	__HAL_RCC_GPIOG_CLK_ENABLE();

	for (unsigned int cycle = 1; txWaveRunning; cycle++) {
		printk("ETHTGL: ===== 第 %u 轮开始（每脚 15 秒，循环输出）=====\r\n", cycle);
		for (int i = 0; txWaveRunning && i < 3; i++) {
		uint32_t mask = BIT(pins[i]);

		LL_GPIO_SetPinMode(GPIOG, mask, LL_GPIO_MODE_OUTPUT);
		LL_GPIO_SetPinOutputType(GPIOG, mask, LL_GPIO_OUTPUT_PUSHPULL);
		LL_GPIO_SetPinSpeed(GPIOG, mask, LL_GPIO_SPEED_FREQ_LOW);
		LL_GPIO_SetPinPull(GPIOG, mask, LL_GPIO_PULL_NO);

			printk("ETHTGL: >>> 现在 %s 输出 1Hz 方波，请量 PHY 侧对应脚（15 秒）\r\n",
			       names[i]);
			for (int k = 0; txWaveRunning && k < 30; k++) {   /* 15 秒 = 30 × 500ms */
				LL_GPIO_TogglePin(GPIOG, mask);
				bspWtdgFeed();
				k_msleep(500);
			}
			LL_GPIO_ResetOutputPin(GPIOG, mask);
			LL_GPIO_SetPinMode(GPIOG, mask, LL_GPIO_MODE_ALTERNATE);
			LL_GPIO_SetAFPin_8_15(GPIOG, mask, LL_GPIO_AF_11);
			printk("ETHTGL: <<< %s 结束，恢复 AF11\r\n", names[i]);
		}
	}

	printk("ETHTGL: 循环波形已停止（全部恢复 AF11）\r\n");
}

__maybe_unused static void txWaveStart(void)
{
	(void)k_thread_create(&txWaveThread, txWaveStack,
			      K_THREAD_STACK_SIZEOF(txWaveStack),
			      txWaveThreadFn, NULL, NULL, NULL,
			      K_LOWEST_APPLICATION_THREAD_PRIO, 0, K_NO_WAIT);
}

/* ---- 只做一次 PHY 软复位、之后不写任何寄存器：回到 strap 默认值 ----
 * 用途：参考工程(同一 PHY 电路)的 PHY 初始化**一个寄存器都不写**却工作正常，
 * 因此这里验证"我们的寄存器修正是否反而破坏了发送通路"。
 * 注意：复位后 PHY 处于 strap 默认（可能是 factory mode / 非 RMII），RX 也可能
 * 暂时失效 —— 这本身也是有用信息。恢复：重启（开机 fixup 会重新修正）。*/
void bspEthPhyToStrapDefault(void)
{
	uint16_t bmcr = 0;

	printk("ETH-STRAP: 软复位 PHY，回到 strap 默认值，之后不写任何寄存器\r\n");
	(void)phyWr(REG_BMCR, BMCR_RESET);
	for (int i = 0; i < 50; i++) {
		k_msleep(10);
		if (phyRd(REG_BMCR, &bmcr) == 0 && !(bmcr & BMCR_RESET)) {
			break;
		}
	}
	bspEthPhyDump("strap");   /* 打印复位后状态（含 OMSO/CTRL2）*/
	printk("ETH-STRAP: 已回到 strap 默认；测完请重启恢复（reboot）\r\n");
}

/* ---- 运行时切换 REF_CLK 方向（CTRL2.bit7）——仅用于诊断，默认必须为 0 ----
 * 警告：bit7=1 时 PHY 会在 REF_CLK 脚输出 2xXI(=100MHz)。本板 REF_CLK 与 XI/PA1
 * 是分开的（有独立上拉），因此该操作不会与振荡器对驱；但若有人把 REF_CLK 与
 * XI/PA1 并接，则绝不可置 1（会 output-vs-output 对驱，有损坏风险）。*/
void bspEthRefClkOut(unsigned int enable)
{
	uint16_t ctrl2 = 0;

	if (phyRd(REG_CTRL2, &ctrl2) != 0) {
		printk("ETH-REFCLK: 读 CTRL2 失败\r\n");
		return;
	}
	if (enable) {
		ctrl2 |= BIT(7);
	} else {
		ctrl2 &= (uint16_t)~BIT(7);
	}
	(void)phyWr(REG_CTRL2, ctrl2);
	(void)phyRd(REG_CTRL2, &ctrl2);
	printk("ETH-REFCLK: CTRL2=0x%04X refclk_sel=%u %s\r\n",
	       ctrl2, (unsigned int)((ctrl2 >> 7) & 1u),
	       (ctrl2 & BIT(7)) ?
		"(PHY 正输出 2xXI：量到 100MHz=驱动正常 / 无输出=驱动已损坏；切勿与 XI/PA1 并接!)" :
		"(未输出，安全默认值)");
}

/* ---- 强行驱动 RMII 发送总线：TX_EN 常高 + TXD0/TXD1 1Hz 翻转 ----
 * 目的：绕过 MAC/驱动，直接让 PHY 收到"发送数据"的请求，判断 PHY 内部数据通路
 * 到底通不通。判据不是 MDI 上有没有信号（idle 符号一直有），而是**对端链路是否掉**：
 *   掉链路 => PHY 真把数据发出去了（数据通路好）
 *   链路保持 => PHY 完全忽略 TXD/TX_EN（芯片内部数据通路坏）
 * 注意：期间以太网失效，ethdata 0 或重启恢复。*/
static struct k_work_delayable txDataWork;
static bool txDataOn;
static bool txDataLevel;

static void txDataSetAf11(void)
{
	static const uint8_t pins[3] = { 11, 13, 12 };

	for (int i = 0; i < 3; i++) {
		LL_GPIO_SetPinMode(GPIOG, BIT(pins[i]), LL_GPIO_MODE_ALTERNATE);
		LL_GPIO_SetAFPin_8_15(GPIOG, BIT(pins[i]), LL_GPIO_AF_11);
	}
}

static void txDataHandler(struct k_work *work)
{
	ARG_UNUSED(work);

	if (!txDataOn) {
		return;
	}
	txDataLevel = !txDataLevel;

	/* TX_EN(PG11) 常高：持续请求发送；TXD0(PG13)/TXD1(PG12) 1Hz 翻转 */
	LL_GPIO_SetOutputPin(GPIOG, BIT(11));
	if (txDataLevel) {
		LL_GPIO_SetOutputPin(GPIOG, BIT(13) | BIT(12));
	} else {
		LL_GPIO_ResetOutputPin(GPIOG, BIT(13) | BIT(12));
	}
	k_work_reschedule(&txDataWork, K_MSEC(500));
}

void bspEthTxDriveData(unsigned int enable)
{
	static const uint8_t pins[3] = { 11, 13, 12 };

	__HAL_RCC_GPIOG_CLK_ENABLE();

	if (!enable) {
		txDataOn = false;
		(void)k_work_cancel_delayable(&txDataWork);
		txDataSetAf11();
		printk("ETH-TXDATA: 停止，三个引脚恢复 AF11\r\n");
		return;
	}

	for (int i = 0; i < 3; i++) {
		LL_GPIO_SetPinMode(GPIOG, BIT(pins[i]), LL_GPIO_MODE_OUTPUT);
		LL_GPIO_SetPinOutputType(GPIOG, BIT(pins[i]), LL_GPIO_OUTPUT_PUSHPULL);
		LL_GPIO_SetPinSpeed(GPIOG, BIT(pins[i]), LL_GPIO_SPEED_FREQ_LOW);
		LL_GPIO_SetPinPull(GPIOG, BIT(pins[i]), LL_GPIO_PULL_NO);
		LL_GPIO_ResetOutputPin(GPIOG, BIT(pins[i]));
	}

	txDataOn = true;
	txDataLevel = false;
	k_work_init_delayable(&txDataWork, txDataHandler);
	k_work_reschedule(&txDataWork, K_MSEC(500));
	printk("ETH-TXDATA: TX_EN(PG11)=常高, TXD0(PG13)/TXD1(PG12)=1Hz 方波\r\n");
	printk("ETH-TXDATA: 请看 **Mac 侧链路**：掉链路=PHY 真在发数据；保持=PHY 忽略数据\r\n");
}

/* ---- MAC 内部环回自测（MACCR.LM）----
 * 把 MAC 发出的帧在 MAC 内部回送给自己的接收端，**完全绕开 PHY**：
 *   能收到自己发的帧 => MAC/DMA/缓冲/描述符发出的数据是好的 => 故障在 PHY
 *   收不到            => MAC 侧发出数据本身有问题（驱动/DMA/缓冲）
 * 结束后自动关闭环回。*/
/* 把 RMII 的三根接收脚临时切成 GPIO 输入，采样一段时间统计跳变，
 * 用完恢复 AF11。用于在没有示波器时判断"MCU 侧是否真的看得到 PHY 输出"。
 *   PA7 = ETH_RMII_CRS_DV, PC4 = ETH_RMII_RXD0, PC5 = ETH_RMII_RXD1 (AF11) */
void bspEthRxPinSample(uint32_t ms)
{
	uint32_t pa7_m = (3u << 14), pc4_m = (3u << 8), pc5_m = (3u << 10);
	uint32_t pa7_moder = GPIOA->MODER, pc_moder = GPIOC->MODER;
	uint32_t pa7_afr = GPIOA->AFR[0], pc_afr = GPIOC->AFR[0];
	uint32_t pa7_pupd = GPIOA->PUPDR, pc_pupd = GPIOC->PUPDR;
	uint32_t n = 0, chg_crs = 0, chg_d0 = 0, chg_d1 = 0, hi_crs = 0, hi_d0 = 0, hi_d1 = 0;
	uint32_t last_crs, last_d0, last_d1;

	printk("ETHRX: 采样 PA7(CRS_DV)/PC4(RXD0)/PC5(RXD1) %u ms（期间请在 Mac 上持续 ping）\r\n",
	       (unsigned)ms);

	__HAL_RCC_GPIOA_CLK_ENABLE();
	__HAL_RCC_GPIOC_CLK_ENABLE();

	/* 输入 + **内部上拉**：用于区分"PHY 主动驱动"与"线悬空/断开"。
	 *   - 线通：PHY 推挽输出盖过上拉 -> 读到 PHY 的真实电平
	 *   - 线断：上拉拉高 -> 读到高电平 */
	GPIOA->MODER = (pa7_moder & ~pa7_m);
	GPIOC->MODER = (pc_moder & ~(pc4_m | pc5_m));
	GPIOA->PUPDR = (pa7_pupd & ~pa7_m) | (1u << 14);          /* PA7 上拉 */
	GPIOC->PUPDR = (pc_pupd & ~(pc4_m | pc5_m)) | (1u << 8) | (1u << 10);
	k_busy_wait(50);

	last_crs = (GPIOA->IDR >> 7) & 1u;
	last_d0  = (GPIOC->IDR >> 4) & 1u;
	last_d1  = (GPIOC->IDR >> 5) & 1u;

	for (uint32_t i = 0; i < ms * 500u; i++) {   /* 紧凑采样，约 1~2 us 一次 */
		uint32_t c = (GPIOA->IDR >> 7) & 1u;
		uint32_t d0 = (GPIOC->IDR >> 4) & 1u;
		uint32_t d1 = (GPIOC->IDR >> 5) & 1u;

		if (c != last_crs) { chg_crs++; last_crs = c; }
		if (d0 != last_d0) { chg_d0++; last_d0 = d0; }
		if (d1 != last_d1) { chg_d1++; last_d1 = d1; }
		hi_crs += c; hi_d0 += d0; hi_d1 += d1;
		n++;
		if ((i & 0x3FFu) == 0u) {
			bspWtdgFeed();      /* 忙循环期间保持喂狗 */
		}
	}

	/* 恢复 AF11 */
	GPIOA->MODER = pa7_moder | pa7_m;
	GPIOC->MODER = pc_moder | (pc4_m | pc5_m);
	GPIOA->AFR[0] = pa7_afr;
	GPIOC->AFR[0] = pc_afr;
	GPIOA->PUPDR = pa7_pupd;
	GPIOC->PUPDR = pc_pupd;

	/* 紧凑单行 + 重复 3 次：串口日志容易被其它线程的 printk 打断，重复可提高成功率 */
	for (int rep = 0; rep < 3; rep++) {
		printk("ETHRX2 CRS:%u/%u%% D0:%u/%u%% D1:%u/%u%%\r\n",
		       (unsigned)chg_crs, (unsigned)(n ? (hi_crs * 100u) / n : 0u),
		       (unsigned)chg_d0, (unsigned)(n ? (hi_d0 * 100u) / n : 0u),
		       (unsigned)chg_d1, (unsigned)(n ? (hi_d1 * 100u) / n : 0u));
		k_msleep(30);
	}
	printk("ETHRX2 格式: 引脚:跳变次数/高电平百分比   (采样时内部上拉已开)\r\n");
	printk("ETHRX2 0/0%%=被PHY驱动低(线通)  0/100%%=悬空(线断)  >0=有信号\r\n");
}

/* PHY 内部环回 + 同时采样 RMII 接收引脚。
 * 原理：把 PHY 置为内部环回（BMCR bit14），此时 MAC 发出的帧在 PHY 内部折返到
 * 接收侧，PHY 应该在 CRS_DV/RXD[1:0] 上输出这些帧。采样期间 RX 三脚切成 GPIO
 * 输入（因此 MAC 自己不收，但发送照常），统计跳变与高电平比例：
 *   有跳变  => PHY 的 RX->RMII 输出通路是好的，问题在外部帧进不来（磁性/MDI）
 *   无跳变  => PHY 内部 RX 解码/输出坏了，只能换 PHY
 * 结束后恢复 BMCR 与 AF11。*/
/* 独立线程跑环回+采样：命令线程栈只有 1~2KB，socket + 采样会溢出 */
static K_THREAD_STACK_DEFINE(ethLoopSampleStack, 3072);
static struct k_thread ethLoopSampleThread;

static void ethLoopSampleThreadFn(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p2); ARG_UNUSED(p3);
	bspEthLoopbackRxPinTest((uint32_t)(uintptr_t)p1);
}

void bspEthLoopbackRxPinTestStart(uint32_t ms)
{
	k_thread_create(&ethLoopSampleThread, ethLoopSampleStack,
			K_THREAD_STACK_SIZEOF(ethLoopSampleStack),
			ethLoopSampleThreadFn, (void *)(uintptr_t)ms, NULL, NULL,
			6, 0, K_NO_WAIT);
}

/* 远端(模拟)环回：CTRL2(0x1F) bit2 = 1。
 * 手册：1 = Remote (analog) loopback is enabled —— 把从网线收到的数据在模拟侧
 * 直接回环到发送侧，因此对端(Mac)应该能收到自己刚发出的帧。
 * 用途：验证 PHY 的 MDI 接收 + 发送通路是否正常（不涉及 RMII/解码后的输出）。*/
void bspEthAnalogLoopbackTest(uint32_t ms)
{
	uint16_t ctrl2 = 0;

	if (phyRd(0x1F, &ctrl2) != 0) {
		printk("ETHALOOP: CTRL2 读失败\r\n");
		return;
	}
	(void)phyWr(0x1F, (uint16_t)(ctrl2 | BIT(2)));
	k_msleep(20);
	(void)phyRd(0x1F, &ctrl2);
	printk("ETHALOOP: 远端模拟环回已打开 %u ms（CTRL2=0x%04X RMT_LOOP=%u）\r\n",
	       (unsigned)ms, ctrl2, (unsigned)((ctrl2 >> 2) & 1u));
	printk("ETHALOOP: 请在 Mac 上持续 ping，并对比 netstat -i -I en8 的 Ipkts\r\n");

	for (uint32_t i = 0; i < ms / 100u; i++) {
		k_msleep(100);
		bspWtdgFeed();
		max6703aFeed();
		bspDoutUpdate();
	}

	(void)phyWr(0x1F, (uint16_t)(ctrl2 & ~BIT(2)));
	bspEthPhyNormalize();
	printk("ETHALOOP: 已关闭模拟环回并归一化 CTRL2\r\n");
}

void bspEthLoopbackRxPinTest(uint32_t ms)
{
	uint16_t bmcr = 0;
	uint32_t pa7_m = (3u << 14), pc4_m = (3u << 8), pc5_m = (3u << 10);
	uint32_t pa7_moder = GPIOA->MODER, pc_moder = GPIOC->MODER;
	uint32_t pa7_afr = GPIOA->AFR[0], pc_afr = GPIOC->AFR[0];
	uint32_t pa7_pupd = GPIOA->PUPDR, pc_pupd = GPIOC->PUPDR;
	uint32_t n = 0, sent = 0;
	uint32_t chg_crs = 0, chg_d0 = 0, chg_d1 = 0, hi_crs = 0, hi_d0 = 0, hi_d1 = 0;
	uint32_t last_crs, last_d0, last_d1;
	int fd;

	if (phyRd(REG_BMCR, &bmcr) != 0) {
		printk("ETHLOOPS: BMCR 读失败\r\n");
		return;
	}

	/* 置 PHY 内部环回 */
	(void)phyWr(REG_BMCR, (uint16_t)((bmcr & ~BMCR_RESET) | BIT(14)));
	k_msleep(50);
	printk("ETHLOOPS: PHY 内部环回已打开，开始发帧并采样 RX 引脚 %u ms\r\n", (unsigned)ms);

	/* RX 三脚切成输入（无上下拉：PHY 若在驱动会盖过一切）*/
	__HAL_RCC_GPIOA_CLK_ENABLE();
	__HAL_RCC_GPIOC_CLK_ENABLE();
	GPIOA->MODER = (pa7_moder & ~pa7_m);
	GPIOC->MODER = (pc_moder & ~(pc4_m | pc5_m));
	GPIOA->PUPDR = (pa7_pupd & ~pa7_m);
	GPIOC->PUPDR = (pc_pupd & ~(pc4_m | pc5_m));
	k_busy_wait(50);

	last_crs = (GPIOA->IDR >> 7) & 1u;
	last_d0  = (GPIOC->IDR >> 4) & 1u;
	last_d1  = (GPIOC->IDR >> 5) & 1u;

	/* 发帧用的 socket（只发不收）*/
	fd = zsock_socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (fd >= 0) {
		int on = 1;
		struct sockaddr_in bcast = { .sin_family = AF_INET, .sin_port = htons(9) };

		(void)zsock_setsockopt(fd, ZSOCK_SOL_SOCKET, ZSOCK_SO_BROADCAST, &on, sizeof(on));
		bcast.sin_addr.s4_addr32[0] = 0xFFFFFFFFu;

		for (uint32_t i = 0; i < ms * 500u; i++) {
			uint32_t c = (GPIOA->IDR >> 7) & 1u;
			uint32_t d0 = (GPIOC->IDR >> 4) & 1u;
			uint32_t d1 = (GPIOC->IDR >> 5) & 1u;

			if (c != last_crs) { chg_crs++; last_crs = c; }
			if (d0 != last_d0) { chg_d0++; last_d0 = d0; }
			if (d1 != last_d1) { chg_d1++; last_d1 = d1; }
			hi_crs += c; hi_d0 += d0; hi_d1 += d1;
			n++;

			/* 每 ~20ms 发一帧，让 PHY 的接收侧持续有活动 */
			if ((i % 10000u) == 0u) {
				static const char pl[] = "ETHLOOPS-loopback-frame";

				if (zsock_sendto(fd, pl, sizeof(pl), 0,
						 (struct sockaddr *)&bcast, sizeof(bcast)) > 0) {
					sent++;
				}
			}
			if ((i & 0x3FFu) == 0u) {
				bspWtdgFeed();
			}
		}
		zsock_close(fd);
	}

	/* 恢复引脚与 PHY */
	GPIOA->MODER = pa7_moder | pa7_m;
	GPIOC->MODER = pc_moder | (pc4_m | pc5_m);
	GPIOA->AFR[0] = pa7_afr;
	GPIOC->AFR[0] = pc_afr;
	GPIOA->PUPDR = pa7_pupd;
	GPIOC->PUPDR = pc_pupd;
	(void)phyWr(REG_BMCR, (uint16_t)((bmcr & ~BIT(14)) | BIT(12) | BIT(9)));
	k_msleep(30);
	bspEthPhyNormalize();

	for (int rep = 0; rep < 3; rep++) {
		printk("ETHLOOPS2 sent:%u CRS:%u/%u%% D0:%u/%u%% D1:%u/%u%%\r\n",
		       (unsigned)sent,
		       (unsigned)chg_crs, (unsigned)(n ? (hi_crs * 100u) / n : 0u),
		       (unsigned)chg_d0, (unsigned)(n ? (hi_d0 * 100u) / n : 0u),
		       (unsigned)chg_d1, (unsigned)(n ? (hi_d1 * 100u) / n : 0u));
		k_msleep(30);
	}
	printk("ETHLOOPS2 有跳变 => PHY 的 RX->RMII 输出正常（问题在外部帧/磁性）\r\n");
	printk("ETHLOOPS2 全 0   => PHY 内部 RX 输出坏（换 PHY）\r\n");
}

void bspEthMacLoopbackSelfTest(void)
{
	static const char payload[] = "macloopback";
	ETH_TypeDef *eth = (ETH_TypeDef *)DT_REG_ADDR(DT_NODELABEL(mac));
	struct sockaddr_in bcast = { .sin_family = AF_INET, .sin_port = htons(9) };
	uint32_t cr0 = eth->MACCR;
	char rxbuf[64];
	int fd, n;

	printk("ETH-MACLOOP: 开始 MAC 内部环回自测 (MACCR=0x%08X)\r\n", (unsigned int)cr0);

	/* DWMAC 要求：LM 只能在 MAC 停止（TE/RE=0）时修改，否则写入无效 */
	eth->MACCR = cr0 & ~(ETH_MACCR_TE | ETH_MACCR_RE);
	k_msleep(10);
	eth->MACCR = (cr0 & ~(ETH_MACCR_TE | ETH_MACCR_RE)) | ETH_MACCR_LM;
	k_msleep(10);
	eth->MACCR = cr0 | ETH_MACCR_LM;
	k_msleep(10);
	printk("ETH-MACLOOP: 环回中 MACCR=0x%08X (LM=%u)\r\n",
	       (unsigned int)eth->MACCR, (unsigned int)((eth->MACCR & ETH_MACCR_LM) ? 1u : 0u));

	fd = zsock_socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (fd < 0) {
		eth->MACCR = cr0;
		printk("ETH-MACLOOP: socket 失败 (%d)\r\n", errno);
		return;
	}
	{
		int on = 1;
		(void)zsock_setsockopt(fd, ZSOCK_SOL_SOCKET, ZSOCK_SO_BROADCAST, &on, sizeof(on));
	}
	(void)zsock_bind(fd, (struct sockaddr *)&bcast, sizeof(bcast));
	bcast.sin_addr.s4_addr32[0] = 0xFFFFFFFFu;

	n = zsock_sendto(fd, payload, sizeof(payload), 0,
			 (struct sockaddr *)&bcast, sizeof(bcast));
	printk("ETH-MACLOOP: sendto=%d\r\n", n);

	{
		struct zsock_pollfd pfd = { .fd = fd, .events = ZSOCK_POLLIN };
		int ready = 0;

		for (int i = 0; i < 5 && !ready; i++) {
			bspWtdgFeed();
			if (zsock_poll(&pfd, 1, 200) > 0) {
				ready = 1;
			}
		}
		if (ready) {
			n = zsock_recv(fd, rxbuf, sizeof(rxbuf), 0);
			printk("ETH-MACLOOP: 收到自己的帧 %d 字节 %s\r\n", n,
			       (n == (int)sizeof(payload) && memcmp(rxbuf, payload, sizeof(payload)) == 0) ?
			       "=> MAC 发出的数据是好的（故障在 PHY）" : "=> 内容不符");
			printk("ETH-MACLOOP-RESULT: MAC_OK\r\n");
		} else {
			printk("ETH-MACLOOP: 未收到自己的帧 => MAC 侧发出数据有问题\r\n");
			printk("ETH-MACLOOP-RESULT: MAC_FAIL\r\n");
		}
	}
	zsock_close(fd);
	eth->MACCR = cr0;                     /* 关闭环回，恢复原配置 */
	printk("ETH-MACLOOP: 已恢复 MACCR=0x%08X\r\n", (unsigned int)eth->MACCR);
}

/* ---- PHY 全寄存器 dump（0x00..0x1F）：与手册逐一对照，排除"某个使能位是关的"---- */
void bspEthPhyDumpAll(void)
{
	printk("ETH-REGS: PHY 寄存器 0x00-0x1F\r\n");
	for (uint8_t base = 0; base < 0x20; base += 4) {
		uint16_t v[4];

		for (int i = 0; i < 4; i++) {
			if (phyRd((uint8_t)(base + i), &v[i]) != 0) {
				v[i] = 0xFFFF;
			}
		}
		printk("  0x%02X:%04X 0x%02X:%04X 0x%02X:%04X 0x%02X:%04X\r\n",
		       base, v[0], base + 1, v[1], base + 2, v[2], base + 3, v[3]);
	}
}

/* ---- 只广播 10BASE-T 并重启自协商：用于判断 PHY 是"整条发送通路坏"还是"仅100M坏" ----
 * 若 10M 下能通，则既证明 100M 发送通路有问题，也提供了一个可用的临时速率。
 * 恢复：重启（或 eth100m）。*/
void bspEthForce10M(void)
{
	uint16_t bmcr = 0;
	uint16_t anar = 0;

	(void)phyRd(REG_BMCR, &bmcr);
	(void)phyRd(REG_ANAR, &anar);

	/* 只广播 10BASE-T（bit5）与 10BASE-T 全双工（bit6）*/
	(void)phyWr(REG_ANAR, (uint16_t)(BIT(5) | BIT(6)));
	(void)phyWr(REG_BMCR, (uint16_t)(bmcr | BMCR_ANENABLE | BMCR_ANRESTART));
	printk("ETH-SPEED: ANAR 0x%04X -> 0x%04X（只广播 10BASE-T），已重启自协商\r\n",
	       anar, (unsigned int)(BIT(5) | BIT(6)));
}

/* ---- 恢复 100/10 全能力自协商 ---- */
void bspEthForce100M(void)
{
	uint16_t bmcr = 0;
	uint16_t anar = 0;

	(void)phyRd(REG_BMCR, &bmcr);
	(void)phyRd(REG_ANAR, &anar);
	(void)phyWr(REG_ANAR, 0x01E1u);   /* 标准值：10/100 半/全双工 */
	(void)phyWr(REG_BMCR, (uint16_t)(bmcr | BMCR_ANENABLE | BMCR_ANRESTART));
	printk("ETH-SPEED: ANAR 0x%04X -> 0x01E1，已重启自协商\r\n", anar);
}

/* ---- MAC 发送计数验证（最后一环：MAC 到底有没有真的把帧发出去）----
 * 发若干广播 UDP（不需 ARP，立刻进 MAC），对比发送前后 MAC 的 MMC 计数：
 *   MMCTIR   bit21 = TX good packet 计数中断状态（读后自动清）
 *   MMCTPCGR       = TX good packet 计数
 * 计数增长 => MAC 确实发出去了 => 问题在 PHY 侧（换 PHY）
 * 计数不变 => MAC/DMA 根本没发   => 问题在驱动/MAC 配置侧 */
#define ETH_MMC_TXGPKTIS  BIT(21)

/* MMC 发送计数增量：持久保存并跟随 NET 行反复打印，避免被日志洪水吞掉 */
static char ethMmcDelta[24] = "?";

/* RX 侧 MMC 计数：判断板子到底有没有收到帧（以及是否 CRC/对齐错误）*/
/* 打开/关闭 MAC 的 "接收全部"（MACPFR.RA）。
 * 诊断用：若打开后 RX 计数开始增长，说明 PHY->MAC 的接收通路是好的，
 * 之前收不到只是过滤/协议栈问题；若仍为 0，则是 RX 物理通路问题。*/
void bspEthSetPromisc(bool on)
{
	ETH_TypeDef *eth = (ETH_TypeDef *)DT_REG_ADDR(DT_NODELABEL(mac));

	if (on) {
		eth->MACPFR |= ETH_MACPFR_RA;
	} else {
		eth->MACPFR &= ~ETH_MACPFR_RA;
	}
	printk("ETH-PROMISC: MACPFR=0x%08X (RA=%u)\r\n",
	       (unsigned int)eth->MACPFR, (unsigned int)((eth->MACPFR >> 31) & 1u));
}

void bspEthMmcRxReport(void)
{
	ETH_TypeDef *eth = (ETH_TypeDef *)DT_REG_ADDR(DT_NODELABEL(mac));

	(void)eth->MMCRIR;   /* 读清状态位，保证后续计数是最新值 */
	printk("ETHMMC-RX: good_unicast=%u  crc_err=%u  align_err=%u\r\n",
	       (unsigned int)eth->MMCRUPGR, (unsigned int)eth->MMCRCRCEPR,
	       (unsigned int)eth->MMCRAEPR);
}

void bspEthMmcTxTest(void)
{
	static const char payload[] = "ethmmc";
	ETH_TypeDef *eth = (ETH_TypeDef *)DT_REG_ADDR(DT_NODELABEL(mac));
	struct sockaddr_in bcast = { .sin_family = AF_INET, .sin_port = htons(9) };
	uint32_t tir0, tir1, cnt0, cnt1;
	int fd, sent = 0;

	tir0 = eth->MMCTIR;          /* 读清状态位 */
	cnt0 = eth->MMCTPCGR;

	fd = zsock_socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (fd >= 0) {
		int on = 1;
		struct net_if *iface = net_if_get_default();

		(void)zsock_setsockopt(fd, ZSOCK_SOL_SOCKET, ZSOCK_SO_BROADCAST, &on, sizeof(on));
		bcast.sin_addr.s4_addr32[0] = 0xFFFFFFFFu;   /* 255.255.255.255 */
		if (iface != NULL) {
			(void)net_if_up(iface);
		}
		for (int i = 0; i < 20; i++) {
			if (zsock_sendto(fd, payload, sizeof(payload), 0,
					 (struct sockaddr *)&bcast, sizeof(bcast)) >= 0) {
				sent++;
			}
			k_msleep(5);
		}
		zsock_close(fd);
	}

	tir1 = eth->MMCTIR;
	cnt1 = eth->MMCTPCGR;

	printk("ETHMMC: 广播发包 %d 个 | TXGPKTIS(前/后)=%u/%u | TX_PKT_GOOD %u -> %u (%+d)\r\n",
	       sent, (tir0 & ETH_MMC_TXGPKTIS) ? 1u : 0u, (tir1 & ETH_MMC_TXGPKTIS) ? 1u : 0u,
	       (unsigned int)cnt0, (unsigned int)cnt1, (int)(cnt1 - cnt0));
	(void)snprintk(ethMmcDelta, sizeof(ethMmcDelta), "%+d",
		       (int)(cnt1 - cnt0));

	printk("ETHMMC: %s\r\n",
	       (cnt1 != cnt0 || (tir1 & ETH_MMC_TXGPKTIS)) ?
		"=> MAC 已把帧发出（问题在 PHY 侧，考虑换 PHY）" :
		"=> MAC 没有发出任何帧（问题在 MAC/DMA/驱动侧）");
	printk("ETHMMC-RESULT: tx_pkt_good_delta=%s %s\r\n", ethMmcDelta,
	       (cnt1 != cnt0 || (tir1 & ETH_MMC_TXGPKTIS)) ? "MAC_TX_OK" : "MAC_TX_NONE");
}

/* ---- TX 引脚慢方波输出（MCU 为 BGA、探不到 MCU 引脚时用）----
 * 把某根 ETH TX 引脚配成推挽输出并以 0.5Hz 翻转，PHY 一侧用万用表即可看到 0/3.3V
 * 交替：跟着变 → 该网络通；纹丝不动（悬空）→ 断线/虚焊。*/
static const uint8_t txTogglePinNo[3] = { 11, 13, 12 };   /* TX_EN, TXD0, TXD1 */
static const char *const txToggleName[3] = { "TX_EN/PG11", "TXD0/PG13", "TXD1/PG12" };
static struct k_work_delayable txToggleWork;
static int8_t txToggleIdx = -1;
static bool txToggleLevel;

static void txToggleHandler(struct k_work *work)
{
	uint32_t mask;

	ARG_UNUSED(work);

	if (txToggleIdx < 0) {
		return;
	}
	mask = BIT(txTogglePinNo[txToggleIdx]);
	txToggleLevel = !txToggleLevel;
	if (txToggleLevel) {
		LL_GPIO_SetOutputPin(GPIOG, mask);
	} else {
		LL_GPIO_ResetOutputPin(GPIOG, mask);
	}
	k_work_reschedule(&txToggleWork, K_MSEC(500));
}

void bspEthTxToggle(uint8_t pin)
{
	if (txToggleIdx >= 0) {
		uint32_t old = BIT(txTogglePinNo[txToggleIdx]);

		LL_GPIO_SetPinMode(GPIOG, old, LL_GPIO_MODE_ALTERNATE);
		LL_GPIO_SetAFPin_8_15(GPIOG, old, LL_GPIO_AF_11);
		txToggleIdx = -1;
		(void)k_work_cancel_delayable(&txToggleWork);
	}

	if (pin > 2) {
		txWaveRunning = false;      /* 同时停掉开机循环波形线程 */
		printk("ETHTOGGLE: 已停止，引脚恢复 AF11\r\n");
		return;
	}

	txWaveRunning = false;          /* 手动模式优先，停掉循环波形线程 */
	__HAL_RCC_GPIOG_CLK_ENABLE();
	txToggleIdx = (int8_t)pin;
	txToggleLevel = false;
	LL_GPIO_SetPinMode(GPIOG, BIT(txTogglePinNo[pin]), LL_GPIO_MODE_OUTPUT);
	LL_GPIO_SetPinOutputType(GPIOG, BIT(txTogglePinNo[pin]), LL_GPIO_OUTPUT_PUSHPULL);
	LL_GPIO_SetPinSpeed(GPIOG, BIT(txTogglePinNo[pin]), LL_GPIO_SPEED_FREQ_LOW);
	LL_GPIO_SetPinPull(GPIOG, BIT(txTogglePinNo[pin]), LL_GPIO_PULL_NO);

	k_work_init_delayable(&txToggleWork, txToggleHandler);
	k_work_reschedule(&txToggleWork, K_MSEC(500));
	printk("ETHTOGGLE: %s 输出 0.5Hz 方波（万用表量 PHY 侧对应脚：应 0/3.3V 交替）\r\n",
	       txToggleName[pin]);
}

/* ---- PHY 内部环回自测（不需要任何外部仪器）----
 * BMCR.bit14(LOOPBACK)=1 时，PHY 把从 MAC 收到的 TXD/TX_EN 数据直接回送到
 * RXD/CRS，**不经过 MDI/网线**。于是板子发一个广播 UDP：
 *   能在自己的 socket 收到  ⇒ MCU→PHY(TX) 与 PHY→MCU(RX) 两组连线都通 ✓
 *   收不到                  ⇒ 这两组连线中断路/接错 ✗（"能收不能发"的根因）
 * 环回期间对端(交换机/Mac)的链路会短暂断开，测完自动恢复并重启自协商。*/
static void phyLoopbackSelfTest(void);
static void phyLoopbackSelfTestStart(void);

/* 环回自测结果：持久保存，跟随链路监视行一起打印（日志缓冲会丢单条消息，
 * 但这条会反复出现，确保一定能看到）*/
static const char *phyLoopResult = "?";   /* ? / OK / FAIL / NOSOCK */

/* 环回自测放到独立线程（4KB 栈）里跑：它要调 socket/poll、会阻塞数百毫秒，
 * 放在系统工作队列里既会饿死其它 work，也可能爆栈触发复位。*/
K_THREAD_STACK_DEFINE(phyLoopStack, 4096);
static struct k_thread phyLoopThread;
static bool phyLoopStarted;

static void phyLoopThreadFn(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);

	bspWtdgFeed();
	phyLoopbackSelfTest();
	bspWtdgFeed();
}

/* 开机自动跑一次环回自测？bring-up 阶段置 1；正式使用建议置 0，
 * 需要时串口敲 ethloop 手动触发（避免每次开机链路中断约 3 秒）。*/
#define ETH_LOOPBACK_TEST_ON_BOOT 0   /* 结论已得到(FAIL)；改用手动 ethloop，避免与引脚波形测试互相干扰 */

void bspEthPhyLoopbackTestStart(void)
{
	phyLoopbackSelfTestStart();
}

static void phyLoopbackSelfTestStart(void)
{
	if (phyLoopStarted) {
		return;
	}
	phyLoopStarted = true;
	(void)k_thread_create(&phyLoopThread, phyLoopStack,
			      K_THREAD_STACK_SIZEOF(phyLoopStack),
			      phyLoopThreadFn, NULL, NULL, NULL,
			      K_LOWEST_APPLICATION_THREAD_PRIO, 0, K_NO_WAIT);
}

static void phyLoopbackSelfTest(void)
{
	static const char payload[] = "phloopback";
	uint16_t bmcr = 0;
	char rxbuf[64];
	int fd, ret, n;
	struct sockaddr_in bcast = { .sin_family = AF_INET, .sin_port = htons(9) };
	struct net_if *iface = net_if_get_default();

	if (phyRd(REG_BMCR, &bmcr) != 0 || iface == NULL) {
		return;
	}

	printk("ETH-LOOP: 开始 PHY 内部环回自测 (BMCR=0x%04X)\r\n", bmcr);

	/* 环回测试期间需要接口可用：显式拉起（正常链路状态回调稍后会修正）*/
	(void)net_if_up(iface);
	net_if_carrier_on(iface);

	/* 进入环回：bit14=1，自协商关，100M 全双工 */
	(void)phyWr(REG_BMCR, (uint16_t)(BIT(14) | BIT(13) | BIT(8)));
	k_msleep(30);

	fd = zsock_socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (fd < 0) {
		phyLoopResult = "NOSOCK";
		printk("ETH-LOOP: socket 创建失败 (%d)\r\n", errno);
		goto restore;
	}

	(void)zsock_bind(fd, (struct sockaddr *)&bcast, sizeof(bcast));
	{
		int on = 1;

		(void)zsock_setsockopt(fd, ZSOCK_SOL_SOCKET, ZSOCK_SO_BROADCAST,
				       &on, sizeof(on));
	}
	bcast.sin_addr.s4_addr32[0] = 0xFFFFFFFFu;   /* 255.255.255.255 */

	ret = zsock_sendto(fd, payload, sizeof(payload), 0,
			   (struct sockaddr *)&bcast, sizeof(bcast));
	if (ret < 0) {
		printk("ETH-LOOP: sendto 失败 ret=%d errno=%d\r\n", ret, errno);
		zsock_close(fd);
		goto restore;
	}

	{
		struct zsock_pollfd pfd = { .fd = fd, .events = ZSOCK_POLLIN };

		for (int i = 0; i < 3; i++) {
			bspWtdgFeed();
			if (zsock_poll(&pfd, 1, 200) > 0) {
				break;
			}
		}

		if (zsock_poll(&pfd, 1, 0) > 0) {
			n = zsock_recv(fd, rxbuf, sizeof(rxbuf), 0);
			if (n == (int)sizeof(payload) &&
			    memcmp(rxbuf, payload, sizeof(payload)) == 0) {
				phyLoopResult = "OK";
				printk("ETH-LOOP: 收到自己发出的帧 ✓ "
				       "=> MCU<->PHY 的 RMII 收发连线正常\r\n");
				printk("ETH-LOOP-RESULT: OK\r\n");
			} else {
				printk("ETH-LOOP: 收到帧但内容不符 (n=%d)，需人工确认\r\n", n);
			}
		} else {
			phyLoopResult = "FAIL";
			printk("ETH-LOOP: 超时未收到自己的帧 ✗ "
			       "=> MCU<->PHY 的 RMII 连线有断/接错\r\n");
			printk("ETH-LOOP-RESULT: FAIL\r\n");
		}
	}
	zsock_close(fd);

restore:
	/* 关环回 + 使能并重启自协商，恢复正常工作 */
	(void)phyWr(REG_BMCR, (uint16_t)((bmcr & ~BIT(14)) | BIT(12) | BIT(9)));
	k_msleep(30);
	printk("ETH-LOOP: 已恢复 PHY 正常模式 (BMCR=0x%04X)\r\n", bmcr);
	bspEthPhyNormalize();   /* 环回测试可能改动 CTRL2，一并归一化 */
}

#define ETH_LINKTEST_PEER "192.168.1.10"
#define ETH_LINKTEST_MAX  20

static struct k_work_delayable linkTestWork;
static uint8_t linkTestCount;

int bspEthLinkTestOnce(void)
{
	struct sockaddr_in peer = { .sin_family = AF_INET, .sin_port = htons(9) };
	int fd = zsock_socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	int ret = -1;
	int err = 0;

	if (fd >= 0) {
		(void)zsock_fcntl(fd, ZVFS_F_SETFL, ZVFS_O_NONBLOCK);
		if (zsock_inet_pton(AF_INET, ETH_LINKTEST_PEER, &peer.sin_addr) == 1) {
			static const char msg[] = "ethlinktest";

			ret = zsock_sendto(fd, msg, sizeof(msg), 0,
					   (struct sockaddr *)&peer, sizeof(peer));
			err = (ret < 0) ? errno : 0;
		}
		zsock_close(fd);
	} else {
		err = errno;
	}

	printk("ETH-LINKTEST: udp->%s ret=%d errno=%d\r\n", ETH_LINKTEST_PEER, ret, err);
	return ret;
}

static void linkTestHandler(struct k_work *work)
{
	ARG_UNUSED(work);

	(void)bspEthLinkTestOnce();

	if (++linkTestCount < ETH_LINKTEST_MAX) {
		k_work_reschedule(&linkTestWork, K_SECONDS(2));
	}
}

static void linkTestStart(void)
{
	k_work_init_delayable(&linkTestWork, linkTestHandler);
	k_work_reschedule(&linkTestWork, K_SECONDS(5));
}

/* ---- 开机后链路监视（bring-up 定位用）----
 * 上电 50ms 时 BMSR 的 link 位必然为 0（自协商要 1~3 秒），单看启动日志容易误判；
 * 这里每 2 秒报一次实时链路/自协商状态，共 24 秒。*/
static struct k_work_delayable linkMonWork;
static uint8_t linkMonFast;   /* 前 24 秒内的快速打印计数 */
static uint16_t linkMonPrevBmsr = 0xFFFFu;
static uint16_t linkMonPrevAnlpar = 0xFFFFu;

static void linkMonHandler(struct k_work *work)
{
	uint16_t bmsr = 0, bmcr = 0, anlpar = 0;
	bool fast = (linkMonFast < 12);   /* 开机前 24 秒：每次都打；之后：状态变化才打 */
	ARG_UNUSED(work);

	if (phyRd(REG_BMSR, &bmsr) == 0 && phyRd(REG_BMCR, &bmcr) == 0) {
		(void)phyRd(REG_ANLPAR, &anlpar);
		if (fast || bmsr != linkMonPrevBmsr || anlpar != linkMonPrevAnlpar) {
			struct net_if *iface = net_if_get_default();
			char ip[NET_IPV4_ADDR_LEN] = "-";
			struct net_in_addr *ifaddr;

			if (iface != NULL) {
				/* ① 链路就绪后把接口拉起来（启动早期调用会失败：carrier 还没拉）*/
				if (net_if_is_carrier_ok(iface) && !net_if_is_up(iface)) {
					(void)net_if_up(iface);
				}

				/* ② 接口 up 之后再配地址 —— 与 Zephyr net_config 的时序一致。此前
				 * 地址是在接口未起时加的，导致收到"问本机 IP"的 ARP 请求不应答。*/
				if (net_if_is_up(iface)) {
					struct net_in_addr a;
					struct net_in_addr m;

					if (net_addr_pton(AF_INET, CONFIG_NET_CONFIG_MY_IPV4_ADDR, &a) == 0) {
						ifaddr = net_if_ipv4_get_global_addr(iface, NET_ADDR_ANY_STATE);
						if (ifaddr == NULL ||
						    net_if_ipv4_get_global_addr(iface,
										NET_ADDR_PREFERRED) == NULL) {
							if (ifaddr != NULL) {
								(void)net_if_ipv4_addr_rm(iface, &a);
							}
							if (net_if_ipv4_addr_add(iface, &a, NET_ADDR_MANUAL, 0) != NULL) {
								if (net_addr_pton(AF_INET,
										  CONFIG_NET_CONFIG_MY_IPV4_NETMASK,
										  &m) == 0) {
									(void)net_if_ipv4_set_netmask_by_addr(iface, &a, &m);
								}
							}
							printk("           NET: ipv4 %s configured -> %s\r\n",
							       CONFIG_NET_CONFIG_MY_IPV4_ADDR,
							       (net_if_ipv4_get_global_addr(iface, NET_ADDR_PREFERRED) != NULL)
								       ? "PREFERRED" : "not preferred");
						}
					}
				}

				ifaddr = net_if_ipv4_get_global_addr(iface, NET_ADDR_ANY_STATE);
				if (ifaddr != NULL) {
					snprintk(ip, sizeof(ip), "%u.%u.%u.%u",
						 ifaddr->s4_addr[0], ifaddr->s4_addr[1],
						 ifaddr->s4_addr[2], ifaddr->s4_addr[3]);
				}
			}
			if (iface != NULL && (bmsr & BIT(2)) && !(linkMonPrevBmsr & BIT(2))) {
#if ETH_LOOPBACK_TEST_ON_BOOT
				phyLoopbackSelfTestStart();   /* 链路首次 up 时启动一次性环回自测线程 */
				bspEthMmcTxTest();            /* 链路首次 up 时验证 MAC 是否真的发出帧 */
#endif
				/* 链路刚 up 时打印一次 MAC 侧关键寄存器：
				 * AHB1ENR 的 ETH1MAC/TX/RX 门控、MACCR 的 TE/RE、DMAMR 的 SWR、
				 * MACPFR（地址过滤）——用来区分"能收不能发"是门控/TE 没置位还是引脚侧。*/
				ETH_TypeDef *eth = (ETH_TypeDef *)DT_REG_ADDR(DT_NODELABEL(mac));

				/* 确认 MAC 的 TX 引脚真的被切成 AF11（否则 MAC 发了也出不了引脚）。
				 * MODER11/12/13 应为 2(AF)，AFRH 对应半字节应为 0xB(AF11)。*/
				printk("           ETHPIN: MODER=0x%08X (11=%u 12=%u 13=%u 期望2)"
				       " AFRH=0x%08X (11=0x%X 12=0x%X 13=0x%X 期望0xB)\r\n",
				       (unsigned int)GPIOG->MODER,
				       (unsigned int)((GPIOG->MODER >> 22) & 3u),
				       (unsigned int)((GPIOG->MODER >> 24) & 3u),
				       (unsigned int)((GPIOG->MODER >> 26) & 3u),
				       (unsigned int)GPIOG->AFR[1],
				       (unsigned int)((GPIOG->AFR[1] >> 12) & 0xFu),
				       (unsigned int)((GPIOG->AFR[1] >> 16) & 0xFu),
				       (unsigned int)((GPIOG->AFR[1] >> 20) & 0xFu));

				printk("           ETHREG: AHB1ENR=0x%08X (MAC=%u TX=%u RX=%u)"
				       " MACCR=0x%08X (RE=%u TE=%u) DMAMR=0x%08X (SWR=%u) MACPFR=0x%08X\r\n",
				       (unsigned int)RCC->AHB1ENR,
				       (unsigned int)((RCC->AHB1ENR >> 15) & 1u),
				       (unsigned int)((RCC->AHB1ENR >> 16) & 1u),
				       (unsigned int)((RCC->AHB1ENR >> 17) & 1u),
				       (unsigned int)eth->MACCR,
				       (unsigned int)(eth->MACCR & 1u),
				       (unsigned int)((eth->MACCR >> 1) & 1u),
				       (unsigned int)eth->DMAMR,
				       (unsigned int)((eth->DMAMR & ETH_DMAMR_SWR) ? 1u : 0u),
				       (unsigned int)eth->MACPFR);
			}

			if (iface != NULL) {
				struct net_linkaddr *ll = net_if_get_link_addr(iface);

				printk("           NET: idx=%d iface=%s carrier=%s pref=%u loop=%s mmc=%s ipv4=%s"
				       " mac=%02x:%02x:%02x:%02x:%02x:%02x\r\n",
				       net_if_get_by_iface(iface),
				       net_if_is_up(iface) ? "up" : "down",
				       net_if_is_carrier_ok(iface) ? "ok" : "off",
				       (net_if_ipv4_get_global_addr(iface, NET_ADDR_PREFERRED) != NULL) ? 1u : 0u,
				       phyLoopResult, ethMmcDelta, ip,
				       (ll && ll->len >= 6) ? ll->addr[0] : 0, (ll && ll->len >= 6) ? ll->addr[1] : 0,
				       (ll && ll->len >= 6) ? ll->addr[2] : 0, (ll && ll->len >= 6) ? ll->addr[3] : 0,
				       (ll && ll->len >= 6) ? ll->addr[4] : 0, (ll && ll->len >= 6) ? ll->addr[5] : 0);
			} else {
				printk("           NET: iface=none\r\n");
			}
			printk("ETH-LINK[t=%us]: BMSR=0x%04X link=%u aneg_done=%u | BMCR=0x%04X aneg_en=%u"
			       " | ANLPAR=0x%04X %s\r\n",
			       (unsigned int)(k_uptime_get_32() / 1000u), bmsr,
			       (bmsr >> 2) & 1u, (bmsr >> 5) & 1u, bmcr, (bmcr >> 12) & 1u,
			       anlpar, (anlpar == 0) ? "(没收到任何链路脉冲/无对端)" : "(对端有应答)");
		}
		linkMonPrevBmsr = bmsr;
		linkMonPrevAnlpar = anlpar;
	}

	if (fast) {
		linkMonFast++;
	}
	k_work_reschedule(&linkMonWork, K_SECONDS(fast ? 2 : 4));
}

static int linkMonStart(void)
{
	k_work_init_delayable(&linkMonWork, linkMonHandler);
	k_work_reschedule(&linkMonWork, K_SECONDS(2));
	return 0;
}

/* SYS_INIT(linkMonStart, APPLICATION, 0);  —— 已禁用：自动诊断会拖累任务调度（心跳灯问题），按需用命令触发 */

/* 链路起来后开始主动自测（carrier ok 才发，避免早期无谓的 ARP 风暴）*/
static void linkTestKick(struct k_work *work);

static struct k_work_delayable linkTestKickWork;

static void linkTestKick(struct k_work *work)
{
	struct net_if *iface = net_if_get_default();

	ARG_UNUSED(work);

	if (iface != NULL && net_if_is_carrier_ok(iface)) {
		linkTestStart();
	} else {
		k_work_reschedule(&linkTestKickWork, K_SECONDS(1));
	}
}

static int linkTestKickInit(void)
{
	k_work_init_delayable(&linkTestKickWork, linkTestKick);
	k_work_reschedule(&linkTestKickWork, K_SECONDS(4));
	return 0;
}

/* SYS_INIT(linkTestKickInit, APPLICATION, 1);  —— 已禁用：自动诊断会拖累任务调度（心跳灯问题），按需用命令触发 */

#if ETH_TXPIN_WAVE_ON_BOOT
static int txWaveInit(void)
{
	txWaveStart();
	return 0;
}
/* SYS_INIT(txWaveInit, APPLICATION, 2);  —— 已禁用：自动诊断会拖累任务调度（心跳灯问题），按需用命令触发 */
#endif
