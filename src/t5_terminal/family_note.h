/**
 * @file family_note.h
 * @brief 玄关语音留言机数据层：family/ 目录 10s WAV 的录/存/放/删 + 未听标记 + 录完提示音
 *
 * 与 voice_memo（wip_wave2b）的关系：本模块是 voice_memo 公开接口的"目录上下文"
 * 薄封装——录音/落盘/回放/删除/列表全部透传 voice_memo_*（目录经
 * voice_memo_dir_set() 切到 family/，补丁见 INTEGRATION.md §3），本文件不重写
 * 任何音频链路；voice_memo 已修复的行为（假边沿守卫 / READY 落盘 / 播放竞态
 * 退避 / 按名删除）因此自动继承。本模块新增的只有三件事：
 *   1) 独立目录 /sdcard/t5_term/family/（与 memo/ 分开：家人留言不混工作备忘）；
 *   2) 未听标记：单 kv "family_heard_last" 存"最后已听文件名"，红点 = 最新一条
 *      不是 last-heard。选单 kv 而非 per-file kv 的理由见 INTEGRATION.md §5；
 *   3) 录完提示音：0.3s 单音（wip_wave2/pomo.c 铃声合成同思路的紧凑实现，
 *      见 INTEGRATION.md §6），保存成功后经 audio_app_play_extern() 出声。
 *
 * 单条时长上限如实沿用 audio_app 的 10s（AUDIO_APP_MAX_BYTES 是编译期常量、
 * 录音缓冲是模块级单例；30s 需改 audio_app，集成风险不成比例，不做——判断
 * 过程见 INTEGRATION.md §2）。
 */

#ifndef __FAMILY_NOTE_H__
#define __FAMILY_NOTE_H__

#include "tal_api.h"
#include "voice_memo.h" /* 复用 VOICE_MEMO_ITEM_T：留言与备忘录条目同构（wav 名/大小/时长） */

#ifdef __cplusplus
extern "C" {
#endif

/* 留言机独立目录（audio_app_save_wav 校验 dir 必须在 TF 根目录下，满足；
 * 目录不存在时由 family_note_init() 经 voice_memo_init() 建好） */
#define FAMILY_NOTE_DIR "/sdcard/t5_term/family"

/* 单条留言最长 10 秒：与 audio_app 的 PSRAM 缓冲上限一致（如实标注，勿改大） */
#define FAMILY_NOTE_MAX_SEC 10

/**
 * @brief 初始化：幂等；切 voice_memo 目录到 family/、TF 在位则建目录、
 *        合成录完提示音、恢复未听标记 kv
 * @return voice_memo_init 的结果：0 正常（含无卡——无卡态由 refresh 返回 -1
 *         反馈"存储不可用"，录音/保存在入口失败）；<0 仅建目录失败
 */
int family_note_init(void);

/**
 * @brief 刷新列表（voice_memo_refresh 透传）：按文件名倒序（新的在前）填 out，
 *        同时更新内部"最新一条"缓存（红点判定与 latest 查询的数据源）
 * @return 0 成功（0 条也算成功）；<0 目录不可读（无卡等，此时"最新一条"清空）
 */
int family_note_refresh(VOICE_MEMO_ITEM_T *out, int max, int *out_count, uint32_t *out_bytes);

/**
 * @brief 查询最新一条留言名（family_note_refresh 成功后有效）
 * @return true 有留言且已拷贝到 out；false 无留言/尚未刷新过
 */
bool family_note_latest(char *out, size_t n);

/**
 * @brief 是否有未听留言：最新一条存在且 != "最后已听文件名"（kv 持久，跨重启）
 */
bool family_note_has_unheard(void);

/**
 * @brief 开始录音（voice_memo_rec_start 透传：先停回放再 audio_app_start_rec，
 *        最长 FAMILY_NOTE_MAX_SEC 秒录满自动停）
 * @return 0 成功；<0 音频未就绪或已在录音/回放
 */
int family_note_rec_start(void);

/**
 * @brief 停止录音并落盘到 family/（voice_memo_rec_stop_save 透传：RECORDING
 *        或 READY+有字节都接受，时间戳名/降级 boot 名 + 重名追加序号）；
 *        落盘成功后响一声 0.3s 短提示音（合成失败静音降级，流程不中断）
 * @return 0 成功；<0 未录音/无卡/写卡失败（失败不响提示音）
 */
int family_note_rec_stop_save(char *out_name, size_t out_len);

/* 是否录音中（映射 audio_app_state()==RECORDING） */
bool family_note_recording(void);

/* 已录时长 ms（录音中为已录；录完为总时长） */
uint32_t family_note_rec_ms(void);

/**
 * @brief 加载并回放 family/ 下指定 WAV（voice_memo_play_open 透传：44B 头校验
 *        + PSRAM 装载 + audio_app_play_extern，含 stop→play 竞态退避）；
 *        成功后把 kv "family_heard_last" 记为该文件名（无条件记账——听旧的一条
 *        不会误清最新一条的红点，规则唯一，见 INTEGRATION.md §5）
 * @return 0 已开始播放；<0 参数错/文件不支持/读取失败/内存不足/录音中
 */
int family_note_play_open(const char *name);

/* 停止回放（未在播放时为 no-op） */
void family_note_play_stop(void);

/* 回放是否进行中（提示音不在此列：仅 0.3s，不参与豁免与进度显示） */
bool family_note_play_active(void);

/* 回放进度快照（估算值；结束以 audio_app_state() 离开 PLAYING 为准） */
bool family_note_play_progress(uint32_t *elapsed_ms, uint32_t *total_ms);

/**
 * @brief 删除一条留言（voice_memo_delete 透传，按名删除）；成功后刷新内部
 *        "最新一条"缓存。未听标记簿记：kv 不改指（保留指向已删文件名，红点
 *        语义见 family_note.c 注释与 INTEGRATION.md §5.4——改指删除后的
 *        最新一条会把"最新未听"误判成已听，漏报比误报严重）；仅目录删空时
 *        清 kv
 * @return 0 成功；<0 参数错/删失败
 */
int family_note_delete(const char *name);

/**
 * @brief 释放回放 PCM 缓冲与提示音缓冲（ui_note destroy 时调；下次 init 重建）
 */
void family_note_deinit(void);

#ifdef __cplusplus
}
#endif

#endif /* __FAMILY_NOTE_H__ */
