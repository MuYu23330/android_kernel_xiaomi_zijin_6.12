// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2015, The Linux Foundation. All rights reserved.
 */

#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/io.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <dt-bindings/phy/phy.h>

#include "dsi_phy.h"

#define S_DIV_ROUND_UP(n, d)	\
	(((n) >= 0) ? (((n) + (d) - 1) / (d)) : (((n) - (d) + 1) / (d)))

static inline s32 linear_inter(s32 tmax, s32 tmin, s32 percent,
				s32 min_result, bool even)
{
	s32 v;

	v = (tmax - tmin) * percent;
	v = S_DIV_ROUND_UP(v, 100) + tmin;
	if (even && (v & 0x1))
		return max_t(s32, min_result, v - 1);
	else
		return max_t(s32, min_result, v);
}

static void dsi_dphy_timing_calc_clk_zero(struct msm_dsi_dphy_timing *timing,
					s32 ui, s32 coeff, s32 pcnt)
{
	s32 tmax, tmin, clk_z;
	s32 temp;

	/* reset */
	temp = 300 * coeff - ((timing->clk_prepare >> 1) + 1) * 2 * ui;
	tmin = S_DIV_ROUND_UP(temp, ui) - 2;
	if (tmin > 255) {
		tmax = 511;
		clk_z = linear_inter(2 * tmin, tmin, pcnt, 0, true);
	} else {
		tmax = 255;
		clk_z = linear_inter(tmax, tmin, pcnt, 0, true);
	}

	/* adjust */
	temp = (timing->hs_rqst + timing->clk_prepare + clk_z) & 0x7;
	timing->clk_zero = clk_z + 8 - temp;
}

int msm_dsi_dphy_timing_calc(struct msm_dsi_dphy_timing *timing,
			     struct msm_dsi_phy_clk_request *clk_req)
{
	const unsigned long bit_rate = clk_req->bitclk_rate;
	const unsigned long esc_rate = clk_req->escclk_rate;
	s32 ui, lpx;
	s32 tmax, tmin;
	s32 pcnt0 = 10;
	s32 pcnt1 = (bit_rate > 1200000000) ? 15 : 10;
	s32 pcnt2 = 10;
	s32 pcnt3 = (bit_rate > 180000000) ? 10 : 40;
	s32 coeff = 1000; /* Precision, should avoid overflow */
	s32 temp;

	if (!bit_rate || !esc_rate)
		return -EINVAL;

	ui = mult_frac(NSEC_PER_MSEC, coeff, bit_rate / 1000);
	lpx = mult_frac(NSEC_PER_MSEC, coeff, esc_rate / 1000);

	tmax = S_DIV_ROUND_UP(95 * coeff, ui) - 2;
	tmin = S_DIV_ROUND_UP(38 * coeff, ui) - 2;
	timing->clk_prepare = linear_inter(tmax, tmin, pcnt0, 0, true);

	temp = lpx / ui;
	if (temp & 0x1)
		timing->hs_rqst = temp;
	else
		timing->hs_rqst = max_t(s32, 0, temp - 2);

	/* Calculate clk_zero after clk_prepare and hs_rqst */
	dsi_dphy_timing_calc_clk_zero(timing, ui, coeff, pcnt2);

	temp = 105 * coeff + 12 * ui - 20 * coeff;
	tmax = S_DIV_ROUND_UP(temp, ui) - 2;
	tmin = S_DIV_ROUND_UP(60 * coeff, ui) - 2;
	timing->clk_trail = linear_inter(tmax, tmin, pcnt3, 0, true);

	temp = 85 * coeff + 6 * ui;
	tmax = S_DIV_ROUND_UP(temp, ui) - 2;
	temp = 40 * coeff + 4 * ui;
	tmin = S_DIV_ROUND_UP(temp, ui) - 2;
	timing->hs_prepare = linear_inter(tmax, tmin, pcnt1, 0, true);

	tmax = 255;
	temp = ((timing->hs_prepare >> 1) + 1) * 2 * ui + 2 * ui;
	temp = 145 * coeff + 10 * ui - temp;
	tmin = S_DIV_ROUND_UP(temp, ui) - 2;
	timing->hs_zero = linear_inter(tmax, tmin, pcnt2, 24, true);

	temp = 105 * coeff + 12 * ui - 20 * coeff;
	tmax = S_DIV_ROUND_UP(temp, ui) - 2;
	temp = 60 * coeff + 4 * ui;
	tmin = DIV_ROUND_UP(temp, ui) - 2;
	timing->hs_trail = linear_inter(tmax, tmin, pcnt3, 0, true);

	tmax = 255;
	tmin = S_DIV_ROUND_UP(100 * coeff, ui) - 2;
	timing->hs_exit = linear_inter(tmax, tmin, pcnt2, 0, true);

	tmax = 63;
	temp = ((timing->hs_exit >> 1) + 1) * 2 * ui;
	temp = 60 * coeff + 52 * ui - 24 * ui - temp;
	tmin = S_DIV_ROUND_UP(temp, 8 * ui) - 1;
	timing->shared_timings.clk_post = linear_inter(tmax, tmin, pcnt2, 0,
						       false);
	tmax = 63;
	temp = ((timing->clk_prepare >> 1) + 1) * 2 * ui;
	temp += ((timing->clk_zero >> 1) + 1) * 2 * ui;
	temp += 8 * ui + lpx;
	tmin = S_DIV_ROUND_UP(temp, 8 * ui) - 1;
	if (tmin > tmax) {
		temp = linear_inter(2 * tmax, tmin, pcnt2, 0, false);
		timing->shared_timings.clk_pre = temp >> 1;
		timing->shared_timings.clk_pre_inc_by_2 = true;
	} else {
		timing->shared_timings.clk_pre =
				linear_inter(tmax, tmin, pcnt2, 0, false);
		timing->shared_timings.clk_pre_inc_by_2 = false;
	}

	timing->ta_go = 3;
	timing->ta_sure = 0;
	timing->ta_get = 4;

	DBG("PHY timings: %d, %d, %d, %d, %d, %d, %d, %d, %d, %d, %d",
		timing->shared_timings.clk_pre, timing->shared_timings.clk_post,
		timing->shared_timings.clk_pre_inc_by_2, timing->clk_zero,
		timing->clk_trail, timing->clk_prepare, timing->hs_exit,
		timing->hs_zero, timing->hs_prepare, timing->hs_trail,
		timing->hs_rqst);

	return 0;
}

int msm_dsi_dphy_timing_calc_v2(struct msm_dsi_dphy_timing *timing,
				struct msm_dsi_phy_clk_request *clk_req)
{
	const unsigned long bit_rate = clk_req->bitclk_rate;
	const unsigned long esc_rate = clk_req->escclk_rate;
	s32 ui, ui_x8;
	s32 tmax, tmin;
	s32 pcnt0 = 50;
	s32 pcnt1 = 50;
	s32 pcnt2 = 10;
	s32 pcnt3 = 30;
	s32 pcnt4 = 10;
	s32 pcnt5 = 2;
	s32 coeff = 1000; /* Precision, should avoid overflow */
	s32 hb_en, hb_en_ckln, pd_ckln, pd;
	s32 val, val_ckln;
	s32 temp;

