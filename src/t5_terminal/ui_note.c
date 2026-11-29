/**
 * @file ui_note.c
 * @brief 玄关语音留言机页实现：三视图（留言/收听/列表）+ 时钟/红点 + 确认弹窗
 *
 * M1 按需页规矩落地（与 wip_wave2b/ui_memo 同款）：
 * - 弹窗不挂 screen（RESIDENT 才允许）；一切对象挂自身 s_root 容器；
 * - create 建 s_root，destroy 删 s_root 即整页回收，所有 static 指针置 NULL，
 *   重复 destroy 幂等；
 * - timer 在 create 建、destroy 删；on_hide 只停业务不清对象；
 * - 录音/回放经 family_note → voice_memo → audio_app 链路，本文件零线程。
 *
 * 三视图（内容区 320x412，状态栏 28 + 标签栏 40 已扣除）：
 *   VIEW_REC    留言模式（默认）：时钟 / 红点提示 / 超大留言按钮(240x150) /
 *               状态提示行 / "切换收听"
 *   VIEW_LISTEN 收听模式：红点提示 / 最新留言大按钮(240x170，按下即播) /
 *               回放进度行 / "留言列表" 与 "切换留言"
 *   VIEW_LIST   留言列表：标题容量行 / 状态行（播放/删除反馈，ui_memo 同款）
 *               / 列表（行 296x34 + 行内删）/ "返回"
 *
 * 复用 wip_wave2b 已修复的行为：录满自动停的假边沿守卫（200ms timer 捕获
 * RECORDING 翻转沿自动落盘 + 手动保存后同步 prev 抑制假沿）、READY 且有字节
 * 才允许落盘、播放竞态 20/40ms 退避（voice_memo_play_open 内部）、删除确认
 * 弹窗按名快照删除（防 timer 重建列表后按旧索引删错行）。
 */

#include "ui_note.h"
#include "family_note.h"
#include "voice_memo.h"
#include "audio_app.h"
#include "ui_power.h" /* v0.11：息屏豁免注册表（wip 阶段的本地 extern 已删，以头文件为准） */
#include "ui_font.h"
#include "ui_text.h"
#include "fs_app.h"

#include "tal_api.h"

#include <stdio.h>
#include <string.h>

#define NOTE_LIST_MAX 64

/* 三视图 */
typedef enum {
    VIEW_REC = 0,    /* 留言模式（默认） */
    VIEW_LISTEN,     /* 收听模式 */
    VIEW_LIST,       /* 留言列表 */
} NOTE_VIEW_E;

/* 前向声明：refresh_list 构建行时引用下方的事件回调 */
static void row_play_cb(lv_event_t *e);
static void row_del_cb(lv_event_t *e);

static lv_obj_t *s_root = NULL; /* 本页全部对象的根（destroy 删它） */

/* 视图容器（挂 s_root，切换只显隐） */
static lv_obj_t *s_view_rec = NULL;
static lv_obj_t *s_view_listen = NULL;
static lv_obj_t *s_view_list = NULL;

/* 留言模式（VIEW_REC）控件 */
static lv_obj_t *s_clock_lbl = NULL;  /* 时钟 "14:05"（未对时 "--:--"） */
static lv_obj_t *s_new_lbl = NULL;    /* 红点提示行："有新留言" / 空 */
static lv_obj_t *s_rec_btn = NULL;    /* 超大留言按钮 240x150 */
static lv_obj_t *s_rec_lbl = NULL;    /* 按钮文本（空闲/录音中切换） */
static lv_obj_t *s_rec_hint = NULL;   /* 状态提示行（"最长 10 秒"/计时/反馈） */
static lv_obj_t *s_rec_err = NULL;    /* 存储异常行（无卡时黄字提示） */
static lv_obj_t *s_sw_btn = NULL;     /* "切换收听" */

/* 收听模式（VIEW_LISTEN）控件 */
static lv_obj_t *s_unheard_lbl = NULL; /* 红点提示行 */
static lv_obj_t *s_play_btn = NULL;    /* 最新留言大按钮 240x170 */
static lv_obj_t *s_play_lbl = NULL;    /* 按钮文本（留言信息/播放中/空态切换） */
static lv_obj_t *s_prog_lbl = NULL;    /* 回放进度行 */
static lv_obj_t *s_list_btn = NULL;    /* "留言列表"入口 */
static lv_obj_t *s_sw_btn2 = NULL;     /* "切换留言" */

