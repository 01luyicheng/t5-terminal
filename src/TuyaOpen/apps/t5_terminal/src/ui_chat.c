/**
 * @file ui_chat.c
 * @brief AI 对话子页（r4a2，原全屏覆盖层改造）：流式显示、上下文延续。
 *
 * r4a2 变更：由全屏覆盖层改为设置页子页（ui_ds_page_shell 页壳，形态同
 * ui_wifi 接入）。键盘让位（本批核心）：聚焦输入框时把 body 的 pad_bottom
 * 加大到键盘顶之上（弹性列自动把输入行顶到键盘上方 8px、消息区相应缩短），
 * 100ms 定时器检测键盘收起后恢复 8。配置（key/服务/模型/指纹）整块移出，
 * 由设置页"AI 配置"子页实现；"清空"同步移出（ui_chat_clear 供其调用）。
 * 发送/接收/流式/取消的业务逻辑与原 send_cb/stop_cb/clear_cb/tick_cb 一致。
 */

#include "ui_chat.h"
#include "ui_font.h"
#include "ui_kbd.h"
#include "ui_theme.h" /* 波 2c：设计令牌 */
#include "ui_ds.h"    /* 阶段3-B：标签/文本框/按钮/页壳统一走 ui_ds 工厂 */
#include "llm_client.h"
#include "audio_app.h"     /* 语音输入：复用录音机页的录音链路 */
#include "fs_app.h"        /* 语音输入收尾：清掉"未保存录音"标记（防铃声通道一直让路） */
#include "fs_posix_shim.h" /* tal_fs_remove：清掉上面那一步落的临时文件 */
#include "gateway_client.h" /* 语音输入：gw_asr 上传 WAV 转写 */
#include "gw_logic.h"      /* WAV 头拼装（纯逻辑，主机可测） */
#include "tal_api.h"

#include <stdio.h>
#include <string.h>

#define CHAT_LOG_MAX    10
#define CHAT_KBD_TOP    232 /* 开启中文输入时键盘顶（480 - 248，含 32 候选栏）；关时动态取 264 */
#define CHAT_BODY_PAD_B 8   /* body 常态底部内边距（弹性列铺满用） */

static ui_ds_page_t *s_pg = NULL;       /* 页壳（根容器常驻，显隐由设置页管） */
static lv_obj_t *s_log = NULL;          /* 消息区（body 内 flex_grow=1，竖向滚动） */
static lv_obj_t *s_stream_lbl = NULL;
static lv_obj_t *s_input_ta = NULL;
static lv_obj_t *s_send_btn = NULL;     /* 唯一按钮：空闲"发送"/生成中"停止" */
static bool s_btn_busy = false;         /* 按钮当前态（没变不重绘） */
static lv_timer_t *s_timer = NULL;      /* 100ms 流式/状态轮询（on_show 起） */
static lv_timer_t *s_kbd_timer = NULL;  /* 100ms 键盘收起检测（on_show 起） */
static bool s_kbd_vis_last = false;     /* 上次键盘可见态（true→false 时回弹） */
static int s_kbd_top_last = 0;          /* 上次键盘顶（IME 候选栏显隐会变 232/264） */
static bool s_entered = false;          /* 首次进入提示只放一次 */

static lv_obj_t *s_log_items[CHAT_LOG_MAX];
static int s_log_n = 0;
static bool s_streaming_shown = false;

/* ---------- 语音输入（v0.13 网关 ASR） ----------
 * 交互：点"语音"开始录音（audio_app_start_rec，与录音机页同一链路）→ 按钮变
 * "停止"→ 再点停止并上传；到 20s（audio_app_max_ms）自动停并上传。
 * 转写结果只填进输入框、不自动发送（用户可改可确认）。
 * 录音缓冲不落盘：audio_app_pcm() 取 PCM，本模块拼 44B WAV 头后直传网关。 */
typedef enum {
    CHAT_VO_IDLE = 0,  /* 未在语音流程 */
    CHAT_VO_RECORDING, /* 录音中 */
    CHAT_VO_UPLOADING, /* 已提交 gw_asr，等结果 */
} chat_vo_state_t;

