/*
 * uart_cmd.c - host command service (USART1 @ PB14 TX / PB15 RX, 115200, 8N1)
 *
 * Line protocol with a host (PC / serial terminal):
 *   - the UART ISR fills a ring buffer
 *   - the cmd thread calls uartCmdPoll() every 10 ms: take one \r\n-terminated
 *     line, parse and execute it
 *   - responses go back over the same UART
 *   - NOTE: USART1 is also the Zephyr console (printk).
 *
 * Commands (one per line):
 *   help                    - help
 *   info                    - system status (state machine/faults/temp/voltage)
 *   dout <idx> <0|1>        - drive a DOUT bit (idx 0..doutMax-1)
 *   doutall <hex64>         - write the whole 64-bit DOUT bitmap
 *   dac <mv>                - constant DAC output (0..3300 mV)
 *   pwr_on_off <0|1>        - indicator mode (1 = breathing, 0 = off)
 *   pwm <ch> <duty>         - fan PWM duty (ch 0/1, duty 0..100)
 *   pwmoff <ch>             - stop PWM
 *
 * These commands write BSP outputs directly and may be overwritten by the
 * state machine: they are for debug / production test.
 */

/* Standard library */
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Zephyr */
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/drivers/can.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/phy.h>
#include "bsp_eth_phy.h"
#include <stm32h7xx.h>
#include <stm32h7xx_ll_gpio.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/reboot.h>
#include <zephyr/sys/util.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/dfu/mcuboot.h>

/* BSP */
#include "bsp_ain.h"
#include <zephyr/drivers/flash.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/irq.h>
#include "bsp_dio.h"
#include "bsp_aout.h"
#include "bsp_pwm.h"
#include "bsp_wtdg.h"

/* Application */
#include "uart_cmd.h"
#include "state_machine.h"
#include "sensor.h"
#include "ac_meter.h"
#include "tmp75.h"
#include "canopen_status.h"
#include "indicator.h"
#include "max6703a.h"

/* ==================== Constants ==================== */

#define UART_CMD_DEV   DEVICE_DT_GET(DT_NODELABEL(usart1))   /* PB14(TX)/PB15(RX) */

#define RX_BUF_SIZE    8192   /* ring buffer (bytes): holds several DFU lines */
#define CMD_LINE_MAX   1100   /* max line length (dfu block <= 512 B hex) */
#define TX_CHUNK_MAX   128    /* chunk size for multi-line info output */

/* ==================== RX ring buffer ====================
 * Single producer (UART ISR) / single consumer (cmd thread): head written by
 * the ISR, tail read by the thread; a full buffer drops new bytes. */

static uint8_t  rx_buf[RX_BUF_SIZE];
static volatile uint32_t rx_bytes;   /* 收到的字节总数（诊断串口输入）*/
static volatile uint32_t rx_lines;   /* 已执行的行数 */
static volatile uint32_t rx_errs;    /* UART 错误(ORE 等)次数 */
static volatile uint16_t rx_head;
static volatile uint16_t rx_tail;

static char     line[CMD_LINE_MAX];
static uint16_t line_len;
static bool     uart_ready;
static bool     inited;

/* ==================== UART TX ==================== */

static void uartTxStr(const char *s)
{
	if (!uart_ready) {
		return;
	}
	while (*s != '\0') {
		uart_poll_out(UART_CMD_DEV, (unsigned char)*s++);
	}
}

/* ==================== UART RX ISR ==================== */

static void uartRxIsr(const struct device *dev, void *user_data)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(user_data);

	uart_irq_update(dev);
	if (!uart_irq_rx_ready(dev)) {
		return;
	}

	uint8_t c;
	while (uart_fifo_read(dev, &c, 1) == 1) {
		uint16_t next = (uint16_t)((rx_head + 1U) % RX_BUF_SIZE);
		rx_bytes++;
		if (next != rx_tail) {
			rx_buf[rx_head] = c;
			rx_head = next;
		}
		/* buffer full: drop the new byte */
	}
}

/* ==================== Init (lazy, idempotent) ==================== */

static void uartCmdInit(void)
{
	if (inited) {
		return;
	}
	inited = true;

	if (!device_is_ready(UART_CMD_DEV)) {
		uart_ready = false;
		return;
	}
	uart_ready = true;

	uart_irq_callback_user_data_set(UART_CMD_DEV, uartRxIsr, NULL);
	uart_irq_rx_enable(UART_CMD_DEV);

	/* Send the version banner over the command channel. */
	uartTxStr("\r\n===== CiosZhong PSU =====\r\n");
	uartTxStr("  App  v" CONFIG_CIOS_ZHONG_FW_VERSION "  (build " __DATE__ " " __TIME__ ")\r\n");
	uartTxStr("  Boot v" CONFIG_CIOS_ZHONG_BOOT_VERSION " (MCUboot)\r\n");
	uartTxStr("PSU CMD: ready (help for commands)\r\n");
}

/* ==================== Command execution ==================== */

static void cmdHelp(void)
{
	uartTxStr("commands:\r\n"
		  "  help                    - this help\r\n"
		  "  info                    - system status\r\n"
		  "  dout <idx> <0|1>        - set DOUT output (0..doutMax-1)\r\n"
		  "  doutall <hex64>         - write 64-bit DOUT bitmap\r\n"
		  "  dac <mv>                - DAC constant voltage (0..3300 mV)\r\n"
		  "  dacwv <0|1>             - PA5 status-LED breath on/off\r\n"
		  "  pwm <ch> <duty>         - fan PWM duty (ch 0/1, 0..100%)\r\n"
		  "  pwmoff <ch>             - stop PWM\r\n"
		  "  getdout                 - read DOUT bitmap\r\n"
		  "  getdac                  - read DAC mv + wave state\r\n"
		  "  getpwm                  - read PWM duties\r\n"
		  "  getdin                  - read DIN bitmap\r\n"
		  "  ain [raw]               - read all ADC channels (all by default)\r\n"
		  "  temp                    - read TMP75 temperature (I2C1 0x48)\r\n"
		  "  i2cwrite <b> <a> <r> <hex...> - write bytes to I2C device\r\n"
  "  i2cfill <b> <a> <start> <len> <v> - page-safe fill (EEPROM)\r\n"
  "  i2csum <b> <a> <start> <len> - read span and print checksum\r\n"
  "  qspibp                   - bit-bang SPI JEDEC read (use when IO0/IO1 reversed)\r\n"
  "  qspiprobe                - raw QUADSPI: read JEDEC ID bypassing driver\r\n"
  "  flashtest                - erase/write/read-verify storage partition\r\n"
  "  flashinfo                - QSPI NOR: JEDEC ID + first bytes\r\n"
  "  i2cscan [bus]           - scan I2C (bus 1|3, default both)\r\n"
		  "  i2cread <bus> <a> [reg] [len] - read I2C slave (bus 1|3, hex addr/reg/len)\r\n"
		  "  can [bus1|bus2|normal|loopback|listen|baud <rate>] - CANopen status/ctrl\r\n"
		  "  netinfo                 - Ethernet/MAC status + registers\r\n"
		  "  nettest                 - send one UDP to Mac (ARP trigger) for tcpdump\r\n"
		  "  ethpin <1|0|af>         - drive ETH_TX_EN(PG11) as GPIO for meter test\r\n"
		  "  ethloop                 - run PHY internal loopback self-test\r\n"
		    "  ethmmc                  - send broadcast UDP, check MAC MMC tx counters\r\n"
		  "  ethtoggle <0|1|2|off>   - 0.5Hz square wave on TXEN/TXD0/TXD1 (meter at PHY)\r\n"
		  "  ethpromisc <0|1>        - MAC receive-all (diagnose RX path)\r\n"
  "  ethrxpin [ms]           - sample PA7/PC4/PC5 to check PHY RX outputs\r\n"
  "  phynorm                 - clear stray CTRL2 TX_DIS/REMOTE_LOOP\r\n"
  "  ethloopsample [ms]      - PHY loopback + sample RX pins (locate RX fault)\r\n"
  "  ethanalloop [ms]        - remote(analog) loopback: verify MDI RX+TX\r\n"
  "  phydump                 - dump all PHY registers 0x00-0x1F\r\n"
		  "  eth10m | eth100m        - force 10BASE-T / restore 10-100 autoneg\r\n"
		  "  refclk <0|1>            - temporary CTRL2.bit7 (REF_CLK out=100MHz, diag only)\r\n"
		  "  phystrap                - soft-reset PHY to strap default, no reg writes (reboot to undo)\r\n"
		  "  ethdata <0|1>           - force RMII TX (TX_EN high, TXD0/1 1Hz) to test PHY data path\r\n"
		  "  macloop                 - MAC internal loopback self-test (bypasses PHY)\r\n");
}

static void cmdInfo(void)
{
	char buf[TX_CHUNK_MAX];

	snprintk(buf, sizeof(buf), "fw=%s boot=%s\r\n",
		 CONFIG_CIOS_ZHONG_FW_VERSION, CONFIG_CIOS_ZHONG_BOOT_VERSION);
	uartTxStr(buf);

	snprintk(buf, sizeof(buf), "temp1=%d.%d temp2=%d.%d (C)\r\n",
		 sensorTempGet1() / 10, sensorTempGet1() % 10,
		 sensorTempGet2() / 10, sensorTempGet2() % 10);
	uartTxStr(buf);

	snprintk(buf, sizeof(buf), "pdc0=%u.%03uV 12V=%u.%03uV 5V=%u.%03uV 3V3=%u.%03uV\r\n",
		 sensorGetPhys(AIN_ADC_PDC0) / 1000U, sensorGetPhys(AIN_ADC_PDC0) % 1000U,
		 sensorGetPhys(AIN_ADC_12V) / 1000U, sensorGetPhys(AIN_ADC_12V) % 1000U,
		 sensorGetPhys(AIN_ADC_5V0) / 1000U, sensorGetPhys(AIN_ADC_5V0) % 1000U,
		 sensorGetPhys(AIN_ADC_3V3) / 1000U, sensorGetPhys(AIN_ADC_3V3) % 1000U);
	uartTxStr(buf);

	if (acMeterAcPresent()) {
		snprintk(buf, sizeof(buf), "ac=%u.%03uV %u.%uHz\r\n",
			 acMeterGetVinRmsMv() / 1000U, acMeterGetVinRmsMv() % 1000U,
			 acMeterGetVinFreq() / 10, acMeterGetVinFreq() % 10);
	} else {
		snprintk(buf, sizeof(buf), "ac=n/a\r\n");
	}
	uartTxStr(buf);

	uartTxStr("dout=");
	snprintk(buf, sizeof(buf), "0x%016llX\r\n", (unsigned long long)bspDoutGetBitmap());
	uartTxStr(buf);
}