	if (!bit_rate || !esc_rate)
		return -EINVAL;

	timing->hs_halfbyte_en = 0;
	hb_en = 0;
	timing->hs_halfbyte_en_ckln = 0;
	hb_en_ckln = 0;
	timing->hs_prep_dly_ckln = (bit_rate > 100000000) ? 0 : 3;
	pd_ckln = timing->hs_prep_dly_ckln;
	timing->hs_prep_dly = (bit_rate > 120000000) ? 0 : 1;
	pd = timing->hs_prep_dly;

	val = (hb_en << 2) + (pd << 1);
	val_ckln = (hb_en_ckln << 2) + (pd_ckln << 1);

	ui = mult_frac(NSEC_PER_MSEC, coeff, bit_rate / 1000);
	ui_x8 = ui << 3;

	temp = S_DIV_ROUND_UP(38 * coeff - val_ckln * ui, ui_x8);
	tmin = max_t(s32, temp, 0);
	temp = (95 * coeff - val_ckln * ui) / ui_x8;
	tmax = max_t(s32, temp, 0);
	timing->clk_prepare = linear_inter(tmax, tmin, pcnt0, 0, false);

	temp = 300 * coeff - ((timing->clk_prepare << 3) + val_ckln) * ui;
	tmin = S_DIV_ROUND_UP(temp - 11 * ui, ui_x8) - 3;
	tmax = (tmin > 255) ? 511 : 255;
	timing->clk_zero = linear_inter(tmax, tmin, pcnt5, 0, false);

	tmin = DIV_ROUND_UP(60 * coeff + 3 * ui, ui_x8);
	temp = 105 * coeff + 12 * ui - 20 * coeff;
	tmax = (temp + 3 * ui) / ui_x8;
	timing->clk_trail = linear_inter(tmax, tmin, pcnt3, 0, false);

	temp = S_DIV_ROUND_UP(40 * coeff + 4 * ui - val * ui, ui_x8);
	tmin = max_t(s32, temp, 0);
	temp = (85 * coeff + 6 * ui - val * ui) / ui_x8;
	tmax = max_t(s32, temp, 0);
	timing->hs_prepare = linear_inter(tmax, tmin, pcnt1, 0, false);

	temp = 145 * coeff + 10 * ui - ((timing->hs_prepare << 3) + val) * ui;
	tmin = S_DIV_ROUND_UP(temp - 11 * ui, ui_x8) - 3;
	tmax = 255;
	timing->hs_zero = linear_inter(tmax, tmin, pcnt4, 0, false);

	tmin = DIV_ROUND_UP(60 * coeff + 4 * ui + 3 * ui, ui_x8);
	temp = 105 * coeff + 12 * ui - 20 * coeff;
	tmax = (temp + 3 * ui) / ui_x8;
	timing->hs_trail = linear_inter(tmax, tmin, pcnt3, 0, false);

	temp = 50 * coeff + ((hb_en << 2) - 8) * ui;
	timing->hs_rqst = S_DIV_ROUND_UP(temp, ui_x8);

	tmin = DIV_ROUND_UP(100 * coeff, ui_x8) - 1;
	tmax = 255;
	timing->hs_exit = linear_inter(tmax, tmin, pcnt2, 0, false);

	temp = 50 * coeff + ((hb_en_ckln << 2) - 8) * ui;
	timing->hs_rqst_ckln = S_DIV_ROUND_UP(temp, ui_x8);

	temp = 60 * coeff + 52 * ui - 43 * ui;
	tmin = DIV_ROUND_UP(temp, ui_x8) - 1;
	tmax = 63;
	timing->shared_timings.clk_post =
				linear_inter(tmax, tmin, pcnt2, 0, false);

	temp = 8 * ui + ((timing->clk_prepare << 3) + val_ckln) * ui;
	temp += (((timing->clk_zero + 3) << 3) + 11 - (pd_ckln << 1)) * ui;
	temp += hb_en_ckln ? (((timing->hs_rqst_ckln << 3) + 4) * ui) :
				(((timing->hs_rqst_ckln << 3) + 8) * ui);
	tmin = S_DIV_ROUND_UP(temp, ui_x8) - 1;
	tmax = 63;
	if (tmin > tmax) {
		temp = linear_inter(tmax << 1, tmin, pcnt2, 0, false);
		timing->shared_timings.clk_pre = temp >> 1;
		timing->shared_timings.clk_pre_inc_by_2 = 1;
	} else {
		timing->shared_timings.clk_pre =
				linear_inter(tmax, tmin, pcnt2, 0, false);
		timing->shared_timings.clk_pre_inc_by_2 = 0;
	}

	timing->ta_go = 3;
	timing->ta_sure = 0;
	timing->ta_get = 4;

	DBG("%d, %d, %d, %d, %d, %d, %d, %d, %d, %d, %d, %d, %d, %d, %d, %d",
	    timing->shared_timings.clk_pre, timing->shared_timings.clk_post,
	    timing->shared_timings.clk_pre_inc_by_2, timing->clk_zero,
	    timing->clk_trail, timing->clk_prepare, timing->hs_exit,
	    timing->hs_zero, timing->hs_prepare, timing->hs_trail,
	    timing->hs_rqst, timing->hs_rqst_ckln, timing->hs_halfbyte_en,
	    timing->hs_halfbyte_en_ckln, timing->hs_prep_dly,
	    timing->hs_prep_dly_ckln);

	return 0;
}

int msm_dsi_dphy_timing_calc_v3(struct msm_dsi_dphy_timing *timing,
	struct msm_dsi_phy_clk_request *clk_req)
{
	const unsigned long bit_rate = clk_req->bitclk_rate;
	const unsigned long esc_rate = clk_req->escclk_rate;
	s32 ui, ui_x8;
	s32 tmax, tmin;
	s32 pcnt0 = 50;
	s32 pcnt1 = 50;
	s32 pcnt2 = 10;
	s32 pcnt3 = 30;
	s32 pcnt4 = 10;
	s32 pcnt5 = 2;
	s32 coeff = 1000; /* Precision, should avoid overflow */
	s32 hb_en, hb_en_ckln;
	s32 temp;

	if (!bit_rate || !esc_rate)
		return -EINVAL;

	timing->hs_halfbyte_en = 0;
	hb_en = 0;
	timing->hs_halfbyte_en_ckln = 0;
	hb_en_ckln = 0;

	ui = mult_frac(NSEC_PER_MSEC, coeff, bit_rate / 1000);
	ui_x8 = ui << 3;

	temp = S_DIV_ROUND_UP(38 * coeff, ui_x8);
	tmin = max_t(s32, temp, 0);
	temp = (95 * coeff) / ui_x8;
	tmax = max_t(s32, temp, 0);
	timing->clk_prepare = linear_inter(tmax, tmin, pcnt0, 0, false);

