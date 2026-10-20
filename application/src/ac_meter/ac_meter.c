/*
 * ac_meter.c — AC mains voltage meter (zero-cross synced RMS) — application layer.
 *
 * 信号：
 *   - zero_en (PC14, TL3310 输出)  : 过零方波（每工频周期一个边沿，50 Hz），双边沿中断测周期/频率
 *   - adc_vin (AIN_ADC_VIN, PC2_C) : 交流采样，Vadc = 1.65 V + Vin × 0.004773
 *   - PA5     (DAC1_OUT2)          : 输出采样镜像，便于示波器观察（呼吸灯不再占用）
 *
 * 算法（与过零点严格同步的整周期窗口）：
 *   过零边沿     : 结算上一窗口，清空累加器
 *   每个采样点   : Σv、Σv²、n
 *   下一个边沿   : mean = Σv/n；var = Σv²/n − mean²（自动扣 1.65 V 偏置）
 *                  rms_ac = isqrt(var)；Vin_rms = rms_ac × 20953/100
 *   窗口长度 = 两次过零之间的实际采样点数 ⇒ 结果与采样速率无关。
 *
 * 采样线程：5 kHz（200 us 周期），50 Hz 时每周期约 100 点，PA5 波形较平滑。
 *
 * 有效性：超过 2 个最长周期（≈66 ms）无过零边沿 → 判"无交流"，Vin/f 归零。
 */
/*----------------------------------------------------------------------------*/

/* Standard library */
#include <stdbool.h>
#include <stdint.h>

/* Zephyr */
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/sys/printk.h>

/* BSP */
#include "bsp_ain.h"
#include "bsp_aout.h"

/* Application */
#include "ac_meter.h"

/* Verbose init log: 0 = off (default) */
#ifndef AC_METER_VERBOSE_LOG
#define AC_METER_VERBOSE_LOG 0
#endif

/* ==================== zero_en (TL3310) ==================== */

/* zero-en-gpios defined under the zephyr,user node in app.overlay. */
static const struct gpio_dt_spec zero_en_spec =
	GPIO_DT_SPEC_GET(DT_PATH(zephyr_user), zero_en_gpios);

/* ==================== 常量 ==================== */

/* 量程系数（按实测标定）。
 *
 * 理论：Vadc = 1.65 + Vin × 0.004773 ⇒ 系数应为 209.53（MN=20953/DIV=100）。
 * 实测：交流 220 V 时读数 157 V（PA5 峰峰约 2 V，与读数自洽），
 *       即实际硬件分压比只有理论值的 0.714 倍。
 *       标定：209.53 × 220 / 157 = 293.6
 * 若用外部万用表量到的市电不是 220 V，按比例再调此值即可：
 *       MUL_new = 29360 × 实测电压 / 220 */
#define AC_METER_VIN_SCALE_MUL 29360U
#define AC_METER_VIN_SCALE_DIV 100U

/* 12 bit ADC，VDDA = 3.3 V */
#define AC_METER_ADC_VREF_MV   3300U
#define AC_METER_ADC_MAX       4095U

/* 接受的工频周期范围（us）：13–33 ms ≈ 30–77 Hz */
#define AC_METER_PERIOD_MIN_US 13000U
#define AC_METER_PERIOD_MAX_US 33000U

/* 过零边沿最小间隔（us），TL3310 输出抖动保护 */
#define AC_METER_EDGE_MIN_US   2000U

/* 独立采样线程参数：5 kHz */
#define AC_SAMPLER_PERIOD_US   200U
#define AC_SAMPLER_PRIO        5
#define AC_SAMPLER_STACK_SZ    1536

/* 无过零判定阈值（采样点数）：2 × 最长周期(33 ms) / 200 us ≈ 330 */
#define AC_METER_NOEDGE_TICKS  (2U * AC_METER_PERIOD_MAX_US / AC_SAMPLER_PERIOD_US)

/* ==================== 状态 ==================== */

static volatile uint32_t s_last_edge_cycles;  /* 最近一次边沿时刻            */
static volatile uint32_t s_prev_edge_cycles;  /* 上一次边沿时刻（求整周期）  */
static volatile uint32_t s_last_period_us;    /* 实测工频周期（us）          */
static volatile uint32_t s_edge_count;        /* 累计边沿数                  */
static volatile uint32_t s_edge_seq;          /* 边沿序号（每个边沿 +1）      */
static volatile uint32_t s_period_seq;        /* 整周期序号（每 2 个边沿 +1） */
static volatile uint32_t s_edge_parity;       /* 边沿奇偶计数                 */

static struct gpio_callback zero_en_cb;

