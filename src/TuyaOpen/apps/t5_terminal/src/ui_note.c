/**
 * @file ui_note.c
 * @brief 玄关语音留言机页实现（设计系统 v2 M3.1 迁移：ui_ds 组件库版）
 *
 * M3.1 迁移说明（设计文档 docs/design_system_v2.md §5.1 ui_note 行）：
 * - 骨架：ui_ds_page_shell(BACK_LAUNCHER)——页头/返回键/内容区/状态行组件
 *   拥有；三视图容器挂 body 内，显隐切换逻辑原样；
 * - 返回键为迁移新增（设计文档导航总图：留言机是 ON_DEMAND 页，返回键回
 *   启动器）；录音挽留承接 memo 试点放行模式：返回键经 back_gate 拦截弹
 *   挽留弹窗（丢弃/留下），切 tab 路径（on_hide，导航不可取消）保持"自动
 *   保存 + 全局事件知会"不变；
 * - 列表：ui_ds_list——行构建/空态/按下态/行内删钮/容量副头行组件化；
 *   回调传 item 指针（禁 index），播放高亮按名跟踪经 set_active（原
 *   s_playing 索引制改按名，同 memo 试点）；
 * - 弹窗：ui_ds_modal(danger) 删除确认，遮罩/面板/按钮几何组件内定；
 * - 按钮：视图切换/列表返回迁 ui_ds_btn_at（原 TEAL/DISABLED 散底收编
 *   SECONDARY/GHOST 语义）；留言/收听大按钮保留手写（规格要求 240x150/
 *   240x170，超组件 40 高档，设计文档 §5.1 明示保留）；
 * - 自绘区标签：语义色行迁 ui_ds_status_line（红点/提示/进度/存储异常），
 *   一级白字（时钟/大按钮首行/按钮内文本）内联建（组件无 HI 档）。
 *
 * 保留的既有修复（波 2a/2c 成果，一条不丢）：
 * - 红点出门：红点"无→有"翻转沿 ui_notify_post(INFO"新留言")，跨页事件区
 *   可见 10s（s_unheard_prev 沿缓存防重入）；
 * - 列表"返回"语义：固定回默认留言视图（视图内按钮，非页面返回）；
 * - 收听大按钮双行文本层级：首行一级字色 / 次行二级字色（双 label 叠放）；
 * - 录满自动停假边沿守卫（200ms timer 捕 RECORDING 翻转沿 + 手动保存后
 *   同步 prev）、READY 且有字节才落盘（family_note_rec_stop_save 内部）；
 * - 删除确认按名快照（s_del_name，G2 教训：弹窗期间 timer 重建列表不错行）；
 * - 删除/保存后只有真落盘才 refresh_list；
 * - 播放成功即记账 heard：红点当拍清（play_btn_cb/row_click_cb 同拍刷新）；
 * - 息屏豁免注册/注销、destroy 幂等与指针置 NULL。
 *
 * 组件库化后的行为差异（设计文档模板收敛项，非回归）：
 * - 页头新增"留言机"标题与右上"返回"键（ON_DEMAND 导航规范）；
 * - 列表反馈行从列表视图内 y24 移到 shell 状态行 y380（§6.2-B4 恒 y=380）；
 * - 删除确认弹窗升级 danger 红描边/红确认钮（§4.1 列表型规范）；
 * - 空态文案由列表组件居中托管；
 * - 容量头由列表副头行托管；
 * - 列表行主文本/副文本统一组件样式（目录/文件字色差异为组件收敛项）；
 * - 切换/返回按钮底色收编语义档（TEAL/DISABLED→SECONDARY/GHOST）。
 */

#include "ui_note.h"
#include "family_note.h"
#include "voice_memo.h"
#include "audio_app.h"
#include "ui_power.h" /* v0.11：息屏豁免注册表 */
#include "ui_font.h"
#include "ui_app.h"    /* UI_APP_ID_NOTE（红点出门事件）/ ui_app_launch */
#include "ui_notify.h" /* 波 2a：全局提示层 */
#include "ui_ds.h"     /* M3.1：设计系统组件库 */
#include "fs_app.h"
#include "weather_client.h" /* weather_client_localtime：屏幕时间按时区换算 */

#include "tal_api.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NOTE_LIST_MAX 64

/* 三视图 */
typedef enum {
    VIEW_REC = 0,    /* 留言模式（默认） */
    VIEW_LISTEN,     /* 收听模式 */
    VIEW_LIST,       /* 留言列表 */
} NOTE_VIEW_E;

/* 前向声明：删除确认弹窗回调（row_del_cb 的弹窗配置引用） */
static void del_ok_cb(void *ud);
static void del_cancel_cb(void *ud);

/* ---------- 页对象（骨架由 ui_ds 拥有，destroy 删页根即可） ---------- */

static ui_ds_page_t *s_pg = NULL;   /* 页骨架（shell） */
static ui_ds_list_t *s_list = NULL; /* 列表组件 */

/* 视图容器（挂 shell body，切换只显隐） */
static lv_obj_t *s_view_rec = NULL;
static lv_obj_t *s_view_listen = NULL;
static lv_obj_t *s_view_list = NULL;