/* 留言列表（VIEW_LIST）控件 */
static lv_obj_t *s_title_lbl = NULL;   /* "留言列表 共 N 条 · XXXK" */
static lv_obj_t *s_status_lbl = NULL;  /* 状态行（播放/删除/失败反馈，ui_memo 同款） */
static lv_obj_t *s_list = NULL;
static lv_obj_t *s_back_btn = NULL;

/* 列表数据（ui_memo 同款：行按钮数组 + 条目数组 + 播放高亮索引） */
static lv_obj_t *s_rows[NOTE_LIST_MAX];
static VOICE_MEMO_ITEM_T s_items[NOTE_LIST_MAX];
static int s_count = 0;
static int s_playing = -1; /* 正在回放的列表索引，-1 无 */

/* 删除确认弹窗（挂 s_root）+ 待删文件名快照（按名删除，G2 教训：不能用行
 * 索引——timer 重建列表后条目位置可能整体挪动，按旧索引会删错行） */
static lv_obj_t *s_dlg = NULL;
static char s_del_name[32] = {0};

static NOTE_VIEW_E s_view = VIEW_REC;
static lv_timer_t *s_timer = NULL;
static bool s_visible = false;
static bool s_exempt_ok = false;
static AUDIO_APP_STATE_E s_rec_prev = AUDIO_APP_IDLE; /* 检测录满自动停（假边沿守卫） */
static int s_cur_h = -1; /* 时钟缓存：分钟未变不重绘 */
static int s_cur_m = -1;
static bool s_listen_playing = false; /* 收听大按钮播放态缓存（变化才重绘文本） */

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
                         uint32_t bg)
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

    return btn;
}

static void btn_set_bg(lv_obj_t *btn, uint32_t bg)
{
    lv_obj_set_style_bg_color(btn, lv_color_hex(bg), 0);
}

static void label_set_colored(lv_obj_t *lbl, const char *text, uint32_t color)
{
    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_color(lbl, lv_color_hex(color), 0);
}

/**
 * @brief 列表视图状态行反馈（对齐 ui_memo 的 status_set）：操作结果落一行，
 *        不用弹窗/toast——老人机反馈要就地可见
 */
static void status_set(const char *text, uint32_t color)
{
    if (NULL == s_status_lbl) {
        return;
    }
    label_set_colored(s_status_lbl, text, color);
}

/**
 * @brief 文件名 → 显示文本：yyyymmdd_HHMMSS.wav → "MM-DD HH:MM · 3.2s"；
 *        bootNNN.wav → "boot N · 3.2s"（未对时降级名，如实显示）。
 *        与 ui_memo 同款实现（留言与备忘录文件名规范一致）
 */
static void item_text(const VOICE_MEMO_ITEM_T *it, char *out, size_t n)
{
    char when[24] = "";
    char dur[16] = "";

    if (19 == strlen(it->name) && '_' == it->name[8] &&
        it->name[0] >= '2') { /* 时间戳名形态粗校验：非此形态按原名显示 */
        snprintf(when, sizeof(when), "%.2s-%.2s %.2s:%.2s", it->name + 4, it->name + 6,
                 it->name + 9, it->name + 11);
    } else {
        snprintf(when, sizeof(when), "%.10s", it->name);
    }

    if (it->dur_ms >= 1000) {
        snprintf(dur, sizeof(dur), "%u.%us", (unsigned)(it->dur_ms / 1000),
                 (unsigned)((it->dur_ms / 100) % 10));
    } else {
        snprintf(dur, sizeof(dur), "%ums", (unsigned)it->dur_ms);
    }

    snprintf(out, n, "%s  %s", when, dur);
}

/* ---------- 视图切换 ---------- */

static void show_view(NOTE_VIEW_E v)
{
    s_view = v;
    lv_obj_add_flag(s_view_rec, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_view_listen, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_view_list, LV_OBJ_FLAG_HIDDEN);

    switch (v) {
    case VIEW_REC:
        lv_obj_remove_flag(s_view_rec, LV_OBJ_FLAG_HIDDEN);
        break;
    case VIEW_LISTEN:
        lv_obj_remove_flag(s_view_listen, LV_OBJ_FLAG_HIDDEN);
        break;
    case VIEW_LIST:
        lv_obj_remove_flag(s_view_list, LV_OBJ_FLAG_HIDDEN);
        break;
    default:
        break;
    }
}

/* ---------- 页面状态刷新 ---------- */

