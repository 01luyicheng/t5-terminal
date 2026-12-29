/**
 * @file ui_memo.c
 * @brief 语音备忘录页实现（设计系统 v2 试点迁移：ui_ds 组件库版）
 *
 * M3.0 试点迁移说明（设计文档 docs/design_system_v2.md §5.1 首行）：
 * - 骨架：ui_ds_page_shell(BACK_LAUNCHER)——页头/返回键/内容区/状态行全部
 *   组件拥有，本页只摆列表/进度条/按钮行；
 * - 列表：ui_ds_list——行构建/空态/按下态/行内删钮/容量副头行组件化；
 *   回调传 item 指针（禁 index，G2 教训组件化）；播放高亮经 set_active；
 * - 弹窗：ui_ds_modal×2——删除确认（danger 型）与录音挽留（back_gate 拦截
 *   返回键 + danger 弹窗），遮罩/面板/按钮几何组件内定，挂 pg 根（M1 规矩）；
 * - 按钮（r7a 精简）：主钮录音/停止一体（DANGER↔MUTED）+ 播放/转写/朗读
 *   一行三键（"播放"钮兼停回放/停 TTS），"刷新"上收页头主操作槽；
 *   按钮形态 timer 沿触发同步（缓存比较）；
 * - 状态行：ui_ds_page_status（shell 拥有，y=380 底部，位置按模板收敛）。
 *
 * 保留的既有修复（M2/M2b/wave3 成果，一条不丢）：
 * - 录音挽留双路径分流：返回键（可拦截）→ 挽留弹窗二选一；切 tab/跳转
 *   （on_hide 不可拦截）→ 自动保存落盘 + 全局事件知会；
 * - 录满自动停（200ms timer 捕 RECORDING→READY 翻转沿）自动落盘；
 * - 假边沿守卫：手动停止成功后把 s_rec_prev 同步到当前态，防止 timer 在
 *   下一拍把同一次录音再落一次盘；
 * - 删除按名快照（s_del_name）：弹窗打开期间录满自动保存会重建列表，
 *   按名删不错行（G2 教训，现为组件回调形态的按名快照）；
 * - 删除/保存后只有真落盘才 refresh_list；
 * - on_show 目录纠偏（voice_memo_dir_set，防 family_note 残留目录）；
 * - 息屏豁免注册/注销、destroy 幂等与指针置 NULL。
 *
 * 组件库化后的行为差异（设计文档模板收敛项，非回归）：
 * - 状态行从页顶 y24 移到页底 y380（§6.2-B4 恒 y=380）；
 * - 删除确认弹窗升级 danger 红描边/红确认钮（§4.1 列表型规范）；
 * - 空态文案由列表组件居中托管（原为列表内左上角标签）；
 * - 容量头由列表副头行托管（左对齐，原为标题行右侧右对齐）；
 * - on_show 状态行复位为"空闲  最长 10 秒"（shell 统一行为）。
 *
 * v0.13 网关交互（ECS 服务网关：G1 TTS 朗读 + G2 ASR 转文字，设计 §5.3/§6/§7）：
 * - 交互形态取舍：行内右端已有"删"钮，再塞"转/读"两个 32+px 钮会挤爆 320px
 *   （行副文本"时长"需保留）。故采用【底部动作行】方案——r7a 精简后为
 *   主钮（录音/停止一体）+ 一行 3 键（播放/转写/朗读），每键 92x40
 *   达 M1/M3 触控下限；列表行本体、行内删钮、播放/删除/录音挽留/假边沿守卫
 *   逻辑一律不动。播放/删除在动作行复用 row_click_cb/row_del_cb 通路（按当前
 *   选中行名走同一确认与状态分支），避免双份逻辑漂移。
 * - 事件/轮询模型：沿用 ui_chat/ui_dl 惯例，本页 lv_timer（200ms）轮询
 *   gw_status() 快照取状态——不做跨页订阅回调（ui_notify 无页面订阅 API）。
 *   页面提交后本地记 g_task（kind/name/gen），poll 里比对 gw_status().type/
 *   state 过滤上一轮残留；DONE 时 gw_asr_text()/gw_tts_pcm_take() 取数，
 *   gw_ack() 收尾。ASR 文本存 TF 同目录 <同名>.txt（UTF-8 纯文本），列表行
 *   副文本扩为"时长 · 已转写"。
 * - 降级：gw_available()==false（10min 内无成功 ping）时转写/朗读/播放钮灰置；
 *   TTS/ASR 失败显示 gw_status().err_text（人话）。录音文件不受转写失败影响。
 */

#include "ui_memo.h"
#include "voice_memo.h"
#include "audio_app.h"
#include "audio_arbiter.h"
#include "ui_power.h" /* v0.11：息屏豁免注册表 */
#include "ui_font.h"
#include "ui_app.h"    /* UI_APP_ID_LAUNCHER / ui_app_launch（返回语义） */
#include "ui_notify.h" /* 波 2c：切 tab 自动保存的全局事件知会 */
#include "ui_ds.h"     /* M3.0：设计系统组件库 */
#include "fs_app.h"
#include "gateway_client.h" /* v0.13：ECS 服务网关（TTS 朗读 / ASR 转文字） */

#include "tal_api.h"
#include "fs_posix_shim.h" /* tal_fopen/tal_fread/tal_fwrite：TF 明文读写 */

#include <stdio.h>
#include <string.h>

#define MEMO_LIST_MAX 64

/* 前向声明：删除确认弹窗回调（row_del_cb 的弹窗配置引用） */
static void del_ok_cb(void *ud);
static void del_cancel_cb(void *ud);

/* v0.13 网关前向声明 */
static void row_play_cb(void *ud);   /* 动作行"播放"：复用 row_click 通路 */
static void row_asr_cb(void *ud);    /* 动作行"转写"：ASR 提交 */
static void row_tts_cb(void *ud);    /* 动作行"朗读"：TTS 提交 */
static void row_stop2_cb(void *ud);  /* 动作行"停止"：停回放/停 TTS */
static void gw_release_inflight(void); /* 页面不可见/销毁：停轮询+释放 PCM */

/* ---------- 页对象（全部由 ui_ds 组件拥有，destroy 删页根即可） ---------- */

static ui_ds_page_t *s_pg = NULL;    /* 页骨架（shell） */
static ui_ds_list_t *s_list = NULL;  /* 列表组件 */
static lv_obj_t *s_bar = NULL;       /* 回放进度条（body 内自摆） */
static lv_obj_t *s_btn_rec = NULL;   /* 主按钮：录音/停止一体（按态分流） */
static lv_obj_t *s_btn_play = NULL;  /* "播放"按钮：播放/停止一体（按态分流） */
static lv_obj_t *s_btn_asr = NULL;   /* 转写（灰置态由 timer 按 gw_available 切） */
static lv_obj_t *s_btn_tts = NULL;   /* 朗读（同上） */
static bool s_btn_rec_stop = false;  /* 主按钮形态缓存（true=呈"停止"，沿触发） */
static bool s_btn_play_stop = false; /* 播放按钮形态缓存（true=呈"停止"，沿触发） */

/* ---------- 数据 ---------- */

/* 行显示文本缓冲：ui_ds_list_item_t 的 text/right 是引用语义，set_items 构建
 * 行时由 LVGL 拷贝进 label，但 set_items 调用期间必须有效——不能用栈缓冲 */
static char s_when[MEMO_LIST_MAX][24];
static char s_dur[MEMO_LIST_MAX][16];
static ui_ds_list_item_t s_rows_ui[MEMO_LIST_MAX]; /* 列表组件的显示条目 */
static VOICE_MEMO_ITEM_T s_items[MEMO_LIST_MAX];   /* 数据条目（ud 指回这里） */
static int s_count = 0;
static char s_playing_name[32] = {0}; /* 正在回放的文件名（按名跟踪，重建列表后
                                       * 按名找回 item 再 set_active——列表组件
                                       * 的 item 指针在重建后失效，禁跨帧持有） */