/* 留言模式（VIEW_REC）控件 */
static lv_obj_t *s_clock_lbl = NULL;  /* 时钟 "14:05"（未对时 "--:--"，一级白字） */
static lv_obj_t *s_new_lbl = NULL;    /* 红点提示行："有新留言" / 空 */
static lv_obj_t *s_rec_btn = NULL;    /* 超大留言按钮 240x150（规格，手写保留） */
static lv_obj_t *s_rec_lbl = NULL;    /* 按钮文本（空闲/录音中切换） */
static lv_obj_t *s_rec_hint = NULL;   /* 状态提示行（"最长 10 秒"/计时/反馈） */
static lv_obj_t *s_rec_err = NULL;    /* 存储异常行（无卡时黄字提示） */
static lv_obj_t *s_sw_btn = NULL;     /* "切换收听"（组件钮） */

/* 收听模式（VIEW_LISTEN）控件 */
static lv_obj_t *s_unheard_lbl = NULL; /* 红点提示行 */
static lv_obj_t *s_play_btn = NULL;    /* 最新留言大按钮 240x170（规格，手写保留） */
static lv_obj_t *s_play_l1 = NULL;     /* 大按钮首行（一级字色，双行分层） */
static lv_obj_t *s_play_l2 = NULL;     /* 大按钮次行（二级字色，双行分层） */
static lv_obj_t *s_prog_lbl = NULL;    /* 回放进度行 */
static lv_obj_t *s_list_btn = NULL;    /* "留言列表"入口（组件钮） */
static lv_obj_t *s_sw_btn2 = NULL;     /* "切换留言"（组件钮） */

/* 留言列表（VIEW_LIST）控件 */
static lv_obj_t *s_back_btn = NULL;    /* "去留言"=回留言视图（组件钮，非页面返回） */

/* 列表数据（组件化：显示缓冲 + 条目数组 + 按名跟踪播放高亮） */
static char s_when[NOTE_LIST_MAX][24];
static char s_dur[NOTE_LIST_MAX][16];
static ui_ds_list_item_t s_rows_ui[NOTE_LIST_MAX];
static VOICE_MEMO_ITEM_T s_items[NOTE_LIST_MAX];
static int s_count = 0;
static char s_playing_name[32] = {0}; /* 正在回放的文件名（按名跟踪，重建列表后
                                       * 按名找回 item 再 set_active——列表组件
                                       * 的 item 指针在重建后失效，禁跨帧持有） */
static char s_del_name[32] = {0};     /* 待删文件名快照：确认时按名字删（G2 教训，
                                       * 弹窗期间 timer 录满自动保存会重建列表） */
static char s_del_msg[64] = {0};      /* 删除确认弹窗次行（快照格式化文本） */

static NOTE_VIEW_E s_view = VIEW_REC;
static lv_timer_t *s_timer = NULL;
static bool s_visible = false;
static bool s_exempt_ok = false;
static AUDIO_APP_STATE_E s_rec_prev = AUDIO_APP_IDLE; /* 检测录满自动停（假边沿守卫） */
static int s_cur_h = -1; /* 时钟缓存：分钟未变不重绘 */
static int s_cur_m = -1;
static bool s_listen_playing = false; /* 收听大按钮播放态缓存（变化才重绘文本） */
static bool s_unheard_prev = false;   /* 红点出门沿缓存（只在无→有 post） */

/* ---------- 小工具 ---------- */

/* 留言人标识（v0.12.1 惊艳包 B）：文件名前缀 b_/m_/w_ ↔ 显示名。定义在小
 * 工具段（item_when 与录音人选择弹窗共用；选择弹窗在下方） */
static const char *const NOTE_WHO_NAME[3] = {"爸爸", "妈妈", "我"};
static const char *const NOTE_WHO_PFX[3] = {"b_", "m_", "w_"};

/** 一级白字/按钮内文本（自绘区展示型标签，内联建；组件无 HI 档） */
static lv_obj_t *hi_label(lv_obj_t *parent, const char *text)
{
    lv_obj_t *lbl = lv_label_create(parent);

    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_font(lbl, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(UI_COL_TEXT_HI), 0);
    lv_obj_remove_flag(lbl, LV_OBJ_FLAG_CLICKABLE);
    return lbl;
}

/**
 * @brief 文件名 → 显示两段（v0.12.1 留言人标识）：新前缀名
 *        "爸爸·11-30 14:32"（b_/m_/w_ 前缀 + 时间戳）；旧时间戳名（无
 *        前缀）"留言·11-30 14:32"；boot/rec 名"爸爸·boot001"/"留言·boot001"。
 *        与 ui_memo 同款（文件名规范一致）
 */
static void item_when(const VOICE_MEMO_ITEM_T *it, char *out, size_t n)
{
    const char *who;
    const char *ts;
    size_t len;

    if ((it->name[0] == 'b' || it->name[0] == 'm' || it->name[0] == 'w') && it->name[1] == '_') {
        who = NOTE_WHO_NAME[(it->name[0] == 'b') ? 0 : (it->name[0] == 'm') ? 1 : 2];
        ts = it->name + 2;
        len = strlen(ts);
    } else {
        who = "留言"; /* 旧文件名兼容：无前缀一律显示"留言" */
        ts = it->name;
        len = strlen(ts);
    }
    if (19 == len && '_' == ts[8] && ts[0] >= '2') { /* YYYYMMDD_HHMMSS.wav=19 */
        snprintf(out, n, "%s·%.2s-%.2s %.2s:%.2s", who, ts + 4, ts + 6, ts + 9, ts + 11);
    } else {
        snprintf(out, n, "%s·%.10s", who, ts); /* bootNNN/rec_NNN 原样（DOT 截断兜底） */
    }
}