static lv_obj_t *s_vo_btn = NULL;  /* 语音/停止按钮（输入行左侧） */
static chat_vo_state_t s_vo = CHAT_VO_IDLE;
static uint32_t s_vo_gen = 0;      /* gw_asr 提交回填的代数（过滤残留文本） */
static uint32_t s_vo_last_sec = 0xFFFFFFFFu; /* 录音计时显示缓存（秒，没变不重绘） */

/* ---------- 工具 ---------- */

/* 阶段3-B：标签统一走 ui_ds 组件（cjk_16/字表核对组件内建，消除 C4 直引
 * 字体）；颜色令牌覆盖保持既有色阶。w=0 → 不预设几何，由调用方布局。 */
static lv_obj_t *mk_label(lv_obj_t *parent, const char *text, uint32_t color)
{
    lv_obj_t *lbl = ui_ds_status_line(parent, 0, 0, 0, text, UI_DS_ST_INFO);

    if (NULL != lbl) {
        lv_obj_set_style_text_color(lbl, lv_color_hex(color), 0);
    }
    return lbl;
}

/* 页壳状态行承担原 s_status_lbl：颜色走语义档（对齐原 UI_COL_* 三级灰/绿/
 * 黄/红用意） */
static void status_set(const char *text, ui_ds_st_t st)
{
    if (NULL != s_pg) {
        ui_ds_page_status(s_pg, text, st);
    }
}

/* 静态状态（就绪/未配置）：notify_cfg 与 on_show 共用 */
static void status_refresh(void)
{
    status_set(llm_has_key() ? "就绪" : "请先配置 API 密钥",
               llm_has_key() ? UI_DS_ST_OK : UI_DS_ST_WARN);
}

/* 唯一按钮按生成态同步：文本没变不重复 set（tick_cb/on_show 调） */
static void btn_sync(void)
{
    bool busy = (LLM_BUSY == llm_state());

    if (NULL == s_send_btn || busy == s_btn_busy) {
        return;
    }
    s_btn_busy = busy;
    ui_ds_btn_set_text(s_send_btn, busy ? "停止" : "发送");
    ui_ds_btn_set_style(s_send_btn, busy ? UI_DS_BTN_DANGER : UI_DS_BTN_PRIMARY);
}

static void log_scroll_bottom(void)
{
    if (NULL != s_log) {
        lv_obj_scroll_to_y(s_log, LV_COORD_MAX, LV_ANIM_OFF);
    }
}

/* 往日志里追加一条，超过上限删最旧，避免控件无限增长 */
static void log_add(const char *who, const char *text, uint32_t color)
{
    char buf[LLM_REPLY_MAX + 32];
    lv_obj_t *lbl = NULL;

    if (NULL == s_log) {
        return;
    }

    if (s_log_n >= CHAT_LOG_MAX && NULL != s_log_items[0]) {
        lv_obj_delete(s_log_items[0]);
        memmove(&s_log_items[0], &s_log_items[1], sizeof(s_log_items[0]) * (CHAT_LOG_MAX - 1));
        s_log_n = CHAT_LOG_MAX - 1;
    }

    snprintf(buf, sizeof(buf), "%s%s", who, text);
    lbl = mk_label(s_log, buf, color);
    lv_obj_set_width(lbl, LV_PCT(100)); /* 消息区 296 宽（body 320 - 左右 12），自动换行 */
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);

    s_log_items[s_log_n++] = lbl;
    log_scroll_bottom();
}

/* ---------- 键盘让位（r4a2 核心） ---------- */

/* 键盘弹出：body 的 pad_bottom 抬到键盘顶上方 8px（body 屏幕底边 443 →
 * 443-(264-8)=187），弹性列自动把输入行顶到键盘正上方、消息区相应缩短；
 * 收起：恢复常态 8。body 不可滚动、无锚点滚动，纯 flex 收缩，与设置页
 * C1-C4 锚点机制互不干扰（kbd_pad_apply 对本子页短路，见 ui_settings.c） */
static void chat_kbd_pad(bool on)
{
    if (NULL == s_pg) {
        return;
    }
    if (on) {
        lv_area_t a;
        int top = ui_kbd_top_y(); /* 264（无候选栏）/232（中文输入激活），关时不变 */

        lv_obj_get_coords(ui_ds_page_body(s_pg), &a);
        lv_obj_set_style_pad_bottom(ui_ds_page_body(s_pg), (int)a.y2 - (top - 8), 0);
    } else {
        lv_obj_set_style_pad_bottom(ui_ds_page_body(s_pg), CHAT_BODY_PAD_B, 0);
    }
}