static void cmdDout(const char *args)
{
	char *tok;
	char *save = NULL;
	long idx, state;

	if (args == NULL) {
		goto err;
	}
	tok = strtok_r((char *)args, " \t", &save);
	if (tok == NULL) { goto err; }
	idx = strtol(tok, NULL, 0);
	tok = strtok_r(NULL, " \t", &save);
	if (tok == NULL) { goto err; }
	state = strtol(tok, NULL, 0);

	if (idx < 0 || idx >= doutMax || (state != 0 && state != 1)) {
		goto err;
	}
	bspDoutSetBitmap(BIT64((uint8_t)idx), state != 0);
	uartTxStr("OK\r\n");
	return;
err:
	uartTxStr("ERR usage: dout <idx> <0|1>\r\n");
}

static void cmdDoutAll(const char *args)
{
	char *end = NULL;
	unsigned long long mask;

	if (args == NULL) {
		goto err;
	}
	mask = strtoull(args, &end, 16);
	if (end == args || (*end != '\0' && *end != '\r' && *end != '\n')) {
		goto err;
	}
	/* Clear all, then set the bits of the requested bitmap */
	bspDoutSetBitmap(UINT64_MAX, false);
	bspDoutSetBitmap(mask, true);
	uartTxStr("OK\r\n");
	return;
err:
	uartTxStr("ERR usage: doutall <hex64>\r\n");
}

static void cmdDac(const char *args)
{
	char *end = NULL;
	long mv;

	if (args == NULL) {
		goto err;
	}
	mv = strtol(args, &end, 0);
	if (end == args || mv < 0 || mv > 3300) {
		goto err;
	}
	/* Constant output: switch to MANUAL so indicatorUpdate() leaves it alone */
	indicatorSetMode(INDICATOR_MANUAL);
	bspAoutWrite(AOUT_PWR_ON_OFF, (int16_t)mv);
	uartTxStr("OK\r\n");
	return;
err:
	uartTxStr("ERR usage: dac <mv> (0..3300)\r\n");
}

static void cmdDacWave(const char *args)
{
	char *end = NULL;
	long on;

	if (args == NULL) {
		goto err;
	}
	on = strtol(args, &end, 0);
	if (end == args || (on != 0 && on != 1)) {
		goto err;
	}
	/* pwr_on_off (PA5): 1 = breathing, 0 = off */
	indicatorSetMode(on ? INDICATOR_BREATH : INDICATOR_OFF);
	uartTxStr(on ? "OK breath on\r\n" : "OK breath off\r\n");
	return;
err:
	uartTxStr("ERR usage: dacwv <0|1> (PA5 status LED breath on/off)\r\n");
}

static void cmdPwm(const char *args)
{
	char *tok;
	char *save = NULL;
	long ch, duty;

	if (args == NULL) {
		goto err;
	}
	tok = strtok_r((char *)args, " \t", &save);
	if (tok == NULL) { goto err; }
	ch = strtol(tok, NULL, 0);
	tok = strtok_r(NULL, " \t", &save);
	if (tok == NULL) { goto err; }
	duty = strtol(tok, NULL, 0);

	if (ch < 0 || ch >= (long)bspPwmGetCount() || duty < 0 || duty > 100) {
		goto err;
	}
	bspPwmSetDutyCycle((uint8_t)ch, (uint32_t)duty);
	bspPwmStart((uint8_t)ch);
	uartTxStr("OK\r\n");
	return;
err:
	uartTxStr("ERR usage: pwm <ch> <duty 0..100>\r\n");
}

static void cmdPwmOff(const char *args)
{
	char *end = NULL;
	long ch;

	if (args == NULL) {
		goto err;
	}
	ch = strtol(args, &end, 0);
	if (end == args || ch < 0 || ch >= (long)bspPwmGetCount()) {
		goto err;
	}
	bspPwmStop((uint8_t)ch);
	uartTxStr("OK\r\n");
	return;
err:
	uartTxStr("ERR usage: pwmoff <ch>\r\n");
}

/* ---- Status query (for the host UI) ---- */

static void cmdGetDout(void)
{
	char buf[48];

	snprintk(buf, sizeof(buf), "dout=0x%016llX\r\n",
		 (unsigned long long)bspDoutGetBitmap());
	uartTxStr(buf);
}

static void cmdGetDac(void)
{
	char buf[48];

	snprintk(buf, sizeof(buf), "dac=%d ind=%d\r\n",
		 (int)bspAoutGetMv(AOUT_PWR_ON_OFF),
		 (int)indicatorGetMode());
	uartTxStr(buf);
}

static void cmdGetPwm(void)
{
	char buf[96];
	size_t off = 0;
	const uint8_t count = bspPwmGetCount();

	for (uint8_t i = 0; i < count; i++) {
		if (off >= sizeof(buf) - 16U) {
			break;
		}
		const int w = snprintk(buf + off, sizeof(buf) - off, "%spwm%u=%u",
				       (i == 0U) ? "" : " ", (unsigned)i,
				       (unsigned)bspPwmGetDutyCycle(i));
		if (w < 0) {
			break;
		}
		off += (size_t)w;
	}
	if (off > sizeof(buf) - 2U) {
		off = sizeof(buf) - 2U;
	}
	snprintk(buf + off, sizeof(buf) - off, "\r\n");
	uartTxStr(buf);
}

static void cmdGetDin(void)
{
	char buf[48];

	snprintk(buf, sizeof(buf), "din=0x%08X\r\n", (unsigned)bspDinGetBitmap());
	uartTxStr(buf);
}

/* ---- temp: read the TMP75 (I2C1, 0x48) ---- */
/* can — CANopen 节点状态、总线健康与心跳自证。
 * 回环模式（can loopback）下 rxhb 计数增长即证明
 * 节点确实在发送 boot-up/心跳帧。 */
/* ethpin — 把 ETH_TX_EN(PG11) 当普通 GPIO 驱动，用万用表判定
 * "MCU 引脚/焊接" 与 "PG11↔PHY TX_EN 连线" 哪一侧有问题。
 *   ethpin 1  → 推挽输出高（应量到 ≈3.3V）
 *   ethpin 0  → 推挽输出低（应量到 ≈0V）
 *   ethpin af → 恢复 AF11（交还以太网；否则重启也能恢复）
 * 注意：切入 GPIO 后以太网会失效，直到 af/重启。*/
static void ethPinReport(void)
{
	uint32_t moder = GPIOG->MODER;
	uint32_t odr = GPIOG->ODR;
	uint32_t idr = GPIOG->IDR;
	uint32_t afr1 = GPIOG->AFR[1];
	unsigned int mode11 = (unsigned int)((moder >> 22) & 0x3u);
	unsigned int odr11 = (unsigned int)((odr >> 11) & 1u);
	unsigned int idr11 = (unsigned int)((idr >> 11) & 1u);
	char buf[240];

	snprintk(buf, sizeof(buf),
		 "GPIOG: MODER11=%u(1=out,2=AF) ODR11=%u IDR11=%u AFRH11=%u%s\r\n"
		 "       MODER=0x%08X ODR=0x%08X IDR=0x%08X AFR[1]=0x%08X\r\n",
		 mode11, odr11, idr11, (unsigned int)((afr1 >> 12) & 0xFu),
		 (mode11 == 1u && idr11 != odr11) ?
			"  <- IDR!=ODR：引脚被外部拉偏/短路（硬件问题）" : "",
		 (unsigned int)moder, (unsigned int)odr, (unsigned int)idr,
		 (unsigned int)afr1);
	uartTxStr(buf);
}

static void cmdEthPin(const char *args)
{
	if (args != NULL && strstr(args, "af") != NULL) {
		LL_GPIO_SetPinMode(GPIOG, LL_GPIO_PIN_11, LL_GPIO_MODE_ALTERNATE);
		LL_GPIO_SetAFPin_8_15(GPIOG, LL_GPIO_PIN_11, LL_GPIO_AF_11);
		uartTxStr("OK PG11 -> AF11 (Ethernet TX_EN)\r\n");
		ethPinReport();
		return;
	}

	LL_GPIO_SetPinMode(GPIOG, LL_GPIO_PIN_11, LL_GPIO_MODE_OUTPUT);
	LL_GPIO_SetPinOutputType(GPIOG, LL_GPIO_PIN_11, LL_GPIO_OUTPUT_PUSHPULL);
	LL_GPIO_SetPinSpeed(GPIOG, LL_GPIO_PIN_11, LL_GPIO_SPEED_FREQ_LOW);
	LL_GPIO_SetPinPull(GPIOG, LL_GPIO_PIN_11, LL_GPIO_PULL_NO);

	if (args != NULL && strstr(args, "0") != NULL) {
		LL_GPIO_ResetOutputPin(GPIOG, LL_GPIO_PIN_11);
		uartTxStr("OK PG11 -> GPIO output LOW (expect ~0V)\r\n");
	} else {
		LL_GPIO_SetOutputPin(GPIOG, LL_GPIO_PIN_11);
		uartTxStr("OK PG11 -> GPIO output HIGH (expect ~3.3V)\r\n");
	}
	ethPinReport();
}