/**
 * @brief 时钟：分钟比对后才重绘；时间未同步（设备无 RTC 电池，开机 1970）
 *        如实显示 "--:--"。时间取 UTC（与留言文件名的时间戳同源，显示一致）
 */
static void clock_update(void)
{
    TIME_T posix = tal_time_get_posix();
    POSIX_TM_S tm;
    char buf[12];

    memset(&tm, 0, sizeof(tm));
    if (NULL == tal_time_gmtime_r(&posix, &tm) || tm.tm_year + 1900 < 2024) {
        s_cur_h = -1;
        s_cur_m = -1;
        lv_label_set_text(s_clock_lbl, "--:--");
        return;
    }
    if (tm.tm_hour == s_cur_h && tm.tm_min == s_cur_m) {
        return; /* 分钟未变不重绘 */
    }
    s_cur_h = tm.tm_hour;
    s_cur_m = tm.tm_min;
    snprintf(buf, sizeof(buf), "%02d:%02d", s_cur_h, s_cur_m);
    lv_label_set_text(s_clock_lbl, buf);
}

/**
 * @brief 红点提示行（留言/收听两视图各一行）：有未听留言时红字"有新留言"，
 *        否则空（元素少：听过就消失，不留灰字）
 */
static void unheard_update(void)
{
    if (family_note_has_unheard()) {
        label_set_colored(s_new_lbl, "有新留言", 0xf87171);
        label_set_colored(s_unheard_lbl, "有新留言", 0xf87171);
    } else {
        lv_label_set_text(s_new_lbl, "");
        lv_label_set_text(s_unheard_lbl, "");
    }
}

/**
 * @brief 收听大按钮文本/底色：空态 / 播放中 / 空闲三态
 */
static void listen_btn_update(void)
{
    char name[32];
    bool playing = family_note_play_active();

    if (playing) {
        if (!s_listen_playing) {
            s_listen_playing = true;
            lv_label_set_text(s_play_lbl, "播放中…\n再按一下停止");
            btn_set_bg(s_play_btn, 0x1e40af);
        }
        return;
    }

    if (s_listen_playing) {
        s_listen_playing = false; /* 播放刚结束：复位，文本在下方按内容重设 */
    }

    if (!family_note_latest(name, sizeof(name))) {
        lv_label_set_text(s_play_lbl, "暂无留言\n家人按一下即可录");
        btn_set_bg(s_play_btn, 0x334155);
        return;
    }

    {
        char one[48];
        char text[64];
        VOICE_MEMO_ITEM_T it;

        memset(&it, 0, sizeof(it));
        /* 显示信息取最后一次 refresh 的最新条目（含时长估算）；s_count==0 而
         * latest 有名字的组合理论上不出现（refresh 失败会同步清 latest），
         * 此处兜底用空条目显示文件名形态 */
        if (s_count > 0) {
            it = s_items[0];
        } else {
            snprintf(it.name, sizeof(it.name), "%s", name);
        }
        item_text(&it, one, sizeof(one));
        snprintf(text, sizeof(text), "最新留言\n%s", one);
        lv_label_set_text(s_play_lbl, text);
        btn_set_bg(s_play_btn, 0x2563eb);
    }
}

/**
 * @brief 留言模式页整体刷新（红点 + 时钟 + 存储异常行）
 */
static void rec_page_update(void)
{
    unheard_update();
    clock_update();

    if (FS_APP_STORAGE_TF != fs_app_storage()) {
        label_set_colored(s_rec_err, "无 TF 卡，留言不可保存", 0xfbbf24);
    } else {
        lv_label_set_text(s_rec_err, "");
    }
}

/* ---------- 列表（VIEW_LIST，ui_memo 同款交互） ---------- */

