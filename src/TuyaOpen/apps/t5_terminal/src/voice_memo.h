/**
 * @file voice_memo.h
 * @brief 语音备忘录数据层：/sdcard/t5_term/memo/ 下短 WAV 的录/存/放/删
 *
 * 与 audio_app 的关系（为什么本文件没有自己的线程和音频句柄）：
 * - 录音直接复用 audio_app 的内存模式录音（audio_app_start_rec/stop_rec），
 *   上限由 AUDIO_APP_MAX_BYTES 决定（AUDIO_APP_MAX_SEC=20s）；长录音的文件
 *   模式（audio_app_start_rec_file，录音机页专用）不在本模块切换——本模块
 *   落盘依赖 audio_app_save_wav 读 PSRAM 缓冲，且 ui_memo 丢弃路径直接调
 *   audio_app_stop_rec，保持内存模式可确保既有语义不变；
 * - 回放走 wip_wave2/pomo.c 确立的 audio_app_play_extern() 集成增量（见
 *   INTEGRATION.md §audio_app.c，~15 行）：把 WAV 里的 PCM 装进 audio_app
 *   的播放链路。本模块零线程、零音频句柄，天然与媒体页互斥（同一状态机）。
 *
 * 文件名规范：时间有效（已联网对时）用 yyyymmdd_HHMMSS.wav；时间未同步
 * （设备无 RTC 电池，开机为 1970）降级为 bootNNN.wav，序号取该次开机内
 * 递增且目录中不存在的最小值（同 pomo.c __day_key 的降级思路）。
 */

#ifndef __VOICE_MEMO_H__
#define __VOICE_MEMO_H__

#include "tal_api.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 备忘录目录。audio_app_save_wav 内部校验 dir 必须在 TF 根目录下（FS_APP_STORAGE_TF），
 * 该路径满足；目录不存在时由 voice_memo_init() 建好。
 * wave3 目录参数化后本宏的语义收窄为"备忘录目录"（= 模块默认目录），voice_memo.c
 * 内部经运行期上下文 s_dir 工作（默认初值取本宏）；VOICE_MEMO_DIR_MEMO 是它的
 * 显式别名，供"切回备忘录目录"的调用点（ui_memo on_show 纠偏、import_from_root）
 * 表意用——与留言机的 FAMILY_NOTE_DIR 对仗 */
#define VOICE_MEMO_DIR      "/sdcard/t5_term/memo"
#define VOICE_MEMO_DIR_MEMO VOICE_MEMO_DIR

/* 历史遗留常量（代码零引用，仅注释保留）：本模块实际沿用 audio_app 内存模式
 * 上限 AUDIO_APP_MAX_SEC=20s（见 audio_app.h）；长录音文件模式（10 分钟）为
 * audio_app_start_rec_file，供录音机页使用，不改变本模块 10s 时代的命名/文案口径。
 * ui_memo.c 里"最长 10 秒"文案由页面负责人另行更新，本文件不动 ui_memo.c */
#define VOICE_MEMO_MAX_SEC 10

/* 列表条目（UI 层持数组；name 长度按 yyyymmdd_HHMMSS.wav=19、bootNNN.wav=10 留余量） */
typedef struct {
    char     name[32];
    uint32_t size;      /* 文件字节数（含 44B WAV 头） */
    uint32_t dur_ms;    /* 时长 = (size-44)/32 ms（16k/16bit/mono = 32 字节每毫秒），估算值 */
} VOICE_MEMO_ITEM_T;

/**
 * @brief 初始化：幂等；TF 在位则确保 VOICE_MEMO_DIR 存在
 * @return 0 成功；<0 无卡或建目录失败（列表/播放仍可探测，录音/保存会失败）
 */
int voice_memo_init(void);

/**
 * @brief 刷新列表：按文件名倒序（新的在前）填 out
 * @param out        UI 分配的数组
 * @param max        数组容量
 * @param out_count  实际条数（可 NULL）
 * @param out_bytes  memo/ 目录内 .wav 总字节数（可 NULL）
 * @return 0 成功（0 条也算成功）；<0 目录不可读（无卡等）
 *
 * 时长用 size-44 估算、不在刷新时逐文件读 WAV 头：几十个文件的零散小读会
 * 造成可见卡顿；格式校验延迟到播放加载时做（文件不支持在那时报）。
 */
int voice_memo_refresh(VOICE_MEMO_ITEM_T *out, int max, int *out_count, uint32_t *out_bytes);

/**
 * @brief 开始录音（复用 audio_app 链路，最长 VOICE_MEMO_MAX_SEC 秒自动停）
 * @return 0 成功；<0 音频未就绪或已在录音/回放
 */
int voice_memo_rec_start(void);

