/**
 * @file ui_weather.h
 * @brief 时钟页（M2 tab 0"时钟"内容，原 HOME 换壳）：大字时间 + 当前天气 + 3 天简报
 *
 * 页面只是展示层：数据由 weather_client.c 的常驻线程维护，本页用 1s lv_timer
 * 拉快照（weather_client_snapshot），网络线程绝不直接碰 LVGL 对象（ui_vnc 同款）。
 */
#ifndef __UI_WEATHER_H__
#define __UI_WEATHER_H__

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 构建时钟页内容（挂在 ui_app 的第 0 个 tab 页容器里，开机调用一次）
 * @param parent 页面容器（320x412）
 */
lv_obj_t *ui_weather_create(lv_obj_t *parent);

/** 切入本页：触发数据超龄刷新 + 把息屏空闲时间覆盖为 1 分钟（页面级覆盖，不写 KV） */
void ui_weather_on_show(void);

/** 切出本页：恢复用户的全局息屏设置 */
void ui_weather_on_hide(void);

/**
 * @brief 状态栏时钟（HH:MM）：与时钟页同一数据源（SNTP 对过的系统时刻 +
 *        天气响应里的时区偏移），每次直接现算，不做二次缓存。
 *        未对过时返回 "--:--"。给 ui_app 的 1s 心跳调用（LVGL 线程）。
 */
void ui_weather_status_time(char *buf, int cap);

/**
 * @brief 自测探针：同步拉一次对时+天气（最坏阻塞 ~45-50s，只给自测线程用，
 *        不要在持锁区内或 LVGL 线程调用）
 * @return 0 成功；<0 失败（note 带人话原因）
 */
int ui_weather_selftest(char *note, int note_len);

#ifdef __cplusplus
}
#endif

#endif /* __UI_WEATHER_H__ */
