/*!
 * @file tps25762.h
 * @brief TPS25762-Q1 (TI USB Type-C PD controller) telemetry driver
 *
 * 硬件：I2C3，SCL = PH7，SDA = PH8（板级 DTS 已使能，400 kHz）
 * 寄存器与换算依据：TI《TPS257xx-Q1 系统遥测》ZHDA100A
 *   - I2C 目标地址：端口 A = 0x22/0x23，端口 B = 0x26/0x27（由 TVSP 引导电阻决定）
 *   - 读协议：标准“寄存器地址 + 读 N 字节”（允许在 N 字节前提前结束）
 *   - STATUS（0x1A）：遥测块位于字节 6..12
 *       byte 6-7  DCDC1 电压  10 mV/LSB（低 12 位有效）
 *       byte 8    DCDC1 电流  25 mA/LSB
 *       byte 9    VIN  电压   80 mV/LSB
 *       byte 10   VBUS 电压   98 mV/LSB
 *       byte 11   VBUS 电流   23 mA/LSB
 *       byte 12   VNTC 电压   14 mV/LSB
 */
#ifndef TPS25762_H_
#define TPS25762_H_

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>

/* 遥测换算后的工程值（单位：mV / mA） */
struct tps25762_status {
	uint16_t dcdc1_mv;  /* DCDC1 输出电压（10 mV/LSB，低 12 位有效） */
	uint16_t dcdc1_ma;  /* DCDC1 输出电流（25 mA/LSB） */
	uint16_t vin_mv;    /* VIN 电压（80 mV/LSB） */
	uint16_t vbus_mv;   /* VBUS 电压（98 mV/LSB） */
	uint16_t vbus_ma;   /* VBUS 电流（23 mA/LSB） */
	uint16_t vntc_mv;   /* VNTC 电压（14 mV/LSB） */
};

/**
 * @brief 探测器件（依次尝试 0x22/0x23/0x26/0x27）并读取一次器件信息
 * @return 0 成功；-ENODEV 无器件应答；其它为 I2C 错误码
 */
int tps25762Init(void);

/** @brief 是否已找到器件 */
bool tps25762Ready(void);

/** @brief 当前使用的 I2C 地址（0 表示未找到） */
uint8_t tps25762Addr(void);

/** @brief 读取 STATUS(0x1A) 并换算成工程值，成功返回 0 */
int tps25762ReadStatus(struct tps25762_status *st);

/** @brief 读取任意寄存器（原始字节） */
int tps25762ReadReg(uint8_t reg, uint8_t *buf, size_t len);

/** @brief 打印地址、STATUS 原始字节与换算值、DEVICE_INFO（控制台 tps 命令用） */
void tps25762Dump(void);

#endif /* TPS25762_H_ */
