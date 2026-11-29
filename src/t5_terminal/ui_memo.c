/**
 * @file ui_memo.c
 * @brief 语音备忘录页实现：全部对象（含确认弹窗）挂自身 s_root 容器
 *
 * M1 按需页规矩落地：
 * - 弹窗不挂 screen（ui_files 是 RESIDENT 才允许挂 screen；按需应用一切对象
 *   只挂自身 page 容器，见 ui_app.h ui_app_desc_t 注释）；
 * - create 建一个 s_root 根容器挂在 parent 下，destroy 删 s_root 即整页回收，
 *   所有 static 指针置 NULL，重复 destroy 幂等；
 * - timer 在 create 建、destroy 删；on_hide 只停业务不清对象（再进来续用）；
 * - 录音/回放经 voice_memo → audio_app 链路，本文件零线程。
 *
 * 页面布局（内容区 320x412，状态栏 28 + 标签栏 40 已扣除）：
 *   y 0..20   标题行：备忘录 + 容量头（共 N 条 · XXXK）
 *   y 22..40  状态行（录音计时 / 回放进度文字 / 提示）
 *   y 44..260 列表（flex column，行高 34，可见约 6 行，可滚动）
 *   y 266..284 回放进度条（lv_bar，只读）
 *   y 296..332 按钮行：录音 / 停止 / 删除 / 刷新
 *   y 340..   空态提示区
 */

#include "ui_memo.h"
#include "voice_memo.h"
#include "audio_app.h"
#include "ui_power.h" /* v0.11：息屏豁免注册表（wip 阶段的本地 extern 已删，以头文件为准） */
#include "ui_font.h"
#include "ui_app.h"
#include "ui_text.h"
#include "fs_app.h"

#include "tal_api.h"

#include <stdio.h>
#include <string.h>

#define MEMO_LIST_MAX 64

/* 前向声明：refresh_list 构建行时引用下方的事件回调 */
static void row_play_cb(lv_event_t *e);
static void row_del_cb(lv_event_t *e);

static lv_obj_t *s_root = NULL;      /* 本页全部对象的根（destroy 删它） */
static lv_obj_t *s_cap_lbl = NULL;   /* 容量头：共 N 条 · XXXK */
static lv_obj_t *s_status_lbl = NULL;
static lv_obj_t *s_list = NULL;
static lv_obj_t *s_bar = NULL;       /* 回放进度条 */
static lv_obj_t *s_rec_btn = NULL;
static lv_obj_t *s_stop_btn = NULL;
static lv_obj_t *s_del_btn = NULL;

static lv_obj_t *s_rows[MEMO_LIST_MAX];
static VOICE_MEMO_ITEM_T s_items[MEMO_LIST_MAX];
static int s_count = 0;
static int s_playing = -1; /* 正在回放的列表索引，-1 无 */

static lv_obj_t *s_dlg = NULL;    /* 删除确认弹窗（挂 s_root） */
static char s_del_name[32] = {0}; /* 待删文件名快照：确认时按名字删。不能用行索引——
                                   * memo timer 的录满自动保存会重建列表，弹窗打开
                                   * 期间条目位置可能整体挪动，按旧索引会删错行 */

static lv_timer_t *s_timer = NULL;
static bool s_visible = false;
static bool s_exempt_ok = false; /* 豁免注册成功与否（注销时对应） */
static AUDIO_APP_STATE_E s_rec_prev = AUDIO_APP_IDLE; /* 检测录满自动停 */

/* ---------- 小工具 ---------- */

static lv_obj_t *label_new(lv_obj_t *parent, const char *text, uint32_t color)
{
    lv_obj_t *lbl = lv_label_create(parent);

    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_font(lbl, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(color), 0);
    lv_obj_remove_flag(lbl, LV_OBJ_FLAG_CLICKABLE); /* v9 API（clear_flag 是 v8 旧名） */

    return lbl;
}