static void item_dur(const VOICE_MEMO_ITEM_T *it, char *out, size_t n)
{
    if (it->dur_ms >= 1000) {
        snprintf(out, n, "%u.%us", (unsigned)(it->dur_ms / 1000),
                 (unsigned)((it->dur_ms / 100) % 10));
    } else {
        snprintf(out, n, "%ums", (unsigned)it->dur_ms);
    }
}

/* ---------- 视图切换 ---------- */

static void rec_page_update(void); /* 前向声明：back_to_rec 复用进页刷新 */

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

/* 列表"返回"：固定回默认留言视图（视图内按钮，非页面返回；从列表进可从
 * 收听/留言两侧来，"返回"统一回默认页——原语义保留） */
static void back_to_rec_cb(void *user_data)
{
    (void)user_data;
    rec_page_update();
    show_view(VIEW_REC);
}

/* ---------- 页面状态刷新 ---------- */

/**
 * @brief 时钟：分钟比对后才重绘；时间未同步（设备无 RTC 电池，开机 1970）
 *        如实显示 "--:--"。屏幕上显示本地时间（UTC + 时区偏移）；留言文件名
 *        里的时间戳仍是 UTC，两者不要求一致
 */
static void clock_update(void)
{
    TIME_T posix = tal_time_get_posix();
    POSIX_TM_S tm;
    char buf[12];

    memset(&tm, 0, sizeof(tm));
    if (!weather_client_localtime(posix, &tm) || tm.tm_year + 1900 < 2024) {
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
 *
 * 红点出门（波 2a，保留）：只在"无→有"翻转沿 post 一条 INFO（"新留言"3 字
 * 已核对字表），事件区跨页可见 10s；持续未听期间不重复 post（防重入纪律，
 * 同 RING）。沿的来源即 family_note 未听标记的判定翻转：s_latest != s_heard
 * 由 refresh（新留言落盘/删除后）/play_open（记账 heard）驱动，本函数在上述
 * 动作的 UI 路径上被调，恰好是判定值可变之处——prev 缓存取"翻转沿"最稳妥。
 * INFO 类不亮屏不弹回（见 ui_notify.h），app_id 传留言机只为语义完整。
 * 到达路径核实（波 2c 审查）：family/ 目录只有本页写入（family_note 数据层
 * 单例），三条落盘沿（手动保存/录满自动停/切 tab 自动保存）均已同步驱动
 * 本函数——人切在别的页也会在状态栏事件区看到。数据层保持零 UI 依赖。 */
static void unheard_update(void)
{
    bool un = family_note_has_unheard();

    if (un) {
        ui_ds_status_line_set(s_new_lbl, "有新留言", UI_DS_ST_ERR);
        ui_ds_status_line_set(s_unheard_lbl, "有新留言", UI_DS_ST_ERR);
        if (!s_unheard_prev) {
            ui_notify_post(UI_NOTIFY_INFO, "新留言", UI_APP_ID_NOTE);
        }
    } else {
        ui_ds_status_line_set(s_new_lbl, "", UI_DS_ST_ERR);
        ui_ds_status_line_set(s_unheard_lbl, "", UI_DS_ST_ERR);
    }
    s_unheard_prev = un;
}

/**
 * @brief 收听大按钮文本/底色：空态 / 播放中 / 空闲三态
 *        （双 label 分层：首行一级白字 / 次行二级灰字；播放中底色用深绿，
 *        与全局"绿 = 运行中"同一含义，白字对比度达标）
 */
static void listen_btn_update(void)
{
    char name[32];
    bool playing = family_note_play_active();

    if (playing) {
        if (!s_listen_playing) {
            s_listen_playing = true;
            lv_label_set_text(s_play_l1, "播放中…");
            ui_ds_status_line_set(s_play_l2, "再按一下停止", UI_DS_ST_INFO);
            lv_obj_set_style_bg_color(s_play_btn, lv_color_hex(UI_COL_OK_DEEP), 0);
        }
        return;
    }

    if (s_listen_playing) {
        s_listen_playing = false; /* 播放刚结束：复位，文本在下方按内容重设 */
    }

    if (!family_note_latest(name, sizeof(name))) {
        lv_label_set_text(s_play_l1, "暂无留言");
        ui_ds_status_line_set(s_play_l2, "家人按一下即可录", UI_DS_ST_INFO);
        lv_obj_set_style_bg_color(s_play_btn, lv_color_hex(UI_COL_BORDER), 0);
        return;
    }

    {
        char one[48];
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
        {
            char when[24];
            char dur[16];

            item_when(&it, when, sizeof(when));
            item_dur(&it, dur, sizeof(dur));
            snprintf(one, sizeof(one), "%s  %s", when, dur);
        }
        lv_label_set_text(s_play_l1, "最新留言");
        ui_ds_status_line_set(s_play_l2, one, UI_DS_ST_INFO);
        lv_obj_set_style_bg_color(s_play_btn, lv_color_hex(UI_COL_PRIMARY), 0);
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
        ui_ds_status_line_set(s_rec_err, "无 TF 卡，留言不可保存", UI_DS_ST_WARN);
    } else {
        ui_ds_status_line_set(s_rec_err, "", UI_DS_ST_WARN);
    }
}

/* ---------- 留言人选择（v0.12.1 惊艳包 B 场景闭环） ----------
 * 录音前弹"爸爸/妈妈/我"三选（上次选择 KV 记忆 + 主色高亮，点按即录）；
 * 文件名带前缀 b_/m_/w_（voice_memo 层生成），列表行显示"爸爸·14:32"，
 * 旧文件名（无前缀）显示"留言·时间"。KV key note_who 值 0/1/2 */
#define NOTE_WHO_KV "note_who"

static ui_ds_modal_t *s_who_modal = NULL; /* 当前选择弹窗（三钮回调关闭用） */

static uint8_t note_who_load(void)
{
    uint8_t *val = NULL;
    size_t len = 0;
    uint8_t who = 1; /* 默认妈妈：玄关常见第一位录音人 */

    if (0 == tal_kv_get(NOTE_WHO_KV, &val, &len) && NULL != val && len > 0) {
        char num[8];
        size_t n = (len < sizeof(num) - 1) ? len : (sizeof(num) - 1);

        memcpy(num, val, n);
        num[n] = '\0';
        tal_kv_free(val);
        if (atoi(num) >= 0 && atoi(num) <= 2) {
            who = (uint8_t)atoi(num);
        }
    } else if (NULL != val) {
        tal_kv_free(val);
    }
    return who;
}

static void who_btn_cb(void *user_data)
{
    int who = (int)(intptr_t)user_data;
    ui_ds_modal_t *m = s_who_modal;

    if (who < 0 || who > 2) {
        return; /* 非法 who 不碰弹窗（防御） */
    }
    if (family_note_recording()) {
        return; /* 双点防重入：首钮已开录，第二钮不重复（弹窗 fading 窗口连点） */
    }
    s_who_modal = NULL;
    if (NULL != m) {
        ui_ds_modal_close(m); /* 弹窗先关再开录（组件先关后执行业务惯例） */
    }
    {
        char buf[4];
        char pfx[4];

        snprintf(buf, sizeof(buf), "%u", who);
        if (0 != tal_kv_set(NOTE_WHO_KV, (const uint8_t *)buf, strlen(buf))) {
            PR_ERR("note who kv save failed");
        }
        snprintf(pfx, sizeof(pfx), "%s", NOTE_WHO_PFX[who]);
        if (0 != voice_memo_pfx_set(pfx)) {
            PR_ERR("note pfx set failed: %s", pfx);
        }
    }
    {
        int rt = family_note_rec_start();

        if (0 != rt) {
            ui_ds_status_line_set(s_rec_hint, "录音失败（回放中或音频未就绪）", UI_DS_ST_ERR);
        }
    }
}

static void rec_btn_open_who_dialog(void)
{
    ui_ds_modal_cfg_t cfg = {0};
    lv_obj_t *content = NULL;
    uint8_t last = note_who_load();
    int x = 0;

    cfg.title = "谁在留言？";
    cfg.content_h = 56; /* 三钮 40 高 + 上下留白（content 型三段布局） */
    s_who_modal = ui_ds_modal_open(s_pg, &cfg);
    content = ui_ds_modal_content(s_who_modal);
    if (NULL == content) {
        return;
    }
    /* 上次选择高亮（PRIMARY），其余次要描边；点按即关弹窗 + 开录。who 经
     * btn user_data 传递（组件回调签名 void(*)(void*)，同 modal 快捷词钮） */
    for (int k = 0; k < 3; k++) {
        lv_obj_t *b = ui_ds_btn_at(content, x, 8, 88, NOTE_WHO_NAME[k],
                                   (k == (int)last) ? UI_DS_BTN_PRIMARY
                                                    : UI_DS_BTN_SECONDARY,
                                   who_btn_cb);

        lv_obj_set_user_data(b, (void *)(intptr_t)k);
        x += 92;
    }
}

/* ---------- 列表（VIEW_LIST，组件化） ---------- */

/** 播放高亮清除：清名字跟踪 + 组件激活态 */
static void playing_highlight_sync(void)
{
    s_playing_name[0] = '\0';
    ui_ds_list_set_active(s_list, NULL);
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

static void refresh_list(void)
{
    char cap[48];
    char keep_name[32] = {0}; /* 刷新后回放中的条目仍在：按名恢复高亮 */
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
    rt = family_note_refresh(s_items, NOTE_LIST_MAX, &n, &bytes);
    s_count = (0 == rt) ? n : 0;

    /* 容量头（列表副头行）：条数 + 目录实际占用 */
    snprintf(cap, sizeof(cap), "留言列表 共 %d 条 · %uK", s_count,
             (unsigned)((bytes + 1023) / 1024));
    ui_ds_list_head_set(s_list, cap);

    if (0 != rt) {
        ui_ds_list_set_empty_text(s_list, "无 TF 卡，留言列表不可用");
        ui_ds_list_set_items(s_list, NULL, 0);
        ui_ds_page_status(s_pg, "存储不可用", UI_DS_ST_ERR);
        return;
    }
    ui_ds_list_set_empty_text(s_list, "暂无留言，回留言模式按一下录");

    for (int i = 0; i < s_count && i < NOTE_LIST_MAX; i++) {
        item_when(&s_items[i], s_when[i], sizeof(s_when[i]));
        item_dur(&s_items[i], s_dur[i], sizeof(s_dur[i]));
        s_rows_ui[i].text = s_when[i];
        s_rows_ui[i].right = s_dur[i];
        s_rows_ui[i].danger_del = true;
        s_rows_ui[i].ud = &s_items[i];
    }
    ui_ds_list_set_items(s_list, s_rows_ui, s_count);

    /* 回放中的条目按名字找回 item，恢复高亮（保存新录音后列表重建的场景） */
    playing_highlight_by_name(keep_name);
}

/* ---------- 大按钮事件（手写按钮保留 lv_event 签名） ---------- */

/**
 * @brief 超大留言按钮：空闲按下开始录音；录音中再按结束并落盘（数据层保存
 *        成功后响提示音）
 */
static void rec_btn_cb(lv_event_t *e)
{
    (void)e;

    if (FS_APP_STORAGE_TF != fs_app_storage()) {
        ui_ds_status_line_set(s_rec_hint, "未插 TF 卡，留言只在内存里", UI_DS_ST_WARN);
        return;
    }
    if (family_note_recording()) {
        /* 录音中再按 = 结束并保存。防重入由 family_note_rec_stop_save 的
         * 状态守卫（RECORDING 或 READY+有字节）兜底 */
        char name[32] = {0};
        int rt = family_note_rec_stop_save(name, sizeof(name));

        if (OPRT_OK == rt) {
            ui_ds_status_line_set(s_rec_hint, "已保存", UI_DS_ST_OK);
            /* 手动路径已落盘：把 prev 同步到当前态。否则 200ms 后 timer 看到
             * 余 RECORDING→READY"翻转沿"会再走一次保存（守卫放宽后能过），
             * 重复落盘一条副本并覆盖"已保存"提示（假边沿守卫，memo 同款） */
            s_rec_prev = audio_app_state();
            refresh_list();
            unheard_update(); /* 新留言落盘：红点行刷新（沿内 post"新留言"） */
        } else {
            ui_ds_status_line_set(s_rec_hint, "保存失败（卡满或写卡出错）", UI_DS_ST_ERR);
        }
        return;
    }

    /* 空闲：弹留言人三选（v0.12.1 惊艳包 B）；点按即按所选人开录 */
    rec_btn_open_who_dialog();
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
                ui_ds_status_line_set(s_prog_lbl, "文件不支持（非本机录音格式）", UI_DS_ST_WARN);
            } else if (OPRT_MALLOC_FAILED == rt) {
                ui_ds_status_line_set(s_prog_lbl, "内存不足，无法回放", UI_DS_ST_ERR);
            } else if (family_note_recording()) {
                ui_ds_status_line_set(s_prog_lbl, "录音中，先结束录音再收听", UI_DS_ST_WARN);
            } else if (AUDIO_APP_PLAYING == audio_app_state()) {
                /* 忙 ≠ 故障：刚录完的提示音（0.3s play_extern）或上一条回放
                 * 还在播放线程里，play_open 的 20/40ms 退避耗尽仍撞 PLAYING
                 * 被拒——提示等一下再点即可，不去误导用户查卡 */
                ui_ds_status_line_set(s_prog_lbl, "播放中，先结束播放再收听", UI_DS_ST_WARN);
            } else {
                ui_ds_status_line_set(s_prog_lbl, "读取失败，文件或卡异常", UI_DS_ST_ERR);
            }
        } else {
            /* 成功即已在数据层记账 heard（family_note_play_open -> __heard_save）：
             * 红点当拍就清，不等下一次保存/删除/切视图触发 unheard_update */
            unheard_update();
        }
        /* 成功路径：按钮文本/底色由 timer 的 listen_btn_update 切到播放态 */
    }
}