static char s_sel_name[32] = {0};     /* 动作行选中行名：点行即记（与回放解耦，
                                       * 未回放也可对选中行转写/朗读/删除），空=未选 */
static char s_del_name[32] = {0};     /* 待删文件名快照：确认时按名字删。不能用
                                       * 行指针/索引——弹窗期间 timer 的录满自动
                                       * 保存会重建列表（G2 教训，组件化后依然
                                       * 由应用按名快照，见 ui_ds.h 注释） */
static char s_del_msg[64] = {0};      /* 删除确认弹窗次行（快照格式化文本，弹窗
                                       * 打开期间组件引用它，须持久存储） */

static lv_timer_t *s_timer = NULL;
static bool s_visible = false;
static bool s_exempt_ok = false; /* 豁免注册成功与否（注销时对应） */
static AUDIO_APP_STATE_E s_rec_prev = AUDIO_APP_IDLE; /* 检测录满自动停 */

/* ---------- v0.13 网关状态（G2 ASR 转文字 + G1 TTS 朗读） ----------
 * 单任务状态机：一次只允许一个 ASR 或 TTS（核心是单队列，提交返回 -1 即"忙"）。
 * g_busy 为页面本地提交门闩（在 gw_status 反映 BUSY 之前就拦重复提交）；
 * g_kind 记当前在途任务类型，poll 里按 gw_status().type 过滤上一轮残留。 */
typedef enum {
    GM_IDLE = 0,
    GM_KIND_ASR, /* 转写在途：poll DONE 后取 gw_asr_text 存 .txt */
    GM_KIND_TTS, /* 朗读在途：poll DONE 后取 gw_tts_pcm_take 播放 */
} gm_kind_t;

static gm_kind_t g_kind = GM_IDLE;
static char g_name[32] = {0}; /* 在途任务对应的录音文件名（按名取结果/存盘） */
static uint32_t g_gen = 0;    /* TTS 提交回填的代数（过滤残留 PCM） */
static uint32_t g_asr_gen = 0; /* ASR 提交回填的代数（过滤残留转写文本） */
static uint8_t *g_pcm = NULL; /* TTS 取到的 PSRAM PCM 所有权（播完/停/销毁释放） */
static size_t g_pcm_len = 0;  /* g_pcm 的 PCM 字节数（重试提交用） */
static uint32_t g_tts_deadline = 0; /* v0.13 2-C：TTS 提交重试截止（ms 时间轴，0=无） */
static bool g_avail = false;  /* gw_available 缓存（动作行按钮灰置依据） */

/* 转写/朗读硬上限：一律取 gateway_client.h 的权威定义（WAV ≤GW_ASR_WAV_MAX
 * =700KB、TTS ≤GW_TTS_TEXT_MAX=600B/200 字）。原先本地另抄一份 360KB/60 字，
 * 与服务端放宽后不同步，长录音/长文本会被本地判死，故删除本地副本。
 * GW_TXT_CAP：ASR 文本存盘缓冲，必须 ≥GW_ASR_TEXT_MAX+1（头文件口径 1500） */
#define GW_TXT_CAP (GW_ASR_TEXT_MAX + 1)
#define GW_POLL_MS 300        /* gw_status 轮询节流（200ms timer 内每 300ms 查一次） */

/* ---------- 小工具 ---------- */

/**
 * @brief 文件名 → 显示文本：yyyymmdd_HHMMSS.wav → "MM-DD HH:MM"（主文本）；
 *        bootNNN.wav → "boot N"（未对时降级名，如实显示）
 */
static void item_when(const VOICE_MEMO_ITEM_T *it, char *out, size_t n)
{
    if (19 == strlen(it->name) && '_' == it->name[8] &&
        it->name[0] >= '2') { /* 时间戳名形态粗校验：非此形态按原名显示 */
        /* yyyymmdd_HHMMSS：name[4..5]=月、[6..7]=日、[9..10]=时、[11..12]=分 */
        snprintf(out, n, "%.2s-%.2s %.2s:%.2s", it->name + 4, it->name + 6,
                 it->name + 9, it->name + 11);
    } else {
        snprintf(out, n, "%.10s", it->name); /* bootNNN 原样 */
    }
}

/** 时长副文本：>=1s → "3.2s"；否则 "850ms" */
static void item_dur(const VOICE_MEMO_ITEM_T *it, char *out, size_t n)
{
    if (it->dur_ms >= 1000) {
        snprintf(out, n, "%u.%us", (unsigned)(it->dur_ms / 1000),
                 (unsigned)((it->dur_ms / 100) % 10));
    } else {
        snprintf(out, n, "%ums", (unsigned)it->dur_ms);
    }
}

/** 播放高亮清除：清名字跟踪 + 组件激活态 */
static void playing_highlight_sync(void)
{
    s_playing_name[0] = '\0';
    ui_ds_list_set_active(s_list, NULL);
}

/* ---------- v0.13 网关小工具 ---------- */

/** 由录音名推导同名 .txt 转写文件路径（去 .wav 换 .txt），写入 out */
static void txt_path_of(const char *wav_name, char *out, size_t n)
{
    char base[32];

    snprintf(base, sizeof(base), "%s", (NULL != wav_name) ? wav_name : "");
    {
        size_t l = strlen(base);

        if (l > 4 && 0 == strcmp(base + l - 4, ".wav")) {
            base[l - 4] = '\0'; /* 去扩展名 */
        }
    }
    snprintf(out, n, "%s/%s.txt", VOICE_MEMO_DIR, base);
}

/** 该录音是否已有转写（.txt 存在且非空）——朗读按钮可用性的判据 */
static bool transcribed(const char *wav_name)
{
    char path[128];
    TUYA_FILE f = NULL;
    bool ok = false;
    int sz = 0;

    txt_path_of(wav_name, path, sizeof(path));
    f = tal_fopen(path, "r");
    if (NULL == f) {
        return false;
    }
    sz = tal_fgetsize(f);
    tal_fclose(f);
    ok = (sz > 0);
    return ok;
}

/** 读 WAV 到 PSRAM（≤GW_ASR_WAV_MAX）；返回缓冲（调用方 tal_psram_free）与字节数。
 *  文件过大或读失败返回 NULL（不分配/已释放）。录音 ≤20s=640KB+44B 头恒在上限内。 */
static uint8_t *wav_read(const char *wav_name, size_t *out_len)
{
    char path[128];
    TUYA_FILE f = NULL;
    int fsz = 0;
    uint8_t *buf = NULL;
    int got = 0;

    *out_len = 0;
    snprintf(path, sizeof(path), "%s/%s", VOICE_MEMO_DIR, wav_name);
    f = tal_fopen(path, "r");
    if (NULL == f) {
        return NULL;
    }
    fsz = tal_fgetsize(f);
    if (fsz <= 44 || fsz > (int)GW_ASR_WAV_MAX) { /* 至少 44B 头 + 有 PCM，且不超上限 */
        tal_fclose(f);
        return NULL;
    }
    buf = (uint8_t *)tal_psram_malloc((uint32_t)fsz);
    if (NULL == buf) {
        tal_fclose(f);
        return NULL;
    }
    got = tal_fread(buf, fsz, f);
    tal_fclose(f);
    if (got != fsz) { /* 半截文件：以实读为准，太短则放弃 */
        if (got <= 44) {
            tal_psram_free(buf);
            return NULL;
        }
    }
    *out_len = (size_t)got;
    return buf;
}