static lv_obj_t *btn_new(lv_obj_t *parent, int x, int y, int w, int h, const char *text,
                         uint32_t bg, lv_event_cb_t cb)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_t *lbl = NULL;

    lv_obj_set_pos(btn, x, y);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_style_bg_color(btn, lv_color_hex(bg), 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x4b5f7d), LV_STATE_PRESSED);
    lv_obj_set_style_radius(btn, 6, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);

    lbl = label_new(btn, text, 0xffffff);
    lv_obj_center(lbl);

    if (NULL != cb) {
        lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
    }

    return btn;
}

static void status_set(const char *text, uint32_t color)
{
    if (NULL == s_status_lbl) {
        return;
    }
    lv_label_set_text(s_status_lbl, text);
    lv_obj_set_style_text_color(s_status_lbl, lv_color_hex(color), 0);
}

/**
 * @brief 文件名 → 显示文本：yyyymmdd_HHMMSS.wav → "MM-DD HH:MM · 3.2s"；
 *        bootNNN.wav → "boot N · 3.2s"（未对时降级名，如实显示）
 */
static void item_text(const VOICE_MEMO_ITEM_T *it, char *out, size_t n)
{
    char when[24] = "";
    char dur[16] = "";

    if (19 == strlen(it->name) && '_' == it->name[8] &&
        it->name[0] >= '2') { /* 时间戳名形态粗校验：非此形态按原名显示 */
        /* yyyymmdd_HHMMSS：name[4..5]=月、[6..7]=日、[9..10]=时、[11..12]=分 */
        snprintf(when, sizeof(when), "%.2s-%.2s %.2s:%.2s", it->name + 4, it->name + 6,
                 it->name + 9, it->name + 11);
    } else {
        snprintf(when, sizeof(when), "%.10s", it->name); /* bootNNN 原样 */
    }

    if (it->dur_ms >= 1000) {
        snprintf(dur, sizeof(dur), "%u.%us", (unsigned)(it->dur_ms / 1000),
                 (unsigned)((it->dur_ms / 100) % 10));
    } else {
        snprintf(dur, sizeof(dur), "%ums", (unsigned)it->dur_ms);
    }

    snprintf(out, n, "%s  %s", when, dur);
}

/* ---------- 列表 ---------- */

static void highlight_playing(void)
{
    for (int i = 0; i < s_count && i < MEMO_LIST_MAX; i++) {
        if (NULL == s_rows[i]) {
            continue;
        }
        lv_obj_set_style_bg_color(s_rows[i], lv_color_hex(i == s_playing ? 0x1d4ed8 : 0x1e293b), 0);
    }
}