/* netinfo — 以太网/MAC 状态与关键寄存器（定位 HAL_ETH_Init 失败用）*/
static void cmdNetInfo(void)
{
	char buf[320];
	char ip[NET_IPV4_ADDR_LEN] = "-";
	struct net_if *iface = net_if_get_default();
	const struct device *mac = DEVICE_DT_GET_OR_NULL(DT_NODELABEL(mac));
	ETH_TypeDef *eth = (ETH_TypeDef *)DT_REG_ADDR(DT_NODELABEL(mac));
	struct net_in_addr *ifaddr;

	if (iface != NULL) {
		ifaddr = net_if_ipv4_get_global_addr(iface, NET_ADDR_ANY_STATE);
		if (ifaddr != NULL) {
			snprintk(ip, sizeof(ip), "%u.%u.%u.%u",
				 ifaddr->s4_addr[0], ifaddr->s4_addr[1],
				 ifaddr->s4_addr[2], ifaddr->s4_addr[3]);
		}
	}

	{
		/* KSZ8081 关键寄存器：0x16=OMSO(strap 覆盖, bit15=factory mode),
		 * 0x1F=CTRL2(bit7=REF_CLK_SEL), 0x01=BMSR(链路/自协商) */
		const struct device *phy = DEVICE_DT_GET_OR_NULL(DT_NODELABEL(eth_phy));
		uint32_t omso = 0, ctrl2 = 0, bmsr = 0, anlpar = 0;

		if (phy != NULL && device_is_ready(phy)) {
			(void)phy_read(phy, 0x16, &omso);
			(void)phy_read(phy, 0x1F, &ctrl2);
			(void)phy_read(phy, 0x01, &bmsr);
			(void)phy_read(phy, 0x05, &anlpar);
			/* ---- SYSCFG EPIS：ETH 接口选择（RMII 必须为 4）---- */
	/* ETH TX 三脚必须处于 AF11（MODER=10）。注意 bspEthPhyFixup() 的引脚自检
	 * 会把它们设成 GPIO 输出，若驱动 pinctrl 未接管，信号到不了焊盘。*/
	{
		uint32_t moder = GPIOG->MODER;
		uint32_t afr1  = GPIOG->AFR[1];
		unsigned m11 = (unsigned)((moder >> 22) & 3u);
		unsigned m12 = (unsigned)((moder >> 24) & 3u);
		unsigned m13 = (unsigned)((moder >> 26) & 3u);
		unsigned a11 = (unsigned)((afr1 >> 12) & 0xFu);
		unsigned a12 = (unsigned)((afr1 >> 16) & 0xFu);
		unsigned a13 = (unsigned)((afr1 >> 20) & 0xFu);

		printk("PIN: PG11 MODER=%u AF=%u | PG12 MODER=%u AF=%u | PG13 MODER=%u AF=%u %s\r\n",
		       m11, a11, m12, a12, m13, a13,
		       (m11 == 2u && m12 == 2u && m13 == 2u &&
		        a11 == 11u && a12 == 11u && a13 == 11u)
		       ? "OK(AF11)" : "<- 不是 AF11！TX 信号到不了 PHY");
	}

	printk("SYSCFG: PMCR=0x%08X EPIS_SEL=%u (RMII=4) %s\r\n",
	       (unsigned int)SYSCFG->PMCR, (unsigned int)((SYSCFG->PMCR >> 21) & 7u),
	       (((SYSCFG->PMCR >> 21) & 7u) == 4u) ? "OK" : "<- 不是 RMII！");

	/* ---- ETH DMA 通道 + TX 描述符（诊断“发送不出去”）---- */
	{
		ETH_TypeDef *eth = (ETH_TypeDef *)DT_REG_ADDR(DT_NODELABEL(mac));

		printk("DMA: DMACTCR=0x%08X(ST=%u) DMACRCR=0x%08X(ST=%u) DMACSR=0x%08X\r\n",
		       (unsigned int)eth->DMACTCR, (unsigned int)(eth->DMACTCR & 1u),
		       (unsigned int)eth->DMACRCR, (unsigned int)(eth->DMACRCR & 1u),
		       (unsigned int)eth->DMACSR);
		printk("DMA: TXDLAR=0x%08X TXDTPR=0x%08X CATDR=0x%08X ISR=0x%08X\r\n",
		       (unsigned int)eth->DMACTDLAR, (unsigned int)eth->DMACTDTPR,
		       (unsigned int)eth->DMACCATDR, (unsigned int)eth->DMAISR);
		if (eth->DMACTDLAR != 0u) {
			volatile uint32_t *d = (volatile uint32_t *)eth->DMACTDLAR;

			printk("DMA: TXDESC0=%08X %08X %08X %08X (OWN=%u)\r\n",
			       (unsigned int)d[0], (unsigned int)d[1],
			       (unsigned int)d[2], (unsigned int)d[3],
			       (unsigned int)((d[0] >> 31) & 1u));
		}
	}

	bspEthMmcRxReport();

	/* RX 侧 DMA 就绪状态：判断 MAC 接收通道是否真的在等帧 */
	{
		ETH_TypeDef *eth = (ETH_TypeDef *)DT_REG_ADDR(DT_NODELABEL(mac));
		uint32_t rdl = eth->DMACRDLAR;
		uint32_t maccr = eth->MACCR;

		/* 逐项核对 MAC 的关键配置，与 ST 官方 HAL / 参考工程对照 */
		printk("MACCFG: MACCR=0x%08X (FES=%u=100M DM=%u=full TE=%u RE=%u LM=%u CST=%u ACS=%u)\r\n",
		       (unsigned int)maccr,
		       (unsigned)((maccr >> 14) & 1u),   /* FES 1=100M */
		       (unsigned)((maccr >> 13) & 1u),   /* DM  1=full duplex */
		       (unsigned)((maccr >> 1) & 1u),
		       (unsigned)(maccr & 1u),
		       (unsigned)((maccr >> 12) & 1u),
		       (unsigned)((maccr >> 25) & 1u),   /* CST: CRC 剥离 */
		       (unsigned)((maccr >> 20) & 1u));  /* ACS: 自动填充 */
		printk("MACCFG: MACPFR=0x%08X (PR=%u RA=%u DBF=%u PM=%u DAIF=%u)\r\n",
		       (unsigned int)eth->MACPFR,
		       (unsigned)(eth->MACPFR & 1u),               /* PR 混杂 */
		       (unsigned)((eth->MACPFR >> 31) & 1u),       /* RA 全收 */
		       (unsigned)((eth->MACPFR >> 5) & 1u),        /* DBF 禁广播 */
		       (unsigned)((eth->MACPFR >> 4) & 1u),        /* PM 全组播 */
		       (unsigned)((eth->MACPFR >> 3) & 1u));       /* DAIF */
		printk("MACCFG: DMACRCR=0x%08X (ST=%u RBSZ=%u) DMACTCR=0x%08X (ST=%u TQS=%u)\r\n",
		       (unsigned int)eth->DMACRCR, (unsigned)(eth->DMACRCR & 1u),
		       (unsigned)((eth->DMACRCR >> 1) & 0x3FFFu),
		       (unsigned int)eth->DMACTCR, (unsigned)(eth->DMACTCR & 1u),
		       (unsigned)((eth->DMACTCR >> 16) & 0xFu));

		printk("RXCH: MACCR.RE=%u TE=%u LM=%u | DMACRDLAR=0x%08X DMACRDR=0x%08X DMASR=0x%08X\r\n",
		       (unsigned)(maccr & 1u), (unsigned)((maccr >> 1) & 1u),
		       (unsigned)((maccr >> 12) & 1u),
		       (unsigned int)rdl, (unsigned int)eth->DMACRDTPR,
		       (unsigned int)eth->DMACSR);

		if (rdl != 0u) {
			volatile uint32_t *d = (volatile uint32_t *)rdl;

			/* RDES3 最高位 = OWN（1 表示 DMA 拥有该描述符，正在等帧）*/
			printk("RXDESC0[%08X]: RDES0=0x%08X RDES1=0x%08X RDES2=0x%08X RDES3=0x%08X (OWN=%u)\r\n",
			       (unsigned int)rdl, (unsigned int)d[0], (unsigned int)d[1],
			       (unsigned int)d[2], (unsigned int)d[3],
			       (unsigned)((d[3] >> 31) & 1u));
		}
	}


	printk("PHY: OMSO=0x%04X (factory=%u)  CTRL2=0x%04X (REF_CLK_SEL=%u)\r\n",
			       omso, (omso >> 15) & 1u, ctrl2, (ctrl2 >> 7) & 1u);
			printk("     BMSR=0x%04X link=%u aneg_done=%u  ANLPAR=0x%04X %s\r\n",
			       bmsr, (bmsr >> 2) & 1u, (bmsr >> 5) & 1u, anlpar,
			       (anlpar == 0) ? "(无对端)" : "(对端有应答)");
		} else {
			printk("PHY: device not ready\r\n");
		}
	}

	snprintk(buf, sizeof(buf),
		 "--- Ethernet ---\r\n"
		 "mac=%s  iface=%s  carrier=%s  mtu=%u\r\n"
		 "ipv4=%s\r\n"
		 "RCC_AHB1ENR=0x%08X  (ETH1MAC=%u ETH1TX=%u ETH1RX=%u)\r\n"
		 "DMAMR=0x%08X (SWR=%u)  MACMDIOAR=0x%08X  MACPFR=0x%08X\r\n",
		 (mac != NULL && device_is_ready(mac)) ? "ready" : "not-ready",
		 (iface != NULL) ? (net_if_is_up(iface) ? "up" : "down") : "none",
		 (iface != NULL) ? (net_if_is_carrier_ok(iface) ? "link-ok" : "no-link") : "-",
		 (iface != NULL) ? net_if_get_mtu(iface) : 0,
		 ip,
		 (unsigned)RCC->AHB1ENR,
		 (unsigned)((RCC->AHB1ENR >> 15) & 1u),
		 (unsigned)((RCC->AHB1ENR >> 16) & 1u),
		 (unsigned)((RCC->AHB1ENR >> 17) & 1u),
		 (unsigned)eth->DMAMR,
		 (unsigned)((eth->DMAMR & ETH_DMAMR_SWR) ? 1u : 0u),
		 (unsigned)eth->MACMDIOAR,
		 (unsigned)eth->MACPFR);
	uartTxStr(buf);
}

static void cmdCan(const char *args)
{
	/* CANopen 节点状态在总线上的取值（co_type.h NODE_STATE_T）：
	 * 1 = INITIALISING, 4 = STOPPED, 5 = OPERATIONAL, 127 = PRE-OPERATIONAL */
	static const char *const nmtName[] = {
		[1] = "INITIALISING", [4] = "STOPPED", [5] = "OPERATIONAL",
		[127] = "PRE-OPERATIONAL"
	};
	/* 顺序必须与 Zephyr 的 enum can_state 一致：
	 * 0 ERROR_ACTIVE / 1 ERROR_WARNING / 2 ERROR_PASSIVE / 3 BUS_OFF / 4 STOPPED */
	static const char *const busName[] = {
		"error-active", "error-warning", "error-passive",
		"bus-off", "stopped"
	};
	char buf[256];
	enum can_state state = CAN_STATE_ERROR_ACTIVE;
	struct can_bus_err_cnt err = { 0, 0 };
	const struct device *can = canopenGetDevice();
	const uint8_t nmt = canopenNmtState;
	const char *nmtTxt = (nmt < ARRAY_SIZE(nmtName) && nmtName[nmt] != NULL)
			     ? nmtName[nmt] : "UNKNOWN";

	/* can bus1|bus2 —— 运行时切换 CAN 通道；can loopback|normal —— 切换控制器模式 */
	if (args != NULL) {
		if (strstr(args, "bus1") != NULL) {
			uartTxStr(canopenSetBus(1) == 0 ? "OK CAN channel = 1 (FDCAN1 PH13/PH14)\r\n"
						       : "ERR switch to FDCAN1 failed\r\n");
			return;
		}
		if (strstr(args, "bus2") != NULL) {
			uartTxStr(canopenSetBus(2) == 0 ? "OK CAN channel = 2 (FDCAN2 PB13/PB5)\r\n"
						       : "ERR switch to FDCAN2 failed\r\n");
			return;
		}
		if (strncmp(args, "baud", 4) == 0) {
			unsigned long v = strtoul(args + 4, NULL, 10);

			if (v == 0 || canopenSetBitrate((uint32_t)v) != 0) {
				snprintk(buf, sizeof(buf), "ERR set baud %lu failed\r\n", v);
				uartTxStr(buf);
			} else {
				snprintk(buf, sizeof(buf), "OK CAN baudrate = %lu\r\n", v);
				uartTxStr(buf);
			}
			return;
		}
		if (strstr(args, "listen") != NULL) {
			(void)canopenSetMode(CANOPEN_MODE_LISTEN);
			uartTxStr("OK CAN mode = listen-only (no TX/ACK)\r\n");
			return;
		}
		if (strstr(args, "loopback") != NULL) {
			(void)canopenSetMode(CANOPEN_MODE_LOOPBACK);
			uartTxStr("OK CAN mode = loopback (internal)\r\n");
			return;
		}
		if (strstr(args, "normal") != NULL) {
			(void)canopenSetMode(CANOPEN_MODE_NORMAL);
			uartTxStr("OK CAN mode = normal\r\n");
			return;
		}
	}

	if (can != NULL && device_is_ready(can)) {
		(void)can_get_state(can, &state, &err);
	}

	snprintk(buf, sizeof(buf),
		 "--- CANopen ---\r\n"
		 "node=%u  bitrate=%u  mode=%s  chan=%u(FDCAN%u)  pins rx=%u tx=%u\r\n"
		 "nmt=%s (raw=%u)\r\n"
		 "state=%s  txerr=%u  rxerr=%u\r\n"
		 "hb=1000ms  txreq=%u  txdone=%u  txfail=%u  txrej=%u  rxframes=%u  rxhb=%u\r\n",
		 (unsigned)CONFIG_CIOS_ZHONG_CANOPEN_NODE_ID,
		 (unsigned)canopenGetBitrate(),
		 (canopenGetMode() == CANOPEN_MODE_LOOPBACK) ? "loopback"
			: (canopenGetMode() == CANOPEN_MODE_LISTEN) ? "listen" : "normal",
		 canopenGetBus(), canopenGetBus(),
		 (unsigned)(canopenGetPinLevels() & 1u),
		 (unsigned)((canopenGetPinLevels() >> 1) & 1u),
		 nmtTxt, (unsigned)nmt,
		 ((unsigned)state < ARRAY_SIZE(busName)) ? busName[state] : "?",
		 (unsigned)err.tx_err_cnt, (unsigned)err.rx_err_cnt,
		 (unsigned)canopenGetTxAttempts(),
		 (unsigned)canopenGetTxDone(),
		 (unsigned)canopenGetTxFail(),
		 (unsigned)canopenGetTxReject(),
		 (unsigned)canopenGetRxFrames(),
		 (unsigned)canopenGetHeartbeatRxCount());
	uartTxStr(buf);
}

