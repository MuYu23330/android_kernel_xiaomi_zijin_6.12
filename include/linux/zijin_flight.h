/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef ZIJIN_FLIGHT_H
#define ZIJIN_FLIGHT_H
enum zj_marker {
	ZJM_POWER, ZJM_ON_START, ZJM_ON_END, ZJM_OFF_START, ZJM_OFF_END,
	ZJM_TOUCH, ZJM_HAPTIC, ZJM_CHARGER, ZJM_COUNT,
};
void zj_flight_mark(enum zj_marker marker, int result);
#endif