/** 写转写文本到 <同名>.txt（UTF-8 纯文本）。失败返回 false */
static bool txt_write(const char *wav_name, const char *text)
{
    char path[128];
    TUYA_FILE f = NULL;
    size_t w = 0;

    txt_path_of(wav_name, path, sizeof(path));
    f = tal_fopen(path, "w");
    if (NULL == f) {
        return false;
    }
    w = tal_fwrite((void *)text, (int)strlen(text), f);
    tal_fclose(f);
    return (w == strlen(text));
}

/** 读 <同名>.txt 前若干字用于朗读；返回实读字节数（0=失败/空）。
 *
 * 按【完整 UTF-8 字符】截断：上限同时受两个约束——
 *   - 字节：GW_TTS_TEXT_MAX（600B，≈200 汉字，服务端上限）；
 *   - 字符：GW_TTS_CHAR_MAX（200 字，服务端口径，纯 ASCII 时 200 字只有 200B，
 *     字节上限拦不住，故必须按字符数也拦一道）。
 * 原实现按字节截（tal_fread 读满 cap），可能把多字节汉字切成半个，写进
 * JSON 后服务端 json.loads 失败报"文本不能为空"（实测已复现）。 */
static size_t txt_read_head(const char *wav_name, char *out, size_t cap)
{
    char path[128];
    TUYA_FILE f = NULL;
    size_t got = 0;
    size_t bytes = 0;
    size_t chars = 0;
    size_t i = 0;
    size_t lim = 0;

    out[0] = '\0';
    txt_path_of(wav_name, path, sizeof(path));
    f = tal_fopen(path, "r");
    if (NULL == f) {
        return 0;
    }
    /* 读满 cap-1 字节（留 NUL）；后面按完整字符再截，绝不写半截多字节 */
    lim = (cap > 1) ? (cap - 1) : 0;
    if (0 == lim) {
        tal_fclose(f);
        return 0;
    }
    got = tal_fread(out, (int)lim, f);
    tal_fclose(f);
    /* 截掉尾部 NUL/换行：TTS 文本不含控制符 */
    while (got > 0 && (out[got - 1] == '\0' || out[got - 1] == '\n' || out[got - 1] == '\r')) {
        got--;
    }
    /* 逐字符走一遍：遇到"剩余空间放不下这个字符"或"字符数到上限"就停，
     * 保证 out 永远是完整 UTF-8（不写半截多字节）。
     * 两个上限都查：bytes（服务端 200 字≈600B 的字节口径）与 chars
     * （纯 ASCII 时 200 字只有 200B，字节上限拦不住，必须按字拦）。 */
    while (i < got) {
        unsigned char c = (unsigned char)out[i];
        size_t len = 1;

        if (0 != (c & 0x80)) {
            if ((c & 0xE0) == 0xC0) {
                len = 2;
            } else if ((c & 0xF0) == 0xE0) {
                len = 3;
            } else if ((c & 0xF8) == 0xF0) {
                len = 4;
            } else {
                break; /* 孤立续字节/非法首字节：截到这里为止 */
            }
        }
        if (i + len > got) {
            break; /* 文件被截在半字符处：不写半截 */
        }
        if (chars >= GW_TTS_CHAR_MAX) {
            break; /* 字符数到服务端上限 */
        }
        if (bytes + len > GW_TTS_TEXT_MAX) {
            break; /* 字节到上限（防越界写） */
        }
        bytes += len;
        chars++;
        i += len;
    }
    out[bytes] = '\0';
    return bytes;
}

/** 释放在途/在播的 TTS PCM 所有权（停轮询+页面销毁统一出口） */
static void gw_release_inflight(void)
{
    if (NULL != g_pcm) {
        /* PCM 可能正被 audio_app 播放（同步 memcpy 已拷走，此处释放安全）；
         * 只停 TTS 自己占着的喇叭（按 owner 释放，避免误杀抢占 TTS 的铃声），
         * 再还 PSRAM */
        arb_release(ARB_SRC_TTS);
        tal_psram_free(g_pcm);
        g_pcm = NULL;
        g_pcm_len = 0;
        g_tts_deadline = 0;
    }
    g_kind = GM_IDLE;
    g_name[0] = '\0';
    g_gen = 0;
    g_asr_gen = 0;
}

/** 动作行按钮灰置同步：网关不可用 或 有在途任务 时转写/朗读禁用 */
static void action_btns_sync(void)
{
    bool busy = (GM_IDLE != g_kind);
    bool en = g_avail && !busy;

    if (NULL != s_btn_asr) {
        ui_ds_btn_set_enabled(s_btn_asr, en);
    }
    if (NULL != s_btn_tts) {
        ui_ds_btn_set_enabled(s_btn_tts, en);
    }
}

/** 播放高亮恢复：按名在列表组件里找回 item（重建后指针失效，禁按旧指针高亮） */
static void playing_highlight_by_name(const char *name)
{
    if (NULL == s_list || NULL == name || '\0' == name[0]) {
        return;
    }
    for (int i = 0; i < s_count; i++) {
        const ui_ds_list_item_t *it = ui_ds_list_item(s_list, i);
        const VOICE_MEMO_ITEM_T *m = (NULL != it) ? (const VOICE_MEMO_ITEM_T *)it->ud : NULL;

        if (NULL != m && 0 == strcmp(m->name, name)) {
            snprintf(s_playing_name, sizeof(s_playing_name), "%s", name);
            ui_ds_list_set_active(s_list, it);
            return;
        }
    }
    s_playing_name[0] = '\0'; /* 条目已不在（被删/刷新丢失）：清跟踪 */
}

/* ---------- 动作行回调（播放/转写/朗读/停止） ---------- */

static void row_play_cb(void *ud)
{
    (void)ud;
    if ('\0' == s_sel_name[0]) {
        ui_ds_page_status(s_pg, "先点一条录音再操作", UI_DS_ST_WARN);
        return;
    }
    /* 复用 row_click 的播放分支：直接按名打开（不再经组件 item 指针，避免跨帧悬垂） */
    {
        int rt = voice_memo_play_open(s_sel_name);

        if (0 == rt) {
            snprintf(s_playing_name, sizeof(s_playing_name), "%s", s_sel_name);
            playing_highlight_by_name(s_sel_name);
            ui_ds_page_status(s_pg, "回放中…", UI_DS_ST_ACCENT);
        } else if (OPRT_NOT_SUPPORTED == rt) {
            ui_ds_page_status(s_pg, "文件不支持（非本机录音格式）", UI_DS_ST_WARN);
        } else if (OPRT_MALLOC_FAILED == rt) {
            ui_ds_page_status(s_pg, "内存不足，无法回放", UI_DS_ST_ERR);
        } else if (voice_memo_recording()) {
            ui_ds_page_status(s_pg, "录音中，先点「停止」再播放", UI_DS_ST_WARN);
        } else {
            ui_ds_page_status(s_pg, "读取失败，文件或卡异常", UI_DS_ST_ERR);
        }
    }
}