static void cmdTemp(void)
{
	char buf[64];
	int32_t milliDegC = 0;
	int rc;

	if (!tmp75IsReady()) {
		uartTxStr("ERR tmp75 not ready\r\n");
		return;
	}

	rc = tmp75Read(&milliDegC);
	if (rc != 0) {
		snprintk(buf, sizeof(buf), "ERR tmp75 read rc=%d (errs=%u)\r\n",
			 rc, (unsigned)tmp75ErrorCount());
		uartTxStr(buf);
		return;
	}

	/* Split into integer and fraction, handling the sign manually */
	int32_t whole = milliDegC / 1000;
	int32_t frac  = milliDegC % 1000;
	if (frac < 0) {
		frac = -frac;
	}
	snprintk(buf, sizeof(buf), "temp=%d.%03d C (raw_ok, errs=%u)\r\n",
		 (int)whole, (int)frac, (unsigned)tmp75ErrorCount());
	uartTxStr(buf);
}

/* ---- ain: read all ADC channels ----
 * Without arguments prints the physical voltage of every channel; the optional
 * "raw" argument also prints the raw ADC codes. */
static void cmdAin(const char *args)
{
	char buf[96];
	char rawbuf[24];
	const bool with_raw = (args != NULL) && (strstr(args, "raw") != NULL);

	uartTxStr("--- AIN (all channels) ---\r\n");

	for (uint8_t i = 0; i < BSP_AIN_NUMBER; i++) {
		const uint32_t raw = bspAinGetRawValue(i);
		const char *rawtxt;

		if (with_raw) {
			snprintk(rawbuf, sizeof(rawbuf), "  raw=%u", (unsigned)raw);
			rawtxt = rawbuf;
		} else {
			rawtxt = "";
		}

		if (i == AIN_ADC_TEMP1 || i == AIN_ADC_TEMP2) {
			/* temperature channel: cache holds temp x10, not a voltage */
			int16_t t = (int16_t)sensorGetPhys(i);
			int16_t frac = t % 10;
			if (frac < 0) {
				frac = -frac;
			}
			snprintk(buf, sizeof(buf), "AIN[%2u] %-14s %4d.%d C%s\r\n",
				 (unsigned)i, bspAinGetName(i), t / 10, frac, rawtxt);
		} else if (i == AIN_ADC_VIN) {
			/* mains AC channel: RMS is computed by ac_meter */
			if (acMeterAcPresent()) {
				uint32_t rms = acMeterGetVinRmsMv();
				snprintk(buf, sizeof(buf),
					 "AIN[%2u] %-14s %5u.%03u Vrms @ %u.%u Hz%s\r\n",
					 (unsigned)i, bspAinGetName(i),
					 rms / 1000U, rms % 1000U,
					 acMeterGetVinFreq() / 10, acMeterGetVinFreq() % 10,
					 rawtxt);
			} else {
				snprintk(buf, sizeof(buf),
					 "AIN[%2u] %-14s   n/a (no AC)%s\r\n",
					 (unsigned)i, bspAinGetName(i), rawtxt);
			}
		} else {
			const uint32_t mv = sensorGetPhys(i);
			snprintk(buf, sizeof(buf), "AIN[%2u] %-14s %5u.%03u V%s\r\n",
				 (unsigned)i, bspAinGetName(i),
				 mv / 1000U, mv % 1000U, rawtxt);
		}
		uartTxStr(buf);
	}
}

/* ---- I2C bus selector: 1 = I2C1 (TMP75), 3 = I2C3 (TPS25762) ---- */
static const struct device *i2cBusByNum(long bus)
{
	if (bus == 1) {
#if DT_NODE_HAS_STATUS(DT_NODELABEL(i2c1), okay)
		return DEVICE_DT_GET(DT_NODELABEL(i2c1));
#endif
	} else if (bus == 3) {
#if DT_NODE_HAS_STATUS(DT_NODELABEL(i2c3), okay)
		return DEVICE_DT_GET(DT_NODELABEL(i2c3));
#endif
	}
	return NULL;
}

static const char *i2cBusName(long bus)
{
	return (bus == 1) ? "i2c1" : "i2c3";
}

/* ---- i2cscan [bus]: probe slave addresses on one bus, or both if omitted ---- */
static void i2cScanOne(const struct device *bus, const char *name)
{
	char buf[64];
	uint8_t dummy = 0;
	int found = 0;

	if (bus == NULL || !device_is_ready(bus)) {
		snprintk(buf, sizeof(buf), "scan %s: not ready\r\n", name);
		uartTxStr(buf);
		return;
	}

	snprintk(buf, sizeof(buf), "scan %s (7-bit addr 0x08..0x77):\r\n", name);
	uartTxStr(buf);

	for (uint16_t addr = 0x08; addr <= 0x77; addr++) {
		/* Zero-length write = START + address + STOP (standard quick command),
		 * so no data byte is ever sent. */
		if (i2c_write(bus, &dummy, 0, (uint8_t)addr) == 0) {
			snprintk(buf, sizeof(buf), "  ACK  0x%02X\r\n", addr);
			uartTxStr(buf);
			found++;
		}
	}

	snprintk(buf, sizeof(buf), "total %d device(s)\r\n", found);
	uartTxStr(buf);
}

static void cmdI2cScan(const char *args)
{
	char *save = NULL, *tok;
	long bus = 0;

	if (args != NULL) {
		tok = strtok_r((char *)args, " \t", &save);
		if (tok != NULL) {
			bus = strtol(tok, NULL, 0);
		}
	}

	if (bus == 0) {                 /* no arg: scan both buses */
		i2cScanOne(i2cBusByNum(1), "i2c1");
		i2cScanOne(i2cBusByNum(3), "i2c3 (TPS25762)");
	} else if (bus == 1 || bus == 3) {
		i2cScanOne(i2cBusByNum(bus), i2cBusName(bus));
	} else {
		uartTxStr("ERR bus must be 1 or 3\r\n");
	}
}

/* ---- i2cread <bus> <addr> [reg] [len]: read an I2C slave ----
 *   bus 1 = I2C1 (TMP75), 3 = I2C3 (TPS25762)
 *   i2cread 3 0x50          -> plain read (command-style device)
 *   i2cread 3 0x50 0x00 4   -> read 4 bytes from register 0x00
 * All arguments are hex except the bus number; len defaults to 2, max 32. */
/* ---- i2cwrite <bus> <addr> <reg> <hex...>：写若干字节 ---- */
static void cmdI2cWrite(const char *args)
{
	char *save = NULL;
	const char *tok = strtok_r((char *)args, " \t", &save);
	uint8_t buf[32];
	int n = 0;

	if (tok == NULL) { uartTxStr("ERR usage: i2cwrite <bus> <addr> <reg> <hex...>\r\n"); return; }
	long bus = strtol(tok, NULL, 0);
	if ((tok = strtok_r(NULL, " \t", &save)) == NULL) { uartTxStr("ERR usage\r\n"); return; }
	long addr = strtol(tok, NULL, 0);
	if ((tok = strtok_r(NULL, " \t", &save)) == NULL) { uartTxStr("ERR usage\r\n"); return; }
	long reg = strtol(tok, NULL, 0);

	while ((tok = strtok_r(NULL, " \t", &save)) != NULL && n < (int)sizeof(buf)) {
		buf[n++] = (uint8_t)strtol(tok, NULL, 16);
	}
	if (n == 0) { uartTxStr("ERR no data bytes\r\n"); return; }

	const struct device *dev = i2cBusByNum(bus);
	if (dev == NULL || !device_is_ready(dev)) { uartTxStr("ERR bus not ready\r\n"); return; }

	int rc = i2c_burst_write(dev, (uint8_t)addr, (uint8_t)reg, buf, (uint32_t)n);
	printk("WRITE bus%ld 0x%02lX[0x%02lX] %d bytes rc=%d\r\n", bus, addr, reg, n, rc);
}

/* ---- i2cfill <bus> <addr> <start> <len> <byte>：按 8 字节页写满一段 ---- */
static void cmdI2cFill(const char *args)
{
	char *save = NULL;
	const char *tok = strtok_r((char *)args, " \t", &save);
	uint8_t buf[8];

	if (tok == NULL) { uartTxStr("ERR usage: i2cfill <bus> <addr> <start> <len> <byte>\r\n"); return; }
	long bus = strtol(tok, NULL, 0);
	if ((tok = strtok_r(NULL, " \t", &save)) == NULL) { uartTxStr("ERR usage\r\n"); return; }
	long addr = strtol(tok, NULL, 0);
	if ((tok = strtok_r(NULL, " \t", &save)) == NULL) { uartTxStr("ERR usage\r\n"); return; }
	long start = strtol(tok, NULL, 0);
	if ((tok = strtok_r(NULL, " \t", &save)) == NULL) { uartTxStr("ERR usage\r\n"); return; }
	long len = strtol(tok, NULL, 0);
	if ((tok = strtok_r(NULL, " \t", &save)) == NULL) { uartTxStr("ERR usage\r\n"); return; }
	uint8_t val = (uint8_t)strtol(tok, NULL, 16);

	const struct device *dev = i2cBusByNum(bus);
	if (dev == NULL || !device_is_ready(dev)) { uartTxStr("ERR bus not ready\r\n"); return; }
	if (len <= 0) { uartTxStr("ERR len\r\n"); return; }

	int errs = 0;
	for (long off = 0; off < len; off += 8) {
		long chunk = (len - off > 8) ? 8 : (len - off);
		long reg = start + off;

		for (int i = 0; i < chunk; i++) { buf[i] = val; }
		/* 页内地址必须按 8 字节对齐，避免 EEPROM 页回卷 */
		long aligned_reg = reg & ~7L;
		int skip = (int)(reg - aligned_reg);
		uint8_t page[8];

		memset(page, 0xFF, sizeof(page));
		for (int i = 0; i < chunk; i++) { page[skip + i] = val; }
		int rc = i2c_burst_write(dev, (uint8_t)addr, (uint8_t)aligned_reg,
					 page, (skip + chunk <= 8) ? (uint32_t)(skip + chunk) : 8u);
		if (rc != 0) { errs++; }
		k_msleep(6);   /* EEPROM 写周期 */
		if (off != 0 && (off % 512) == 0) { bspWtdgFeed(); }
	}
	printk("FILL bus%ld 0x%02lX start=0x%02lX len=%ld val=0x%02X errs=%d\r\n",
	       bus, addr, start, len, val, errs);
}