static void highlight_playing(void)
{
    for (int i = 0; i < s_count && i < NOTE_LIST_MAX; i++) {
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

    rt = family_note_refresh(s_items, NOTE_LIST_MAX, &n, &bytes);
    s_count = (rt == 0) ? n : 0;

    snprintf(cap, sizeof(cap), "留言列表 共 %d 条 · %uK", s_count,
             (unsigned)((bytes + 1023) / 1024));
    lv_label_set_text(s_title_lbl, cap);

    if (0 != rt) {
        lv_obj_t *lbl = label_new(s_list, "无 TF 卡，留言列表不可用", 0xfbbf24);

        lv_obj_set_width(lbl, 280);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
        status_set("存储不可用", 0xf87171); /* ui_memo 同款：列表区行内提示 + 状态行 */
        return;
    }
    if (0 == s_count) {
        label_new(s_list, "暂无留言，回留言模式按一下录", 0x64748b);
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

    /* 回放中的条目按名字找回索引，恢复高亮（列表被重建的场景） */
    for (int i = 0; i < s_count; i++) {
        if ('\0' != keep_name[0] && 0 == strcmp(s_items[i].name, keep_name)) {
            s_playing = i;
            highlight_playing();
            break;
        }
    }
}

/* ---------- 事件 ---------- */

/**
 * @brief 超大留言按钮：空闲按下开始录音；录音中再按结束并落盘（数据层保存
 *        成功后响提示音）
 */
static void rec_btn_cb(lv_event_t *e)
{
    (void)e;

    if (FS_APP_STORAGE_TF != fs_app_storage()) {
        label_set_colored(s_rec_hint, "未插 TF 卡，留言只在内存里", 0xfbbf24);
        return;
    }
    if (family_note_recording()) {
        /* 录音中再按 = 结束并保存。防重入由 voice_memo_rec_stop_save 的
         * 状态守卫（RECORDING 或 READY+有字节）兜底 */
        char name[32] = {0};
        int rt = family_note_rec_stop_save(name, sizeof(name));

        if (OPRT_OK == rt) {
            label_set_colored(s_rec_hint, "已保存", 0x4ade80);
            /* 手动路径已落盘：把 prev 同步到当前态。否则 200ms 后 timer 看到
             * 余 RECORDING→READY"翻转沿"会再走一次保存（守卫放宽后能过），
             * 重复落盘一条副本并覆盖"已保存"提示（ui_memo 同款假边沿守卫） */
            s_rec_prev = audio_app_state();
            refresh_list();
            unheard_update();
        } else {
            label_set_colored(s_rec_hint, "保存失败（卡满或写卡出错）", 0xf87171);
        }
        return;
    }

    {
        int rt = family_note_rec_start();

        if (0 != rt) {
            label_set_colored(s_rec_hint, "录音失败（回放中或音频未就绪）", 0xf87171);
        }
    }
}

/**
 * @brief 收听大按钮：空闲且有最新留言 → 播放；播放中 → 停止
 */
static void play_btn_cb(lv_event_t *e)
{
    (void)e;
    char name[32];

    if (family_note_play_active()) {
        family_note_play_stop(); /* 再点 = 停止（文本/进度由 timer 收尾复位） */
        return;
    }
    if (!family_note_latest(name, sizeof(name))) {
        return; /* 空目录：按钮显示"暂无留言"，点击无操作 */
    }

    {
        int rt = family_note_play_open(name);

        if (OPRT_OK != rt) {
            if (OPRT_NOT_SUPPORTED == rt) {
                label_set_colored(s_prog_lbl, "文件不支持（非本机录音格式）", 0xfbbf24);
            } else if (OPRT_MALLOC_FAILED == rt) {
                label_set_colored(s_prog_lbl, "内存不足，无法回放", 0xf87171);
            } else if (family_note_recording()) {
                label_set_colored(s_prog_lbl, "录音中，先结束录音再收听", 0xfbbf24);
            } else if (AUDIO_APP_PLAYING == audio_app_state()) {
                /* 忙 ≠ 故障（审查修复）：刚录完的提示音（0.3s play_extern）或
                 * 上一条回放还在播放线程里，play_open 的 20/40ms 退避耗尽仍
                 * 撞 PLAYING 被拒——旧文案"读取失败，文件或卡异常"误导用户
                 * 去检查卡；提示等一下再点即可 */
                label_set_colored(s_prog_lbl, "播放中，先结束播放再收听", 0xfbbf24);
            } else {
                label_set_colored(s_prog_lbl, "读取失败，文件或卡异常", 0xf87171);
            }
        } else {
            /* 成功即已在数据层记账 heard（family_note_play_open -> __heard_save）：
             * 红点当拍就清，不等下一次保存/删除/切视图触发 unheard_update
             * （timer 的周期刷新不含红点行，旧代码播放成功后红点一直挂着） */
            unheard_update();
        }
        /* 成功路径：按钮文本/底色由 timer 的 listen_btn_update 切到播放态 */
    }
}

/* 视图切换入口（各自独立回调，避免共用回调时 user_data 传视图枚举的间接性） */

static void sw_listen_cb(lv_event_t *e)
{
    (void)e;
    listen_btn_update();
    unheard_update();
    show_view(VIEW_LISTEN);
}

static void sw_rec_cb(lv_event_t *e)
{
    (void)e;
    rec_page_update();
    show_view(VIEW_REC);
}

static void list_open_cb(lv_event_t *e)
{
    (void)e;
    refresh_list();
    show_view(VIEW_LIST);
}

/* ---------- 删除确认弹窗（挂 s_root，按名删除） ---------- */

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
        int rt = family_note_delete(s_del_name);

        if (0 != rt) {
            PR_ERR("note delete %s failed: %d", s_del_name, rt);
            status_set("删除失败", 0xf87171); /* ui_memo 同款反馈 */
        } else {
            status_set("已删除", 0x4ade80);
            /* 正在回放的就是这条：按名字比对后再停（列表可能在弹窗期间被
             * timer 重建，s_playing 指的已不是同一条） */
            if (s_playing >= 0 && s_playing < s_count &&
                0 == strcmp(s_items[s_playing].name, s_del_name)) {
                family_note_play_stop();
            }
            unheard_update();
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

    lbl = label_new(panel, "删除这条留言？", 0xe5e7eb);
    lv_obj_set_pos(lbl, 10, 8);

    item_text(&s_items[idx], text, sizeof(text));
    lbl = label_new(panel, text, 0xf87171);
    lv_obj_set_pos(lbl, 10, 46);
    lv_obj_set_width(lbl, 280);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);

    {
        lv_obj_t *ok = btn_new(panel, 130, 100, 72, 36, "确定", 0x2563eb);

        lv_obj_add_event_cb(ok, dlg_ok_cb, LV_EVENT_CLICKED, NULL);
        lv_obj_t *cancel = btn_new(panel, 210, 100, 80, 36, "取消", 0x475569);

        lv_obj_add_event_cb(cancel, dlg_cancel_cb, LV_EVENT_CLICKED, NULL);
    }
}

static void row_play_cb(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    int rt = 0;

    if (idx < 0 || idx >= s_count) {
        return;
    }

    if (idx == s_playing && family_note_play_active()) {
        family_note_play_stop(); /* 再点同一条 = 停止 */
        status_set("已停止回放", 0x64748b);
        return;
    }

    rt = family_note_play_open(s_items[idx].name);
    if (OPRT_OK == rt) {
        s_playing = idx;
        status_set("回放中…", 0x93c5fd);
        unheard_update(); /* 播放成功即已记账 heard：红点行同拍刷新（同 play_btn_cb） */
    } else {
        /* 失败文案与 play_btn_cb 同口径（含忙/读失败区分），落状态行 */
        if (OPRT_NOT_SUPPORTED == rt) {
            status_set("文件不支持（非本机录音格式）", 0xfbbf24);
        } else if (OPRT_MALLOC_FAILED == rt) {
            status_set("内存不足，无法回放", 0xf87171);
        } else if (family_note_recording()) {
            status_set("录音中，先结束录音再收听", 0xfbbf24);
        } else if (AUDIO_APP_PLAYING == audio_app_state()) {
            status_set("播放中，先结束播放再收听", 0xfbbf24);
        } else {
            status_set("读取失败，文件或卡异常", 0xf87171);
        }
        s_playing = -1;
    }
    highlight_playing();
}

/* ---------- 周期任务（200ms） ---------- */

static void note_timer_cb(lv_timer_t *t)
{
    (void)t;

    char buf[64];
    uint32_t el = 0;
    uint32_t total = 0;

    if (!s_visible) {
        return;
    }

    /* 录满自动停（audio_app 回调里置 READY）：捕获翻转沿自动落盘，用户不需要
     * 再点一次；提示音由 family_note_rec_stop_save 数据层统一出声 */
    {
        AUDIO_APP_STATE_E st = audio_app_state();

        if (AUDIO_APP_RECORDING == s_rec_prev && AUDIO_APP_RECORDING != st && s_visible) {
            char name[32] = {0};
            int rt = family_note_rec_stop_save(name, sizeof(name));

            if (OPRT_OK == rt) {
                label_set_colored(s_rec_hint, "录满 10 秒，已自动保存", 0x4ade80);
                refresh_list(); /* 只有真落了盘才重建列表 */
                unheard_update();
            } else {
                /* 保存失败不 refresh_list：目录里没有新文件，重建列表毫无意义，
                 * 反而可能用"存储不可用"等文案把失败提示盖掉（ui_memo 同款） */
                label_set_colored(s_rec_hint, "录音已停止，保存失败", 0xf87171);
            }
        }
        s_rec_prev = st;
    }

    /* 留言模式页：时钟 + 录音状态/按钮态 */
    if (VIEW_REC == s_view) {
        clock_update();
        if (family_note_recording()) {
            uint32_t ms = family_note_rec_ms();

            snprintf(buf, sizeof(buf), "录音 %u.%us / 10.0s · 再按一下结束",
                     (unsigned)(ms / 1000), (unsigned)((ms / 100) % 10));
            label_set_colored(s_rec_hint, buf, 0xf87171);
            lv_label_set_text(s_rec_lbl, "录音中…");
            btn_set_bg(s_rec_btn, 0xdc2626);
        } else {
            /* 空闲态复位按钮（录音结束沿/手动保存后回到"按一下留言"）；
             * 反馈行保留最后一次动作的结果（"已保存"/错误提示），不被覆盖 */
            lv_label_set_text(s_rec_lbl, "按一下留言");
            btn_set_bg(s_rec_btn, 0x2563eb);
        }
    }

    /* 回放进度（估算值，结束以 play_active 翻 false 为准）与播放结束收尾。
     * 收尾不依赖视图：列表页发起的回放结束后也要清行高亮 */
    if (family_note_play_progress(&el, &total)) {
        listen_btn_update(); /* 内部只在播放态首次进入时改文本/底色 */
        if (VIEW_LISTEN == s_view) {
            snprintf(buf, sizeof(buf), "回放 %u.%us / %u.%us", (unsigned)(el / 1000),
                     (unsigned)((el / 100) % 10), (unsigned)(total / 1000),
                     (unsigned)((total / 100) % 10));
            label_set_colored(s_prog_lbl, buf, 0x93c5fd);
        }
    } else {
        bool was_playing = s_listen_playing;

        listen_btn_update(); /* 复位按钮文本/底色（s_listen_playing 归 false） */
        if (was_playing && VIEW_LISTEN == s_view) {
            label_set_colored(s_prog_lbl, "回放结束", 0x64748b);
        }
        if (s_playing >= 0) {
            s_playing = -1;
            highlight_playing();
            status_set("回放结束", 0x64748b); /* 列表页发起的回放：状态行同拍收尾 */
        }
    }
}

/* ---------- 对外（M1 注册表四件套） ---------- */

void ui_note_create(lv_obj_t *parent)
{
    if (NULL != s_root) {
        return; /* 重复 create 防御（注册表机制下不应发生） */
    }

    s_root = lv_obj_create(parent);
    lv_obj_remove_style_all(s_root);
    lv_obj_set_size(s_root, lv_pct(100), lv_pct(100));
    lv_obj_remove_flag(s_root, LV_OBJ_FLAG_SCROLLABLE);

    /* ===== VIEW_REC：留言模式（默认页，玄关摆放形态，元素刻意少） ===== */
    s_view_rec = lv_obj_create(s_root);
    lv_obj_remove_style_all(s_view_rec);
    lv_obj_set_size(s_view_rec, lv_pct(100), lv_pct(100));
    lv_obj_remove_flag(s_view_rec, LV_OBJ_FLAG_SCROLLABLE);

    s_clock_lbl = label_new(s_view_rec, "--:--", 0xe5e7eb);
    lv_obj_set_width(s_clock_lbl, 320);
    lv_obj_set_style_text_align(s_clock_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(s_clock_lbl, 0, 4);

    s_new_lbl = label_new(s_view_rec, "", 0xf87171);
    lv_obj_set_width(s_new_lbl, 320);
    lv_obj_set_style_text_align(s_new_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(s_new_lbl, 0, 30);

    s_rec_btn = lv_button_create(s_view_rec);
    lv_obj_set_pos(s_rec_btn, 40, 64);
    lv_obj_set_size(s_rec_btn, 240, 150); /* 规格 ≥200x120 */
    lv_obj_set_style_bg_color(s_rec_btn, lv_color_hex(0x2563eb), 0);
    lv_obj_set_style_bg_color(s_rec_btn, lv_color_hex(0x4b5f7d), LV_STATE_PRESSED);
    lv_obj_set_style_radius(s_rec_btn, 10, 0);
    lv_obj_set_style_border_width(s_rec_btn, 0, 0);
    lv_obj_set_style_shadow_width(s_rec_btn, 0, 0);
    s_rec_lbl = label_new(s_rec_btn, "按一下留言", 0xffffff);
    lv_obj_center(s_rec_lbl);
    lv_obj_add_event_cb(s_rec_btn, rec_btn_cb, LV_EVENT_CLICKED, NULL);

    s_rec_hint = label_new(s_view_rec, "最长 10 秒", 0x64748b);
    lv_obj_set_width(s_rec_hint, 320);
    lv_obj_set_style_text_align(s_rec_hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(s_rec_hint, 0, 224);

    s_rec_err = label_new(s_view_rec, "", 0xfbbf24);
    lv_obj_set_width(s_rec_err, 320);
    lv_obj_set_style_text_align(s_rec_err, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(s_rec_err, 0, 250);

    s_sw_btn = btn_new(s_view_rec, 90, 350, 140, 44, "切换收听", 0x0f766e);
    lv_obj_add_event_cb(s_sw_btn, sw_listen_cb, LV_EVENT_CLICKED, NULL);

    /* ===== VIEW_LISTEN：收听模式 ===== */
    s_view_listen = lv_obj_create(s_root);
    lv_obj_remove_style_all(s_view_listen);
    lv_obj_set_size(s_view_listen, lv_pct(100), lv_pct(100));
    lv_obj_remove_flag(s_view_listen, LV_OBJ_FLAG_SCROLLABLE);

    s_unheard_lbl = label_new(s_view_listen, "", 0xf87171);
    lv_obj_set_width(s_unheard_lbl, 320);
    lv_obj_set_style_text_align(s_unheard_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(s_unheard_lbl, 0, 2);

    s_play_btn = lv_button_create(s_view_listen);
    lv_obj_set_pos(s_play_btn, 40, 34);
    lv_obj_set_size(s_play_btn, 240, 170);
    lv_obj_set_style_bg_color(s_play_btn, lv_color_hex(0x334155), 0);
    lv_obj_set_style_bg_color(s_play_btn, lv_color_hex(0x4b5f7d), LV_STATE_PRESSED);
    lv_obj_set_style_radius(s_play_btn, 10, 0);
    lv_obj_set_style_border_width(s_play_btn, 0, 0);
    lv_obj_set_style_shadow_width(s_play_btn, 0, 0);
    s_play_lbl = label_new(s_play_btn, "暂无留言", 0xffffff);
    lv_obj_center(s_play_lbl);
    lv_obj_add_event_cb(s_play_btn, play_btn_cb, LV_EVENT_CLICKED, NULL);

    s_prog_lbl = label_new(s_view_listen, "", 0x93c5fd);
    lv_obj_set_width(s_prog_lbl, 320);
    lv_obj_set_style_text_align(s_prog_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(s_prog_lbl, 0, 212);

    s_list_btn = btn_new(s_view_listen, 50, 310, 100, 46, "留言列表", 0x475569);
    lv_obj_add_event_cb(s_list_btn, list_open_cb, LV_EVENT_CLICKED, NULL);

    s_sw_btn2 = btn_new(s_view_listen, 170, 310, 100, 46, "切换留言", 0x0f766e);
    lv_obj_add_event_cb(s_sw_btn2, sw_rec_cb, LV_EVENT_CLICKED, NULL);

    /* ===== VIEW_LIST：留言列表 ===== */
    s_view_list = lv_obj_create(s_root);
    lv_obj_remove_style_all(s_view_list);
    lv_obj_set_size(s_view_list, lv_pct(100), lv_pct(100));
    lv_obj_remove_flag(s_view_list, LV_OBJ_FLAG_SCROLLABLE);

    s_title_lbl = label_new(s_view_list, "留言列表 共 0 条", 0x7dd3fc);
    lv_obj_set_pos(s_title_lbl, 8, 2);

    s_status_lbl = label_new(s_view_list, "", 0x94a3b8);
    lv_obj_set_pos(s_status_lbl, 8, 24);
    lv_obj_set_width(s_status_lbl, 304);
    lv_label_set_long_mode(s_status_lbl, LV_LABEL_LONG_DOT);

    s_list = lv_obj_create(s_view_list);
    lv_obj_set_pos(s_list, 6, 46); /* 状态行占 y24..42：列表整体下移 20px（原 y26） */
    lv_obj_set_size(s_list, 308, 300);
    lv_obj_set_style_bg_color(s_list, lv_color_hex(0x111827), 0);
    lv_obj_set_style_bg_opa(s_list, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(s_list, lv_color_hex(0x1e293b), 0);
    lv_obj_set_style_border_width(s_list, 1, 0);
    lv_obj_set_style_radius(s_list, 6, 0);
    lv_obj_set_style_pad_all(s_list, 4, 0);
    lv_obj_set_style_pad_row(s_list, 3, 0);
    lv_obj_set_flex_flow(s_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_add_flag(s_list, LV_OBJ_FLAG_SCROLLABLE);

    s_back_btn = btn_new(s_view_list, 90, 352, 140, 44, "返回", 0x475569);
    lv_obj_add_event_cb(s_back_btn, sw_listen_cb, LV_EVENT_CLICKED, NULL);

    s_timer = lv_timer_create(note_timer_cb, 200, NULL);

    PR_NOTICE("ui_note created");
}

void ui_note_on_show(void)
{
    s_visible = true;
    s_rec_prev = audio_app_state();

    /* 数据层初始化（幂等）：切 voice_memo 目录到 family/、建目录、合成提示音、
     * 恢复未听标记；无卡时返回 <0 仍继续（列表空态 + 页面提示） */
    (void)family_note_init();

    /* 息屏豁免（假设 API）：注册失败只告警不阻断页面功能。回放豁免走
     * voice_memo_power_busy（voice_memo 装载回放态），录音豁免 ui_power 硬编码
     * 已覆盖（AUDIO_APP_RECORDING）；提示音仅 0.3s 不参与豁免 */
    if (!s_exempt_ok) {
        if (0 == ui_power_exempt_register(voice_memo_power_busy)) {
            s_exempt_ok = true;
        } else {
            PR_WARN("ui_power_exempt_register failed (integrated?)");
        }
    }

    show_view(VIEW_REC); /* 每次进入回默认留言模式（进门第一眼 = 默认页 + 红点） */
    lv_label_set_text(s_prog_lbl, ""); /* 清上次会话残留（错误提示/"回放结束"/进度），审查修复 */
    refresh_list();      /* 先刷列表：s_items/s_count 就绪后 rec/listen 页才有数据 */
    rec_page_update();
    listen_btn_update();
}

void ui_note_on_hide(void)
{
    /* 与 ui_media_on_hide / ui_memo_on_hide 同语义：停录音/回放，录音数据不落盘
     * （切走即丢弃内存录音；落盘属长阻塞文件 IO，不放在 hide/destroy 路径） */
    if (family_note_recording()) {
        audio_app_stop_rec();
    }
    family_note_play_stop();

    if (s_exempt_ok) {
        (void)ui_power_exempt_unregister(voice_memo_power_busy);
        s_exempt_ok = false;
    }

    s_visible = false;
}

void ui_note_destroy(void)
{
    /* 幂等：重复调用 / 从未 create 过都必须安全 */
    ui_note_on_hide();

    if (NULL != s_dlg) {
        lv_obj_delete(s_dlg);
        s_dlg = NULL;
    }
    if (NULL != s_timer) {
        lv_timer_del(s_timer);
        s_timer = NULL;
    }
    if (NULL != s_root) {
        lv_obj_del(s_root); /* 连带回收三视图/弹窗外全部本页对象 */
        s_root = NULL;
    }

    family_note_deinit(); /* 停播 + 释放回放 PCM 缓冲 + 释放提示音缓冲 */

    s_view_rec = NULL;
    s_view_listen = NULL;
    s_view_list = NULL;
    s_clock_lbl = NULL;
    s_new_lbl = NULL;
    s_rec_btn = NULL;
    s_rec_lbl = NULL;
    s_rec_hint = NULL;
    s_rec_err = NULL;
    s_sw_btn = NULL;
    s_unheard_lbl = NULL;
    s_play_btn = NULL;
    s_play_lbl = NULL;
    s_prog_lbl = NULL;
    s_list_btn = NULL;
    s_sw_btn2 = NULL;
    s_title_lbl = NULL;
    s_status_lbl = NULL;
    s_list = NULL;
    s_back_btn = NULL;
    memset(s_rows, 0, sizeof(s_rows));
    s_count = 0;
    s_playing = -1;
    s_del_name[0] = '\0';
    s_view = VIEW_REC;
    s_cur_h = -1;
    s_cur_m = -1;
    s_listen_playing = false;

    PR_NOTICE("ui_note destroyed");
}