/* G2 ASR 转文字：读 WAV 到 PSRAM → 校验头 → gw_asr → poll 取文本存 .txt */
static void row_asr_cb(void *ud)
{
    (void)ud;
    if (GM_IDLE != g_kind) {
        ui_ds_page_status(s_pg, "网关忙，稍后再试", UI_DS_ST_WARN);
        return;
    }
    if (!g_avail) {
        ui_ds_page_status(s_pg, "网关不可用，请先到设置页测连", UI_DS_ST_WARN);
        return;
    }
    if (voice_memo_recording()) {
        ui_ds_page_status(s_pg, "录音中，先停止再转写", UI_DS_ST_WARN);
        return;
    }
    if ('\0' == s_sel_name[0]) {
        ui_ds_page_status(s_pg, "先点一条录音再转写", UI_DS_ST_WARN);
        return;
    }
    {
        uint8_t *wav = NULL;
        size_t wlen = 0;
        int rt = 0;
        uint32_t gen = 0;

        wav = wav_read(s_sel_name, &wlen);
        if (NULL == wav) {
            ui_ds_page_status(s_pg, "读取录音失败或文件过大", UI_DS_ST_ERR);
            return;
        }
        rt = gw_asr(wav, wlen, &gen);
        /* gw_asr 已在提交时把 WAV 拷进模块自有 PSRAM，本缓冲可还（契约 §3） */
        tal_psram_free(wav);
        if (0 == rt) {
            g_kind = GM_KIND_ASR;
            snprintf(g_name, sizeof(g_name), "%s", s_sel_name);
            g_asr_gen = gen;
            ui_ds_page_status(s_pg, "转写中…", UI_DS_ST_ACCENT);
            action_btns_sync();
        } else if (-2 == rt) {
            ui_ds_page_status(s_pg, "请先在设置页填网关地址", UI_DS_ST_WARN);
        } else { /* -1：忙（并发兜底，理论已被 g_kind 拦住） */
            ui_ds_page_status(s_pg, "网关忙，稍后再试", UI_DS_ST_WARN);
        }
    }
}

/* G1 TTS 朗读：读 <同名>.txt 前 200 字（按完整 UTF-8 字符截）→ gw_tts → poll 取 PCM 播放 */
static void row_tts_cb(void *ud)
{
    (void)ud;
    if (GM_IDLE != g_kind) {
        ui_ds_page_status(s_pg, "网关忙，稍后再试", UI_DS_ST_WARN);
        return;
    }
    if (!g_avail) {
        ui_ds_page_status(s_pg, "网关不可用，请先到设置页测连", UI_DS_ST_WARN);
        return;
    }
    if ('\0' == s_sel_name[0]) {
        ui_ds_page_status(s_pg, "先点一条录音再朗读", UI_DS_ST_WARN);
        return;
    }
    if (!transcribed(s_sel_name)) {
        ui_ds_page_status(s_pg, "先转文字再朗读", UI_DS_ST_WARN);
        return;
    }
    {
        char text[GW_TTS_TEXT_MAX + 1];
        size_t tn = 0;
        int rt = 0;
        uint32_t gen = 0;

        tn = txt_read_head(s_sel_name, text, sizeof(text));
        if (0 == tn) {
            ui_ds_page_status(s_pg, "转写文本为空，无法朗读", UI_DS_ST_WARN);
            return;
        }
        rt = gw_tts(text, &gen);
        if (0 == rt) {
            g_kind = GM_KIND_TTS;
            snprintf(g_name, sizeof(g_name), "%s", s_sel_name);
            g_gen = gen;
            ui_ds_page_status(s_pg, "生成语音中…", UI_DS_ST_ACCENT);
            action_btns_sync();
        } else if (-2 == rt) {
            ui_ds_page_status(s_pg, "请先在设置页填网关地址", UI_DS_ST_WARN);
        } else { /* -1：文本过长/忙 */
            ui_ds_page_status(s_pg, "文本过长或网关忙", UI_DS_ST_WARN);
        }
    }
}

/* "播放"钮的停止形态（r7a 并钮）：停备忘录回放 + 停 TTS 在播 PCM（两路都停） */
static void row_stop2_cb(void *ud)
{
    (void)ud;
    voice_memo_play_stop();
    if ('\0' != s_playing_name[0]) {
        playing_highlight_sync();
    }
    if (NULL != g_pcm) {
        gw_release_inflight();
    }
    ui_ds_page_status(s_pg, "已停止", UI_DS_ST_DIM);
    lv_bar_set_value(s_bar, 0, LV_ANIM_OFF);
}

/* ---------- 列表 ---------- */

static void refresh_list(void)
{
    char keep_name[32] = {0}; /* 刷新后回放中的条目仍在：按名恢复高亮 */
    char cap[48];
    uint32_t bytes = 0;
    int n = 0;
    int rt = 0;

    if (NULL == s_list) {
        return;
    }

    /* 回放跟踪恢复：组件 item 指针即将失效，先把名字留底 */
    if ('\0' != s_playing_name[0]) {
        snprintf(keep_name, sizeof(keep_name), "%s", s_playing_name);
    }
    playing_highlight_sync();

    s_count = 0;
    rt = voice_memo_refresh(s_items, MEMO_LIST_MAX, &n, &bytes);
    s_count = (0 == rt) ? n : 0;

    /* 容量头（列表副头行）：条数 + 目录实际占用 */
    snprintf(cap, sizeof(cap), "共 %d 条 · %uK", s_count, (unsigned)((bytes + 1023) / 1024));
    ui_ds_list_head_set(s_list, cap);

    if (0 != rt) {
        ui_ds_list_set_empty_text(s_list, "无 TF 卡，备忘录不可用");
        ui_ds_list_set_items(s_list, NULL, 0);
        ui_ds_page_status(s_pg, "存储不可用", UI_DS_ST_ERR);
        return;
    }
    ui_ds_list_set_empty_text(s_list, "暂无录音，点「录音」开始");

    for (int i = 0; i < s_count && i < MEMO_LIST_MAX; i++) {
        item_when(&s_items[i], s_when[i], sizeof(s_when[i]));
        item_dur(&s_items[i], s_dur[i], sizeof(s_dur[i]));
        /* v0.13：已转写的行副文本扩为"时长 · 已转写"（宽度 320 取舍：主文本保
         * 时刻、副文本标状态；首行摘要在打开/转写后由状态行呈现，副文本不再塞） */
        if (transcribed(s_items[i].name)) {
            char dur[16];

            item_dur(&s_items[i], dur, sizeof(dur));
            snprintf(s_dur[i], sizeof(s_dur[i]), "%s · 已转写", dur);
        }
        s_rows_ui[i].text = s_when[i];
        s_rows_ui[i].right = s_dur[i];
        s_rows_ui[i].danger_del = true;
        s_rows_ui[i].ud = &s_items[i];
    }
    ui_ds_list_set_items(s_list, s_rows_ui, s_count);

    /* 回放中的条目按名字找回 item，恢复高亮（保存新录音后列表重建的场景） */
    playing_highlight_by_name(keep_name);
}

/* ---------- 删除确认弹窗（danger 型） ---------- */

static void del_ok_cb(void *ud)
{
    (void)ud;

    /* 弹窗已由组件先关（on_ok 先关弹窗再执行业务，settings 先例）。
     * s_del_name 是打开弹窗那一刻的名字快照：弹窗期间 timer 的录满自动保存
     * 可能重建过列表，按名删不会错行（G2 教训） */
    if ('\0' != s_del_name[0]) {
        int rt = voice_memo_delete(s_del_name);

        if (0 != rt) {
            ui_ds_page_status(s_pg, "删除失败", UI_DS_ST_ERR);
            PR_ERR("memo delete %s failed: %d", s_del_name, rt);
        } else {
            ui_ds_page_status(s_pg, "已删除", UI_DS_ST_OK);
            /* 正在回放的就是这条：按名比对后再停（s_playing_name 指的已不是
             * 同一条的情形也被此守卫覆盖） */
            if (0 == strcmp(s_playing_name, s_del_name)) {
                voice_memo_play_stop();
                playing_highlight_sync();
            }
        }
    }
    /* 删掉的正是选中行：清选中名，动作行按钮回灰置态（在清 s_del_name 前比对） */
    if ('\0' != s_sel_name[0] && 0 == strcmp(s_sel_name, s_del_name)) {
        s_sel_name[0] = '\0';
    }
    s_del_name[0] = '\0';
    refresh_list();
}

