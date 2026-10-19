/*
 * bsp_ain.h — Analog Input (Zephyr port) — cios-zhong
 */

#ifndef BSP_AIN_H
#define BSP_AIN_H

/* Standard library */
#include <stdbool.h>
#include <stdint.h>

/* Zephyr */
#include <zephyr/devicetree.h>

/* Channel count derives from the io-channels array in app.overlay. */
#define BSP_AIN_IO_CHANNELS_NODE DT_PATH(zephyr_user)
#define BSP_AIN_NUMBER           DT_PROP_LEN(BSP_AIN_IO_CHANNELS_NODE, io_channels)

/* AIN logical channels (matches app.overlay io-channels order) */

enum {
	AIN_ADC_12V,            /*  0: PH2   — 12V monitor, direct          */
	AIN_ADC_PDC7,           /*  1: PF11  — PSU output, 47k:4.7k divider */
	AIN_ADC_PDC6,           /*  2: PF12  — PSU output, 47k:4.7k divider */
	AIN_ADC_PDC5,           /*  3: PF13  — PSU output, 47k:4.7k divider */
	AIN_ADC_5V0,            /*  4: PF14  — 5V monitor, direct            */
	AIN_ADC_TEMP1,          /*  5: PA3   — NTC sensor 1 (no divider)    */
	AIN_ADC_TEMP2,          /*  6: PA4   — NTC sensor 2 (no divider)    */
	AIN_ADC_PDC0,           /*  7: PA6   — 24V rail, op-amp ×10         */
	AIN_ADC_PDC4,           /*  8: PA0_C — PSU output, 47k:4.7k divider */
	AIN_ADC_PDC2,           /*  9: PB0   — PSU output, 47k:4.7k divider */
	AIN_ADC_PDC3,           /* 10: PB1   — PSU output, 47k:4.7k divider */
	AIN_ADC_3V3,            /* 11: PC0   — 3.3V monitor, direct         */
	AIN_ADC_PDC1,           /* 12: PC2   — PSU output, 47k:4.7k divider */
	AIN_ADC_VIN,            /* 13: PC2_C — mains AC, direct ADC3_INP0   */
	AIN_ADC_PDC0_ALT,       /* 14: PC3_C — second 24V, op-amp ×10      */
};

/* ==================== API ==================== */

void     bspAinInit(void);
void     bspAinPoll(void);

/* Raw ADC value (12-bit, 0–4095) */
uint32_t bspAinGetRawValue(uint8_t channel);

/*
 * One-shot blocking read of a single AIN channel, bypassing the poll
 * snapshot. Returns the raw 12-bit count (0–4095), or 0 on failure.
 * Used by the ac_meter module to sample AIN_ADC_VIN at a high rate —
 * that channel is excluded from bspAinPoll() so this is its sole reader.
 */
uint32_t bspAinReadRaw(uint8_t channel);

const char *bspAinGetName(uint8_t channel);

/* ==================== PC2 电流采样 ====================
 * PC2 = ADC3_INP12（AIN_ADC_PDC1）
 * 硬件关系： V(采样电压) = I(电流) × 5.49(放大) × 0.0183Ω(分流)
 *            => I(A) = V / 0.100467
 * 参考电压 3.3 V、12 bit。输出均为整数：raw(0..4095) / mV / mA。*/
#define BSP_AIN_CUR_CH   AIN_ADC_PDC1
void bspAinReadCurrent(uint32_t *raw, uint32_t *mv, uint32_t *ma);

/* 打印全部 ADC 通道（原始 ADC + 换算后的物理量）。
 * PC2 通道打印电流(A)，温度通道打印 °C，市电通道打印 Vrms/Hz，其余打印电压(V)。*/
void bspAinPrintAll(bool with_raw);

#endif /* BSP_AIN_H */