	temp = 300 * coeff - (timing->clk_prepare << 3) * ui;
	tmin = S_DIV_ROUND_UP(temp, ui_x8) - 1;
	tmax = (tmin > 255) ? 511 : 255;
	timing->clk_zero = linear_inter(tmax, tmin, pcnt5, 0, false);

	tmin = DIV_ROUND_UP(60 * coeff + 3 * ui, ui_x8);
	temp = 105 * coeff + 12 * ui - 20 * coeff;
	tmax = (temp + 3 * ui) / ui_x8;
	timing->clk_trail = linear_inter(tmax, tmin, pcnt3, 0, false);

	temp = S_DIV_ROUND_UP(40 * coeff + 4 * ui, ui_x8);
	tmin = max_t(s32, temp, 0);
	temp = (85 * coeff + 6 * ui) / ui_x8;
	tmax = max_t(s32, temp, 0);
	timing->hs_prepare = linear_inter(tmax, tmin, pcnt1, 0, false);

	temp = 145 * coeff + 10 * ui - (timing->hs_prepare << 3) * ui;
	tmin = S_DIV_ROUND_UP(temp, ui_x8) - 1;
	tmax = 255;
	timing->hs_zero = linear_inter(tmax, tmin, pcnt4, 0, false);

	tmin = DIV_ROUND_UP(60 * coeff + 4 * ui, ui_x8) - 1;
	temp = 105 * coeff + 12 * ui - 20 * coeff;
	tmax = (temp / ui_x8) - 1;
	timing->hs_trail = linear_inter(tmax, tmin, pcnt3, 0, false);

	temp = 50 * coeff + ((hb_en << 2) - 8) * ui;
	timing->hs_rqst = S_DIV_ROUND_UP(temp, ui_x8);

	tmin = DIV_ROUND_UP(100 * coeff, ui_x8) - 1;
	tmax = 255;
	timing->hs_exit = linear_inter(tmax, tmin, pcnt2, 0, false);

	temp = 50 * coeff + ((hb_en_ckln << 2) - 8) * ui;
	timing->hs_rqst_ckln = S_DIV_ROUND_UP(temp, ui_x8);

	temp = 60 * coeff + 52 * ui - 43 * ui;
	tmin = DIV_ROUND_UP(temp, ui_x8) - 1;
	tmax = 63;
	timing->shared_timings.clk_post =
		linear_inter(tmax, tmin, pcnt2, 0, false);

	temp = 8 * ui + (timing->clk_prepare << 3) * ui;
	temp += (((timing->clk_zero + 3) << 3) + 11) * ui;
	temp += hb_en_ckln ? (((timing->hs_rqst_ckln << 3) + 4) * ui) :
		(((timing->hs_rqst_ckln << 3) + 8) * ui);
	tmin = S_DIV_ROUND_UP(temp, ui_x8) - 1;
	tmax = 63;
	if (tmin > tmax) {
		temp = linear_inter(tmax << 1, tmin, pcnt2, 0, false);
		timing->shared_timings.clk_pre = temp >> 1;
		timing->shared_timings.clk_pre_inc_by_2 = 1;
	} else {
		timing->shared_timings.clk_pre =
			linear_inter(tmax, tmin, pcnt2, 0, false);
		timing->shared_timings.clk_pre_inc_by_2 = 0;
	}

	timing->shared_timings.byte_intf_clk_div_2 = true;

	timing->ta_go = 3;
	timing->ta_sure = 0;
	timing->ta_get = 4;

	DBG("%d, %d, %d, %d, %d, %d, %d, %d, %d, %d, %d, %d, %d, %d, %d, %d",
		timing->shared_timings.clk_pre, timing->shared_timings.clk_post,
		timing->shared_timings.clk_pre_inc_by_2, timing->clk_zero,
		timing->clk_trail, timing->clk_prepare, timing->hs_exit,
		timing->hs_zero, timing->hs_prepare, timing->hs_trail,
		timing->hs_rqst, timing->hs_rqst_ckln, timing->hs_halfbyte_en,
		timing->hs_halfbyte_en_ckln, timing->hs_prep_dly,
		timing->hs_prep_dly_ckln);

	return 0;
}

int msm_dsi_dphy_timing_calc_v4(struct msm_dsi_dphy_timing *timing,
	struct msm_dsi_phy_clk_request *clk_req)
{
	const unsigned long bit_rate = clk_req->bitclk_rate;
	const unsigned long esc_rate = clk_req->escclk_rate;
	s32 ui, ui_x8;
	s32 tmax, tmin;
	s32 pcnt_clk_prep = 50;
	s32 pcnt_clk_zero = 2;
	s32 pcnt_clk_trail = 30;
	s32 pcnt_hs_prep = 50;
	s32 pcnt_hs_zero = 10;
	s32 pcnt_hs_trail = 30;
	s32 pcnt_hs_exit = 10;
	s32 coeff = 1000; /* Precision, should avoid overflow */
	s32 hb_en;
	s32 temp;

	if (!bit_rate || !esc_rate)
		return -EINVAL;

	hb_en = 0;

	ui = mult_frac(NSEC_PER_MSEC, coeff, bit_rate / 1000);
	ui_x8 = ui << 3;

	/* TODO: verify these calculations against latest downstream driver
	 * everything except clk_post/clk_pre uses calculations from v3 based
	 * on the downstream driver having the same calculations for v3 and v4
	 */

	temp = S_DIV_ROUND_UP(38 * coeff, ui_x8);
	tmin = max_t(s32, temp, 0);
	temp = (95 * coeff) / ui_x8;
	tmax = max_t(s32, temp, 0);
	timing->clk_prepare = linear_inter(tmax, tmin, pcnt_clk_prep, 0, false);

	temp = 300 * coeff - (timing->clk_prepare << 3) * ui;
	tmin = S_DIV_ROUND_UP(temp, ui_x8) - 1;
	tmax = (tmin > 255) ? 511 : 255;
	timing->clk_zero = linear_inter(tmax, tmin, pcnt_clk_zero, 0, false);

	tmin = DIV_ROUND_UP(60 * coeff + 3 * ui, ui_x8);
	temp = 105 * coeff + 12 * ui - 20 * coeff;
	tmax = (temp + 3 * ui) / ui_x8;
	timing->clk_trail = linear_inter(tmax, tmin, pcnt_clk_trail, 0, false);

	temp = S_DIV_ROUND_UP(40 * coeff + 4 * ui, ui_x8);
	tmin = max_t(s32, temp, 0);
	temp = (85 * coeff + 6 * ui) / ui_x8;
	tmax = max_t(s32, temp, 0);
	timing->hs_prepare = linear_inter(tmax, tmin, pcnt_hs_prep, 0, false);

	temp = 145 * coeff + 10 * ui - (timing->hs_prepare << 3) * ui;
	tmin = S_DIV_ROUND_UP(temp, ui_x8) - 1;
	tmax = 255;
	timing->hs_zero = linear_inter(tmax, tmin, pcnt_hs_zero, 0, false);