/* 过零同步窗口累加器（仅采样线程访问） */
static int32_t  s_win_sum;                    /* Σv  (mV)   */
static uint64_t s_win_sumsq;                  /* Σv² (mV²)  */
static uint32_t s_win_cnt;                    /* 采样点数   */
static uint32_t s_win_edges;                  /* 已结算到的边沿序号 */
static int16_t  s_win_min;                    /* 窗口内最小采样(mV) */
static int16_t  s_win_max;                    /* 窗口内最大采样(mV) */
static uint32_t s_dbg_rms_ac;                 /* 最近一次 rms_ac (mV) */
static int32_t  s_dbg_mean;                   /* 最近一次 mean (mV) */
static uint32_t s_dbg_n;                      /* 最近一次窗口采样点数 */
static int16_t  s_dbg_min;                    /* 最近一次窗口最小采样 */
static int16_t  s_dbg_max;                    /* 最近一次窗口最大采样 */

/* 发布结果 */
static volatile uint32_t s_vin_rms_mv;
static volatile int16_t  s_freq_dhz;          /* ×10，500 = 50.0 Hz */
static volatile bool     s_ac_present;

/* 采样线程 */
static struct k_thread s_ac_thread;
K_THREAD_STACK_DEFINE(s_ac_stack, AC_SAMPLER_STACK_SZ);

/* ==================== 工具 ==================== */

static uint32_t isqrt32(uint64_t n)
{
	uint32_t x = 0U;
	uint32_t bit = 1UL << 30;   /* highest power of 4 <= UINT32_MAX */

	while (bit > n) {
		bit >>= 2;
	}
	while (bit != 0U) {
		if (n >= ((uint64_t)x + bit)) {
			n -= (uint64_t)x + bit;
			x = (x >> 1) + bit;
		} else {
			x >>= 1;
		}
		bit >>= 2;
	}
	return x;
}

/* ==================== 过零中断 ==================== */

static void zeroEnCallback(const struct device *port, struct gpio_callback *cb,
			   gpio_port_pins_t pins)
{
	uint32_t now  = k_cycle_get_32();
	uint32_t last = s_last_edge_cycles;
	uint32_t gap_us;

	ARG_UNUSED(port); ARG_UNUSED(cb); ARG_UNUSED(pins);

	if (last == 0U) {
		s_last_edge_cycles = now;
		s_edge_count++;
		s_edge_seq++;
		return;
	}

	gap_us = (uint32_t)k_cyc_to_us_floor32(now - last);
	if (gap_us < AC_METER_EDGE_MIN_US) {
		return;   /* 抖动，忽略 */
	}

	/* 双边沿中断：本板每工频周期只有一个边沿（50 Hz），边沿间隔 = 整周期（20 ms） */
	{
		uint32_t period_us = (uint32_t)k_cyc_to_us_floor32(now - s_prev_edge_cycles);

		if (period_us > 0U) {
			s_last_period_us = period_us;
		}
	}

	s_prev_edge_cycles = last;
	s_last_edge_cycles = now;
	s_edge_count++;
	s_edge_seq++;

	/* TL3310 输出为 2× 工频（相邻边沿间隔 = 半个工频周期）。
	 * 每 2 个边沿构成一个完整工频周期，作为 RMS 窗口的同步点。*/
	if (++s_edge_parity >= 2U) {
		s_edge_parity = 0U;
		s_period_seq++;
	}
}

/* ==================== 计算与采样 ==================== */

/* 结算一个完整周期：mean/variance/isqrt → Vin_rms */
static void windowFinalize(void)
{
	const uint32_t n = s_win_cnt;

	if (n < 4U) {
		return;   /* 点数太少，丢弃 */
	}

	const int64_t mean = (int64_t)s_win_sum / (int64_t)n;
	const int64_t var  = (int64_t)(s_win_sumsq / n) - (mean * mean);

	const uint32_t rms_ac = (var > 0) ? isqrt32((uint64_t)var) : 0U;

	s_dbg_rms_ac = rms_ac;
	s_dbg_mean   = (int32_t)mean;
	s_dbg_n      = n;
	s_dbg_min    = s_win_min;
	s_dbg_max    = s_win_max;
	s_vin_rms_mv = (rms_ac * AC_METER_VIN_SCALE_MUL) / AC_METER_VIN_SCALE_DIV;
}