static void del_cancel_cb(void *ud)
{
    (void)ud;
    s_del_name[0] = '\0';
}

/* ---------- 录音挽留（波 2c 严重项修复，组件化版） ----------
 * 两条退出路径分流处理：
 *   - 返回键（back_gate 可拦截导航）：RECORDING 态弹"正在录音，返回将丢弃？"
 *     确认（danger 型），"丢弃"=危险红停录不落盘并继续导航 / "留下"=只关弹窗
 *     留在本页（遮罩点击/取消同语义）；
 *   - 切 tab / 启动器跳转（on_hide，注册表机制不可取消导航）：自动保存——
 *     录音数据还在 audio_app 缓冲，走 rec_stop_save 的 READY 态落盘路径，
 *     "切走即自动保存"比弹窗更安全（无导航可拦，挽留无从谈起）。
 * 与 on_hide 的旧注释取舍：落盘确属长阻塞 IO（约 100~300ms，LVGL 线程），
 * 但只发生在"用户主动切走且正在录音"这一低频沿上，一次性的可感知卡顿
 * 远比白丢 10s 录音可接受——旧版"切走即丢弃内存录音"行为废止。 */

/* 挽留弹窗"丢弃"：停录音（数据不落盘，同旧 on_hide 行为）并继续导航。
 * 只在 RECORDING 态才丢——弹窗开着时录满自动停可能已落盘，此时不得删文件。
 * （on_ok 先关弹窗再执行业务：组件 settings 先例） */
static void back_discard_ok_cb(void *ud)
{
    (void)ud;

    if (voice_memo_recording()) {
        audio_app_stop_rec(); /* 丢弃：内存录音不落盘 */
    }
    ui_app_launch(UI_APP_ID_LAUNCHER);
}

/* 返回键拦截器（shell 返回语义前的闸门）：录音中弹挽留弹窗并拦下导航，
 * 其余放行（→ 启动器，on_hide 由注册表链自然执行） */
static bool back_gate_cb(void)
{
    static const ui_ds_modal_cfg_t k_dlg = {
        .title = "正在录音，返回将丢弃？",
        .msg = "「留下」继续录音，「丢弃」放弃本条",
        .ok_text = "丢弃",
        .danger = true, /* 危险动作红色识别（§6.2-B3）；确认钮=丢弃 */
        .on_ok = back_discard_ok_cb,
        .on_cancel = NULL, /* "留下"：只关弹窗留在本页 */
        .ud = NULL,
    };

    if (voice_memo_recording()) {
        ui_ds_modal_open(s_pg, &k_dlg);
        return false; /* 已处理：拦截默认导航 */
    }
    return true; /* 放行：shell 执行 BACK_LAUNCHER */
}

/* ---------- 列表事件（组件回调：item 指针本体，禁 index） ---------- */

static void row_click_cb(const ui_ds_list_item_t *it)
{
    const VOICE_MEMO_ITEM_T *m = (const VOICE_MEMO_ITEM_T *)it->ud;
    int rt = 0;

    if (NULL == m) {
        return;
    }
    /* 记录选中行名（动作行转写/朗读/删除的作用对象；与是否开始回放无关） */
    snprintf(s_sel_name, sizeof(s_sel_name), "%s", m->name);
    if (0 == strcmp(m->name, s_playing_name) && voice_memo_play_active()) {
        voice_memo_play_stop(); /* 再点同一条 = 停止 */
        playing_highlight_sync();
        ui_ds_page_status(s_pg, "已停止回放", UI_DS_ST_DIM);
        return;
    }

    rt = voice_memo_play_open(m->name);
    if (0 == rt) {
        snprintf(s_playing_name, sizeof(s_playing_name), "%s", m->name);
        ui_ds_list_set_active(s_list, it);
        ui_ds_page_status(s_pg, "回放中…", UI_DS_ST_ACCENT);
    } else if (OPRT_NOT_SUPPORTED == rt) {
        ui_ds_page_status(s_pg, "文件不支持（非本机录音格式）", UI_DS_ST_WARN);
        playing_highlight_sync();
    } else if (OPRT_MALLOC_FAILED == rt) {
        ui_ds_page_status(s_pg, "内存不足，无法回放", UI_DS_ST_ERR);
        playing_highlight_sync();
    } else if (voice_memo_recording()) {
        /* play_open 因录音占用而拒绝：与文件/卡故障区分开（录音中点行播） */
        ui_ds_page_status(s_pg, "录音中，先点「停止」再播放", UI_DS_ST_WARN);
        playing_highlight_sync();
    } else {
        ui_ds_page_status(s_pg, "读取失败，文件或卡异常", UI_DS_ST_ERR);
        playing_highlight_sync();
    }
}

static void row_del_cb(const ui_ds_list_item_t *it)
{
    const VOICE_MEMO_ITEM_T *m = (const VOICE_MEMO_ITEM_T *)it->ud;
    static const ui_ds_modal_cfg_t k_dlg = {
        .title = "删除这条录音？",
        .msg = s_del_msg, /* 点删时先写快照（见下），弹窗读的是同一缓冲 */
        .ok_text = "确定",
        .danger = true,   /* 删除一律 danger 型（§4.1 列表型规范） */
        .on_ok = del_ok_cb,
        .on_cancel = del_cancel_cb,
        .ud = NULL,
    };

    if (NULL == m) {
        return;
    }
    snprintf(s_del_name, sizeof(s_del_name), "%s", m->name); /* 名字快照，见声明处 */
    /* 弹窗次行 = 快照的格式化显示（原"时刻 · 时长"形态，弹窗期间组件引用
     * s_del_msg，持久缓冲） */
    {
        char when[24];
        char dur[16];

        item_when(m, when, sizeof(when));
        item_dur(m, dur, sizeof(dur));
        snprintf(s_del_msg, sizeof(s_del_msg), "%s  %s", when, dur);
    }
    ui_ds_modal_open(s_pg, &k_dlg);
}

/* ---------- 按钮行 ---------- */

static void rec_cb(void *user_data)
{
    (void)user_data;

    if (FS_APP_STORAGE_TF != fs_app_storage()) {
        ui_ds_page_status(s_pg, "未插 TF 卡，无法保存录音", UI_DS_ST_WARN);
        return;
    }
    if (voice_memo_recording()) {
        /* 防重入：audio_app_start_rec 不拒绝 RECORDING 态，重复点会把已录
         * 数据清零重录，必须在这里拦 */
        ui_ds_page_status(s_pg, "已在录音中", UI_DS_ST_WARN);
        return;
    }

    {
        int rt = voice_memo_rec_start();

        if (0 != rt) {
            ui_ds_page_status(s_pg, "录音失败（回放中或音频未就绪）", UI_DS_ST_ERR);
        }
    }
}

static void stop_rec_cb(void *user_data)
{
    (void)user_data;

    /* 波 2a：非录音态按钮已切禁用态（timer 翻转沿），此处守卫兜底双保险 */
    if (!voice_memo_recording()) {
        return;
    }

    {
        char name[32] = {0};
        int rt = voice_memo_rec_stop_save(name, sizeof(name));

        if (0 == rt) {
            ui_ds_page_status(s_pg, "已保存", UI_DS_ST_OK);
            /* 手动路径已落盘：把 prev 同步到当前态。否则 200ms 后 timer 看到余
             * RECORDING→READY"翻转沿"会再走一次 rec_stop_save（守卫放宽后能
             * 过），重复落盘一条副本并覆盖"已保存"提示 */
            s_rec_prev = audio_app_state();
            /* 转写完成事件预留（v0.13 转写功能，本波只立占位不接线）：
             * 转写落地后，这里（落盘成功沿）与 memo_timer_cb 的录满自动停
             * 成功分支各 post 一条全局事件：
             *   ui_notify_post(UI_NOTIFY_DONE, "转写完成", UI_APP_ID_MEMO);
             * "转写完成"四字已逐字核对 lv_font_cjk_16 字表，文案可直接用 */
        } else if (FS_APP_STORAGE_TF != fs_app_storage()) {
            ui_ds_page_status(s_pg, "未插 TF 卡，录音已丢弃", UI_DS_ST_ERR);
        } else {
            ui_ds_page_status(s_pg, "保存失败（卡满或写卡出错）", UI_DS_ST_ERR);
        }
        refresh_list();
    }
}