	tmin = DIV_ROUND_UP(60 * coeff + 4 * ui, ui_x8) - 1;
	temp = 105 * coeff + 12 * ui - 20 * coeff;
	tmax = (temp / ui_x8) - 1;
	timing->hs_trail = linear_inter(tmax, tmin, pcnt_hs_trail, 0, false);

	temp = 50 * coeff + ((hb_en << 2) - 8) * ui;
	timing->hs_rqst = S_DIV_ROUND_UP(temp, ui_x8);

	tmin = DIV_ROUND_UP(100 * coeff, ui_x8) - 1;
	tmax = 255;
	timing->hs_exit = linear_inter(tmax, tmin, pcnt_hs_exit, 0, false);

	/* recommended min
	 * = roundup((mipi_min_ns + t_hs_trail_ns)/(16*bit_clk_ns), 0) - 1
	 */
	temp = 60 * coeff + 52 * ui + + (timing->hs_trail + 1) * ui_x8;
	tmin = DIV_ROUND_UP(temp, 16 * ui) - 1;
	tmax = 255;
	timing->shared_timings.clk_post = linear_inter(tmax, tmin, 5, 0, false);

	/* recommended min
	 * val1 = (tlpx_ns + clk_prepare_ns + clk_zero_ns + hs_rqst_ns)
	 * val2 = (16 * bit_clk_ns)
	 * final = roundup(val1/val2, 0) - 1
	 */
	temp = 52 * coeff + (timing->clk_prepare + timing->clk_zero + 1) * ui_x8 + 54 * coeff;
	tmin = DIV_ROUND_UP(temp, 16 * ui) - 1;
	tmax = 255;
	timing->shared_timings.clk_pre = DIV_ROUND_UP((tmax - tmin) * 125, 10000) + tmin;

	timing->shared_timings.byte_intf_clk_div_2 = true;

	DBG("%d, %d, %d, %d, %d, %d, %d, %d, %d, %d",
		timing->shared_timings.clk_pre, timing->shared_timings.clk_post,
		timing->clk_zero, timing->clk_trail, timing->clk_prepare, timing->hs_exit,
		timing->hs_zero, timing->hs_prepare, timing->hs_trail, timing->hs_rqst);

	return 0;
}

int msm_dsi_cphy_timing_calc_v4(struct msm_dsi_dphy_timing *timing,
	struct msm_dsi_phy_clk_request *clk_req)
{
	const unsigned long bit_rate = clk_req->bitclk_rate;
	const unsigned long esc_rate = clk_req->escclk_rate;
	s32 ui, ui_x7;
	s32 tmax, tmin;
	s32 coeff = 1000; /* Precision, should avoid overflow */
	s32 temp;

	if (!bit_rate || !esc_rate)
		return -EINVAL;

	ui = mult_frac(NSEC_PER_MSEC, coeff, bit_rate / 1000);
	ui_x7 = ui * 7;

	temp = S_DIV_ROUND_UP(38 * coeff, ui_x7);
	tmin = max_t(s32, temp, 0);
	temp = (95 * coeff) / ui_x7;
	tmax = max_t(s32, temp, 0);
	timing->clk_prepare = linear_inter(tmax, tmin, 50, 0, false);

	tmin = DIV_ROUND_UP(50 * coeff, ui_x7);
	tmax = 255;
	timing->hs_rqst = linear_inter(tmax, tmin, 1, 0, false);

	tmin = DIV_ROUND_UP(100 * coeff, ui_x7) - 1;
	tmax = 255;
	timing->hs_exit = linear_inter(tmax, tmin, 10, 0, false);

	tmin = 1;
	tmax = 32;
	timing->shared_timings.clk_post = linear_inter(tmax, tmin, 80, 0, false);

	tmin = min_t(s32, 64, S_DIV_ROUND_UP(262 * coeff, ui_x7) - 1);
	tmax = 64;
	timing->shared_timings.clk_pre = linear_inter(tmax, tmin, 20, 0, false);

	DBG("%d, %d, %d, %d, %d",
		timing->shared_timings.clk_pre, timing->shared_timings.clk_post,
		timing->clk_prepare, timing->hs_exit, timing->hs_rqst);

	return 0;
}

static int dsi_phy_enable_resource(struct msm_dsi_phy *phy)
{
	struct device *dev = &phy->pdev->dev;
	int ret;
	/* v186：GDSC 每次进 resource 都要重新使能。
	 *
	 * 【v185 实测证据（本轮唯一的变量就是六点对照读数）】
	 *   probe 时刻（v182 的手动使能刚做完、ahb_clk 已开）：
	 *     f2_0 0xae00000 MDSS      = 0x70020000
	 *     f2_1 0xae01000 DPU       = 0x70020000
	 *     f2_2 0xae94000 DSI ctrl  = 0x20050000
	 *     f2_3 0xae94400 PHY CMN   = 0x14        ← **非 0，可读**
	 *     f2_5 0xae94200 dyn_ref   = 0x80000000
	 *   ⟹ 映射、地址、偏移、电源域**全部正确**，
	 *     「0xae94400 整块读全 0」这个 v177~v184 追了五轮的假设**被推翻**。
	 *
	 *   而 msm_dsi_phy_enable() 时刻（同一物理地址、独立 ioremap）：
	 *     f2_10 phy->base+0x000 = 0 / f2_11 +0x140 = 0
	 *     f2_16 ALT_ioremap+0x000 = 0 / f2_21 ALT_ioremap+0x140 = 0
	 *     f2_15 0xaf01004 = 0x22f801 ⟹ BIT(31)=0 没上电、BIT(0)=1 被软件塌缩
	 *   ⟹ **probe 到 enable 之间 MDSS GDSC 又被关掉了**，
	 *     所以 v182「只在 probe 做一次」的修法只撑到 probe 结束。
	 *
	 * 【修法】把手动使能下沉到 dsi_phy_enable_resource()：
	 *   probe 和 msm_dsi_phy_enable() 两个调用点都会走到，幂等
	 *   （已经上电时清 BIT(0) 是 no-op，轮询立刻成功）。
	 *   仍然**只清 SW_COLLAPSE 不置 HW_CTRL**：gdsc_hwctrl 之后 GDSC 变成硬件
	 *   触发，靠 pm_runtime 引用计数维持；手动路径没有 runtime 引用，
	 *   置 HW_CTRL 会让 GDSC 在无时钟请求时自动断电（v182 已论证）。
	 *
	 * 【槽位】f2_0 = 使能前 GDSCR / f2_1 = 使能后 GDSCR / f2_4 = 轮询次数
	 *   （1000 = 超时，-1 = ioremap 失败）。probe 里的旧六点对照已删除，
	 *   v185 的实测值已记录在案，不需要再占槽位。
	 */
	{
		extern void zj_fix2(unsigned int key, long val);
		void __iomem *zb;
		u32 zbef = 0, zaft = 0;
		int zpoll = -1;

		zb = ioremap(0xaf01004, 8);
		if (zb) {
			zbef = readl(zb);
			writel(zbef & ~BIT(0), zb);	/* 清 SW_COLLAPSE */
			for (zpoll = 0; zpoll < 1000; zpoll++) {
				if (readl(zb) & BIT(31))	/* 等 PWR_ON */
					break;
				udelay(10);
			}
			zaft = readl(zb);
			iounmap(zb);
			zj_fix2(0 /* 使能前 GDSCR */, (long)zbef);
			zj_fix2(1 /* 使能后 GDSCR */, (long)zaft);
			zj_fix2(4 /* 轮询次数 */, (long)zpoll);
		} else {
			zj_fix2(0, -1);
			zj_fix2(1, -1);
			zj_fix2(4, -1);
		}
	}

	ret = pm_runtime_resume_and_get(dev);
	if (ret)
		return ret;

	ret = clk_prepare_enable(phy->ahb_clk);
	if (ret) {
		DRM_DEV_ERROR(dev, "%s: can't enable ahb clk, %d\n", __func__, ret);
		pm_runtime_put_sync(dev);
	}

	return ret;
}

