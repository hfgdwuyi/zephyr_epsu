/*!
 * @file tps25762.c
 * @brief TPS25762-Q1 (TI USB Type-C PD controller) telemetry driver
 *
 * 见 tps25762.h 顶部的硬件与手册依据说明。
 */
/*----------------------------------------------------------------------------*/

/* Standard library */
#include <errno.h>

/* Zephyr */
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>

/* Application */
#include "tps25762.h"

/* TPS25762 挂在 I2C3（SCL = PH7 / SDA = PH8） */
#define TPS25762_BUS_NODE  DT_NODELABEL(i2c3)

/* 寄存器地址（ZHDA100A） */
#define TPS_REG_CUSTOM_ID    0x06u
#define TPS_REG_STATUS       0x1Au
#define TPS_REG_DEVICE_INFO  0x2Fu

/* STATUS 寄存器长度：遥测块在字节 6..12，故需读到第 12 字节 */
#define TPS_STATUS_LEN       13u

/* 可能的 I2C 目标地址：端口 A 在前（本板只有一个 Type-C 口，优先 A） */
static const uint8_t tps_candidates[] = { 0x22u, 0x23u, 0x26u, 0x27u };

static const struct device *const tps_bus = DEVICE_DT_GET(TPS25762_BUS_NODE);

static uint8_t  tps_addr;
static bool     tps_ready;
static uint32_t tps_errors;

static bool tpsProbe(uint8_t addr)
{
	/* 零长度写 = 只发地址，看器件是否 ACK */
	return i2c_write(tps_bus, NULL, 0, addr) == 0;
}

int tps25762Init(void)
{
	uint8_t info[8] = { 0 };
	int rc;

	tps_ready = false;
	tps_addr  = 0;

	if (!device_is_ready(tps_bus)) {
		printk("TPS25762: I2C3 未就绪\n");
		return -ENODEV;
	}

	for (size_t i = 0; i < ARRAY_SIZE(tps_candidates); i++) {
		if (tpsProbe(tps_candidates[i])) {
			tps_addr  = tps_candidates[i];
			tps_ready = true;
			break;
		}
	}

	if (!tps_ready) {
		printk("TPS25762: 无应答（I2C3 上 0x22/0x23/0x26/0x27 均无 ACK）\n");
		return -ENODEV;
	}

	rc = tps25762ReadReg(TPS_REG_DEVICE_INFO, info, sizeof(info));
	if (rc) {
		printk("TPS25762: 找到 @0x%02X（DEVICE_INFO 读取失败 %d）\n", tps_addr, rc);
		return 0;
	}

	printk("TPS25762: 找到 @0x%02X  DEVICE_INFO=%02X %02X %02X %02X %02X %02X %02X %02X\n",
	       tps_addr,
	       info[0], info[1], info[2], info[3], info[4], info[5], info[6], info[7]);

	(void)tps25762ReadReg(TPS_REG_CUSTOM_ID, info, 4);
	printk("TPS25762: CUSTOM_ID=%02X %02X %02X %02X\n", info[0], info[1], info[2], info[3]);

	return 0;
}

bool tps25762Ready(void)
{
	return tps_ready;
}

uint8_t tps25762Addr(void)
{
	return tps_addr;
}

int tps25762ReadReg(uint8_t reg, uint8_t *buf, size_t len)
{
	int rc;

	if (!tps_ready) {
		return -ENODEV;
	}

	rc = i2c_burst_read(tps_bus, tps_addr, reg, buf, len);
	if (rc) {
		tps_errors++;
	}
	return rc;
}

int tps25762ReadStatus(struct tps25762_status *st)
{
	uint8_t b[TPS_STATUS_LEN];
	int rc;

	if (st == NULL) {
		return -EINVAL;
	}

	rc = tps25762ReadReg(TPS_REG_STATUS, b, sizeof(b));
	if (rc) {
		return rc;
	}

	/* 遥测块 = 字节 6..12（见手册表 3-1） */
	st->dcdc1_mv = (uint16_t)((((uint16_t)b[7] << 8) | b[6]) & 0x0FFFu) * 10u;
	st->dcdc1_ma = (uint16_t)b[8] * 25u;
	st->vin_mv   = (uint16_t)b[9] * 80u;
	st->vbus_mv  = (uint16_t)b[10] * 98u;
	st->vbus_ma  = (uint16_t)b[11] * 23u;
	st->vntc_mv  = (uint16_t)b[12] * 14u;

	return 0;
}

void tps25762Dump(void)
{
	struct tps25762_status st;
	uint8_t raw[TPS_STATUS_LEN];
	int rc;

	if (!tps_ready) {
		rc = tps25762Init();
		if (rc) {
			printk("TPS25762: 未找到（%d）\n", rc);
			return;
		}
	}

	printk("TPS25762: addr=0x%02X  i2c_err=%u\n", tps_addr, (unsigned int)tps_errors);

	rc = tps25762ReadReg(TPS_REG_STATUS, raw, sizeof(raw));
	if (rc) {
		printk("TPS25762: 读 STATUS(0x1A) 失败：%d\n", rc);
		return;
	}

	printk("TPS25762: STATUS raw[6..12] = %02X %02X %02X %02X %02X %02X %02X\n",
	       raw[6], raw[7], raw[8], raw[9], raw[10], raw[11], raw[12]);

	if (tps25762ReadStatus(&st) == 0) {
		printk("TPS25762: DCDC1=%u mV / %u mA\n", st.dcdc1_mv, st.dcdc1_ma);
		printk("TPS25762: VIN  =%u mV\n", st.vin_mv);
		printk("TPS25762: VBUS =%u mV / %u mA\n", st.vbus_mv, st.vbus_ma);
		printk("TPS25762: VNTC =%u mV\n", st.vntc_mv);
	}
}