/* 页头主操作槽"刷新"（primary_cb 签名 void(*)(void)）：转发 refresh_list 并置
 * 状态行，行为与原按钮行"刷新"一致 */
static void primary_refresh_cb(void)
{
    refresh_list();
    ui_ds_page_status(s_pg, "已刷新", UI_DS_ST_DIM);
}

/* 主按钮"录音/停止"一体：按录音态分流（录音中=停录落盘，否则=起录） */
static void rec_main_cb(void *user_data)
{
    (void)user_data;
    if (voice_memo_recording()) {
        stop_rec_cb(NULL);
    } else {
        rec_cb(NULL);
    }
}

/* "播放"按钮一体：回放或 TTS 在播时是"停止"（停回放+释放 TTS），否则"播放" */
static void play_main_cb(void *user_data)
{
    (void)user_data;
    if (voice_memo_play_active() || NULL != g_pcm) {
        row_stop2_cb(NULL);
    } else {
        row_play_cb(NULL);
    }
}

/* ---------- 周期任务 ---------- */

/* TTS 播放提交（v0.13 整改 2-C）：经统一仲裁，TTS 优先级高于白噪音/提示音，
 * 白噪音在播时会抢占（修掉"噪音下朗读必失败"）；遇更高/等权在播返回 BUSY，
 * 由 gw_poll 在 g_tts_deadline 内下一拍重试（修掉"TTS 不重试"）。
 * @return ARB_OK 已起播；ARB_BUSY 稍后再试；ARB_ERR 永久失败（已释放 PCM） */
static int tts_try_submit(void)
{
    int rt;

    if (NULL == g_pcm || 0 == g_pcm_len) {
        return ARB_ERR;
    }
    rt = arb_request(ARB_SRC_TTS, ARB_PRIO_TTS, g_pcm, (uint32_t)g_pcm_len, 100, NULL, NULL);
    if (ARB_OK == rt) {
        g_tts_deadline = 0; /* 已起播：不再走"等通道"重试（避免被抢占后整个重播） */
    } else if (ARB_ERR == rt) {
        /* 参数/超长等永久失败：释放所有权并提示，不再重试 */
        tal_psram_free(g_pcm);
        g_pcm = NULL;
        g_pcm_len = 0;
        g_tts_deadline = 0;
        if (NULL != s_pg) {
            ui_ds_page_status(s_pg, "播放语音失败", UI_DS_ST_ERR);
        }
    }
    return rt;
}

/* v0.13 网关轮询（LVGL 线程，memo_timer 节流调用）：取 gw_available 灰置 +
 * 在途任务 DONE/ERROR 收尾。DONE 取数据（ASR 存 txt / TTS 取 PCM 播放），
 * 播完由本函数检测 audio_app 离开 PLAYING 再释放 PSRAM（不碰工作线程）。 */
static void gw_poll(void)
{
    static uint32_t s_last_poll = 0;
    uint32_t now = (uint32_t)tal_system_get_millisecond();
    gw_status_t st;

    if (NULL == s_pg) {
        return;
    }
    /* 节流：200ms timer 内每 GW_POLL_MS 查一次快照（省锁） */
    if ((int32_t)(now - s_last_poll) < GW_POLL_MS && GM_IDLE == g_kind) {
        return;
    }
    s_last_poll = now;

    /* v0.13 2-C：TTS PCM 已取得但尚未起播（首次被 BUSY 或中途让路）→ 重试提交。
     * 仅当通道空闲（非 PLAYING）才重试，避免与自己的在播混淆；超时则放弃。 */
    if (GM_KIND_TTS == g_kind && NULL != g_pcm && 0 != g_tts_deadline &&
        AUDIO_APP_PLAYING != audio_app_state()) {
        int srt = tts_try_submit();

        if (ARB_OK == srt) {
            ui_ds_page_status(s_pg, "朗读中…", UI_DS_ST_ACCENT);
            return; /* 已起播：等播完由下面空闲分支释放 */
        }
        if (ARB_BUSY == srt && (int32_t)(now - g_tts_deadline) < 0) {
            return; /* 通道被更高优先级短暂占用：下一拍再试 */
        }
        /* 超时仍被占用：放弃这一次朗读（PCM 已由 tts_try_submit/下面释放） */
        if (NULL != g_pcm) {
            tal_psram_free(g_pcm);
            g_pcm = NULL;
            g_pcm_len = 0;
            g_tts_deadline = 0;
        }
        ui_ds_page_status(s_pg, "音频通道忙，朗读取消", UI_DS_ST_WARN);
        gw_release_inflight();
        action_btns_sync();
        return;
    }

    /* 在途任务：先查状态机（DONE/ERROR 才收尾，BUSY 每拍只刷按钮态） */
    if (GM_IDLE != g_kind) {
        gw_status(&st);
        if (GW_BUSY == st.state) {
            return; /* 仍在跑 */
        }
        /* 任务已定：分类取数 */
        if (GW_ERROR == st.state) {
            const char *e = ('\0' != st.err_text[0]) ? st.err_text : "网关出错";

            ui_ds_page_status(s_pg, e, UI_DS_ST_ERR);
            if (GM_KIND_TTS == g_kind && NULL != g_pcm) {
                /* 理论不会走到（PCM 只在 DONE 后 take），防御释放 */
                arb_release(ARB_SRC_TTS);
                tal_psram_free(g_pcm);
                g_pcm = NULL;
                g_pcm_len = 0;
                g_tts_deadline = 0;
            }
            gw_ack();
            g_kind = GM_IDLE;
            g_name[0] = '\0';
            action_btns_sync();
            refresh_list();
            return;
        }
        /* DONE：按类型过滤取数 */
        if (GM_KIND_ASR == g_kind && GW_TASK_ASR == st.type) {
            char txt[GW_TXT_CAP];

            if (gw_asr_text(txt, sizeof(txt), g_asr_gen)) {
                if (txt_write(g_name, txt)) {
                    ui_ds_page_status(s_pg, "转写完成，已保存", UI_DS_ST_OK);
                } else {
                    ui_ds_page_status(s_pg, "转写成功，存文件失败", UI_DS_ST_ERR);
                }
            } else {
                ui_ds_page_status(s_pg, "取转写结果失败", UI_DS_ST_ERR);
            }
            gw_ack();
            g_kind = GM_IDLE;
            g_name[0] = '\0';
            action_btns_sync();
            refresh_list(); /* 行副文本刷新为"时长 · 已转写" */
            return;
        }
        if (GM_KIND_TTS == g_kind && GW_TASK_TTS == st.type) {
            uint8_t *pcm = NULL;
            size_t plen = 0;

            if (gw_tts_pcm_take(&pcm, &plen, g_gen) && NULL != pcm && plen > 0) {
                int prt;

                /* 所有权先移交，再由仲裁提交：BUSY 时可跨拍重试，不丢 PCM */
                g_pcm = pcm;
                g_pcm_len = plen;
                g_tts_deadline = now + 5000; /* 最多等 5s 等通道空出来 */
                gw_ack();
                prt = tts_try_submit();
                if (ARB_OK == prt) {
                    ui_ds_page_status(s_pg, "朗读中…", UI_DS_ST_ACCENT);
                } else if (ARB_BUSY == prt) {
                    ui_ds_page_status(s_pg, "等待音频通道…", UI_DS_ST_ACCENT);
                } /* ARB_ERR 已在 tts_try_submit 内释放并提示 */
            } else {
                ui_ds_page_status(s_pg, "取语音失败", UI_DS_ST_ERR);
                gw_ack();
            }
            /* g_kind 保持 GM_KIND_TTS 直到 PCM 播完/超时才清 */
            return;
        }
        /* 类型不匹配（残留/异常）：直接收尾 */
        gw_ack();
        g_kind = GM_IDLE;
        g_name[0] = '\0';
        action_btns_sync();
        return;
    }

    /* 空闲：检测 TTS 在播 PCM 是否已结束（audio_app 离开 PLAYING → 释放） */
    if (NULL != g_pcm && AUDIO_APP_PLAYING != audio_app_state()) {
        tal_psram_free(g_pcm);
        g_pcm = NULL;
        g_pcm_len = 0;
        g_tts_deadline = 0;
        g_kind = GM_IDLE;
        g_name[0] = '\0';
        ui_ds_page_status(s_pg, "朗读结束", UI_DS_ST_DIM);
        lv_bar_set_value(s_bar, 0, LV_ANIM_OFF);
    }

    /* 刷新可用缓存 + 动作行按钮灰置 */
    {
        bool av = gw_available();

        if (av != g_avail) {
            g_avail = av;
            action_btns_sync();
        }
    }
}