/* 采样线程（5 kHz）：采样 → PA5 镜像 → 累加；过零边沿结算上一周期 */
static void acSamplerThreadFn(void *p1, void *p2, void *p3)
{
	uint32_t print_cnt   = 0;
	uint32_t no_edge_cnt = 0;

	ARG_UNUSED(p1); ARG_UNUSED(p2); ARG_UNUSED(p3);

	while (1) {
		const uint32_t raw  = bspAinReadRaw(AIN_ADC_VIN);
		const int16_t  v_mv = (int16_t)((raw * AC_METER_ADC_VREF_MV) / AC_METER_ADC_MAX);

		/* PA5 镜像输出（示波器观察采样波形）*/
		bspAoutWrite(AOUT_PWR_ON_OFF, v_mv);

		const uint32_t seq = s_period_seq;

		if (seq != s_win_edges) {
			/* 新过零边沿：结算上一周期，开启新窗口 */
			if (s_win_edges != 0U) {
				windowFinalize();
				s_ac_present = (s_vin_rms_mv > 0U);
			}
			s_win_edges = seq;
			s_win_sum   = 0;
			s_win_sumsq = 0;
			s_win_cnt   = 0;
			s_win_min   = 0x7FFF;
			s_win_max   = -0x7FFF;
			no_edge_cnt = 0;
		} else if (++no_edge_cnt > AC_METER_NOEDGE_TICKS) {
			/* 长时间无过零 → 无交流 */
			s_ac_present = false;
			s_vin_rms_mv = 0U;
			s_freq_dhz   = 0;
			no_edge_cnt  = 0;
		}

		s_win_sum   += v_mv;
		s_win_sumsq += (uint64_t)((int32_t)v_mv * (int32_t)v_mv);
		s_win_cnt++;
		if (v_mv < s_win_min) { s_win_min = v_mv; }
		if (v_mv > s_win_max) { s_win_max = v_mv; }

		/* 频率（仅当周期在合理范围内）*/
		{
			const uint32_t p = s_last_period_us;

			if (p >= AC_METER_PERIOD_MIN_US && p <= AC_METER_PERIOD_MAX_US) {
				s_freq_dhz = (int16_t)(10000000U / p);
			}
		}

		/* 约每秒打印一次计算结果 */
		if (++print_cnt >= (1000000U / AC_SAMPLER_PERIOD_US)) {
			print_cnt = 0;
			printk("AC: Vin=%u.%u Vrms  f=%u.%u Hz  edges=%u\r\n",
			       (unsigned)(s_vin_rms_mv / 1000U),
			       (unsigned)((s_vin_rms_mv % 1000U) / 100U),
			       (unsigned)(s_freq_dhz / 10), (unsigned)(s_freq_dhz % 10),
			       (unsigned)s_edge_count);
			printk("ACDBG: rms_ac=%u mV  mean=%d mV  n_fin=%u  min=%d  max=%d  p-p=%d\r\n",
			       (unsigned)s_dbg_rms_ac, (int)s_dbg_mean, (unsigned)s_dbg_n,
			       (int)s_dbg_min, (int)s_dbg_max,
			       (int)(s_dbg_max - s_dbg_min));
		}

		k_usleep(AC_SAMPLER_PERIOD_US);
	}
}

/* 保留接口：调度器仍会调用，实际采样由 acSamplerThreadFn 完成 */
void acMeterUpdate(void)
{
}

/* ==================== 初始化 ==================== */

void acMeterInit(void)
{
	s_last_edge_cycles = 0;
	s_prev_edge_cycles = 0;
	s_last_period_us   = 0;
	s_edge_count       = 0;
	s_edge_seq         = 0;
	s_period_seq       = 0;
	s_edge_parity      = 0;
	s_vin_rms_mv       = 0;
	s_freq_dhz         = 0;
	s_ac_present       = false;
	s_win_sum          = 0;
	s_win_sumsq        = 0;
	s_win_cnt          = 0;
	s_win_edges        = 0;
	s_win_min          = 0x7FFF;
	s_win_max          = 0;
	s_dbg_rms_ac       = 0;
	s_dbg_mean         = 0;
	s_dbg_n            = 0;
	s_dbg_min          = 0;
	s_dbg_max          = 0;

	/* zero_en GPIO：输入 + 双边沿中断 */
	if (!device_is_ready(zero_en_spec.port)) {
		printk("AC_METER: zero_en GPIO not ready\n");
		return;
	}
	gpio_pin_configure_dt(&zero_en_spec, GPIO_INPUT);
	gpio_init_callback(&zero_en_cb, zeroEnCallback, BIT(zero_en_spec.pin));
	gpio_add_callback(zero_en_spec.port, &zero_en_cb);
	gpio_pin_interrupt_configure_dt(&zero_en_spec, GPIO_INT_EDGE_BOTH);

	/* 启动独立采样线程（5 kHz）：过零同步整周期 RMS + PA5 镜像 */
	k_thread_create(&s_ac_thread, s_ac_stack, K_THREAD_STACK_SIZEOF(s_ac_stack),
			acSamplerThreadFn, NULL, NULL, NULL,
			AC_SAMPLER_PRIO, 0, K_NO_WAIT);

#if AC_METER_VERBOSE_LOG
	printk("AC_METER: zero_en on %s pin %u, init done\n",
	       zero_en_spec.port->name, zero_en_spec.pin);
#endif
}

/* ==================== 查询接口 ==================== */

uint32_t acMeterGetVinRmsMv(void)
{
	return s_vin_rms_mv;
}

int16_t acMeterGetVinFreq(void)
{
	return s_freq_dhz;
}

uint32_t acMeterGetEdgeCount(void)
{
	return s_edge_count;
}

bool acMeterAcPresent(void)
{
	return s_ac_present;
}