static void dsi_phy_disable_resource(struct msm_dsi_phy *phy)
{
	clk_disable_unprepare(phy->ahb_clk);
	pm_runtime_put(&phy->pdev->dev);
}

static const struct of_device_id dsi_phy_dt_match[] = {
#ifdef CONFIG_DRM_MSM_DSI_28NM_PHY
	{ .compatible = "qcom,dsi-phy-28nm-hpm",
	  .data = &dsi_phy_28nm_hpm_cfgs },
	{ .compatible = "qcom,dsi-phy-28nm-hpm-fam-b",
	  .data = &dsi_phy_28nm_hpm_famb_cfgs },
	{ .compatible = "qcom,dsi-phy-28nm-lp",
	  .data = &dsi_phy_28nm_lp_cfgs },
	{ .compatible = "qcom,dsi-phy-28nm-8226",
	  .data = &dsi_phy_28nm_8226_cfgs },
	{ .compatible = "qcom,dsi-phy-28nm-8937",
	  .data = &dsi_phy_28nm_8937_cfgs },
#endif
#ifdef CONFIG_DRM_MSM_DSI_20NM_PHY
	{ .compatible = "qcom,dsi-phy-20nm",
	  .data = &dsi_phy_20nm_cfgs },
#endif
#ifdef CONFIG_DRM_MSM_DSI_28NM_8960_PHY
	{ .compatible = "qcom,dsi-phy-28nm-8960",
	  .data = &dsi_phy_28nm_8960_cfgs },
#endif
#ifdef CONFIG_DRM_MSM_DSI_14NM_PHY
	{ .compatible = "qcom,dsi-phy-14nm",
	  .data = &dsi_phy_14nm_cfgs },
	{ .compatible = "qcom,dsi-phy-14nm-2290",
	  .data = &dsi_phy_14nm_2290_cfgs },
	{ .compatible = "qcom,dsi-phy-14nm-660",
	  .data = &dsi_phy_14nm_660_cfgs },
	{ .compatible = "qcom,dsi-phy-14nm-8953",
	  .data = &dsi_phy_14nm_8953_cfgs },
	{ .compatible = "qcom,sm6125-dsi-phy-14nm",
	  .data = &dsi_phy_14nm_2290_cfgs },
#endif
#ifdef CONFIG_DRM_MSM_DSI_10NM_PHY
	{ .compatible = "qcom,dsi-phy-10nm",
	  .data = &dsi_phy_10nm_cfgs },
	{ .compatible = "qcom,dsi-phy-10nm-8998",
	  .data = &dsi_phy_10nm_8998_cfgs },
#endif
#ifdef CONFIG_DRM_MSM_DSI_7NM_PHY
	{ .compatible = "qcom,dsi-phy-7nm",
	  .data = &dsi_phy_7nm_cfgs },
	{ .compatible = "qcom,dsi-phy-7nm-8150",
	  .data = &dsi_phy_7nm_8150_cfgs },
	{ .compatible = "qcom,sc7280-dsi-phy-7nm",
	  .data = &dsi_phy_7nm_7280_cfgs },
	{ .compatible = "qcom,sm6375-dsi-phy-7nm",
	  .data = &dsi_phy_7nm_6375_cfgs },
	{ .compatible = "qcom,sm8350-dsi-phy-5nm",
	  .data = &dsi_phy_5nm_8350_cfgs },
	{ .compatible = "qcom,sm8450-dsi-phy-5nm",
	  .data = &dsi_phy_5nm_8450_cfgs },
	{ .compatible = "qcom,sm8550-dsi-phy-4nm",
	  .data = &dsi_phy_4nm_8550_cfgs },
	{ .compatible = "qcom,sm8650-dsi-phy-4nm",
	  .data = &dsi_phy_4nm_8650_cfgs },
#endif
	{}
};

/*
 * Currently, we only support one SoC for each PHY type. When we have multiple
 * SoCs for the same PHY, we can try to make the index searching a bit more
 * clever.
 */
static int dsi_phy_get_id(struct msm_dsi_phy *phy)
{
	struct platform_device *pdev = phy->pdev;
	const struct msm_dsi_phy_cfg *cfg = phy->cfg;
	struct resource *res;
	int i;

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "dsi_phy");
	if (!res)
		return -EINVAL;

	for (i = 0; i < cfg->num_dsi_phy; i++) {
		if (cfg->io_start[i] == res->start)
			return i;
	}

	return -EINVAL;
}

