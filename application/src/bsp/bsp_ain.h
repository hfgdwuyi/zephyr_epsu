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

/* ==================== 电流采样通道（pdc1..pdc7）====================
 * 每路独立的采样系数（V = Iout × 系数）：
 *   pdc1: 5.49 × 0.0183 = 0.100467 V/A
 *   pdc2: 11   × 0.0183 = 0.201300 V/A
 *   pdc3: 3.63 × 0.0183 = 0.066429 V/A
 *   pdc4: 5.49 × 0.0183 = 0.100467 V/A
 *   pdc5: 0.02 × 47     = 0.940000 V/A
 *   pdc6: 15   × 0.0279 = 0.418500 V/A
 *   pdc7: 47   × 0.0279 = 1.311300 V/A
 * 注：pdc0 / pdc0_alt 为 24V 电压采样，不在此列。*/

typedef struct {
	uint8_t     ch;        /* AIN 通道索引 */
	const char *name;      /* pdc1..pdc7 */
	uint32_t    uv_per_a;  /* 采样系数，单位 µV/A（= V/A × 1e6）*/
} bspAinCurCh_t;

#define BSP_AIN_CUR_COUNT  7
extern const bspAinCurCh_t bspAinCurCh[BSP_AIN_CUR_COUNT];

/* 读某路电流：raw = 原始 ADC，ma = 换算电流（mA）*/
void bspAinReadCurrentCh(uint8_t ch, uint32_t *raw, uint32_t *ma);

/* 打印全部电流通道：raw + 换算电流（含原始 ADC 值）*/
void bspAinPrintCurrents(bool with_raw);

void bspAinPrintAll(bool with_raw);

#endif /* BSP_AIN_H */