static void memo_timer_cb(lv_timer_t *t)
{
    (void)t;

    char buf[64];
    uint32_t el = 0;
    uint32_t total = 0;

    if (!s_visible || NULL == s_pg) {
        return;
    }

    /* v0.13：网关轮询（在途任务收尾 + TTS PCM 释放 + 可用态灰置），最先跑 */
    gw_poll();

    /* 录满自动停（audio_app 回调里置 READY）：捕获翻转沿自动落盘，
     * 用户不需要再点一次停止 */
    {
        AUDIO_APP_STATE_E st = audio_app_state();

        if (AUDIO_APP_RECORDING == s_rec_prev && AUDIO_APP_RECORDING != st &&
            s_visible) {
            char name[32] = {0};
            int rt = voice_memo_rec_stop_save(name, sizeof(name));

            if (0 == rt) {
                ui_ds_page_status(s_pg, "录满 10 秒，已自动保存", UI_DS_ST_OK);
                refresh_list(); /* 只有真落了盘才重建列表 */
                /* 转写完成事件预留：占位说明见 stop_rec_cb 成功分支（v0.13） */
            } else {
                /* 保存失败不 refresh_list：目录里没有新文件，重建列表毫无意义，
                 * 反而可能用"存储不可用"等文案把失败提示盖掉 */
                ui_ds_page_status(s_pg, "录音已停止，保存失败", UI_DS_ST_ERR);
            }
        }
        s_rec_prev = st;
    }

    /* 按钮形态同步（只在变化沿 set，文案+样式都相同时不重复刷组件）：
     * 主按钮 录音(DANGER)↔停止(MUTED)；"播放"钮 播放(SECONDARY)↔停止(MUTED)。
     * 两"停止"不会同时出现（录音时不能播放、播放时不能录音），无需互斥处理 */
    {
        bool rec_stop = voice_memo_recording();
        bool play_stop = (voice_memo_play_active() || NULL != g_pcm);

        if (rec_stop != s_btn_rec_stop) {
            s_btn_rec_stop = rec_stop;
            ui_ds_btn_set_text(s_btn_rec, rec_stop ? "停止" : "录音");
            ui_ds_btn_set_style(s_btn_rec, rec_stop ? UI_DS_BTN_MUTED : UI_DS_BTN_DANGER);
        }
        if (play_stop != s_btn_play_stop) {
            s_btn_play_stop = play_stop;
            ui_ds_btn_set_text(s_btn_play, play_stop ? "停止" : "播放");
            ui_ds_btn_set_style(s_btn_play, play_stop ? UI_DS_BTN_MUTED : UI_DS_BTN_SECONDARY);
        }
    }

    /* 录音状态行 */
    if (voice_memo_recording()) {
        uint32_t ms = voice_memo_rec_ms();

        snprintf(buf, sizeof(buf), "录音 %u.%us / 10.0s", (unsigned)(ms / 1000),
                 (unsigned)((ms / 100) % 10));
        ui_ds_page_status(s_pg, buf, UI_DS_ST_ERR);
        lv_bar_set_value(s_bar, 0, LV_ANIM_OFF); /* 录音期间进度条归零 */
        return;
    }

    /* 回放进度（估算值，结束以 play_active 翻 false 为准） */
    if (voice_memo_play_progress(&el, &total)) {
        snprintf(buf, sizeof(buf), "回放 %u.%us / %u.%us", (unsigned)(el / 1000),
                 (unsigned)((el / 100) % 10), (unsigned)(total / 1000),
                 (unsigned)((total / 100) % 10));
        ui_ds_page_status(s_pg, buf, UI_DS_ST_ACCENT);
        lv_bar_set_value(s_bar, (0 == total) ? 0 : (int32_t)(el * 100 / total), LV_ANIM_OFF);
        return;
    }

    if ('\0' != s_playing_name[0]) {
        /* 播放刚结束：收尾高亮与状态 */
        playing_highlight_sync();
        lv_bar_set_value(s_bar, 0, LV_ANIM_OFF);
        ui_ds_page_status(s_pg, "回放结束", UI_DS_ST_DIM);
    }
}

/* ---------- 对外（M1 注册表四件套） ---------- */