static int dsi_phy_driver_probe(struct platform_device *pdev)
{
	struct msm_dsi_phy *phy;
	struct device *dev = &pdev->dev;
	u32 phy_type;
	int ret;
	/* zijin v155：固定判据槽 */
	extern void zj_fix(unsigned int key, long val);
	extern void zj_fix2(unsigned int key, long val);
	int zi;
	void __iomem *gb;
	u32 gbefore = 0, gafter = 0;
	int gpoll = -1;

	zj_fix(5 /* DSI_PHY_PROBE */, 1);

	/* v182：FIX2 区跨热复位会残留（v181 就因为 DSI 没 bind、
	 * msm_dsi_phy_enable() 从未执行，导致读到的 f2_* 全是上一轮的旧值）。
	 * 先清零，这样后面一眼能区分"probe 写的"和"msm_dsi_phy_enable() 写的"。 */
	for (zi = 0; zi < 23; zi++)
		zj_fix2(zi, 0);

	/* v182：【根因修复】手动使能 MDSS GDSC。
	 *
	 * 【证据】dispcc-sc7280.c:788 disp_cc_mdss_core_gdsc 的 .gdscr = 0x1004
	 *   ⟹ 物理地址 0xaf00000 + 0x1004 = 0xaf01004。
	 *   6.12 gdsc.c：PWR_ON_MASK=BIT(31)、SW_COLLAPSE_MASK=BIT(0)。
	 *   v177/v179/v180/v181 四轮实测 0xaf01004 = 0x22f801
	 *   ⟹ BIT(31)=0（没上电）、BIT(0)=1（被软件断电）、BIT(30)=0（HW_CTRL 未置）。
	 *   ⟹ 整个 MDSS（0xae00000 起，含 DPU 0xae01000 和 DSI PHY 0xae94400）
	 *     寄存器全部读不到 ⟹ PHY_STATUS(0x140) 恒为 0 ⟹ "Ref gen not ready"。
	 *   基 DT 的 MDSS 节点与 6.12 MSM 驱动都没有 power-domains
	 *   （drivers/gpu/drm/msm 下 .c 与 mdp 目录 grep power-domains /
	 *     dev_pm_domain_attach / genpd 零命中）⟹ GDSC 永远不会被使能。
	 *
	 * 【为什么不用 DT power-domains】v181 试过 <0x2c 0>，实测失败：
	 *   dsi_phy_enable_resource: can't enable ahb clk, -16 (-EBUSY)
	 *   msm_dsi_phy: probe failed with error -16
	 *   msm_dsi: probe failed with error -22 ⟹ 显示链路整体倒退，已回退。
	 *
	 * 【序列依据】6.12 gdsc_enable()：gdsc_toggle_logic(GDSC_ON) 清 SW_COLLAPSE
	 *   → force_mem_on → retain_ff_on → gdsc_hwctrl(true) 置 HW_CTRL → 等 PWR_ON。
	 *   我们**只清 SW_COLLAPSE，不置 HW_CTRL**：gdsc_hwctrl 之后 GDSC 变成硬件
	 *   触发，靠 pm_runtime 引用计数维持；手动路径没有 runtime 引用，
	 *   置 HW_CTRL 会让 GDSC 在无时钟请求时自动断电。实测 BIT(30) 本来就是 0。
	 *   RETAIN_FF_ENABLE 只是省电优化，跳过不影响上电。
	 */
	gb = ioremap(0xaf01004, 8);
	if (!gb) {
		zj_fix2(15 /* ZJF2_GDSC_AF01004 */, -1);
	} else {
		gbefore = readl(gb);
		writel(gbefore & ~BIT(0), gb);	/* 清 SW_COLLAPSE */
		for (gpoll = 0; gpoll < 1000; gpoll++) {
			if (readl(gb) & BIT(31))	/* 等 PWR_ON */
				break;
			udelay(10);
		}
		gafter = readl(gb);
		iounmap(gb);
		zj_fix2(15 /* ZJF2_GDSC_AF01004：使能前 */, gbefore);
		zj_fix2(16 /* 使能后（语义由 v182 接管，原 0xaf01000 对照已过时） */,
			gafter);
		zj_fix(0 /* 轮询次数；1000 = 超时；-1 = ioremap 失败 */, gpoll);
	}
	phy = devm_kzalloc(dev, sizeof(*phy), GFP_KERNEL);
	if (!phy)
		return -ENOMEM;

	phy->provided_clocks = devm_kzalloc(dev,
			struct_size(phy->provided_clocks, hws, NUM_PROVIDED_CLKS),
			GFP_KERNEL);
	if (!phy->provided_clocks)
		return -ENOMEM;

	phy->provided_clocks->num = NUM_PROVIDED_CLKS;

	phy->cfg = of_device_get_match_data(&pdev->dev);
	if (!phy->cfg)
		return -ENODEV;

	phy->pdev = pdev;

	phy->id = dsi_phy_get_id(phy);
	if (phy->id < 0)
		return dev_err_probe(dev, phy->id,
				     "Couldn't identify PHY index\n");

	phy->regulator_ldo_mode = of_property_read_bool(dev->of_node,
				"qcom,dsi-phy-regulator-ldo-mode");
	if (!of_property_read_u32(dev->of_node, "phy-type", &phy_type))
		phy->cphy_mode = (phy_type == PHY_TYPE_CPHY);

	phy->base = msm_ioremap_size(pdev, "dsi_phy", &phy->base_size);
	if (IS_ERR(phy->base))
		return dev_err_probe(dev, PTR_ERR(phy->base),
				     "Failed to map phy base\n");

	phy->pll_base = msm_ioremap_size(pdev, "dsi_pll", &phy->pll_size);
	if (IS_ERR(phy->pll_base))
		return dev_err_probe(dev, PTR_ERR(phy->pll_base),
				     "Failed to map pll base\n");

	if (phy->cfg->has_phy_lane) {
		phy->lane_base = msm_ioremap_size(pdev, "dsi_phy_lane", &phy->lane_size);
		if (IS_ERR(phy->lane_base))
			return dev_err_probe(dev, PTR_ERR(phy->lane_base),
					     "Failed to map phy lane base\n");
	}

	if (phy->cfg->has_phy_regulator) {
		phy->reg_base = msm_ioremap_size(pdev, "dsi_phy_regulator", &phy->reg_size);
		if (IS_ERR(phy->reg_base))
			return dev_err_probe(dev, PTR_ERR(phy->reg_base),
					     "Failed to map phy regulator base\n");
	}

	if (phy->cfg->ops.parse_dt_properties) {
		ret = phy->cfg->ops.parse_dt_properties(phy);
		if (ret)
			return ret;
	}

	ret = devm_regulator_bulk_get_const(dev, phy->cfg->num_regulators,
					    phy->cfg->regulator_data,
					    &phy->supplies);
	if (ret)
		return ret;

	phy->ahb_clk = msm_clk_get(pdev, "iface");
	if (IS_ERR(phy->ahb_clk))
		return dev_err_probe(dev, PTR_ERR(phy->ahb_clk),
				     "Unable to get ahb clk\n");

	ret = devm_pm_runtime_enable(&pdev->dev);
	if (ret)
		return ret;

	/* PLL init will call into clk_register which requires
	 * register access, so we need to enable power and ahb clock.
	 */
	ret = dsi_phy_enable_resource(phy);
	if (ret)
		return ret;

	/* v185 的「MDSS 域六点对照读数」已完成使命并已删除：
	 * 实测 f2_0=0x70020000 / f2_1=0x70020000 / f2_2=0x20050000 / f2_3=0x14 /
	 * f2_5=0x80000000 ⟹ probe 时刻整个 MDSS 域（含 0xae94400 PHY CMN）**可读**，
	 * 「PHY 区不可读」的假设被推翻；根因是 probe 之后 GDSC 又被关掉
	 * （enable 时刻 f2_15=0x22f801）。v186 已把 GDSC 使能下沉到
	 * dsi_phy_enable_resource()，f2_0/f2_1/f2_4 改记 GDSCR 使能前/后/轮询次数。
	 */

	if (phy->cfg->ops.pll_init) {
		ret = phy->cfg->ops.pll_init(phy);
		if (ret)
			return dev_err_probe(dev, ret,
					     "PLL init failed; need separate clk driver\n");
	}

	ret = devm_of_clk_add_hw_provider(dev, of_clk_hw_onecell_get,
				     phy->provided_clocks);
	if (ret)
		return dev_err_probe(dev, ret,
				     "Failed to register clk provider\n");

	dsi_phy_disable_resource(phy);

	platform_set_drvdata(pdev, phy);

	zj_fix(6 /* DSI_PHY_RET */, 0);
	return 0;
}