/* 视图切换入口（组件钮回调） */

static void sw_listen_cb(void *user_data)
{
    (void)user_data;
    listen_btn_update();
    unheard_update();
    show_view(VIEW_LISTEN);
}

static void sw_rec_cb(void *user_data)
{
    (void)user_data;
    rec_page_update();
    show_view(VIEW_REC);
}

static void list_open_cb(void *user_data)
{
    (void)user_data;
    refresh_list();
    show_view(VIEW_LIST);
}

/* ---------- 删除确认弹窗（ui_ds_modal danger，按名删除） ---------- */

static void del_ok_cb(void *ud)
{
    (void)ud;

    /* 弹窗已由组件先关（on_ok 先关弹窗再执行业务）。s_del_name 是打开弹窗
     * 那一刻的名字快照：弹窗期间 timer 的录满自动保存可能重建过列表，按名
     * 删不会错行（G2 教训，组件化后依然由应用按名快照） */
    if ('\0' != s_del_name[0]) {
        int rt = family_note_delete(s_del_name);

        if (0 != rt) {
            PR_ERR("note delete %s failed: %d", s_del_name, rt);
            ui_ds_page_status(s_pg, "删除失败", UI_DS_ST_ERR);
        } else {
            ui_ds_page_status(s_pg, "已删除", UI_DS_ST_OK);
            /* 正在回放的就是这条：按名比对后再停（s_playing_name 指的已不是
             * 同一条的情形也被此守卫覆盖） */
            if (0 == strcmp(s_playing_name, s_del_name)) {
                family_note_play_stop();
                playing_highlight_sync();
            }
            unheard_update(); /* 删的可能是未听留言：红点行同拍刷新 */
        }
    }
    s_del_name[0] = '\0';
    refresh_list();
}