/* ---- i2csum <bus> <addr> <start> <len>：读整段并打印校验和 ---- */
static void cmdI2cSum(const char *args)
{
	char *save = NULL;
	const char *tok = strtok_r((char *)args, " \t", &save);
	uint8_t buf[32];

	if (tok == NULL) { uartTxStr("ERR usage: i2csum <bus> <addr> <start> <len>\r\n"); return; }
	long bus = strtol(tok, NULL, 0);
	if ((tok = strtok_r(NULL, " \t", &save)) == NULL) { uartTxStr("ERR usage\r\n"); return; }
	long addr = strtol(tok, NULL, 0);
	if ((tok = strtok_r(NULL, " \t", &save)) == NULL) { uartTxStr("ERR usage\r\n"); return; }
	long start = strtol(tok, NULL, 0);
	if ((tok = strtok_r(NULL, " \t", &save)) == NULL) { uartTxStr("ERR usage\r\n"); return; }
	long len = strtol(tok, NULL, 0);

	const struct device *dev = i2cBusByNum(bus);
	if (dev == NULL || !device_is_ready(dev)) { uartTxStr("ERR bus not ready\r\n"); return; }
	if (len <= 0) { uartTxStr("ERR len\r\n"); return; }

	uint32_t sum = 0, cnt = 0;
	int errs = 0, first_ff = 1;

	for (long off = 0; off < len; off += 32) {
		uint32_t chunk = (uint32_t)((len - off > 32) ? 32 : (len - off));
		long reg = (start + off) & 0xFFFFL;
		int rc = i2c_burst_read(dev, (uint8_t)addr, (uint8_t)(reg & 0xFF),
					buf, chunk);
		if (rc != 0) { errs++; continue; }
		for (uint32_t i = 0; i < chunk; i++) {
			sum += buf[i];
			cnt++;
			if (buf[i] != 0xFF) { first_ff = 0; }
		}
		if ((off & 0x3FF) == 0) { bspWtdgFeed(); }
	}
	printk("SUM bus%ld 0x%02lX start=0x%02lX len=%ld read=%u sum=0x%08X allFF=%d errs=%d\r\n",
	       bus, addr, start, len, cnt, sum, first_ff, errs);
}

/* ---- flashinfo：读 QSPI NOR 的 JEDEC ID / 参数 / 前 16 字节 ---- */
/* ---- qspiprobe：裸寄存器操作 QUADSPI，读 JEDEC ID（绕开 Zephyr 驱动）----
 * 目的：区分"驱动配置问题"与"器件真的不响应"。做了三件事：
 *   1. 打印 QUADSPI 的 CR/DCR/SR
 *   2. 发 0x9F 读 3 字节 JEDEC ID（单线，最低时钟）
 *   3. 发 0xAB 退出深度掉电后再读一次 */
#define QSPI_BASE   0x52005000UL
#define QSPI_CR     (*(volatile uint32_t *)(QSPI_BASE + 0x00))
#define QSPI_DCR    (*(volatile uint32_t *)(QSPI_BASE + 0x04))
#define QSPI_SR     (*(volatile uint32_t *)(QSPI_BASE + 0x08))
#define QSPI_FCR    (*(volatile uint32_t *)(QSPI_BASE + 0x0C))
#define QSPI_DLR    (*(volatile uint32_t *)(QSPI_BASE + 0x10))
#define QSPI_CCR    (*(volatile uint32_t *)(QSPI_BASE + 0x14))
#define QSPI_AR     (*(volatile uint32_t *)(QSPI_BASE + 0x18))
#define QSPI_DR     (*(volatile uint32_t *)(QSPI_BASE + 0x20))

static void qspi_cmd_read(uint8_t instr, uint8_t *out, int n, bool quad)
{
	QSPI_CR &= ~1u;                            /* 先关闭重新配置 */
	uint32_t dcr_wr = (10u << 16) | (2u << 8) | 0u;
	uint32_t cr_wr  = (63u << 24) | (1u << 0); /* 最大分频（最慢时钟）+ EN */

	QSPI_DCR = dcr_wr;
	QSPI_CR  = cr_wr;

	uint32_t cr_rd = QSPI_CR, dcr_rd = QSPI_DCR;
	printk("QSPI-RAW: WR CR=0x%08X -> RD 0x%08X %s\r\n",
	       (unsigned)cr_wr, (unsigned)cr_rd,
	       (cr_rd == cr_wr) ? "OK(写入生效)" : "<- 写入无效!");
	printk("QSPI-RAW: WR DCR=0x%08X -> RD 0x%08X %s\r\n",
	       (unsigned)dcr_wr, (unsigned)dcr_rd,
	       (dcr_rd == dcr_wr) ? "OK(写入生效)" : "<- 写入无效!");
	QSPI_FCR = 0x1Fu;                       /* 清 TEF/TCF/FTF/SMF/TOF */
	QSPI_AR = 0;
	QSPI_DLR = (uint32_t)(n - 1);
	QSPI_CCR = (uint32_t)instr | (1u << 8) | (1u << 26);  /* IMODE=1(单线) FMODE=1(间接读) */

	uint32_t sr_now = QSPI_SR;              /* 写 CCR 后立即读 */

	/* 等 TCF(bit1)=传输完成 或 TEF(bit0)=传输错误，而不是只等 FTF */
	uint32_t spins = 0;
	while (!(QSPI_SR & ((1u << 1) | (1u << 0))) && spins < 200000u) {
		spins++;
		if ((spins & 0x3FFFu) == 0u) { bspWtdgFeed(); }
	}
	uint32_t sr_wait = QSPI_SR;

	printk("QSPI-RAW: SR(立即)=0x%08X SR(等待后)=0x%08X spins=%u TEF=%u TCF=%u FTF=%u BUSY=%u\r\n",
	       (unsigned)sr_now, (unsigned)sr_wait, (unsigned)spins,
	       (unsigned)(sr_wait & 1u), (unsigned)((sr_wait >> 1) & 1u),
	       (unsigned)((sr_wait >> 2) & 1u), (unsigned)((sr_wait >> 5) & 1u));

	if (!(sr_wait & ((1u << 1) | (1u << 2)))) {
		out[0] = 0xEE;
		for (int i = 1; i < n; i++) { out[i] = 0; }
		return;
	}

	for (int i = 0; i < n; i++) {
		/* 有数据就读；FTF 未置也读一次，避免时序判断错误 */
		out[i] = (uint8_t)(QSPI_DR & 0xFF);
	}
	for (uint32_t w = 0; w < 200000u && (QSPI_SR & (1u << 5)); w++) {
		if ((w & 0x3FFFu) == 0u) { bspWtdgFeed(); }
	}
}

/* ---- qspibp：用软件模拟单线 SPI 读 JEDEC ID ----
 * 用途：硬件上 IO0/IO1 接反时，QUADSPI 硬件无法交换引脚功能，
 * 但用 GPIO 模拟 SPI 可以自由选择用哪根线收数据。
 *   PF8 = flash 的 IO1（MCU 发命令用，因为接反了）
 *   PF9 = flash 的 IO0（MCU 收数据用，因为接反了）
 *   PF10 = CLK, PG6 = CS
 */
static void qspibp_delay(void)
{
	for (volatile int i = 0; i < 40; i++) { }
}

static void cmdQspiBitBang(void)
{
	volatile uint32_t *rcc_ahb4 = (volatile uint32_t *)0x580244E0UL;
	volatile uint32_t *gpf = (volatile uint32_t *)0x58021400UL;
	volatile uint32_t *gpg = (volatile uint32_t *)0x58021800UL;
	uint8_t id[3] = { 0 };

	*rcc_ahb4 |= (1u << 5) | (1u << 6);

	/* 接线已修复为标准接法：MCU PF8 -> flash IO0(SI) = MOSI；MCU PF9 -> flash IO1(SO) = MISO
	 * 所以 PF8/PF10 输出（MOSI/CLK），PF9 输入（MISO） */
	gpf[0] = (gpf[0] & ~((3u<<16)|(3u<<18)|(3u<<20))) | ((1u<<16)|(0u<<18)|(1u<<20));
	gpf[2] |= (3u<<16)|(3u<<18)|(3u<<20);
	gpf[3] = (gpf[3] & ~((3u<<16)|(3u<<18)|(3u<<20))) | ((0u<<16)|(2u<<18)|(0u<<20)); /* PF9 上拉 */
	gpg[0] = (gpg[0] & ~(3u<<12)) | (1u<<12);   /* PG6 输出 */

	uint32_t *gpf_odr = &gpf[5];   /* GPIOF ODR */
	uint32_t *gpf_idr = &gpf[4];
	uint32_t *gpg_odr = &gpg[5];

	printk("QSPIBP: 模拟读 JEDEC ID（PF8=MOSI->flash IO0/SI, PF9=MISO<-flash IO1/SO, PF10=CLK, PG6=CS）\r\n");

	/* CS 低 */
	*gpg_odr &= ~(1u << 6);
	qspibp_delay();

	/* 发 0x9F（MSB first），在 PF8 上 */
	uint8_t cmd = 0x9F;
	for (int b = 7; b >= 0; b--) {
		if (cmd & (1u << b)) { *gpf_odr |= (1u << 8); } else { *gpf_odr &= ~(1u << 8); }
		qspibp_delay();
		*gpf_odr &= ~(1u << 10);     /* CLK 低 */
		qspibp_delay();
		*gpf_odr |= (1u << 10);      /* CLK 高（flash 在其上升沿采样）*/
		qspibp_delay();
	}
	*gpf_odr &= ~(1u << 10);
	qspibp_delay();

	/* 读 3 字节，从 PF9（= flash 的 IO0）采样 */
	for (int n = 0; n < 3; n++) {
		uint8_t v = 0;
		for (int b = 7; b >= 0; b--) {
			*gpf_odr |= (1u << 10);      /* 上升沿，flash 输出下一位 */
			qspibp_delay();
			if (*gpf_idr & (1u << 9)) { v |= (uint8_t)(1u << b); }
			*gpf_odr &= ~(1u << 10);
			qspibp_delay();
		}
		id[n] = v;
	}

	*gpg_odr |= (1u << 6);               /* CS 高 */
	printk("QSPIBP: JEDEC -> %02X %02X %02X\r\n", id[0], id[1], id[2]);
	printk("QSPIBP: 判读 9D/EF/C2 开头=器件正常（接线反了但能用软件读）\r\n");
}