static void refresh_list(void)
{
    char cap[48];
    char keep_name[32] = {0}; /* 刷新后回放中的条目仍在：保留高亮 */
    uint32_t bytes = 0;
    int n = 0;
    int rt = 0;

    if (NULL == s_list) {
        return;
    }

    if (s_playing >= 0 && s_playing < s_count) {
        snprintf(keep_name, sizeof(keep_name), "%s", s_items[s_playing].name);
    }
    s_playing = -1;
    s_count = 0;
    lv_obj_clean(s_list);
    memset(s_rows, 0, sizeof(s_rows));

    rt = voice_memo_refresh(s_items, MEMO_LIST_MAX, &n, &bytes);
    s_count = (rt == 0) ? n : 0;

    /* 容量头：条数 + 目录实际占用 */
    snprintf(cap, sizeof(cap), "共 %d 条 · %uK", s_count, (unsigned)((bytes + 1023) / 1024));
    lv_label_set_text(s_cap_lbl, cap);

    if (0 != rt) {
        lv_obj_t *lbl = label_new(s_list, "无 TF 卡，备忘录不可用", 0xfbbf24);

        lv_obj_set_width(lbl, 280);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
        status_set("存储不可用", 0xf87171);
        return;
    }
    if (0 == s_count) {
        label_new(s_list, "暂无录音，点「录音」开始", 0x64748b);
        return;
    }

    for (int i = 0; i < s_count; i++) {
        char text[64];
        char fit[64];
        lv_obj_t *row = lv_button_create(s_list);
        lv_obj_t *lbl = NULL;
        lv_obj_t *del = NULL;

        lv_obj_set_size(row, 296, 34);
        lv_obj_set_style_bg_color(row, lv_color_hex(0x1e293b), 0);
        lv_obj_set_style_radius(row, 4, 0);
        lv_obj_set_style_border_width(row, 0, 0);
        lv_obj_set_style_shadow_width(row, 0, 0);
        lv_obj_set_style_pad_all(row, 4, 0);
        lv_obj_add_event_cb(row, row_play_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        item_text(&s_items[i], text, sizeof(text));
        ui_text_fit(fit, sizeof(fit), text, &lv_font_cjk_16, 200);
        lbl = label_new(row, fit, 0xe5e7eb);
        lv_obj_set_width(lbl, 200);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
        lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 0, 0);

        /* 行内小删除按钮：LVGL 点击命中子对象时事件只发给命中者，不会同时
         * 触发 row 的 CLICKED，无需冒泡处理 */
        del = lv_button_create(row);
        lv_obj_set_size(del, 40, 26);
        lv_obj_align(del, LV_ALIGN_RIGHT_MID, 0, 0);
        lv_obj_set_style_bg_color(del, lv_color_hex(0x7f1d1d), 0);
        lv_obj_set_style_radius(del, 4, 0);
        lv_obj_set_style_border_width(del, 0, 0);
        lv_obj_set_style_shadow_width(del, 0, 0);
        lbl = label_new(del, "删", 0xffffff);
        lv_obj_center(lbl);
        lv_obj_add_event_cb(del, row_del_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        s_rows[i] = row;
    }

    /* 回放中的条目按名字找回索引，恢复高亮（保存新录音后列表重建的场景） */
    for (int i = 0; i < s_count; i++) {
        if ('\0' != keep_name[0] && 0 == strcmp(s_items[i].name, keep_name)) {
            s_playing = i;
            highlight_playing();
            break;
        }
    }
}

/* ---------- 事件 ---------- */

static void row_play_cb(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    int rt = 0;

    if (idx < 0 || idx >= s_count) {
        return;
    }

    if (idx == s_playing && voice_memo_play_active()) {
        voice_memo_play_stop(); /* 再点同一条 = 停止 */
        status_set("已停止回放", 0x64748b);
        return;
    }

    rt = voice_memo_play_open(s_items[idx].name);
    if (OPRT_OK == rt) {
        s_playing = idx;
        highlight_playing();
        status_set("回放中…", 0x93c5fd);
    } else if (OPRT_NOT_SUPPORTED == rt) {
        status_set("文件不支持（非本机录音格式）", 0xfbbf24);
        s_playing = -1;
    } else if (OPRT_MALLOC_FAILED == rt) {
        status_set("内存不足，无法回放", 0xf87171);
        s_playing = -1;
    } else if (voice_memo_recording()) {
        /* play_open 因录音占用而拒绝：与文件/卡故障区分开（录音中点行播） */
        status_set("录音中，先点「停止」再播放", 0xfbbf24);
        s_playing = -1;
    } else {
        status_set("读取失败，文件或卡异常", 0xf87171);
        s_playing = -1;
    }
}

static void dlg_close(void)
{
    if (NULL != s_dlg) {
        lv_obj_delete(s_dlg);
        s_dlg = NULL;
    }
}

static void dlg_ok_cb(lv_event_t *e)
{
    (void)e;

    if ('\0' != s_del_name[0]) {
        int rt = voice_memo_delete(s_del_name);

        if (0 != rt) {
            status_set("删除失败", 0xf87171);
            PR_ERR("memo delete %s failed: %d", s_del_name, rt);
        } else {
            status_set("已删除", 0x4ade80);
            /* 正在回放的就是这条：按名字比对后再停（列表可能在弹窗期间被
             * timer 重建，s_playing 指的已不是同一条） */
            if (s_playing >= 0 && s_playing < s_count &&
                0 == strcmp(s_items[s_playing].name, s_del_name)) {
                voice_memo_play_stop();
            }
        }
    }
    s_del_name[0] = '\0';
    dlg_close();
    refresh_list();
}

static void dlg_cancel_cb(lv_event_t *e)
{
    (void)e;
    s_del_name[0] = '\0';
    dlg_close();
}

static void row_del_cb(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    lv_obj_t *panel = NULL;
    lv_obj_t *lbl = NULL;
    char text[64];

    if (idx < 0 || idx >= s_count) {
        return;
    }

    dlg_close();
    snprintf(s_del_name, sizeof(s_del_name), "%s", s_items[idx].name); /* 名字快照，见声明处 */

    /* 确认弹窗：挂 s_root（M1 规矩：按需应用弹层不得挂 screen） */
    s_dlg = lv_obj_create(s_root);
    lv_obj_remove_style_all(s_dlg);
    lv_obj_set_size(s_dlg, 320, 412);
    lv_obj_set_pos(s_dlg, 0, 0);
    lv_obj_set_style_bg_color(s_dlg, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_dlg, LV_OPA_60, 0);
    lv_obj_remove_flag(s_dlg, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_dlg, LV_OBJ_FLAG_CLICKABLE); /* 吃掉下层点击 */

    panel = lv_obj_create(s_dlg);
    lv_obj_set_size(panel, 300, 150);
    lv_obj_set_pos(panel, 10, 80);
    lv_obj_set_style_bg_color(panel, lv_color_hex(0x111827), 0);
    lv_obj_set_style_border_color(panel, lv_color_hex(0x2563eb), 0);
    lv_obj_set_style_border_width(panel, 1, 0);
    lv_obj_set_style_radius(panel, 8, 0);
    lv_obj_remove_flag(panel, LV_OBJ_FLAG_SCROLLABLE);

    lbl = label_new(panel, "删除这条录音？", 0xe5e7eb);
    lv_obj_set_pos(lbl, 10, 8);

    item_text(&s_items[idx], text, sizeof(text));
    lbl = label_new(panel, text, 0xf87171);
    lv_obj_set_pos(lbl, 10, 46);
    lv_obj_set_width(lbl, 280);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);

    {
        lv_obj_t *ok = btn_new(panel, 130, 100, 72, 36, "确定", 0x2563eb, dlg_ok_cb);

        (void)ok;
        (void)btn_new(panel, 210, 100, 80, 36, "取消", 0x475569, dlg_cancel_cb);
    }
}