static void del_cancel_cb(void *ud)
{
    (void)ud;
    s_del_name[0] = '\0';
}

/* ---------- 列表事件（组件回调：item 指针本体，禁 index） ---------- */

static void row_click_cb(const ui_ds_list_item_t *it)
{
    const VOICE_MEMO_ITEM_T *m = (const VOICE_MEMO_ITEM_T *)it->ud;
    int rt = 0;

    if (NULL == m) {
        return;
    }
    if (0 == strcmp(m->name, s_playing_name) && family_note_play_active()) {
        family_note_play_stop(); /* 再点同一条 = 停止 */
        playing_highlight_sync();
        ui_ds_page_status(s_pg, "已停止回放", UI_DS_ST_DIM);
        return;
    }

    rt = family_note_play_open(m->name);
    if (OPRT_OK == rt) {
        snprintf(s_playing_name, sizeof(s_playing_name), "%s", m->name);
        ui_ds_list_set_active(s_list, it);
        ui_ds_page_status(s_pg, "回放中…", UI_DS_ST_ACCENT);
        unheard_update(); /* 播放成功即已记账 heard：红点行同拍刷新 */
    } else if (OPRT_NOT_SUPPORTED == rt) {
        ui_ds_page_status(s_pg, "文件不支持（非本机录音格式）", UI_DS_ST_WARN);
        playing_highlight_sync();
    } else if (OPRT_MALLOC_FAILED == rt) {
        ui_ds_page_status(s_pg, "内存不足，无法回放", UI_DS_ST_ERR);
        playing_highlight_sync();
    } else if (family_note_recording()) {
        ui_ds_page_status(s_pg, "录音中，先结束录音再收听", UI_DS_ST_WARN);
        playing_highlight_sync();
    } else if (AUDIO_APP_PLAYING == audio_app_state()) {
        /* 忙 ≠ 故障（同 play_btn_cb 口径）：提示音/上一条回放还在播放线程 */
        ui_ds_page_status(s_pg, "播放中，先结束播放再收听", UI_DS_ST_WARN);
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
        .title = "删除这条留言？",
        .msg = s_del_msg, /* 点删时先写快照（见下），弹窗读的是同一缓冲 */
        .ok_text = "确定",
        .danger = true, /* 删除一律 danger 型（§4.1 列表型规范） */
        .on_ok = del_ok_cb,
        .on_cancel = del_cancel_cb,
        .ud = NULL,
    };

    if (NULL == m) {
        return;
    }
    snprintf(s_del_name, sizeof(s_del_name), "%s", m->name); /* 名字快照，见声明处 */
    /* 弹窗次行 = 快照的格式化显示（"时刻 · 时长"形态，弹窗期间组件引用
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

/* ---------- 录音挽留（返回键路径，memo 试点放行模式） ----------
 * 两条退出路径分流处理：
 *   - 返回键（back_gate 可拦截导航）：RECORDING 态弹"正在录音，返回将丢弃？"
 *     确认（danger 型），"丢弃"=危险红停录不落盘并继续导航 / "留下"=只关弹窗
 *     留在本页（遮罩点击/取消同语义）；
 *   - 切 tab（on_hide，注册表机制不可取消导航）：自动保存——录音数据还在
 *     audio_app 缓冲，走 rec_stop_save 的 READY 态落盘路径，"切走即自动保存"
 *     比弹窗更安全（无导航可拦，挽留无从谈起），成功/失败 post 全局事件。
 * note 原无页级返回键（退出只有切 tab 一条路）；迁移按 ON_DEMAND 导航规范
 * 补右上返回键后，返回键路径与 memo 试点同款拦截，避免新增绕过挽留的路径。 */

static void back_discard_ok_cb(void *ud)
{
    (void)ud;

    if (family_note_recording()) {
        audio_app_stop_rec(); /* 丢弃：内存录音不落盘（同 memo 试点） */
    }
    ui_app_launch(UI_APP_ID_LAUNCHER);
}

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

    if (family_note_recording()) {
        ui_ds_modal_open(s_pg, &k_dlg);
        return false; /* 已处理：拦截默认导航 */
    }
    return true; /* 放行：shell 执行 BACK_LAUNCHER */
}