/* 输入框聚焦：ui_ds_textfield 自带 ui_kbd_bind（保留），这里额外加让位 */
static void ta_focus_pad_cb(lv_event_t *e)
{
    (void)e;
    chat_kbd_pad(true);
}

/* 100ms 键盘收起检测：true→false 时把 pad_bottom 恢复 8（只在 on_show 后
 * 运行，on_hide 停表）。同款写法见 ui_settings.c kbd_hide_timer_cb */
static void kbd_timer_cb(lv_timer_t *t)
{
    bool vis = ui_kbd_is_visible();
    int top = vis ? ui_kbd_top_y() : 0;

    (void)t;
    if (s_kbd_vis_last && !vis) {
        chat_kbd_pad(false);
    } else if (vis && top != s_kbd_top_last) {
        /* 键盘在屏期间几何变化（中文输入开关/网关可用态）→ 重新让位 */
        chat_kbd_pad(true);
    }
    s_kbd_vis_last = vis;
    s_kbd_top_last = top;
}

/* ---------- 对话（发送/停止/清空/流式逻辑与原实现逐字一致，仅状态行换壳） ---------- */

static void send_action(void)
{
    const char *text = (NULL != s_input_ta) ? lv_textarea_get_text(s_input_ta) : "";
    int rt = 0;

    if (NULL == text || '\0' == text[0]) {
        return;
    }
    if (strlen(text) > LLM_TEXT_MAX) {
        status_set("内容太长（上限 220 字）", UI_DS_ST_ERR);
        return;
    }
    if (LLM_BUSY == llm_state()) {
        status_set("上一条还在回复，点「停止」可取消", UI_DS_ST_WARN);
        return;
    }
    if (!llm_has_key()) {
        status_set("请先点「配置」填写 API Key", UI_DS_ST_WARN);
        return;
    }

    log_add("我：", text, UI_COL_TEXT_HI); /* r4a2：用户发言=一级文字 */
    lv_textarea_set_text(s_input_ta, "");

    rt = llm_send(text);
    if (0 != rt) {
        status_set("发送失败（检查配置或内存）", UI_DS_ST_ERR);
        return;
    }

    /* r4a3：发送成功收起软键盘（键盘弹出时消息区仅约 108px 高，看不到完整
     * 回复；收起后本页 100ms 定时器自动复原 body 底部内边距）。失败不收 */
    ui_kbd_hide();

    s_streaming_shown = false;
    status_set("回复中…", UI_DS_ST_WARN);
}

static void stop_action(void)
{
    llm_cancel();
    status_set("正在取消…", UI_DS_ST_WARN);
}

/* 唯一按钮：空闲=发送（send_cb 原逻辑）、生成中=停止（stop_cb 原逻辑） */
static void send_btn_cb(lv_event_t *e)
{
    (void)e;
    if (LLM_BUSY == llm_state()) {
        stop_action();
    } else {
        send_action();
    }
}

/* ---------- 语音输入（点"语音"录音 → 再点"停止"上传转写 → 填进输入框） ---------- */

/* 语音按钮文案/样式按状态同步（录音中=停止/DANGER；上传中=转写/MUTED 禁用）。
 * 缓存比较：tick_cb 每 100ms 调一次，没变就不动控件（避免整钮重绘）。 */
static int s_vo_btn_shown = -1; /* -1=未同步过；0=语音(可用) 1=语音(灰) 2=停止 3=转写中 */

static void vo_btn_sync(void)
{
    int want = 0;

    if (NULL == s_vo_btn) {
        return;
    }
    switch (s_vo) {
    case CHAT_VO_RECORDING:
        want = 2;
        break;
    case CHAT_VO_UPLOADING:
        want = 3;
        break;
    default:
        want = gw_available() ? 0 : 1;
        break;
    }
    if (want == s_vo_btn_shown) {
        return;
    }
    s_vo_btn_shown = want;
    switch (want) {
    case 2:
        ui_ds_btn_set_text(s_vo_btn, "停止");
        ui_ds_btn_set_style(s_vo_btn, UI_DS_BTN_DANGER);
        break;
    case 3:
        ui_ds_btn_set_text(s_vo_btn, "转写");
        ui_ds_btn_set_style(s_vo_btn, UI_DS_BTN_MUTED);
        ui_ds_btn_set_enabled(s_vo_btn, false);
        break;
    default:
        ui_ds_btn_set_text(s_vo_btn, "语音");
        ui_ds_btn_set_style(s_vo_btn, UI_DS_BTN_SECONDARY);
        ui_ds_btn_set_enabled(s_vo_btn, (0 == want));
        break;
    }
}