static void rec_cb(lv_event_t *e)
{
    (void)e;

    if (FS_APP_STORAGE_TF != fs_app_storage()) {
        status_set("未插 TF 卡，录音只在内存里", 0xfbbf24);
        return;
    }
    if (voice_memo_recording()) {
        /* 防重入：audio_app_start_rec 不拒绝 RECORDING 态，重复点会把已录
         * 数据清零重录，必须在这里拦 */
        status_set("已在录音中", 0xfbbf24);
        return;
    }

    {
        int rt = voice_memo_rec_start();

        if (0 != rt) {
            status_set("录音失败（回放中或音频未就绪）", 0xf87171);
        }
    }
}

static void stop_rec_cb(lv_event_t *e)
{
    (void)e;

    if (!voice_memo_recording()) {
        return;
    }

    {
        char name[32] = {0};
        int rt = voice_memo_rec_stop_save(name, sizeof(name));

        if (OPRT_OK == rt) {
            status_set("已保存", 0x4ade80);
            /* 手动路径已落盘：把 prev 同步到当前态。否则 200ms 后 timer 看到余
             * RECORDING→READY"翻转沿"会再走一次 rec_stop_save（守卫放宽后能
             * 过），重复落盘一条副本并覆盖"已保存"提示 */
            s_rec_prev = audio_app_state();
        } else if (FS_APP_STORAGE_TF != fs_app_storage()) {
            status_set("未插 TF 卡，录音已丢弃", 0xf87171);
        } else {
            status_set("保存失败（卡满或写卡出错）", 0xf87171);
        }
        refresh_list();
    }
}