static struct platform_driver dsi_phy_platform_driver = {
	.probe      = dsi_phy_driver_probe,
	.driver     = {
		.name   = "msm_dsi_phy",
		.of_match_table = dsi_phy_dt_match,
	},
};

void __init msm_dsi_phy_driver_register(void)
{
	platform_driver_register(&dsi_phy_platform_driver);
}

void __exit msm_dsi_phy_driver_unregister(void)
{
	platform_driver_unregister(&dsi_phy_platform_driver);
}

/* v176 纯取证 */
extern void zj_fix(unsigned int key, long val);
#define ZJF_PHY_RESREG		0
static long zj_phy_resreg;

/* v177 纯取证（FIX2 区，0x12840）
 * v178：部分槽改记物理地址，语义见下面注释与状态记录 §18。
 *   f2_8  → res->start of "dsi_phy"        （原 ahb_rate，已知 19.2MHz 不再需要）
 *   f2_9  → res->start of "dsi_phy_lane"   （原 ahb_enabled，已知 1）
 *   f2_12 → res->start of "dsi_pll"        （原 cmn_1fc，与 cmn_000 重复）
 *   f2_13 → res->start of "gdsc_base"      （原 cmn_200，已完成"越界也是 0"的使命）
 *   f2_16 → 独立 ioremap(res_start_phy) + 0x000 读值（原 gdsc_af01000）
 *   f2_21 → 独立 ioremap(res_start_phy) + PHY_STATUS 读值（原 reg_en_ret）
 *   f2_17 → byname 返回 NULL 的位掩码（bit0=dsi_phy bit1=lane bit2=pll bit3=gdsc）
 */
extern void zj_fix2(unsigned int key, long val);
#define ZJF2_PHY_BASE		0
#define ZJF2_PHY_BASE_SIZE	1
#define ZJF2_PHY_LANE_BASE	2
#define ZJF2_PHY_LANE_SIZE	3
#define ZJF2_PHY_PLL_BASE	4
#define ZJF2_PHY_PLL_SIZE	5
#define ZJF2_PHY_ID		6
#define ZJF2_PM_STATUS		7
#define ZJF2_AHB_RATE		8	/* v178: res->start of "dsi_phy" */
#define ZJF2_AHB_ENABLED	9	/* v178: res->start of "dsi_phy_lane" */
#define ZJF2_CMN_000		10
#define ZJF2_CMN_140		11
#define ZJF2_CMN_1FC		12	/* v178: res->start of "dsi_pll" */
#define ZJF2_CMN_200		13	/* v178: res->start of "gdsc_base" */
#define ZJF2_LANE_000		14
#define ZJF2_GDSC_AF01004	15
#define ZJF2_GDSC_AF01000	16	/* v178: 独立 ioremap +0x000 读值 */
#define ZJF2_NUM_REG		17	/* v178: byname NULL 位掩码 */
#define ZJF2_NUM_DSI_PHY	18
#define ZJF2_QUIRKS		19
#define ZJF2_HAS_PHY_LANE	20
#define ZJF2_REG_EN_RET		21	/* v178: 独立 ioremap +PHY_STATUS 读值 */
#define ZJF2_PHY_STATUS2	22

/* REG_DSI_7nm_PHY_CMN_PHY_STATUS = 0x140（dsi_phy_7nm.c:39）。
 * 这里只为独立 ioremap 交叉验证用，避免 include dsi_phy_7nm.c 的私有头。 */
#define REG_DSI_7nm_PHY_CMN_PHY_STATUS	0x140

int msm_dsi_phy_enable(struct msm_dsi_phy *phy,
			struct msm_dsi_phy_clk_request *clk_req,
			struct msm_dsi_phy_shared_timings *shared_timings)
{
	struct device *dev;
	int ret;

	if (!phy || !phy->cfg->ops.enable)
		return -EINVAL;

	dev = &phy->pdev->dev;

	ret = dsi_phy_enable_resource(phy);
	/* v176 取证：低16位 = dsi_phy_enable_resource() ret */
	zj_phy_resreg = (long)(ret & 0xFFFF);
	zj_fix(ZJF_PHY_RESREG, zj_phy_resreg);
	if (ret) {
		DRM_DEV_ERROR(dev, "%s: resource enable failed, %d\n",
			__func__, ret);
		goto res_en_fail;
	}

	ret = regulator_bulk_enable(phy->cfg->num_regulators, phy->supplies);
	/* v176 取证：高16位 = PHY 自己的 regulator_bulk_enable() ret */
	zj_phy_resreg |= (long)((ret & 0xFFFF) << 16);
	zj_fix(ZJF_PHY_RESREG, zj_phy_resreg);
	if (ret) {
		DRM_DEV_ERROR(dev, "%s: regulator enable failed, %d\n",
			__func__, ret);
		goto reg_en_fail;
	}