/* 录音结束后的收尾：清掉"未保存录音"标记。audio_app 的 s_rec_pending 只有
 * save_wav 成功才会清，语音输入不落盘，故这里落一份临时 WAV 再删掉——
 * 否则 rec_pending 一直为真，铃声/白噪音通道会永久给它让路（守卫见
 * audio_arbiter.c）。目录用根目录：TF 可用时恒可写；失败只打日志不影响转写。 */
static void vo_clear_rec_pending(void)
{
    char path[128] = {0};
    uint32_t sz = 0;
    const char *root = fs_app_root();

    if (NULL == root) {
        return;
    }
    if (OPRT_OK == audio_app_save_wav(root, path, sizeof(path), &sz) && '\0' != path[0]) {
        (void)tal_fs_remove(path);
    }
}

/* 录音缓冲 + 44B WAV 头 → gw_asr 提交。成功 true（gen 回填） */
static bool vo_submit_asr(uint32_t *gen)
{
    const uint8_t *pcm = NULL;
    uint32_t plen = 0;
    uint8_t *wav = NULL;
    size_t total = 0;
    int rt = 0;

    pcm = audio_app_pcm(&plen);
    if (NULL == pcm || 0 == plen) {
        status_set("没录到声音，请重试", UI_DS_ST_WARN);
        return false;
    }
    /* WAV 上限：头 44B + PCM ≤ GW_ASR_WAV_MAX（服务端 700KB/20s） */
    if ((size_t)plen + GW_WAV_HEAD_LEN > GW_ASR_WAV_MAX) {
        status_set("录音太长，无法上传", UI_DS_ST_ERR);
        return false;
    }
    total = (size_t)plen + GW_WAV_HEAD_LEN;
    wav = (uint8_t *)tal_psram_malloc((uint32_t)total);
    if (NULL == wav) {
        status_set("内存不足，无法上传", UI_DS_ST_ERR);
        return false;
    }
    (void)gw_wav_head_make(wav, plen, audio_app_rate(), 1, 16);
    memcpy(wav + GW_WAV_HEAD_LEN, pcm, (size_t)plen);
    rt = gw_asr(wav, total, gen);
    tal_psram_free(wav); /* gw_asr 提交时已拷贝，本缓冲可还（契约 §3） */
    if (0 == rt) {
        return true;
    }
    if (-2 == rt) {
        status_set("请先在设置页配置服务网关", UI_DS_ST_WARN);
    } else {
        status_set("网关忙，稍后再试", UI_DS_ST_WARN);
    }
    return false;
}

/* 停止录音并上传转写（手动停止与 20s 自动停共用） */
static void vo_stop_and_upload(void)
{
    uint32_t gen = 0;

    if (CHAT_VO_RECORDING != s_vo) {
        return;
    }
    (void)audio_app_stop_rec();
    s_vo = CHAT_VO_UPLOADING;
    vo_btn_sync();
    if (vo_submit_asr(&gen)) {
        s_vo_gen = gen;
        status_set("转写中…", UI_DS_ST_ACCENT);
    } else {
        vo_clear_rec_pending();
        s_vo = CHAT_VO_IDLE;
        vo_btn_sync();
    }
}

/* 语音按钮点击：录音/停止两态 */
static void vo_btn_cb(lv_event_t *e)
{
    (void)e;
    if (CHAT_VO_UPLOADING == s_vo) {
        return; /* 上传中按钮已禁用，防连点 */
    }
    if (CHAT_VO_RECORDING == s_vo) {
        vo_stop_and_upload();
        return;
    }
    /* 网关不可用/未配置：不开始录音，直接提示（按钮本身也已灰置） */
    if (!gw_available()) {
        status_set("请先在设置页配置服务网关", UI_DS_ST_WARN);
        return;
    }
    if (LLM_BUSY == llm_state()) {
        status_set("回复中，稍后再录", UI_DS_ST_WARN);
        return;
    }
    if (0 != audio_app_start_rec()) {
        /* OPRT_COM_ERROR 多为麦克风被占用（别的页在录/在播），其余为链路未就绪 */
        status_set("录音失败，麦克风被占用", UI_DS_ST_ERR);
        return;
    }
    s_vo = CHAT_VO_RECORDING;
    s_vo_last_sec = 0xFFFFFFFFu; /* 首拍必刷计时 */
    vo_btn_sync();
    status_set("录音中… 0 秒", UI_DS_ST_WARN);
}