/* ---- flashtest：在 storage 分区做 擦除→写入→回读比对 ---- */
static void cmdFlashTest(void)
{
	const struct device *dev = FIXED_PARTITION_DEVICE(storage_partition);
	off_t off = FIXED_PARTITION_OFFSET(storage_partition);
	size_t part_sz = FIXED_PARTITION_SIZE(storage_partition);
	uint8_t wbuf[256], rbuf[256];
	int i, rc, bad = 0;

	if (!device_is_ready(dev)) {
		uartTxStr("ERR flash not ready\r\n");
		return;
	}
	printk("FLASHTEST: part off=0x%llX size=0x%zX\r\n",
	       (unsigned long long)off, part_sz);

	/* 擦除 4KB（一个扇区）*/
	rc = flash_erase(dev, off, 4096);
	printk("FLASHTEST: erase rc=%d\r\n", rc);
	if (rc) { return; }

	/* 写 256 字节递变图样 */
	for (i = 0; i < (int)sizeof(wbuf); i++) {
		wbuf[i] = (uint8_t)(i ^ 0xA5);
	}
	rc = flash_write(dev, off, wbuf, sizeof(wbuf));
	printk("FLASHTEST: write rc=%d\r\n", rc);
	if (rc) { return; }

	/* 回读比对 */
	memset(rbuf, 0, sizeof(rbuf));
	rc = flash_read(dev, off, rbuf, sizeof(rbuf));
	printk("FLASHTEST: read rc=%d\r\n", rc);
	if (rc) { return; }

	for (i = 0; i < (int)sizeof(wbuf); i++) {
		if (wbuf[i] != rbuf[i]) { bad++; }
	}
	printk("FLASHTEST: 比对 %s (mismatch=%d)\r\n", bad ? "FAIL" : "PASS", bad);
	if (bad) {
		printk("FLASHTEST: 期望[0..7]=%02X %02X %02X %02X %02X %02X %02X %02X\r\n",
		       wbuf[0], wbuf[1], wbuf[2], wbuf[3], wbuf[4], wbuf[5], wbuf[6], wbuf[7]);
		printk("FLASHTEST: 实际[0..7]=%02X %02X %02X %02X %02X %02X %02X %02X\r\n",
		       rbuf[0], rbuf[1], rbuf[2], rbuf[3], rbuf[4], rbuf[5], rbuf[6], rbuf[7]);
	}
}

static void cmdQspiProbe(void)
{
	uint8_t id1[3] = { 0 }, id2[3] = { 0 };
	volatile uint32_t *rcc_ahb3 = (volatile uint32_t *)0x580244D4UL;

	*rcc_ahb3 |= (1u << 14);               /* QSPI 时钟（RCC_AHB3ENR.QSPIEN = bit14）*/

	/* 手动把 QSPI 引脚配成复用功能，绕开 Zephyr pinctrl：
	 *   PF6/PF7/PF8/PF9/PF10 = AF9 (QUADSPI)
	 *   PG6 (NCS)            = AF10 (QUADSPI)
	 * 若 pinctrl 没被应用，这一步能让 CS/CLK 真正输出波形 */
	{
		volatile uint32_t *rcc_ahb4 = (volatile uint32_t *)0x580244E0UL;
		volatile uint32_t *gpf = (volatile uint32_t *)0x58021400UL;
		volatile uint32_t *gpg = (volatile uint32_t *)0x58021800UL;

		*rcc_ahb4 |= (1u << 5) | (1u << 6);        /* GPIOF / GPIOG 时钟 */

		/* PF6..PF10：MODER=AF(2)，OSPEEDR=very high(3) */
		uint32_t mask = (3u << 12) | (3u << 14) | (3u << 16) | (3u << 18) | (3u << 20);
		gpf[0] = (gpf[0] & ~mask) | ((2u << 12) | (2u << 14) | (2u << 16) | (2u << 18) | (2u << 20));
		gpf[2] |= mask;
		/* AFR：PF6/PF7 在 AFR[0] 的高字节，PF8/9/10 在 AFR[1] */
		gpf[8] = (gpf[8] & ~((0xFu << 24) | (0xFu << 28))) | ((9u << 24) | (9u << 28));
		gpf[9] = (gpf[9] & ~((0xFu << 0) | (0xFu << 4) | (0xFu << 8)))
			 | ((9u << 0) | (9u << 4) | (9u << 8));

		/* PG6：MODER=AF(2)，AF10 */
		gpg[0] = (gpg[0] & ~(3u << 12)) | (2u << 12);
		gpg[2] |= (3u << 12);
		gpg[8] = (gpg[8] & ~(0xFu << 24)) | (10u << 24);

		printk("QSPI-RAW: 引脚已手动配置 PF6-10=AF9, PG6=AF10\r\n");
	}

	/* 检查 QUADSPI 的外设时钟源与复位状态 */
	{
		volatile uint32_t *d1ccipr  = (volatile uint32_t *)0x58024454UL;
		volatile uint32_t *ahb3rstr = (volatile uint32_t *)0x5802447CUL;
		volatile uint32_t *ahb3enr  = (volatile uint32_t *)0x580244D4UL;

		printk("QSPI-RAW: D1CCIPR=0x%08X (QSPISEL=%u) AHB3RSTR=0x%08X (QSPIRST=%u) AHB3ENR=0x%08X (QSPIEN=%u)\r\n",
		       (unsigned)*d1ccipr, (unsigned)((*d1ccipr >> 4) & 3u),
		       (unsigned)*ahb3rstr, (unsigned)((*ahb3rstr >> 14) & 1u),
		       (unsigned)*ahb3enr, (unsigned)((*ahb3enr >> 14) & 1u));
	}

	printk("QSPI-RAW: CR=0x%08X DCR=0x%08X SR=0x%08X\r\n",
	       (unsigned)QSPI_CR, (unsigned)QSPI_DCR, (unsigned)QSPI_SR);

	qspi_cmd_read(0x9F, id1, 3, false);
	printk("QSPI-RAW: 0x9F(JEDEC) -> %02X %02X %02X\r\n", id1[0], id1[1], id1[2]);

	qspi_cmd_read(0xAB, id2, 1, false);    /* 退出深度掉电 */
	k_msleep(5);
	qspi_cmd_read(0x9F, id2, 3, false);
	printk("QSPI-RAW: after 0xAB -> %02X %02X %02X\r\n", id2[0], id2[1], id2[2]);

	printk("QSPI-RAW: 判读 9D/EF/C2 开头=正常ID；00 00 00=器件无响应；FF FF FF=线悬空\r\n");
}

static void cmdFlashInfo(void)
{
	const struct device *dev = DEVICE_DT_GET(DT_NODELABEL(is25lp064));
	const struct flash_parameters *p;
	uint8_t buf[16];

	if (!device_is_ready(dev)) {
		uartTxStr("ERR QSPI flash not ready\r\n");
		return;
	}
	p = flash_get_parameters(dev);
	printk("FLASH: write_block=%u erase_value=0x%02X\r\n",
	       (unsigned)p->write_block_size, p->erase_value);

	int rc = flash_read(dev, 0, buf, sizeof(buf));
	printk("FLASH: read(0,16) rc=%d data=", rc);
	for (int i = 0; i < (int)sizeof(buf); i++) {
		printk("%02X ", buf[i]);
	}
	printk("\r\n");
}

static void cmdI2cRead(const char *args)
{
	char *save = NULL, *tok;
	char line[160];
	uint8_t buf[32];
	long bus, addr, reg = -1, len = 2;
	const struct device *dev;
	int rc, n = 0;

	if (args == NULL) {
		uartTxStr("ERR usage: i2cread <bus 1|3> <addr> [reg] [len]\r\n");
		return;
	}

	tok = strtok_r((char *)args, " \t", &save);
	if (tok == NULL) {
		uartTxStr("ERR usage: i2cread <bus 1|3> <addr> [reg] [len]\r\n");
		return;
	}
	bus = strtol(tok, NULL, 0);

	tok = strtok_r(NULL, " \t", &save);
	if (tok == NULL) {
		uartTxStr("ERR usage: i2cread <bus 1|3> <addr> [reg] [len]\r\n");
		return;
	}
	addr = strtol(tok, NULL, 0);

	tok = strtok_r(NULL, " \t", &save);
	if (tok != NULL) {
		reg = strtol(tok, NULL, 0);
		tok = strtok_r(NULL, " \t", &save);
		if (tok != NULL) {
			len = strtol(tok, NULL, 0);
		}
	}
	if (addr < 0x08 || addr > 0x77 || len < 1 || len > (long)sizeof(buf)) {
		uartTxStr("ERR addr 0x08..0x77, len 1..32\r\n");
		return;
	}

	dev = i2cBusByNum(bus);
	if (dev == NULL) {
		uartTxStr("ERR bus must be 1 or 3\r\n");
		return;
	}
	if (!device_is_ready(dev)) {
		uartTxStr("ERR bus not ready\r\n");
		return;
	}

	if (reg >= 0) {
		rc = i2c_burst_read(dev, (uint8_t)addr, (uint8_t)reg,
				    buf, (uint32_t)len);
	} else {
		rc = i2c_read(dev, buf, (uint32_t)len, (uint8_t)addr);
	}

	if (rc != 0) {
		snprintk(line, sizeof(line), "ERR read bus%ld 0x%02lX rc=%d\r\n",
			 bus, addr, rc);
		uartTxStr(line);
		return;
	}

	n = snprintk(line, sizeof(line), "bus%ld 0x%02lX", bus, addr);
	if (reg >= 0) {
		n += snprintk(line + n, sizeof(line) - n, "[0x%02lX]", reg);
	}
	n += snprintk(line + n, sizeof(line) - n, ":");
	for (long i = 0; i < len; i++) {
		n += snprintk(line + n, sizeof(line) - n, " %02X", buf[i]);
	}
	snprintk(line + n, sizeof(line) - n, "\r\n");
	uartTxStr(line);
}

/* ==================== Line parsing and dispatch ==================== */

/* ==================== DFU (serial upgrade -> slot1 + MCUboot) ==========
 * Protocol (line based, hex, block ACK + offset check):
 *   dfu                enter upgrade mode (erase slot1)
 *   size <hex>         total firmware size in bytes
 *   data <off> <hex..> data block: off = offset of this block (hex),
 *                      hex = block payload (<= 512 B per line)
 *   The host waits for "ACK <next_off>" per block and retries on ERR/timeout.
 *   When done: read-back verify -> boot_request_upgrade() -> reset.
 *
 * Note: the layout comment below describes an older SWAP_USING_OFFSET scheme;
 * The build uses MCUboot OVERWRITE_ONLY: the image is written from the start of
 * slot1 (0x0) and MCUboot copies it over slot0. DFU_SECONDARY_IMG_OFFSET = 0.
 */