void ui_memo_create(lv_obj_t *parent)
{
    ui_ds_page_cfg_t page_cfg = {0};
    ui_ds_list_cfg_t list_cfg = {0};
    lv_obj_t *body = NULL;

    if (NULL != s_pg) {
        return; /* 重复 create 防御（注册表机制下不应发生） */
    }

    /* 页骨架：标题/右上返回/内容区/底部状态行全部组件拥有。
     * 返回语义 BACK_LAUNCHER（按需页→启动器，on_hide 由注册表链自然执行）；
     * back_gate 承接录音挽留弹窗（返回键可拦截导航） */
    page_cfg.title = "备忘录";
    page_cfg.back = UI_DS_BACK_LAUNCHER;
    page_cfg.back_gate = back_gate_cb;
    page_cfg.status0 = "空闲  最长 10 秒";
    page_cfg.primary_text = "刷新"; /* 页头主操作槽：原按钮行"刷新"上收（r7a） */
    page_cfg.primary_cb = primary_refresh_cb;
    s_pg = ui_ds_page_shell(parent, &page_cfg);
    body = ui_ds_page_body(s_pg);

    /* 列表：行高/按下态/空态/行内删钮/副头行（容量头）组件化。
     * 几何（r7a）：body(320x332) 内 (12,0,296,204)，可见约 6 行 */
    list_cfg.empty_text = "暂无录音，点「录音」开始";
    list_cfg.head_text = "共 0 条 · 0K";
    /* 列表几何（body 320x332）。自上而下：列表 0..204、进度条 212..224、
     * 主按钮 236..276、动作行 284..324——整行落在 body 的 332 以内；
     * "刷新"已上收页头主操作槽，原两行 7 键收敛为 1 主钮 + 1 行 3 键 */
    list_cfg.on_click = row_click_cb;
    list_cfg.on_del = row_del_cb;
    s_list = ui_ds_list(s_pg, body, 12, 0, 296, 204, &list_cfg);

    /* 回放进度条（body 内自摆，只读） */
    s_bar = lv_bar_create(body);
    lv_obj_set_pos(s_bar, 12, 212);
    lv_obj_set_size(s_bar, 296, 12);
    lv_bar_set_range(s_bar, 0, 100);
    lv_bar_set_value(s_bar, 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(s_bar, lv_color_hex(UI_COL_CARD), 0);
    lv_obj_set_style_bg_color(s_bar, lv_color_hex(UI_COL_PRIMARY), LV_PART_INDICATOR);

    /* 主按钮（r7a 精简）：未录音呈"录音" DANGER，录音中切"停止" MUTED，
     * 一体一回调（rec_main_cb 按态分流）；形态由 on_show 首帧 + timer 沿触发
     * 维护（缓存比较，没变不重刷组件） */
    s_btn_rec = ui_ds_btn_at(body, 12, 236, 296, "录音", UI_DS_BTN_DANGER, rec_main_cb);

    /* 动作行 3 键（y=284，92x40 达触控下限）：播放 / 转写 / 朗读——对选中行
     * (s_sel_name)操作。转写/朗读按 gw_available + 在途任务灰置
     * （action_btns_sync，timer 维护）；"播放"钮在回放/TTS 在播时切"停止"
     * MUTED（play_main_cb 分流），原第二个"停止"钮并入（r7a），恒可点
     * （本地播放不依赖网关） */
    s_btn_play = ui_ds_btn_at(body, 12, 284, 92, "播放", UI_DS_BTN_SECONDARY, play_main_cb);
    s_btn_asr = ui_ds_btn_at(body, 114, 284, 92, "转写", UI_DS_BTN_SECONDARY, row_asr_cb);
    ui_ds_btn_set_enabled(s_btn_asr, false); /* 初始网关未探测：灰置 */
    s_btn_tts = ui_ds_btn_at(body, 216, 284, 92, "朗读", UI_DS_BTN_SECONDARY, row_tts_cb);
    ui_ds_btn_set_enabled(s_btn_tts, false);

    s_timer = lv_timer_create(memo_timer_cb, 200, NULL);

    PR_NOTICE("ui_memo created (ui_ds)");
}

void ui_memo_on_show(void)
{
    s_visible = true;
    s_rec_prev = audio_app_state();

    /* shell 生命周期：状态行复位为"空闲  最长 10 秒"（本页无输入框，
     * 键盘 unbind 义务由 shell on_hide 兜底） */
    ui_ds_page_on_show(s_pg);

    /* 进页立即同步两按钮首帧形态（不等 timer 首拍，消除 200ms 空窗）：
     * on_hide 已停录音/回放，常态应回到"录音"/"播放"；若异常仍录音在途
     * 则呈"停止" */
    s_btn_rec_stop = voice_memo_recording();
    s_btn_play_stop = (voice_memo_play_active() || NULL != g_pcm);
    ui_ds_btn_set_text(s_btn_rec, s_btn_rec_stop ? "停止" : "录音");
    ui_ds_btn_set_style(s_btn_rec, s_btn_rec_stop ? UI_DS_BTN_MUTED : UI_DS_BTN_DANGER);
    ui_ds_btn_set_text(s_btn_play, s_btn_play_stop ? "停止" : "播放");
    ui_ds_btn_set_style(s_btn_play, s_btn_play_stop ? UI_DS_BTN_MUTED : UI_DS_BTN_SECONDARY);

    /* wave3 增量（目录参数化配套，见 wip_wave3/INTEGRATION.md §3.4）：留言机
     * （family_note）与本页共用 voice_memo 目录上下文，该状态是跨页持久的
     * 模块级单例——留言机用过后不纠偏，本页的录音/回放/删除会落到 family/。
     * 进页纠偏回 memo/（family_note 各入口有对称的 __ensure_dir 防御，
     * dir_set 录音中会拒绝，on_show 时必不在录音） */
    (void)voice_memo_dir_set(VOICE_MEMO_DIR_MEMO);
    (void)voice_memo_init(); /* s_inited 被 dir_set 复位时为新目录补建 */

    /* 息屏豁免（假设 API）：注册失败只告警不阻断页面功能 */
    if (!s_exempt_ok) {
        if (0 == ui_power_exempt_register(voice_memo_power_busy)) {
            s_exempt_ok = true;
        } else {
            PR_WARN("ui_power_exempt_register failed (integrated?)");
        }
    }

    refresh_list();
}

void ui_memo_on_hide(void)
{
    /* 波 2c 录音挽留（切 tab 路径）：本函数由注册表机制调用、导航不可取消，
     * RECORDING 态改"自动保存"——录音数据还在 audio_app 缓冲，复用
     * rec_stop_save 的 READY 态落盘路径（约 100~300ms 阻塞 IO，只发生在
     * 用户主动切走的低频沿上，可接受；返回键路径走挽留弹窗，见 back_gate_cb）。
     * 成功/失败都 post 全局事件（切走后状态行不可见，事件区是唯一知会通道） */
    if (voice_memo_recording()) {
        char name[32] = {0};
        int rt = voice_memo_rec_stop_save(name, sizeof(name));

        if (0 == rt) {
            ui_notify_post(UI_NOTIFY_INFO, "已自动保存", UI_APP_ID_MEMO);
        } else {
            ui_notify_post(UI_NOTIFY_ERROR, "保存失败", UI_APP_ID_MEMO);
            PR_ERR("memo auto-save on hide failed: %d", rt);
        }
    }
    voice_memo_play_stop();

    /* v0.13：切走即停网关轮询的副作用——释放在途/在播 TTS PCM（PSRAM 所有权
     * 清晰，所有失败路径都经 gw_release_inflight 释放），停 TTS 播放。不做
     * gw_ack（任务可能仍在服务端跑，回来时状态由下次 on_show 的 poll 收尾，
     * 且 g_kind 已清、按钮已灰置，不会误消费上一轮 gen） */
    gw_release_inflight();

    /* shell 生命周期：收键盘（本页无输入框，no-op 防御）+ 关本页弹窗（挽留/
     * 删除确认）+ 清状态行——切走后弹窗/状态不应残留到下次回页 */
    ui_ds_page_on_hide(s_pg);

    if (s_exempt_ok) {
        (void)ui_power_exempt_unregister(voice_memo_power_busy);
        s_exempt_ok = false;
    }

    s_visible = false;
    s_playing_name[0] = '\0';
}

void ui_memo_destroy(void)
{
    /* 幂等：重复调用 / 从未 create 过都必须安全 */
    ui_memo_on_hide();

    if (NULL != s_timer) {
        lv_timer_del(s_timer);
        s_timer = NULL;
    }
    /* 删页根即整页回收：列表/进度条/按钮/弹窗全是页根子孙件；
     * shell 结构随 root 的 LV_EVENT_DELETE 释放 */
    ui_ds_page_delete(s_pg);
    s_pg = NULL;
    s_list = NULL;
    s_bar = NULL;
    s_btn_rec = NULL;
    s_btn_rec_stop = false;  /* 与初始建页态一致（未录音 = "录音"形态） */
    s_btn_play_stop = false;
    memset(s_rows_ui, 0, sizeof(s_rows_ui));
    s_count = 0;
    s_playing_name[0] = '\0';
    s_sel_name[0] = '\0';
    s_del_name[0] = '\0';
    s_del_msg[0] = '\0';
    g_kind = GM_IDLE;
    g_name[0] = '\0';
    g_gen = 0;
    g_pcm = NULL;
    g_avail = false;
    s_btn_play = NULL;
    s_btn_asr = NULL;
    s_btn_tts = NULL;

    voice_memo_deinit(); /* 停播 + 释放回放 PCM 缓冲 */

    PR_NOTICE("ui_memo destroyed");
}