/* ---------- 周期任务（200ms） ---------- */

static void note_timer_cb(lv_timer_t *t)
{
    (void)t;

    char buf[64];
    uint32_t el = 0;
    uint32_t total = 0;

    if (!s_visible || NULL == s_pg) {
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
                ui_ds_status_line_set(s_rec_hint, "录满 10 秒，已自动保存", UI_DS_ST_OK);
                refresh_list(); /* 只有真落了盘才重建列表 */
                unheard_update();
            } else {
                /* 保存失败不 refresh_list：目录里没有新文件，重建列表毫无意义，
                 * 反而可能用"存储不可用"等文案把失败提示盖掉（memo 同款） */
                ui_ds_status_line_set(s_rec_hint, "录音已停止，保存失败", UI_DS_ST_ERR);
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
            ui_ds_status_line_set(s_rec_hint, buf, UI_DS_ST_ERR);
            lv_label_set_text(s_rec_lbl, "录音中…");
            lv_obj_set_style_bg_color(s_rec_btn, lv_color_hex(UI_COL_DANGER), 0);
        } else {
            /* 空闲态复位按钮（录音结束沿/手动保存后回到"按一下留言"）；
             * 反馈行保留最后一次动作的结果（"已保存"/错误提示），不被覆盖 */
            lv_label_set_text(s_rec_lbl, "按一下留言");
            lv_obj_set_style_bg_color(s_rec_btn, lv_color_hex(UI_COL_PRIMARY), 0);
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
            ui_ds_status_line_set(s_prog_lbl, buf, UI_DS_ST_ACCENT);
        }
    } else {
        bool was_playing = s_listen_playing;

        listen_btn_update(); /* 复位按钮文本/底色（s_listen_playing 归 false） */
        if (was_playing && VIEW_LISTEN == s_view) {
            ui_ds_status_line_set(s_prog_lbl, "回放结束", UI_DS_ST_DIM);
        }
        if ('\0' != s_playing_name[0]) {
            playing_highlight_sync();
            ui_ds_page_status(s_pg, "回放结束", UI_DS_ST_DIM); /* 列表页发起的回放收尾 */
        }
    }
}

