/**
 * @file ui_settings.h
 * @brief P4 SET 页：中心页导航 + Wi-Fi/网关/显示/关于 等子页、软键盘输入、保存到 KV
 *        （r12：SSH 子页删除，主机管理统一在 SSH 终端页）
 */

#ifndef __UI_SETTINGS_H__
#define __UI_SETTINGS_H__

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

lv_obj_t *ui_settings_create(lv_obj_t *page);
void ui_settings_on_show(void);
void ui_settings_on_hide(void);

/**
 * @brief 自测专用：返回 Wi-Fi SSID 输入框（P2 键盘序列测试的绑定目标）
 *
 * r12 起 SSH host 框随子页删除，键盘自测改借本页 Wi-Fi SSID 框：
 * 常驻创建（ui_settings_create 一次建成，不随子页开合重建）。
 * ui_selftest 会先清空、键入校验、再恢复原文本，不写 KV（KV 只在用户点
 * 「保存」时从界面取值）。
 * @return SSID 输入框；配置页未建时 NULL
 */
lv_obj_t *ui_settings_wifi_ssid_ta(void);

/**
 * @brief 全局铃声音量三档系数（v0.12.1 惊艳包 B）：安静 30% / 标准 70% / 最大 100%
 *
 * KV `bell_vol`（0/1/2，默认标准）。消费点：kitchen/pomo 到点铃与
 * family_note 录完提示音经 audio_app_play_extern_vol 提交时取本系数；
 * 白噪音（sleepbox 自有三档）与备忘录回放不消费。任意线程可调
 * （pomo 工作线程在响铃拍调用）：首次调用 lazy 读 KV 并缓存，此后读内存；
 * 与配置页改档的并发最坏慢一拍生效（单字节读写，无锁，无撕裂风险）。
 * @return 30 / 70 / 100（百分比）
 */
uint32_t ui_settings_bell_gain_pct(void);

#ifdef __cplusplus
}
#endif

#endif /* __UI_SETTINGS_H__ */