/* 语音流程轮询（tick_cb 每 100ms 调）：录音计时/20s 自动停/上传结果 */
static void vo_poll(void)
{
    if (CHAT_VO_RECORDING == s_vo) {
        uint32_t ms = audio_app_ms();
        uint32_t sec = ms / 1000u;

        if (sec != s_vo_last_sec) {
            char buf[32];

            s_vo_last_sec = sec;
            snprintf(buf, sizeof(buf), "录音中… %u 秒", (unsigned)sec);
            status_set(buf, UI_DS_ST_WARN);
        }
        /* 到 20 秒上限（缓冲已满，audio_app 自己也会停）→ 自动停止并上传 */
        if (ms >= audio_app_max_ms()) {
            vo_stop_and_upload();
        }
        return;
    }
    if (CHAT_VO_UPLOADING == s_vo) {
        gw_status_t st;

        gw_status(&st);
        if (GW_BUSY == st.state) {
            return; /* 仍在跑 */
        }
        if (GW_ERROR == st.state) {
            const char *e = ('\0' != st.err_text[0]) ? st.err_text : "转写失败";

            gw_ack();
            s_vo = CHAT_VO_IDLE;
            vo_clear_rec_pending();
            vo_btn_sync();
            status_set(e, UI_DS_ST_ERR);
            return;
        }
        if (GW_DONE == st.state && GW_TASK_ASR == st.type) {
            char txt[GW_ASR_TEXT_MAX + 1];

            if (gw_asr_text(txt, sizeof(txt), s_vo_gen) && '\0' != txt[0]) {
                /* 只填进输入框，不自动发送（用户可改可确认） */
                if (NULL != s_input_ta) {
                    lv_textarea_set_text(s_input_ta, txt);
                }
                status_set("转写完成，可修改后发送", UI_DS_ST_OK);
            } else {
                status_set("转写结果为空", UI_DS_ST_WARN);
            }
        } else if (GW_DONE == st.state) {
            /* 类型不匹配（别的页的任务抢先/残留）：本页不取数，但要收尾 */
            status_set("转写被中断", UI_DS_ST_WARN);
        } else if (GW_IDLE == st.state) {
            /* 快照已回到 IDLE：本页上次的提交已被别处 ack 掉，本页不再持有结果。
             * 不能当"转写失败"——直接复位状态（不调 gw_ack，别人已消费） */
            s_vo = CHAT_VO_IDLE;
            vo_clear_rec_pending();
            vo_btn_sync();
            return;
        } else {
            status_set("转写失败", UI_DS_ST_ERR);
        }
        gw_ack();
        s_vo = CHAT_VO_IDLE;
        vo_clear_rec_pending();
        vo_btn_sync();
    }
}