	ret = phy->cfg->ops.enable(phy, clk_req);
	/* v177 取证：把 PHY 的映射地址 / 尺寸 / cfg 一次性记进 FIX2 区，
	 * 用来判断 key10 phy_status=0 到底是「映射错位」还是「电源域没开」。
	 * 注意这几个槽必须放在 ops->enable() **之后**：只有这时 ahb_clk 已开、
	 * PHY 自己的 regulator 已使能，读到的值才有意义。
	 *
	 * v185：f2_0..f2_5 已被 probe 里的「MDSS 域六点对照读数」接管
	 * （v177 的 phy->base/lane_base/pll_base VA+size 取证在 v179 已证实无价值
	 *  —— VA 是各自独立 ioremap 的，差值与 DT 物理地址差值对不上，无法反推），
	 * 这里的六行旧写入**必须删掉**，否则会把 probe 的对照读数全覆盖。
	 */
	zj_fix2(ZJF2_PHY_ID, (long)phy->id);
	/* v178：f2_8/9/12/13/16/17/21 改为记录**物理地址**（v177 已确认 VA 无法反推）。
	 * v177 的结论：
	 *   - f2_15 gdsc_af01004=0x22f801 / f2_16 gdsc_af01000=0
	 *     而 5.4 dsi_pll.h:196-200 的 dsi_pll_check_gdsc_status() 读的是
	 *     gdsc_base **offset 0 的 BIT(31)**，0 ⟹ true ⟹ **GDSC 是开着的**
	 *     ⟹ 「PHY 电源域没开」这条假设**排除**。
	 *   - 6.12 的 dsi_pll 驱动根本不用 gdsc_base（pll/ 目录 grep 无命中）
	 *     ⟹ overlay 的 PHY 节点缺这一段**无影响**。
	 *   - 三个 VA 的差值（0x10200/0x8500）与 DT 物理地址差值（0x200/0x500）
	 *     对不上 ⟹ 各自独立 ioremap，**不能用 VA 反推物理地址**。
	 * 所以这一轮直接记 res->start，并做一次**独立 ioremap** 交叉验证：
	 * 如果独立 ioremap 读得到值而 phy->base 读不到 ⟹ phy->base 映射错了。 */
	{
		struct resource *r_phy, *r_lane, *r_pll, *r_gdsc;
		long nullmask = 0;

		r_phy = platform_get_resource_byname(phy->pdev, IORESOURCE_MEM, "dsi_phy");
		r_lane = platform_get_resource_byname(phy->pdev, IORESOURCE_MEM, "dsi_phy_lane");
		r_pll = platform_get_resource_byname(phy->pdev, IORESOURCE_MEM, "dsi_pll");
		r_gdsc = platform_get_resource_byname(phy->pdev, IORESOURCE_MEM, "gdsc_base");

		if (!r_phy)  nullmask |= 1;
		if (!r_lane) nullmask |= 2;
		if (!r_pll)  nullmask |= 4;
		if (!r_gdsc) nullmask |= 8;
		/* 0x100 标记位：v178 之前这个槽存的是 num_regulators（=1），
		 * 加标记位后绝不会再混淆 —— 看到 0x100+ 才说明是 v178 的 nullmask。 */
		zj_fix2(ZJF2_NUM_REG, 0x100 | nullmask);

		zj_fix2(ZJF2_AHB_RATE, r_phy ? (long)r_phy->start : -1);
		zj_fix2(ZJF2_AHB_ENABLED, r_lane ? (long)r_lane->start : -1);
		zj_fix2(ZJF2_CMN_1FC, r_pll ? (long)r_pll->start : -1);
		zj_fix2(ZJF2_CMN_200, r_gdsc ? (long)r_gdsc->start : -1);

		/* 独立 ioremap 交叉验证（只读，不碰 phy->base）。
		 * r_phy 为 NULL 时也要显式写 -1，否则槽里会留上一轮的值。 */
		if (r_phy) {
			void __iomem *alt = ioremap(r_phy->start, 0x200);

			if (alt) {
				zj_fix2(ZJF2_GDSC_AF01000, (long)readl(alt + 0x000));
				zj_fix2(ZJF2_REG_EN_RET,
					(long)readl(alt + REG_DSI_7nm_PHY_CMN_PHY_STATUS));
				iounmap(alt);
			} else {
				zj_fix2(ZJF2_GDSC_AF01000, -2);
				zj_fix2(ZJF2_REG_EN_RET, -2);
			}
		} else {
			zj_fix2(ZJF2_GDSC_AF01000, -1);
			zj_fix2(ZJF2_REG_EN_RET, -1);
		}
	}
	zj_fix2(ZJF2_PM_STATUS, (long)dev->power.runtime_status);
	zj_fix2(ZJF2_NUM_DSI_PHY, (long)phy->cfg->num_dsi_phy);
	zj_fix2(ZJF2_QUIRKS, (long)phy->cfg->quirks);
	zj_fix2(ZJF2_HAS_PHY_LANE, (long)phy->cfg->has_phy_lane);
	if (phy->base) {
		zj_fix2(ZJF2_CMN_000, (long)readl(phy->base + 0x000));
		zj_fix2(ZJF2_CMN_140, (long)readl(phy->base + 0x140));
	}
	if (phy->lane_base)
		zj_fix2(ZJF2_LANE_000, (long)readl(phy->lane_base + 0x000));
	if (ret) {
		DRM_DEV_ERROR(dev, "%s: phy enable failed, %d\n", __func__, ret);
		goto phy_en_fail;
	}

	memcpy(shared_timings, &phy->timing.shared_timings,
	       sizeof(*shared_timings));

	/*
	 * Resetting DSI PHY silently changes its PLL registers to reset status,
	 * which will confuse clock driver and result in wrong output rate of
	 * link clocks. Restore PLL status if its PLL is being used as clock
	 * source.
	 */
	if (phy->usecase != MSM_DSI_PHY_SLAVE) {
		ret = msm_dsi_phy_pll_restore_state(phy);
		if (ret) {
			DRM_DEV_ERROR(dev, "%s: failed to restore phy state, %d\n",
				__func__, ret);
			goto pll_restor_fail;
		}
	}

	return 0;

pll_restor_fail:
	if (phy->cfg->ops.disable)
		phy->cfg->ops.disable(phy);
phy_en_fail:
	regulator_bulk_disable(phy->cfg->num_regulators, phy->supplies);
reg_en_fail:
	dsi_phy_disable_resource(phy);
res_en_fail:
	return ret;
}

void msm_dsi_phy_disable(struct msm_dsi_phy *phy)
{
	if (!phy || !phy->cfg->ops.disable)
		return;

	phy->cfg->ops.disable(phy);

	regulator_bulk_disable(phy->cfg->num_regulators, phy->supplies);
	dsi_phy_disable_resource(phy);
}

void msm_dsi_phy_set_usecase(struct msm_dsi_phy *phy,
			     enum msm_dsi_phy_usecase uc)
{
	if (phy)
		phy->usecase = uc;
}

/* Returns true if we have to clear DSI_LANE_CTRL.HS_REQ_SEL_PHY */
bool msm_dsi_phy_set_continuous_clock(struct msm_dsi_phy *phy, bool enable)
{
	if (!phy || !phy->cfg->ops.set_continuous_clock)
		return false;

	return phy->cfg->ops.set_continuous_clock(phy, enable);
}

void msm_dsi_phy_pll_save_state(struct msm_dsi_phy *phy)
{
	if (phy->cfg->ops.save_pll_state) {
		phy->cfg->ops.save_pll_state(phy);
		phy->state_saved = true;
	}
}

int msm_dsi_phy_pll_restore_state(struct msm_dsi_phy *phy)
{
	int ret;

	if (phy->cfg->ops.restore_pll_state && phy->state_saved) {
		ret = phy->cfg->ops.restore_pll_state(phy);
		if (ret)
			return ret;

		phy->state_saved = false;
	}

	return 0;
}

void msm_dsi_phy_snapshot(struct msm_disp_state *disp_state, struct msm_dsi_phy *phy)
{
	msm_disp_snapshot_add_block(disp_state,
			phy->base_size, phy->base,
			"dsi%d_phy", phy->id);

	/* Do not try accessing PLL registers if it is switched off */
	if (phy->pll_on)
		msm_disp_snapshot_add_block(disp_state,
			phy->pll_size, phy->pll_base,
			"dsi%d_pll", phy->id);

	if (phy->lane_base)
		msm_disp_snapshot_add_block(disp_state,
			phy->lane_size, phy->lane_base,
			"dsi%d_lane", phy->id);

	if (phy->reg_base)
		msm_disp_snapshot_add_block(disp_state,
			phy->reg_size, phy->reg_base,
			"dsi%d_reg", phy->id);
}