static void del_cb(lv_event_t *e)
{
    (void)e;
    /* 删除入口统一在列表行右侧的小"删"按钮（规格定义），顶部按钮只作提示，
     * 避免无选中语义的重复入口 */
    if (s_count <= 0) {
        status_set("没有录音", 0xfbbf24);
    } else {
        status_set("删除：点列表条目右侧的「删」", 0xfbbf24);
    }
}

static void refresh_btn_cb(lv_event_t *e)
{
    (void)e;
    refresh_list();
    status_set("已刷新", 0x64748b);
}

/* ---------- 周期任务 ---------- */

static void memo_timer_cb(lv_timer_t *t)
{
    (void)t;

    char buf[64];
    uint32_t el = 0;
    uint32_t total = 0;

    if (!s_visible || NULL == s_status_lbl) {
        return;
    }

    /* 录满自动停（audio_app 回调里置 READY）：捕获翻转沿自动落盘，
     * 用户不需要再点一次停止 */
    {
        AUDIO_APP_STATE_E st = audio_app_state();

        if (AUDIO_APP_RECORDING == s_rec_prev && AUDIO_APP_RECORDING != st &&
            s_visible) {
            char name[32] = {0};
            int rt = voice_memo_rec_stop_save(name, sizeof(name));

            if (OPRT_OK == rt) {
                status_set("录满 10 秒，已自动保存", 0x4ade80);
                refresh_list(); /* 只有真落了盘才重建列表 */
            } else {
                /* 保存失败不 refresh_list：目录里没有新文件，重建列表毫无意义，
                 * 反而可能用"存储不可用"等文案把失败提示盖掉 */
                status_set("录音已停止，保存失败", 0xf87171);
            }
        }
        s_rec_prev = st;
    }

    /* 录音状态行 */
    if (voice_memo_recording()) {
        uint32_t ms = voice_memo_rec_ms();

        snprintf(buf, sizeof(buf), "录音 %u.%us / 10.0s", (unsigned)(ms / 1000),
                 (unsigned)((ms / 100) % 10));
        status_set(buf, 0xf87171);
        lv_bar_set_value(s_bar, 0, LV_ANIM_OFF); /* 录音期间进度条归零 */
        return;
    }

    /* 回放进度（估算值，结束以 play_active 翻 false 为准） */
    if (voice_memo_play_progress(&el, &total)) {
        snprintf(buf, sizeof(buf), "回放 %u.%us / %u.%us", (unsigned)(el / 1000),
                 (unsigned)((el / 100) % 10), (unsigned)(total / 1000),
                 (unsigned)((total / 100) % 10));
        status_set(buf, 0x93c5fd);
        lv_bar_set_value(s_bar, (0 == total) ? 0 : (int32_t)(el * 100 / total), LV_ANIM_OFF);
        return;
    }

    if (s_playing >= 0) {
        /* 播放刚结束：收尾高亮与状态 */
        s_playing = -1;
        highlight_playing();
        lv_bar_set_value(s_bar, 0, LV_ANIM_OFF);
        status_set("回放结束", 0x64748b);
    }
}

/* ---------- 对外（M1 注册表四件套） ---------- */