/* 流式刷新：100 ms 拉一次快照，状态变了才动控件 */
static void tick_cb(lv_timer_t *t)
{
    LLM_STATE_E st = llm_state();

    (void)t;
    btn_sync();
    vo_poll(); /* 语音输入：录音计时/20s 自动停/转写结果 */
    if (CHAT_VO_IDLE == s_vo) {
        vo_btn_sync(); /* 网关可用态可能刚变（自动 ping 成功）→ 灰置跟着更新 */
    }

    if (LLM_BUSY == st) {
        const char *r = llm_reply();

        if (NULL != r && '\0' != r[0]) {
            if (!s_streaming_shown) {
                s_stream_lbl = mk_label(s_log, "", UI_COL_TEXT_MID); /* AI 回复=二级文字 */
                lv_obj_set_width(s_stream_lbl, LV_PCT(100));
                lv_label_set_long_mode(s_stream_lbl, LV_LABEL_LONG_WRAP);
                s_streaming_shown = true;
            }
            lv_label_set_text(s_stream_lbl, r);
            log_scroll_bottom();
            status_set("回复中…", UI_DS_ST_WARN);
        }
        return;
    }

    if (LLM_DONE == st) {
        const char *r = llm_reply();

        if (s_streaming_shown && NULL != s_stream_lbl) {
            /* 流式标签转为正式日志条目，避免重复显示 */
            if (s_log_n < CHAT_LOG_MAX) {
                s_log_items[s_log_n++] = s_stream_lbl;
            } else {
                lv_obj_delete(s_stream_lbl);
            }
            s_stream_lbl = NULL;
        } else if (NULL != r && '\0' != r[0]) {
            log_add("AI：", r, UI_COL_TEXT_MID);
        }
        s_streaming_shown = false;
        llm_ack();
        status_set("完成，可继续追问", UI_DS_ST_OK);
        log_scroll_bottom();
        return;
    }

    if (LLM_ERROR == st) {
        const char *err = llm_error();

        if (s_streaming_shown && NULL != s_stream_lbl) {
            lv_obj_delete(s_stream_lbl);
            s_stream_lbl = NULL;
        }
        s_streaming_shown = false;
        status_set((NULL != err && '\0' != err[0]) ? err : "请求失败", UI_DS_ST_ERR);
        llm_ack();
    }
}

/* ---------- 生命周期与对外接口 ---------- */

ui_ds_page_t *ui_chat_create(lv_obj_t *parent, ui_chat_cb_t on_back, ui_chat_cb_t on_cfg)
{
    ui_ds_page_cfg_t cfg = {0};
    lv_obj_t *body = NULL;
    lv_obj_t *row = NULL;

    if (NULL != s_pg) {
        return s_pg; /* 只建一次 */
    }
    cfg.title = "AI 助手";
    cfg.back = UI_DS_BACK_CB;
    cfg.on_back = on_back;
    cfg.primary_text = "配置";
    cfg.primary_cb = on_cfg;
    cfg.status0 = NULL; /* 状态行由 on_show 按 llm_has_key() 刷 */
    s_pg = ui_ds_page_shell(parent, &cfg);
    lv_obj_add_flag(ui_ds_page_root(s_pg), LV_OBJ_FLAG_HIDDEN);

    body = ui_ds_page_body(s_pg);
    /* 竖向弹性列：消息区 flex_grow=1 + 输入行 40 高正好填满 332 高 body，
     * body 本身不可滚动（键盘让位靠 flex 收缩，不走滚动） */
    lv_obj_set_flex_flow(body, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(body, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_left(body, 12, 0);
    lv_obj_set_style_pad_right(body, 12, 0);
    lv_obj_set_style_pad_top(body, 8, 0);
    lv_obj_set_style_pad_bottom(body, CHAT_BODY_PAD_B, 0);
    lv_obj_set_style_pad_row(body, 8, 0);
    lv_obj_remove_flag(body, LV_OBJ_FLAG_SCROLLABLE);

    /* 消息区：竖向滚动 + pad_row 6（沿用原 log 区做法） */
    s_log = lv_obj_create(body);
    lv_obj_remove_style_all(s_log);
    lv_obj_set_width(s_log, LV_PCT(100));
    lv_obj_set_flex_grow(s_log, 1);
    lv_obj_set_flex_flow(s_log, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_log, 6, 0);
    lv_obj_set_scroll_dir(s_log, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_log, LV_SCROLLBAR_MODE_AUTO);

    /* 输入行：透明容器，语音 56 + 4 间隙 + 输入框 152 + 8 间隙 + 发送 72 = 296
     * （行宽）。语音输入复用录音机页链路，转写只填输入框不自动发送 */
    row = lv_obj_create(body);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, LV_PCT(100), 40);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);

    s_vo_btn = ui_ds_btn_at(row, 0, 0, 56, "语音", UI_DS_BTN_SECONDARY, NULL);
    lv_obj_add_event_cb(s_vo_btn, vo_btn_cb, LV_EVENT_CLICKED, NULL);
    s_vo = CHAT_VO_IDLE;
    vo_btn_sync();

    /* pg 传本页页壳：切页时键盘由 shell/ui_settings 的 unbind 路径统一收起。
     * one_line 模式会把高度改成内容高：重设回 40（同 ui_settings ta_new） */
    s_input_ta = ui_ds_textfield(s_pg, row, 60, 0, 152, 40, "问点什么…", 0, false);
    lv_obj_set_height(s_input_ta, 40);
    lv_obj_set_style_pad_top(s_input_ta, 9, 0);
    lv_obj_set_style_pad_bottom(s_input_ta, 9, 0);
    lv_obj_set_style_pad_left(s_input_ta, 4, 0);
    lv_obj_set_style_pad_right(s_input_ta, 4, 0);
    lv_obj_add_event_cb(s_input_ta, ta_focus_pad_cb, LV_EVENT_FOCUSED, NULL);

    s_send_btn = ui_ds_btn_at(row, 224, 0, 72, "发送", UI_DS_BTN_PRIMARY, NULL);
    lv_obj_add_event_cb(s_send_btn, send_btn_cb, LV_EVENT_CLICKED, NULL);
    s_btn_busy = false;

    return s_pg;
}