#define DFU_BLOCK_MAX            512   /* bytes per data line */
#define DFU_HEX_CHARS            (DFU_BLOCK_MAX * 2)
/* OVERWRITE_ONLY: MCUboot reads the image header at the start of slot1 (0x0)
 * and copies it over slot0, so the host writes from offset 0. */
#define DFU_SECONDARY_IMG_OFFSET 0x0U

/* `dfu` erases the whole staging slot before uploading. These are the two values
 * the bootloader and the DFU host tool both assume. A build whose devicetree or
 * flash map disagrees with them must never be able to erase a different region -
 * in the worst case the bootloader at 0x08000000, which bricks the board and
 * makes it unreachable over serial. So the slot is pinned both at build time and
 * at run time, independently of what the flash map resolves to. */
#define DFU_SLOT1_OFFSET  0x100000U   /* slot1 @ 0x08100000 */
#define DFU_SLOT1_SIZE    0x80000U    /* 512 KB */

BUILD_ASSERT(DT_REG_ADDR(DT_NODELABEL(slot1_partition)) == DFU_SLOT1_OFFSET,
	     "slot1_partition is not at 0x100000 in this devicetree");
BUILD_ASSERT(DT_REG_SIZE(DT_NODELABEL(slot1_partition)) == DFU_SLOT1_SIZE,
	     "slot1_partition is not 512 KB in this devicetree");
BUILD_ASSERT(DT_REG_ADDR(DT_NODELABEL(slot1_partition)) >=
	     DT_REG_SIZE(DT_NODELABEL(boot_partition)),
	     "slot1_partition overlaps the MCUboot boot partition");

static struct {
	bool     active;
	uint32_t total;
	uint32_t received;
	struct flash_area const *fa;
	uint8_t  block[DFU_BLOCK_MAX];
} dfu;

static uint8_t hexVal(char ch)
{
	if (ch >= '0' && ch <= '9') return (uint8_t)(ch - '0');
	if (ch >= 'a' && ch <= 'f') return (uint8_t)(ch - 'a' + 10);
	if (ch >= 'A' && ch <= 'F') return (uint8_t)(ch - 'A' + 10);
	return 0xFF;
}

/* Parse a hex string into buf; return the byte count, -1 on bad input */
static int hexParse(const char *s, uint8_t *buf, int max)
{
	int n = 0;
	while (*s != '\0' && n < max) {
		uint8_t hi = hexVal(*s++);
		uint8_t lo = hexVal(*s++);
		if (hi == 0xFF || lo == 0xFF) {
			return -1;
		}
		buf[n++] = (uint8_t)((hi << 4) | lo);
	}
	return n;
}

static void dfuReset(void)
{
	dfu.active = false;
	dfu.total = 0;
	dfu.received = 0;
	dfu.fa = NULL;
	/* 升级结束/中止：恢复 CANopen 收发与分发 */
	canopenResume();
}

bool uartCmdDfuActive(void)
{
	return dfu.active;
}

/* Erase slot1 in chunks, feeding both watchdogs in between.
 *
 * A single flash_area_erase() of the whole 512 KB slot can outlive the feeders
 * (internal WWDG ~250 ms fed every 50 ms, external MAX6703A 1.6 s fed every
 * 500 ms) if those threads cannot get scheduled while the erase runs. An
 * interrupted erase is the dangerous case: the sector ends up blank while the
 * image was never written, which is how a board loses its firmware.
 * One H7 flash sector per chunk keeps each erase far below both timeouts. */
#define DFU_ERASE_CHUNK (128U * 1024U)

static void dfuFeedWatchdogs(void)
{
	bspWtdgFeed();     /* internal WWDG */
	max6703aFeed();    /* external MAX6703A (WDI) */
}

static int dfuEraseSlot1(void)
{
	for (uint32_t off = 0; off < dfu.fa->fa_size; off += DFU_ERASE_CHUNK) {
		const uint32_t len = MIN(DFU_ERASE_CHUNK, dfu.fa->fa_size - off);
		const int rc = flash_area_erase(dfu.fa, (off_t)off, len);

		if (rc != 0) {
			return rc;
		}
		dfuFeedWatchdogs();
	}
	return 0;
}

static void cmdDfuEnter(void)
{
	char buf[96];
	int rc;

	dfuReset();
	/* 升级期间挂起 CANopen：总线上没有主站时会反复重发/进入 bus-off，
	 * 且 1 ms 定时器持续唤醒分发线程，会干扰 DFU 的串口时序。*/
	canopenSuspend();
	rc = flash_area_open(FIXED_PARTITION_ID(slot1_partition), &dfu.fa);
	if (rc != 0) {
		uartTxStr("ERR dfu: open slot1 fail\r\n");
		return;
	}
	/* Hard boundary, deliberately independent of the devicetree: `dfu` runs on the
	 * board, so no build configuration may be able to make it erase the region
	 * that holds the bootloader or the running image. */
	if (dfu.fa->fa_off != (off_t)DFU_SLOT1_OFFSET ||
	    dfu.fa->fa_size != (size_t)DFU_SLOT1_SIZE) {
		snprintk(buf, sizeof(buf),
			 "ERR dfu: slot1 map 0x%lX/%luK != expected 0x%lX/%luK, erase refused\r\n",
			 (unsigned long)dfu.fa->fa_off,
			 (unsigned long)(dfu.fa->fa_size / 1024U),
			 (unsigned long)DFU_SLOT1_OFFSET,
			 (unsigned long)(DFU_SLOT1_SIZE / 1024U));
		uartTxStr(buf);
		flash_area_close(dfu.fa);
		dfuReset();
		return;
	}
	rc = dfuEraseSlot1();
	if (rc != 0) {
		uartTxStr("ERR dfu: erase slot1 fail\r\n");
		flash_area_close(dfu.fa);
		dfuReset();
		return;
	}
	dfu.active = true;
	/* Report the area actually erased so a wrong layout is visible in the host log */
	snprintk(buf, sizeof(buf),
		 "DFU ok, slot1 @0x%lX size %luK erased, send: size <hex>\r\n",
		 (unsigned long)dfu.fa->fa_off,
		 (unsigned long)(dfu.fa->fa_size / 1024U));
	uartTxStr(buf);
}

static void dfuSetSize(const char *args)
{
	char *end = NULL;
	unsigned long sz;

	if (args == NULL) { goto err; }
	sz = strtoul(args, &end, 16);
	if (end == args || sz == 0 || sz > dfu.fa->fa_size) { goto err; }
	dfu.total = (uint32_t)sz;
	uartTxStr("OK, send: data <hex>\r\n");
	return;
err:
	uartTxStr("ERR usage: size <hexlen>\r\n");
}

static void dfuData(const char *args)
{
	char *save = NULL;
	char *end = NULL;
	char *offtok;
	unsigned long off;
	int n;
	char buf[48];

	if (args == NULL) { goto err; }
	offtok = strtok_r((char *)args, " \t", &save);
	if (offtok == NULL) { goto err; }
	off = strtoul(offtok, &end, 16);
	if (end == offtok || save == NULL) { goto err; }

	/* The block offset must match the received length (allows a retry) */
	if ((uint32_t)off != dfu.received) {
		/* stale/out-of-order block: keep state, ask for the current block */
		snprintk(buf, sizeof(buf), "ACK %X\r\n", (unsigned)dfu.received);
		uartTxStr(buf);
		return;
	}

	n = hexParse(save, dfu.block, DFU_BLOCK_MAX);
	if (n <= 0) { goto err; }

	/* The block length must match exactly (always DFU_BLOCK_MAX except the last).
	 * A short line would break the 512-byte alignment, so a bad length is
	 * rejected as a whole and the host retries. */
	uint32_t expected = dfu.total - dfu.received;
	if (expected > DFU_BLOCK_MAX) { expected = DFU_BLOCK_MAX; }
	if ((uint32_t)n != expected) {
		snprintk(buf, sizeof(buf), "ERR len %X need %X\r\n",
			 (unsigned)n, (unsigned)expected);
		uartTxStr(buf);
		return;
	}

	/* Flash offset = host offset + DFU_SECONDARY_IMG_OFFSET. */
	int rc = flash_area_write(dfu.fa, (off_t)(DFU_SECONDARY_IMG_OFFSET + dfu.received),
				  dfu.block, (uint32_t)n);
	if (rc != 0) {
		/* write failed: keep state, the host will resend this block */
		uartTxStr("ERR dfu write\r\n");
		return;
	}
	dfu.received += (uint32_t)n;
	dfuFeedWatchdogs();   /* a slow flash write must not trip a watchdog timer */

	if (dfu.received >= dfu.total) {
		/* done -> verify -> request upgrade -> reset */
		uint32_t magic;
		uint32_t dbg_off = DFU_SECONDARY_IMG_OFFSET;

		if (flash_area_read(dfu.fa, (off_t)dbg_off, &magic, sizeof(magic)) == 0) {
			snprintk(buf, sizeof(buf), "VERIFY slot1+0x%X = 0x%08X\r\n",
				 (unsigned)dbg_off, (unsigned)magic);
			uartTxStr(buf);
		}
		snprintk(buf, sizeof(buf), "DFU done %u/%u, rebooting...\r\n",
			 (unsigned)dfu.received, (unsigned)dfu.total);
		uartTxStr(buf);
		flash_area_close(dfu.fa);
		boot_request_upgrade(0);
		sys_reboot(0);
		return;
	}
	/* Per-block ACK carrying the next expected offset */
	snprintk(buf, sizeof(buf), "ACK %X\r\n", (unsigned)dfu.received);
	uartTxStr(buf);
	return;
err:
	uartTxStr("ERR dfu data\r\n");
}

/* true = handled (dfu-specific command) */
static bool dfuHandle(const char *cmd, const char *args)
{
	if (strcmp(cmd, "dfu") == 0) {
		cmdDfuEnter();
		return true;
	}
	if (!dfu.active) {
		return false;
	}
	if (strcmp(cmd, "size") == 0) {
		dfuSetSize(args);
	} else if (strcmp(cmd, "data") == 0) {
		dfuData(args);
	} else {
		uartTxStr("ERR dfu state\r\n");
	}
	return true;
}

/* 命令解析容错：去掉首尾空白（含制表符），命令名统一转小写后比较，
 * 避免终端多带空格/大写导致 "ERR unknown command"。*/
static void uartCmdNormalize(char *cmdline)
{
	char *p = cmdline;

	while (*p == ' ' || *p == '\t') {
		p++;
	}
	if (p != cmdline) {
		memmove(cmdline, p, strlen(p) + 1U);
	}

	for (char *q = cmdline; *q != '\0' && *q != ' ' && *q != '\t'; q++) {
		if (*q >= 'A' && *q <= 'Z') {
			*q = (char)(*q - 'A' + 'a');
		}
	}

	size_t n = strlen(cmdline);

	while (n > 0U && (cmdline[n - 1U] == ' ' || cmdline[n - 1U] == '\t' ||
			  cmdline[n - 1U] == '\r')) {
		cmdline[--n] = '\0';
	}
}