void ui_memo_create(lv_obj_t *parent)
{
    if (NULL != s_root) {
        return; /* 重复 create 防御（注册表机制下不应发生） */
    }

    s_root = lv_obj_create(parent);
    lv_obj_remove_style_all(s_root);
    lv_obj_set_size(s_root, lv_pct(100), lv_pct(100));
    lv_obj_remove_flag(s_root, LV_OBJ_FLAG_SCROLLABLE);

    {
        lv_obj_t *title = label_new(s_root, "备忘录", 0x7dd3fc);

        lv_obj_set_pos(title, 8, 2);
    }

    s_cap_lbl = label_new(s_root, "共 0 条 · 0K", 0x94a3b8);
    lv_obj_set_pos(s_cap_lbl, 120, 2);
    lv_obj_set_width(s_cap_lbl, 192);
    lv_label_set_long_mode(s_cap_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(s_cap_lbl, LV_TEXT_ALIGN_RIGHT, 0);

    s_status_lbl = label_new(s_root, "空闲  最长 10 秒", 0x94a3b8);
    lv_obj_set_pos(s_status_lbl, 8, 24);
    lv_obj_set_width(s_status_lbl, 304);
    lv_label_set_long_mode(s_status_lbl, LV_LABEL_LONG_DOT);

    s_list = lv_obj_create(s_root);
    lv_obj_set_pos(s_list, 6, 46);
    lv_obj_set_size(s_list, 308, 214);
    lv_obj_set_style_bg_color(s_list, lv_color_hex(0x111827), 0);
    lv_obj_set_style_bg_opa(s_list, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(s_list, lv_color_hex(0x1e293b), 0);
    lv_obj_set_style_border_width(s_list, 1, 0);
    lv_obj_set_style_radius(s_list, 6, 0);
    lv_obj_set_style_pad_all(s_list, 4, 0);
    lv_obj_set_style_pad_row(s_list, 3, 0);
    lv_obj_set_flex_flow(s_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_add_flag(s_list, LV_OBJ_FLAG_SCROLLABLE);

    s_bar = lv_bar_create(s_root);
    lv_obj_set_pos(s_bar, 8, 268);
    lv_obj_set_size(s_bar, 304, 14);
    lv_bar_set_range(s_bar, 0, 100);
    lv_bar_set_value(s_bar, 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(s_bar, lv_color_hex(0x1e293b), 0);
    lv_obj_set_style_bg_color(s_bar, lv_color_hex(0x2563eb), LV_PART_INDICATOR);

    s_rec_btn = btn_new(s_root, 8, 296, 70, 36, "录音", 0xdc2626, rec_cb);
    s_stop_btn = btn_new(s_root, 86, 296, 70, 36, "停止", 0x475569, stop_rec_cb);
    s_del_btn = btn_new(s_root, 164, 296, 70, 36, "删除", 0xb45309, del_cb);
    (void)btn_new(s_root, 242, 296, 70, 36, "刷新", 0x0f766e, refresh_btn_cb);
    (void)s_rec_btn;
    (void)s_stop_btn;
    (void)s_del_btn;

    s_timer = lv_timer_create(memo_timer_cb, 200, NULL);

    PR_NOTICE("ui_memo created");
}

void ui_memo_on_show(void)
{
    s_visible = true;
    s_rec_prev = audio_app_state();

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
    /* 与 ui_media_on_hide 同语义：停录音/回放，录音数据不落盘（媒体页先例：
     * 切走即丢弃内存录音）。落盘属长阻塞文件 IO，不放在 hide/destroy 路径 */
    if (voice_memo_recording()) {
        audio_app_stop_rec();
    }
    voice_memo_play_stop();

    if (s_exempt_ok) {
        (void)ui_power_exempt_unregister(voice_memo_power_busy);
        s_exempt_ok = false;
    }

    s_visible = false;
}

void ui_memo_destroy(void)
{
    /* 幂等：重复调用 / 从未 create 过都必须安全 */
    ui_memo_on_hide();

    if (NULL != s_dlg) {
        lv_obj_delete(s_dlg);
        s_dlg = NULL;
    }
    if (NULL != s_timer) {
        lv_timer_del(s_timer);
        s_timer = NULL;
    }
    if (NULL != s_root) {
        lv_obj_del(s_root); /* 连带回收列表/弹窗外的全部本页对象 */
        s_root = NULL;
    }

    voice_memo_deinit(); /* 停播 + 释放回放 PCM 缓冲 */

    s_cap_lbl = NULL;
    s_status_lbl = NULL;
    s_list = NULL;
    s_bar = NULL;
    s_rec_btn = NULL;
    s_stop_btn = NULL;
    s_del_btn = NULL;
    memset(s_rows, 0, sizeof(s_rows));
    s_count = 0;
    s_playing = -1;
    s_del_name[0] = '\0';

    PR_NOTICE("ui_memo destroyed");
}