/* ---------- 对外（M1 注册表四件套） ---------- */

void ui_note_create(lv_obj_t *parent)
{
    ui_ds_page_cfg_t page_cfg = {0};
    ui_ds_list_cfg_t list_cfg = {0};
    lv_obj_t *body = NULL;

    if (NULL != s_pg) {
        return; /* 重复 create 防御（注册表机制下不应发生） */
    }

    /* 页骨架：标题/右上返回/内容区/底部状态行全部组件拥有。
     * 返回语义 BACK_LAUNCHER（按需页→启动器，on_hide 由注册表链自然执行）；
     * back_gate 承接录音挽留弹窗（返回键可拦截导航，见 back_gate_cb） */
    page_cfg.title = "留言机";
    page_cfg.back = UI_DS_BACK_LAUNCHER;
    page_cfg.back_gate = back_gate_cb;
    page_cfg.status0 = "";
    s_pg = ui_ds_page_shell(parent, &page_cfg);
    body = ui_ds_page_body(s_pg);

    /* ===== VIEW_REC：留言模式（默认页，玄关摆放形态，元素刻意少） ===== */
    s_view_rec = lv_obj_create(body);
    lv_obj_remove_style_all(s_view_rec);
    lv_obj_set_size(s_view_rec, 320, 332);
    lv_obj_remove_flag(s_view_rec, LV_OBJ_FLAG_SCROLLABLE);

    s_clock_lbl = hi_label(s_view_rec, "--:--");
    lv_obj_set_width(s_clock_lbl, 320);
    lv_obj_set_style_text_align(s_clock_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(s_clock_lbl, 0, 2);

    s_new_lbl = ui_ds_status_line(s_view_rec, 0, 26, 320, "", UI_DS_ST_ERR);
    lv_obj_set_style_text_align(s_new_lbl, LV_TEXT_ALIGN_CENTER, 0);

    s_rec_btn = lv_button_create(s_view_rec);
    lv_obj_set_pos(s_rec_btn, 40, 44);
    lv_obj_set_size(s_rec_btn, 240, 150); /* 规格 ≥200x120（手写保留，见文件头） */
    lv_obj_set_style_bg_color(s_rec_btn, lv_color_hex(UI_COL_PRIMARY), 0);
    lv_obj_set_style_bg_color(s_rec_btn, lv_color_hex(UI_COL_PRESSED), LV_STATE_PRESSED);
    lv_obj_set_style_radius(s_rec_btn, UI_RADIUS_MODAL, 0);
    lv_obj_set_style_border_width(s_rec_btn, 0, 0);
    lv_obj_set_style_shadow_width(s_rec_btn, 0, 0);
    s_rec_lbl = hi_label(s_rec_btn, "按一下留言");
    lv_obj_center(s_rec_lbl);
    lv_obj_add_event_cb(s_rec_btn, rec_btn_cb, LV_EVENT_CLICKED, NULL);

    s_rec_hint = ui_ds_status_line(s_view_rec, 0, 200, 320, "最长 10 秒", UI_DS_ST_DIM);
    lv_obj_set_style_text_align(s_rec_hint, LV_TEXT_ALIGN_CENTER, 0);

    s_rec_err = ui_ds_status_line(s_view_rec, 0, 226, 320, "", UI_DS_ST_WARN);
    lv_obj_set_style_text_align(s_rec_err, LV_TEXT_ALIGN_CENTER, 0);

    s_sw_btn = ui_ds_btn_at(s_view_rec, 90, 288, 140, "切换收听",
                            UI_DS_BTN_SECONDARY, sw_listen_cb);

    /* ===== VIEW_LISTEN：收听模式 ===== */
    s_view_listen = lv_obj_create(body);
    lv_obj_remove_style_all(s_view_listen);
    lv_obj_set_size(s_view_listen, 320, 332);
    lv_obj_remove_flag(s_view_listen, LV_OBJ_FLAG_SCROLLABLE);

    s_unheard_lbl = ui_ds_status_line(s_view_listen, 0, 2, 320, "", UI_DS_ST_ERR);
    lv_obj_set_style_text_align(s_unheard_lbl, LV_TEXT_ALIGN_CENTER, 0);

    s_play_btn = lv_button_create(s_view_listen);
    lv_obj_set_pos(s_play_btn, 40, 26);
    lv_obj_set_size(s_play_btn, 240, 170);
    lv_obj_set_style_bg_color(s_play_btn, lv_color_hex(UI_COL_BORDER), 0);
    lv_obj_set_style_bg_color(s_play_btn, lv_color_hex(UI_COL_PRESSED), LV_STATE_PRESSED);
    lv_obj_set_style_radius(s_play_btn, UI_RADIUS_MODAL, 0);
    lv_obj_set_style_border_width(s_play_btn, 0, 0);
    lv_obj_set_style_shadow_width(s_play_btn, 0, 0);
    /* 双行分层（波 2a 保留）：首行一级字色 / 次行二级字色（两 label 上下叠放） */
    s_play_l1 = hi_label(s_play_btn, "暂无留言");
    lv_obj_align(s_play_l1, LV_ALIGN_CENTER, 0, -12);
    s_play_l2 = ui_ds_status_line(s_play_btn, 0, 0, 0, "家人按一下即可录", UI_DS_ST_INFO);
    lv_obj_align(s_play_l2, LV_ALIGN_CENTER, 0, 12);
    lv_obj_add_event_cb(s_play_btn, play_btn_cb, LV_EVENT_CLICKED, NULL);

    s_prog_lbl = ui_ds_status_line(s_view_listen, 0, 202, 320, "", UI_DS_ST_ACCENT);
    lv_obj_set_style_text_align(s_prog_lbl, LV_TEXT_ALIGN_CENTER, 0);

    s_list_btn = ui_ds_btn_at(s_view_listen, 50, 286, 100, "留言列表",
                              UI_DS_BTN_SECONDARY, list_open_cb);
    s_sw_btn2 = ui_ds_btn_at(s_view_listen, 170, 286, 100, "切换留言",
                             UI_DS_BTN_SECONDARY, sw_rec_cb);

    /* ===== VIEW_LIST：留言列表 ===== */
    s_view_list = lv_obj_create(body);
    lv_obj_remove_style_all(s_view_list);
    lv_obj_set_size(s_view_list, 320, 332);
    lv_obj_remove_flag(s_view_list, LV_OBJ_FLAG_SCROLLABLE);

    /* 列表：行高/按下态/空态/行内删钮/副头行（容量头）组件化。
     * 几何：body(320x332) 内 (8,0,304,236)，可见约 6 行；返回钮 y244 */
    list_cfg.empty_text = "暂无留言，回留言模式按一下录";
    list_cfg.head_text = "留言列表 共 0 条";
    list_cfg.on_click = row_click_cb;
    list_cfg.on_del = row_del_cb;
    s_list = ui_ds_list(s_pg, s_view_list, 8, 0, 304, 236, &list_cfg);

    s_back_btn = ui_ds_btn_at(s_view_list, 90, 244, 140, "去留言", UI_DS_BTN_GHOST,
                              back_to_rec_cb);

    s_timer = lv_timer_create(note_timer_cb, 200, NULL);

    PR_NOTICE("ui_note created (ui_ds)");
}

void ui_note_on_show(void)
{
    s_visible = true;
    s_rec_prev = audio_app_state();

    /* shell 生命周期：状态行复位（本页无输入框，键盘 unbind 由 shell on_hide
     * 兜底） */
    ui_ds_page_on_show(s_pg);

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
    ui_ds_status_line_set(s_prog_lbl, "", UI_DS_ST_ACCENT); /* 清上次会话残留
                                                             * （错误提示/进度），审查修复 */
    refresh_list();      /* 先刷列表：s_items/s_count 就绪后 rec/listen 页才有数据 */
    rec_page_update();
    listen_btn_update();
}

void ui_note_on_hide(void)
{
    /* 录音挽留（切 tab 路径，原样保留）：本函数由注册表机制调用、导航不可
     * 取消，RECORDING 态一律"自动保存"：录音数据还在 audio_app 缓冲，复用
     * family_note_rec_stop_save 的 READY 态落盘路径（目录上下文仍是 family/，
     * on_hide 不切目录），提示音由数据层统一出声。成功/失败 post 全局事件
     * （切走后状态行不可见，事件区是唯一知会通道）。返回键路径走挽留弹窗
     * （back_gate_cb） */
    if (family_note_recording()) {
        char name[32] = {0};
        int rt = family_note_rec_stop_save(name, sizeof(name));

        if (OPRT_OK == rt) {
            ui_notify_post(UI_NOTIFY_INFO, "已自动保存", UI_APP_ID_NOTE);
            refresh_list(); /* 新留言已落盘：s_items/s_count 同步（回页即见） */
        } else {
            ui_notify_post(UI_NOTIFY_ERROR, "保存失败", UI_APP_ID_NOTE);
            PR_ERR("note auto-save on hide failed: %d", rt);
        }
    }
    family_note_play_stop();

    /* 留言人选择弹窗若开着（延迟删除窗口）：摘引用防悬垂（弹窗本身由组件
     * 关闭链自删） */
    s_who_modal = NULL;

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

void ui_note_destroy(void)
{
    /* 幂等：重复调用 / 从未 create 过都必须安全 */
    ui_note_on_hide();

    if (NULL != s_timer) {
        lv_timer_del(s_timer);
        s_timer = NULL;
    }
    /* 删页根即整页回收：三视图/列表/按钮/弹窗全是页根子孙件；
     * shell 结构随 root 的 LV_EVENT_DELETE 释放 */
    ui_ds_page_delete(s_pg);
    s_pg = NULL;
    s_list = NULL;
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
    s_play_l1 = NULL;
    s_play_l2 = NULL;
    s_prog_lbl = NULL;
    s_list_btn = NULL;
    s_sw_btn2 = NULL;
    s_back_btn = NULL;
    memset(s_rows_ui, 0, sizeof(s_rows_ui));
    s_count = 0;
    s_playing_name[0] = '\0';
    s_del_name[0] = '\0';
    s_del_msg[0] = '\0';
    s_view = VIEW_REC;
    s_cur_h = -1;
    s_cur_m = -1;
    s_listen_playing = false;
    s_unheard_prev = false; /* 重建后红点沿检测重新起步（首拍未听即 post，合理） */

    family_note_deinit(); /* 停播 + 释放回放 PCM 缓冲 + 释放提示音缓冲 */

    PR_NOTICE("ui_note destroyed (ui_ds)");
}