static void uartCmdExecute(char *cmdline)
{
	uartCmdNormalize(cmdline);

	char *save = NULL;
	char *cmd = strtok_r(cmdline, " \t", &save);
	char *args;

	if (cmd == NULL) {
		return;   /* empty line */
	}
	args = save;   /* remaining args (may be NULL) */

	/* DFU commands are handled first */
	if (dfuHandle(cmd, args)) {
		return;
	}

	if (strcmp(cmd, "help") == 0) {
		cmdHelp();
	} else if (strcmp(cmd, "?") == 0) {
		cmdHelp();
	} else if (strcmp(cmd, "info") == 0) {
		cmdInfo();
	} else if (strcmp(cmd, "dout") == 0) {
		cmdDout(args);
	} else if (strcmp(cmd, "doutall") == 0) {
		cmdDoutAll(args);
	} else if (strcmp(cmd, "dac") == 0) {
		cmdDac(args);
	} else if (strcmp(cmd, "dacwv") == 0) {
		cmdDacWave(args);
	} else if (strcmp(cmd, "pwm") == 0) {
		cmdPwm(args);
	} else if (strcmp(cmd, "pwmoff") == 0) {
		cmdPwmOff(args);
	} else if (strcmp(cmd, "getdout") == 0) {
		cmdGetDout();
	} else if (strcmp(cmd, "getdac") == 0) {
		cmdGetDac();
	} else if (strcmp(cmd, "getpwm") == 0) {
		cmdGetPwm();
	} else if (strcmp(cmd, "getdin") == 0) {
		cmdGetDin();
	} else if (strcmp(cmd, "temp") == 0) {
		cmdTemp();
	} else if (strcmp(cmd, "cur") == 0) {
		uartTxStr("--- 电流采样（pdc1..pdc7）---\r\n");
		bspAinPrintCurrents(true);
	} else if (strcmp(cmd, "netinfo") == 0) {
		cmdNetInfo();
	} else if (strcmp(cmd, "ethpin") == 0) {
		cmdEthPin(args);
	} else if (strcmp(cmd, "ethtoggle") == 0) {
		/* ethtoggle 0|1|2|off —— 让 MCU 的 ETH TX 引脚输出慢方波，
		 * 便于在 PHY 一侧（MCU 为 BGA 探不到）用万用表验证通断 */
		if (args == NULL || strstr(args, "off") != NULL) {
			bspEthTxToggle(0xFF);
		} else {
			bspEthTxToggle((uint8_t)(args[0] - '0'));
		}
	} else if (strcmp(cmd, "ethmmc") == 0) {
		/* 广播发包 + 对比 MAC 的 MMC 发送计数：判断 MAC 是否真的发出帧 */
		bspEthMmcTxTest();
		uartTxStr("OK MMC tx test done (see ETHMMC)\r\n");
	} else if (strcmp(cmd, "macloop") == 0) {
		bspEthMacLoopbackSelfTest();
	} else if (strcmp(cmd, "ethdata") == 0) {
		/* ethdata 1|0 —— 强行驱动发送总线，用对端链路判断 PHY 数据通路 */
		bspEthTxDriveData((args != NULL && args[0] == '1') ? 1u : 0u);
	} else if (strcmp(cmd, "phystrap") == 0) {
		/* 软复位 PHY 回 strap 默认、不写任何寄存器（reboot 恢复）*/
		bspEthPhyToStrapDefault();
	} else if (strcmp(cmd, "refclk") == 0) {
		/* refclk 1|0 —— 临时切换 REF_CLK 方向（诊断：量 REF_CLK 有无 100MHz 输出）*/
		bspEthRefClkOut((args != NULL && args[0] == '1') ? 1u : 0u);
	} else if (strcmp(cmd, "ethpromisc") == 0) {
		/* ethpromisc 0|1 —— 打开 MAC 的"接收全部"，用于判断 RX 通路是否正常 */
		bspEthSetPromisc(!(args != NULL && args[0] == '0'));
		bspEthMmcRxReport();
	} else if (strcmp(cmd, "ethrxpin") == 0) {
		/* ethrxpin [ms] —— 采样 PA7/PC4/PC5 电平，判断 MCU 是否看得到 PHY 的接收输出 */
		bspEthRxPinSample((args != NULL && args[0] >= '0' && args[0] <= '9')
				  ? (uint32_t)(atoi(args)) : 2000u);
	} else if (strcmp(cmd, "phynorm") == 0) {
		/* phynorm —— 清掉 CTRL2 里残留的 Disable-TX / Remote-Loopback，
		 * 诊断命令(ethloop/refclk/ethdata)之后 PHY 会既不收也不发，用这条恢复 */
		bspEthPhyNormalize();
	} else if (strcmp(cmd, "ethloopsample") == 0) {
		/* ethloopsample [ms] —— PHY 内部环回 + 采样 RX 引脚：
		 * 判断"PHY 的 RX->RMII 输出"是否工作，区分 PHY 故障与外部帧进不来 */
		bspEthLoopbackRxPinTestStart((args != NULL && args[0] >= '0' && args[0] <= '9')
					     ? (uint32_t)(atoi(args)) : 2000u);
	} else if (strcmp(cmd, "ethanalloop") == 0) {
		/* ethanalloop [ms] —— 远端(模拟)环回：验证 PHY 的 MDI 接收+发送通路 */
		bspEthAnalogLoopbackTest((args != NULL && args[0] >= '0' && args[0] <= '9')
					 ? (uint32_t)(atoi(args)) : 5000u);
	} else if (strcmp(cmd, "phydump") == 0) {
		bspEthPhyDumpAll();
	} else if (strcmp(cmd, "eth10m") == 0) {
		bspEthForce10M();
		uartTxStr("OK force 10BASE-T (eth100m or reboot to restore)\r\n");
	} else if (strcmp(cmd, "eth100m") == 0) {
		bspEthForce100M();
		uartTxStr("OK restore 10/100 autoneg\r\n");
	} else if (strcmp(cmd, "ethloop") == 0) {
		/* 立刻跑一次 PHY 内部环回自测：验证 MCU<->PHY 的 RMII 连线 */
		bspEthPhyLoopbackTestStart();
		uartTxStr("OK PHY loopback self-test started (see ETH-LOOP-RESULT)\r\n");
	} else if (strcmp(cmd, "nettest") == 0) {
		/* 立刻发一个 UDP 给 Mac（触发 ARP 广播），便于与 Mac 侧 tcpdump 对齐 */
		(void)bspEthLinkTestOnce();
	} else if (strcmp(cmd, "can") == 0) {
		cmdCan(args);
	} else if (strcmp(cmd, "ain") == 0) {
		cmdAin(args);
	} else if (strcmp(cmd, "out") == 0) {
		/* 主动打印当前的继电器 / LED / 驱动位图与指示灯模式 */
		char           obuf[96];
		const uint64_t all = bspDoutGetBitmap();

		snprintk(obuf, sizeof(obuf),
			 "out: r=0x%016llX l=0x%016llX d=0x%016llX ind=%s\r\n",
			 (unsigned long long)(all & SM_RELAY_ALL),
			 (unsigned long long)(all & SM_LED_ALL),
			 (unsigned long long)(all & SM_DRV_ALL),
			 indicatorGetModeName());
		uartTxStr(obuf);
	} else if (strcmp(cmd, "i2cscan") == 0) {
		cmdI2cScan(args);
	} else if (strcmp(cmd, "flashtest") == 0) {
		cmdFlashTest();
	} else if (strcmp(cmd, "qspibp") == 0) {
		cmdQspiBitBang();
	} else if (strcmp(cmd, "qspiprobe") == 0) {
		cmdQspiProbe();
	} else if (strcmp(cmd, "flashinfo") == 0) {
		cmdFlashInfo();
	} else if (strcmp(cmd, "i2cwrite") == 0) {
		cmdI2cWrite(args);
	} else if (strcmp(cmd, "i2cfill") == 0) {
		cmdI2cFill(args);
	} else if (strcmp(cmd, "i2csum") == 0) {
		cmdI2cSum(args);
	} else if (strcmp(cmd, "i2cread") == 0) {
		cmdI2cRead(args);
	} else {
		uartTxStr("ERR unknown command (help for list)\r\n");
	}
}

/* Take one byte from the ring buffer; -1 if empty. */
static int uartRxGetByte(void)
{
	if (rx_tail == rx_head) {
		return -1;
	}
	uint8_t c = rx_buf[rx_tail];
	rx_tail = (uint16_t)((rx_tail + 1U) % RX_BUF_SIZE);
	return (int)c;
}

void uartCmdGetStats(uint32_t *bytes, uint32_t *lines)
{
	if (bytes != NULL) {
		*bytes = rx_bytes;
	}
	if (lines != NULL) {
		*lines = rx_lines;
	}
}

uint32_t uartCmdGetErrors(void)
{
	return rx_errs;
}

/* 防御性恢复：以太网中断等会延迟 USART 中断，115200 下每字节仅 ~87us，
 * 一旦过载(ORE)部分驱动会关掉 RX 中断 → 控制台从此"哑掉"。这里每 10ms
 * 读一次错误标志（读操作即清 ORE）并幂等重挂 RX 中断。*/
static void uartCmdRecover(void)
{
	int err = uart_err_check(UART_CMD_DEV);

	if (err != 0) {
		rx_errs++;
	}
	uart_irq_rx_enable(UART_CMD_DEV);
}

void uartCmdPoll(void)
{
	static uint32_t lastBytes, lastLines, lastErrs;
	static int64_t lastPrint;

	uartCmdInit();
	if (!uart_ready) {
		return;
	}

	uartCmdRecover();

	/* Assemble a line: \n or \r ends it (\r\n counts as one) */
	for (;;) {
		int c = uartRxGetByte();
		if (c < 0) {
			break;
		}
		if (c == '\r' || c == '\n') {
			/* CR / LF / CRLF 都算一行结束：
			 * 有些终端回车只发 CR，只认 LF 会导致命令永不执行。*/
			if (line_len > 0) {
				rx_lines++;
				line[line_len] = '\0';
				uartCmdExecute(line);
			}
			line_len = 0;
			continue;
		}
		if (line_len < CMD_LINE_MAX - 1) {
			line[line_len++] = (char)c;
		}
		/* over-long line: swallow bytes until the end and drop it */
	}

	/* 串口输入诊断：计数有变化时打印（最多每秒一条），在 scheduler 线程上下文，
	 * 不依赖网络工作队列，因此能真实反映 RX 是否还在进数据。*/
	if ((rx_bytes != lastBytes || rx_lines != lastLines || rx_errs != lastErrs) &&
	    (k_uptime_get() - lastPrint) >= 1000) {
		lastBytes = rx_bytes;
		lastLines = rx_lines;
		lastErrs = rx_errs;
		lastPrint = k_uptime_get();
		printk("CMDRX: 收到 %u 字节, 执行 %u 行, 错误 %u\r\n",
		       (unsigned int)rx_bytes, (unsigned int)rx_lines, (unsigned int)rx_errs);
	}
}