/**
 * @brief 停止录音并自动落盘：audio_app_save_wav 落到 VOICE_MEMO_DIR 后改名
 *        为时间戳名（见文件头注释）。落盘在 LVGL 线程同步做（约 100~300ms，
 *        与媒体页保存按钮同一先例）
 * @param out_name 输出新文件名（可 NULL）
 * @param out_len  out_name 容量
 * @return 0 成功；<0 未录音/无卡/写卡失败（rename 失败时保留 rec_NNN.wav 原名）
 */
int voice_memo_rec_stop_save(char *out_name, size_t out_len);

/* 是否录音中（映射 audio_app_state()==RECORDING） */
bool voice_memo_recording(void);

/* 已录时长 ms（录音中为已录；录完为总时长） */
uint32_t voice_memo_rec_ms(void);

/**
 * @brief 切换模块工作目录（wave3 增量：留言机 family_note 与备忘录共用本模块
 *        录/存/放/删链路，目录运行期切换）
 *
 * 相同目录 strcmp 快路径 no-op；换目录会停回放、失效同文件装载缓存（防
 * "family/ 的 boot001"命中"memo/ 的 boot001"旧 PCM）、复位目录已建标志
 * （下一次 voice_memo_init 为新目录重建）。只在 LVGL 线程调用。
 * @return 0 成功；<0 参数错 / 录音中拒绝（录音中切目录会让本条录音的落盘
 *         目标漂移到新目录，公开 API 防御调用方乱序）
 */
int voice_memo_dir_set(const char *dir);

/**
 * @brief 设置文件名前缀（v0.12.1 惊艳包 B，留言人标识）：留言机录音前由
 *        ui_note 按 KV 记住的选择设置（"b_"=爸爸 / "m_"=妈妈 / "w_"=我）；
 *        空串或 NULL 清除（备忘录/导入路径不带前缀）。只接受三种前缀，
 *        非法参数返回 OPRT_INVALID_PARM 不改状态。只在 LVGL 线程调用。
 */
int voice_memo_pfx_set(const char *pfx);
/** 当前生效前缀（""=无前缀；读侧判定列表显示用） */
const char *voice_memo_pfx(void);

/**
 * @brief 加载并回放 memo/ 下指定 WAV
 *
 * 读文件校验 44B 标准头（RIFF/WAVE/fmt/data + 16k/16bit/mono），PCM 装进本模块
 * 的 PSRAM 缓冲（按需 malloc，上限 AUDIO_APP_MAX_BYTES=640KB，失败报错不播），再交给
 * audio_app_play_extern() 复用播放线程。回放中再次调用会先停当前回放。
 * @return 0 已开始播放；<0 参数错/文件不支持/读取失败/内存不足/录音中
 */
int voice_memo_play_open(const char *name);

/* 停止回放（未在播放时为 no-op） */
void voice_memo_play_stop(void);

/* 回放是否进行中 */
bool voice_memo_play_active(void);

/**
 * @brief 回放进度快照（UI 200ms 轮询）
 * @return true 进度有效；false 当前未播放
 *
 * 进度为估算值：起始时刻 + 经过时间，截到总时长；实际结束以 audio_app_state()
 * 离开 PLAYING 为准（播放线程分帧发送，帧间有调度抖动，估算是 v1 的取舍）。
 */
bool voice_memo_play_progress(uint32_t *elapsed_ms, uint32_t *total_ms);

/**
 * @brief 生成下一条录音的落盘名（时间戳/降级 bootNNN + 去重），供媒体页
 *        "保存"按钮把录音同步落一份到 memo/ 时改名用（见 INTEGRATION.md
 *        §ui_media.c 的一行改动）
 */
void voice_memo_next_name(char *out, size_t n);

/**
 * @brief 把存储根目录下刚保存的 WAV 复制一份进 memo/ 并改名为时间戳名
 *
 * 媒体页 save_cb 成功分支调用的一行集成点；失败只打日志不影响媒体页保存。
 * @param root_name fs_app_root() 下的 WAV 文件名（如 rec_001.wav）
 * @return 0 成功；<0 无卡/复制失败
 */
int voice_memo_import_from_root(const char *root_name);

/**
 * @brief 删除一条备忘录（内部调 fs_app_delete，作用于 VOICE_MEMO_DIR）
 */
int voice_memo_delete(const char *name);

/**
 * @brief 释放回放缓冲（ui_memo destroy 时调；下次播放按需重新 malloc）
 */
void voice_memo_deinit(void);

/**
 * @brief 息屏豁免判定回调（ui_power_exempt_register 用，假设 API 见
 *        INTEGRATION.md §ui_power.c）：录音中或备忘录回放中返回 true
 *
 * 录音豁免 ui_power 现有 __exempt_active() 已覆盖（硬编码 audio_app_state），
 * 本回调补上备忘录回放这一路；重复上报幂等，无副作用。
 */
bool voice_memo_power_busy(void);

#ifdef __cplusplus
}
#endif

#endif /* __VOICE_MEMO_H__ */