void ui_chat_on_show(void)
{
    if (NULL == s_pg) {
        return;
    }
    /* 首次进入放一条系统提示（r12：已配置不再引导去"配置"；未配置时引导） */
    if (!s_entered) {
        s_entered = true;
        if (llm_has_key()) {
            log_add("", "输入问题后点「发送」。", UI_COL_TEXT_LO);
        } else {
            log_add("", "还没有配置 API 密钥，点右上角「配置」填写", UI_COL_TEXT_LO);
        }
    }
    chat_kbd_pad(false); /* 上次键盘态残留的让位 pad 复原（收键盘由设置页统一做） */
    status_refresh();
    btn_sync();
    vo_btn_sync(); /* 语音按钮按 gw_available 灰置（自动 ping 可能刚成功） */
    if (NULL == s_timer) {
        s_timer = lv_timer_create(tick_cb, 100, NULL);
    }
    if (NULL == s_kbd_timer) {
        s_kbd_timer = lv_timer_create(kbd_timer_cb, 100, NULL);
    }
}

void ui_chat_on_hide(void)
{
    /* 生成中离开页面：沿用原 chat_close_cb 的处理（取消生成），定时器停掉 */
    if (LLM_BUSY == llm_state()) {
        llm_cancel();
    }
    /* 语音输入：页面隐藏时正在录音要停止（否则麦克风常开、缓冲被别页覆盖）。
     * 录音数据不保存——本页转写只服务聊天输入，离开即放弃 */
    if (CHAT_VO_RECORDING == s_vo) {
        (void)audio_app_stop_rec();
        vo_clear_rec_pending();
        s_vo = CHAT_VO_IDLE;
    }
    /* 上传中离开：轮询要停（定时器被删），状态回 IDLE 但**不**调 gw_ack——任务
     * 可能还在服务端跑，回来时由下次 on_show 的 poll 按类型收尾（同 ui_memo
     * gw_release_inflight 的口径）。这里只复位本地状态与按钮 */
    if (CHAT_VO_UPLOADING == s_vo) {
        s_vo = CHAT_VO_IDLE;
    }
    s_vo_btn_shown = -1; /* 下次 on_show 强制重刷按钮（可能已从上传态回到空闲） */
    if (NULL != s_timer) {
        lv_timer_delete(s_timer);
        s_timer = NULL;
    }
    if (NULL != s_kbd_timer) {
        lv_timer_delete(s_kbd_timer);
        s_kbd_timer = NULL;
    }
    s_kbd_vis_last = false;
}

void ui_chat_notify_cfg(void)
{
    status_refresh(); /* 页壳状态行常驻，页面隐藏时刷新同样生效 */
}

/* 原 clear_cb 的清空逻辑（配置页"清空对话"确认后调用），业务不变 */
void ui_chat_clear(void)
{
    int i = 0;

    if (LLM_BUSY == llm_state()) {
        status_set("回复中不能清空", UI_DS_ST_WARN);
        return;
    }
    for (i = 0; i < s_log_n; i++) {
        if (NULL != s_log_items[i]) {
            lv_obj_delete(s_log_items[i]);
        }
    }
    s_log_n = 0;
    s_streaming_shown = false;
    s_stream_lbl = NULL;
    /* 只清会话历史（多轮上下文），配置/指纹不动 */
    llm_clear_history();
    status_set("已清空（上下文已重置）", UI_DS_ST_OK);
}
