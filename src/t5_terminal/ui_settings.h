/**
 * @file ui_settings.h
 * @brief P4 SET 页：Wi-Fi / SSH 配置、软键盘输入、保存到 KV
 */

#ifndef __UI_SETTINGS_H__
#define __UI_SETTINGS_H__

#include "lvgl.h"
#include "ssh_client.h"

#ifdef __cplusplus
extern "C" {
#endif

lv_obj_t *ui_settings_create(lv_obj_t *page);
void ui_settings_on_show(void);
void ui_settings_on_hide(void);

/**
 * @brief 从界面控件取出 SSH 配置
 * @param cfg 输出配置；host 为空时返回 -1
 * @return 0 成功，-1 缺少 host
 */
int ui_settings_apply_cfg(SSH_CFG_T *cfg);

/**
 * @brief 把 SSH 目标回填到 SET 页输入框（会话列表选中主机时调用）
 *
 * 只改界面，不写 KV；是否保存仍由用户点「保存」决定。
 */
void ui_settings_set_target(const SSH_CFG_T *cfg);

/**
 * @brief 自测专用：返回 SSH host 输入框（P2 键盘序列测试的绑定目标）
 *
 * M2 起 HOME 输入框已删（时钟页换壳），键盘自测借用本页 host 框：
 * ui_selftest 会先清空、键入校验、再恢复原文本，不写 KV（KV 只在用户点
 * 「保存」时从界面取值）。
 * @return host 输入框；配置页未建时 NULL
 */
lv_obj_t *ui_settings_selftest_ta(void);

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
