/**
 * @file ui_weather.c
 * @brief 时钟页（M2 tab 0"时钟"内容，原 HOME 换壳）：大字时间 + 当前天气 + 3 天简报 + 状态行
 *
 * 布局（页内容区 320x412，全静态摆放，不做滚动）：
 *
 *      23:59                <- 大字时间（Montserrat 48/24，未对时显示 --:--）
 *      11月28日 星期五       <- 日期行（cjk_16）
 *      [图标]  -12 度       <- canvas 简笔图标 + 大字温度
 *             晴  风速12km/h 湿度40%
 *      今天   明天   后天    <- 3 天简报（高/低温）
 *      更新 14:30 · 网络正常 <- 状态行（失败时显示旧数据更新时刻 + 失败原因）
 *
 * 时间来源：weather_client 的 SNTP；显示时区用 Open-Meteo 返回的
 * utc_offset_seconds（加到 UTC epoch 后用 gmtime_r 换算），不碰系统时区。
 * 状态栏的 HH:MM（ui_weather_status_time）与本页共用同一数据源，直接现算不缓存。
 *
 * 息屏接入（M2 升级）：on_show 用 ui_power_set_page_idle_override(60) 做"页面级
 * 覆盖"（只改内存不写 KV），on_hide 传 0 恢复用户全局设置——消除了 wip 版
 * ui_power_set_idle_min(1) 写 KV 的副作用（INTEGRATION.md §5 的升级 diff）。
 * ui_power 的豁免机制（录音中/VNC 会话中不息屏）在 ui_power_tick 内部生效，
 * 对本页透明。
 *
 * M3.2 令牌收编（设计文档 §5.1 ui_weather 行，RESIDENT 特例样板）：本页是
 * tab 页（无返回键、有 60s 息屏覆盖），不接 shell/组件、不改结构——只删
 * 自立 WUI_COL_* 宏、色值并入 ui_theme 令牌。散值收敛：太阳黄 0xfbbf24=
 * UI_COL_WARN、云灰 0x94a3b8=TEXT_MID、雪/正文 0xe5e7eb=TEXT_HI、
 * 弱提示 0x64748b=TEXT_LO、底 0x0b111a=BG；雨滴浅蓝 0x60a5fa 并入
 * UI_COL_ACCENT（0x7dd3fc，同"0x38bdf8/0x93c5fd 散值并入"口径）。大字/
 * 简报/状态行/M3.2b 三天分色（高=WARN 低=ACCENT）与现象文字全部保留。
 *
 * 床头场景闭环（v0.12.1，仍不改 RESIDENT 结构）：
 * - 夜间暗色：__timer_cb（每秒已跑）读 ui_power_state()==DIM 时大字/日期/
 *   温度换暗琥珀令牌（UI_COL_NIGHT），天气行/建议行 text_opa 降至 60%；
 *   状态沿判断（记"已应用的样式态"，只在翻转沿重设），AWAKE 恢复原样。
 * - 人话建议：weather_daily_advice(code, temp)（雨雪带伞/路滑，温度防寒/
 *   加外套/防暑）一句放简报下方建议行（WARN 黄），无建议/无数据隐藏。
 */

#include "ui_weather.h"

#include "weather_client.h"
#include "ui_font.h"
#include "ui_theme.h" /* M3.2：唯一色值来源（WUI_COL_* 宏已删，令牌收编） */
#include "ui_power.h"
#include "net_app.h"

#include "tal_api.h"
#include "tal_time_service.h" /* POSIX_TM_S / tal_time_gmtime_r */

#include <stdio.h>
#include <string.h>

/* ---------- 大字体选择：48 -> 24 -> cjk16 三级回退 ----------
 * 48px 需要在 app_default.config 里加 CONFIG_LV_FONT_MONTSERRAT_48=y（集成可选）；
 * 不加也能编译运行：v9 默认开了 montserrat_24，再不行回退 cjk_16。 */
#if defined(LV_FONT_MONTSERRAT_48) && LV_FONT_MONTSERRAT_48
#define WUI_FONT_BIG (&lv_font_montserrat_48)
#define WUI_BIG_LINE 52 /* 48px 字形行高约 50，多留 2px */
#elif defined(LV_FONT_MONTSERRAT_24) && LV_FONT_MONTSERRAT_24
#define WUI_FONT_BIG (&lv_font_montserrat_24)
#define WUI_BIG_LINE 28
#else
#define WUI_FONT_BIG (&lv_font_cjk_16)
#define WUI_BIG_LINE 20
#endif

#define WUI_PAGE_H 412 /* 内容区高：480 - 状态栏28 - 标签栏40 */

#define WUI_ICON_SIZE 48

#define WUI_REFRESH_AGE_MS (35U * 60U * 1000U) /* 数据比这更旧，进页面就要求刷新 */
#define WUI_FORCE_GAP_MS   (30U * 1000U)       /* force 请求 30s 最小间隔（防反复切页插队） */
#define WUI_IDLE_OVERRIDE_S (60U)              /* 本页停留时的息屏覆盖（桌面时钟 1 分钟） */

typedef enum {
    WICON_SUN = 0,      /* 晴 */
    WICON_SUN_CLOUD,    /* 少云 */
    WICON_CLOUD,        /* 阴 */
    WICON_FOG,          /* 雾 */
    WICON_RAIN,         /* 雨 */
    WICON_SNOW,         /* 雪 */
    WICON_STORM,        /* 雷雨 */
} WICON_E;

/* ---------- 页面对象 ---------- */

static lv_obj_t *s_lbl_time = NULL;
static lv_obj_t *s_lbl_date = NULL;
static lv_obj_t *s_canvas = NULL;
static lv_obj_t *s_lbl_temp = NULL;
static lv_obj_t *s_lbl_unit = NULL;
static lv_obj_t *s_lbl_extra = NULL; /* 卡片里的"风速 · 湿度"小字 */

/* 温度数字框宽随文本，单位"度"每次数字变化后重新贴到数字右下侧（旧版数字框
 * 固定 140 宽、单位钉在框右端，"-6" 和"度"之间隔着一大截空白） */
static void __place_unit(void)
{
    if (NULL == s_lbl_temp || NULL == s_lbl_unit) {
        return;
    }
    lv_obj_update_layout(s_lbl_temp);
    lv_obj_align_to(s_lbl_unit, s_lbl_temp, LV_ALIGN_OUT_RIGHT_BOTTOM, 2, 0);
}
static lv_obj_t *s_lbl_cond = NULL; /* 描述 + 风速湿度 */
static lv_obj_t *s_lbl_fc[3] = {NULL, NULL, NULL};        /* 天名：今天/明天/后天 */
static lv_obj_t *s_lbl_fc_desc[3] = {NULL, NULL, NULL};   /* 波 2b：现象文字（daily_code 映射） */
static lv_obj_t *s_lbl_fc_hi[3] = {NULL, NULL, NULL};     /* 波 2b：高温（UI_COL_WARN） */
static lv_obj_t *s_lbl_fc_lo[3] = {NULL, NULL, NULL};     /* 波 2b：低温（UI_COL_ACCENT） */
static lv_obj_t *s_lbl_advice = NULL;                     /* 床头闭环：人话建议行 */
static lv_obj_t *s_lbl_status = NULL;

static bool s_visible = false;
static uint32_t s_data_seq = 0;      /* 上次绘制时的数据代数号 */
static int s_drawn_code = -1;        /* 上次绘制的天气代码（图标只在变化时重画） */
static char s_last_hhmm[8] = {0};    /* 文本缓存：相同内容不 set_text，避免整分钟也重绘 */
static char s_last_date[48] = {0};
static char s_last_advice[64] = {0}; /* 建议行文本缓存（数据变了才 set） */
static uint32_t s_last_force_ms = 0; /* 上次 force 请求时刻：30s 最小间隔（审查项 12） */

static bool s_night = false;         /* 夜间暗色已应用（沿判断：只在 DIM/AWAKE
                                      * 翻转沿重设样式，防每秒重刷——同 ui_power
                                      * 状态机"沿驱动"的做法） */

/* ---------- 小工具 ---------- */

static lv_obj_t *__label(lv_obj_t *parent, const char *text, const lv_font_t *font, uint32_t color)
{
    lv_obj_t *lbl = lv_label_create(parent);

    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_font(lbl, font, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(color), 0);

    return lbl;
}

/* UTC epoch + 时区偏移 -> 当地 POSIX_TM_S */
static bool __local_tm(int utc_off_sec, POSIX_TM_S *tm)
{
    TIME_T utc = weather_time_posix();
    TIME_T local;

    if (0 == utc) {
        return false;
    }
    local = (TIME_T)(utc + (TIME_T)utc_off_sec);
    if (NULL == tal_time_gmtime_r(&local, tm)) { /* tm 已是指针，wip 首编译修正 */
        return false;
    }
    return true;
}

/* ---------- 状态栏时钟（M2：给 ui_app 的 1s 心跳用） ---------- */

void ui_weather_status_time(char *buf, int cap)
{
    WEATHER_DATA_T d;
    POSIX_TM_S tm;
    TIME_T local;
    int off = 0;

    if (NULL == buf || cap <= 0) {
        return;
    }
    buf[0] = '\0';

    /* 未对时（系统时刻还是 1970）：显示占位，等 SNTP 成功后自动出数 */
    if (!weather_time_synced()) {
        snprintf(buf, (size_t)cap, "--:--");
        return;
    }
    /* 时区偏移只认天气快照（wave3b 真机修复 §7）：对时成功但首刷天气未回时
     * utc_offset 尚未取得，旧代码 off=0 按 UTC 显示、快照到手后再"跳变"到目
     * 的地时间——观感是时钟走错。改为同窗口显示占位；快照到手后下个 tick
     * 自动出数（与大字时钟"无快照不动"的行为对齐） */
    if (!weather_client_snapshot(&d)) {
        snprintf(buf, (size_t)cap, "--:--");
        return;
    }
    off = d.utc_off_sec;
    local = (TIME_T)((TIME_T)tal_time_get_posix() + (TIME_T)off);
    if (NULL == tal_time_gmtime_r(&local, &tm)) {
        snprintf(buf, (size_t)cap, "--:--");
        return;
    }
    snprintf(buf, (size_t)cap, "%02d:%02d", tm.tm_hour, tm.tm_min);
}

/* ---------- 图标简笔（canvas 逐像素，避免引入图标字体资源） ---------- */

static void __px(lv_obj_t *cv, int x, int y, uint32_t color)
{
    if (x < 0 || y < 0 || x >= WUI_ICON_SIZE || y >= WUI_ICON_SIZE) {
        return;
    }
    lv_canvas_set_px(cv, x, y, lv_color_hex(color), LV_OPA_COVER);
}

static void __disc(lv_obj_t *cv, int cx, int cy, int r, uint32_t color)
{
    int x;
    int y;

    for (y = cy - r; y <= cy + r; y++) {
        for (x = cx - r; x <= cx + r; x++) {
            int dx = x - cx;
            int dy = y - cy;

            if (dx * dx + dy * dy <= r * r) {
                __px(cv, x, y, color);
            }
        }
    }
}

/* 实心圆裁到 y <= ymax：云的上圆不能盖过天空线 */
static void __disc_clip(lv_obj_t *cv, int cx, int cy, int r, int ymax, uint32_t color)
{
    int x;
    int y;

    for (y = cy - r; y <= ((cy + r) < ymax ? (cy + r) : ymax); y++) {
        for (x = cx - r; x <= cx + r; x++) {
            int dx = x - cx;
            int dy = y - cy;

            if (dx * dx + dy * dy <= r * r) {
                __px(cv, x, y, color);
            }
        }
    }
}

/* 太阳：圆 + 8 根射线 */
static void __draw_sun(lv_obj_t *cv, int cx, int cy, int r)
{
    static const int dir[8][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1},
                                  {1, 1}, {1, -1}, {-1, 1}, {-1, -1}};
    int i;
    int t;

    __disc(cv, cx, cy, r, UI_COL_WARN);
    for (i = 0; i < 8; i++) {
        for (t = r + 2; t <= r + 5; t++) {
            __px(cv, cx + dir[i][0] * t, cy + dir[i][1] * t, UI_COL_WARN);
        }
    }
}

/* 云：三圆 + 底条，全部裁在 y<=32 */
static void __draw_cloud(lv_obj_t *cv, int dx, int dy)
{
    int x;

    __disc_clip(cv, 18 + dx, 24 + dy, 9, 32 + dy, UI_COL_TEXT_MID);
    __disc_clip(cv, 28 + dx, 22 + dy, 10, 32 + dy, UI_COL_TEXT_MID);
    __disc_clip(cv, 23 + dx, 17 + dy, 8, 32 + dy, UI_COL_TEXT_MID);
    for (x = 9 + dx; x <= 38 + dx; x++) {
        for (int y = 26 + dy; y <= 32 + dy; y++) {
            __px(cv, x, y, UI_COL_TEXT_MID);
        }
    }
}

static void __draw_rain(lv_obj_t *cv)
{
    int i;
    int t;

    for (i = 0; i < 3; i++) {
        int x0 = 15 + i * 8;

        for (t = 0; t < 8; t++) {
            __px(cv, x0 + t / 2, 34 + t, UI_COL_ACCENT);
        }
    }
}

static void __draw_snow(lv_obj_t *cv)
{
    int i;

    for (i = 0; i < 4; i++) {
        __px(cv, 14 + i * 7, 36, UI_COL_TEXT_HI);
        __px(cv, 14 + i * 7, 40, UI_COL_TEXT_HI);
        __px(cv, 17 + i * 7, 38, UI_COL_TEXT_HI);
    }
}

static void __draw_bolt(lv_obj_t *cv)
{
    /* 之字闪电：24,32 -> 19,40 -> 25,40 -> 20,47，每段画粗一点 */
    int i;

    for (i = 0; i <= 8; i++) {
        __px(cv, 24 - i / 2, 32 + i, UI_COL_WARN);
        __px(cv, 25 - i / 2, 32 + i, UI_COL_WARN);
    }
    for (i = 0; i <= 5; i++) {
        __px(cv, 19 + i, 40, UI_COL_WARN);
        __px(cv, 19 + i, 41, UI_COL_WARN);
    }
    for (i = 0; i <= 6; i++) {
        __px(cv, 24 - i / 2, 41 + i, UI_COL_WARN);
        __px(cv, 25 - i / 2, 41 + i, UI_COL_WARN);
    }
}

static WICON_E __icon_kind(int code)
{
    if (0 == code) {
        return WICON_SUN;
    }
    if (1 == code || 2 == code) {
        return WICON_SUN_CLOUD;
    }
    if (45 == code || 48 == code) {
        return WICON_FOG;
    }
    if ((code >= 51 && code <= 67) || (code >= 80 && code <= 82)) {
        return WICON_RAIN;
    }
    if ((code >= 71 && code <= 77) || 85 == code || 86 == code) {
        return WICON_SNOW;
    }
    if (code >= 95) {
        return WICON_STORM;
    }
    return WICON_CLOUD; /* 3 与未知代码都按阴处理 */
}

static void __icon_draw(int code)
{
    int x;
    int y;

    if (NULL == s_canvas) {
        return;
    }

    /* 全画布重画：set_px 天然按 LVGL 内部格式落盘，不关心 RGB565 字节序 */
    for (y = 0; y < WUI_ICON_SIZE; y++) {
        for (x = 0; x < WUI_ICON_SIZE; x++) {
            __px(s_canvas, x, y, UI_COL_BG);
        }
    }

    switch (__icon_kind(code)) {
    case WICON_SUN:
        __draw_sun(s_canvas, 24, 22, 8);
        break;
    case WICON_SUN_CLOUD:
        __draw_sun(s_canvas, 31, 14, 6);
        __draw_cloud(s_canvas, -2, 4);
        break;
    case WICON_FOG:
        __draw_cloud(s_canvas, 0, -6);
        for (x = 12; x <= 36; x++) {
            __px(s_canvas, x, 34, UI_COL_TEXT_MID);
            __px(s_canvas, x, 38, UI_COL_TEXT_MID);
            __px(s_canvas, x, 42, UI_COL_TEXT_MID);
        }
        break;
    case WICON_RAIN:
        __draw_cloud(s_canvas, 0, -6);
        __draw_rain(s_canvas);
        break;
    case WICON_SNOW:
        __draw_cloud(s_canvas, 0, -6);
        __draw_snow(s_canvas);
        break;
    case WICON_STORM:
        __draw_cloud(s_canvas, 0, -6);
        __draw_bolt(s_canvas);
        break;
    default:
        __draw_cloud(s_canvas, 0, -2);
        break;
    }
    lv_obj_invalidate(s_canvas);
}

/* ---------- 状态行 ---------- */

/* epoch(UTC) -> HH:MM（buff 至少 6 字节）；epoch==0 返回 "--:--"。
 * why 不走 __local_tm：那是给时钟大字显示"现在"用的（取当前系统时刻）；
 * last_ok/last_fail 是历史时刻，必须按传入 epoch 自己换算，否则状态行
 * 永远显示当前时间而不是数据更新的时刻（审查项 2） */
static void __hhmm(TIME_T epoch, int utc_off, char *buf, int cap)
{
    POSIX_TM_S tm;
    TIME_T local = epoch + (TIME_T)utc_off; /* TIME_T 无符号，负偏移按模 2^32 回绕，gmtime_r 结果正确 */

    if (0 == epoch || NULL == tal_time_gmtime_r(&local, &tm)) {
        snprintf(buf, cap, "--:--");
        return;
    }
    snprintf(buf, cap, "%02d:%02d", tm.tm_hour, tm.tm_min);
}

static void __status_refresh(void)
{
    WEATHER_DATA_T d;
    char ok_hh[8];
    char fail_hh[8];
    char text[96];
    bool online = (NET_APP_ONLINE == net_app_state());

    if (NULL == s_lbl_status) {
        return;
    }
    if (!weather_client_snapshot(&d)) {
        return;
    }

    __hhmm(d.last_ok, d.utc_off_sec, ok_hh, sizeof(ok_hh));
    __hhmm(d.last_fail, d.utc_off_sec, fail_hh, sizeof(fail_hh));

    if (!d.valid) {
        snprintf(text, sizeof(text), "等待数据… Wi-Fi %s", online ? "正常" : "未连接");
    } else if ('\0' != d.fail_note[0]) {
        /* 有旧数据也有失败：给出"最后一次成功"与"最近一次失败"两个时刻 */
        snprintf(text, sizeof(text), "更新 %s · %s 失败(%s)", ok_hh, fail_hh, d.fail_note);
    } else {
        snprintf(text, sizeof(text), "更新 %s · Wi-Fi %s", ok_hh, online ? "正常" : "未连接");
    }

    if (strcmp(text, lv_label_get_text(s_lbl_status)) != 0) {
        lv_label_set_text(s_lbl_status, text);
    }
}

/* ---------- 天气数据绘制 ---------- */

static void __weather_refresh(void)
{
    WEATHER_DATA_T d;
    char line[64];
    int i;

    if (NULL == s_lbl_temp) {
        return;
    }
    if (!weather_client_snapshot(&d)) {
        return;
    }
    if (!d.valid) {
        /* 从未成功：占位文案，状态行会解释原因 */
        lv_label_set_text(s_lbl_temp, "--");
        __place_unit();
        if (NULL != s_lbl_cond) {
            lv_label_set_text(s_lbl_cond, "等待数据…");
        }
        if (NULL != s_lbl_extra) {
            lv_label_set_text(s_lbl_extra, "");
        }
        /* 建议行（床头闭环）：无数据隐藏（缓存清零保下次数据到手必刷新） */
        if (NULL != s_lbl_advice && '\0' != s_last_advice[0]) {
            s_last_advice[0] = '\0';
            lv_label_set_text(s_lbl_advice, "");
        }
        for (i = 0; i < 3; i++) {
            if (NULL != s_lbl_fc[i]) {
                lv_label_set_text(s_lbl_fc[i], "-");
            }
            if (NULL != s_lbl_fc_desc[i]) {
                lv_label_set_text(s_lbl_fc_desc[i], "-");
            }
            if (NULL != s_lbl_fc_hi[i]) {
                lv_label_set_text(s_lbl_fc_hi[i], "-");
            }
            if (NULL != s_lbl_fc_lo[i]) {
                lv_label_set_text(s_lbl_fc_lo[i], "-");
            }
        }
        return;
    }

    /* 当前天气块 */
    lv_label_set_text_fmt(s_lbl_temp, "%d", d.cur_temp);
    __place_unit();
    if (NULL != s_lbl_cond) {
        lv_label_set_text(s_lbl_cond, d.cur_desc);
    }
    if (NULL != s_lbl_extra) {
        snprintf(line, sizeof(line), "风速 %dkm/h · 湿度 %d%%", d.cur_wind, d.cur_hum);
        lv_label_set_text(s_lbl_extra, line);
    }
    if (s_drawn_code != d.cur_code) {
        s_drawn_code = d.cur_code;
        __icon_draw(d.cur_code);
    }

    /* 3 天简报：daily[0] 是当地今天（timezone=auto 保证）。
     * 波 2b：加现象文字（weather_code_desc 映射 daily_code，客户端已解析）+
     * 高低温分色（高=警告黄 / 低=浅蓝），一眼分清冷热走向 */
    for (i = 0; i < 3; i++) {
        if (i < d.daily_n) {
            if (NULL != s_lbl_fc[i]) {
                lv_label_set_text(s_lbl_fc[i],
                                  (0 == i) ? "今天" : ((1 == i) ? "明天" : "后天"));
            }
            if (NULL != s_lbl_fc_desc[i]) {
                lv_label_set_text(s_lbl_fc_desc[i], weather_code_desc(d.daily_code[i]));
            }
            if (NULL != s_lbl_fc_hi[i]) {
                lv_label_set_text_fmt(s_lbl_fc_hi[i], "高 %d", d.daily_max[i]);
            }
            if (NULL != s_lbl_fc_lo[i]) {
                lv_label_set_text_fmt(s_lbl_fc_lo[i], "低 %d", d.daily_min[i]);
            }
        } else {
            if (NULL != s_lbl_fc[i]) {
                lv_label_set_text(s_lbl_fc[i], "-");
            }
            if (NULL != s_lbl_fc_desc[i]) {
                lv_label_set_text(s_lbl_fc_desc[i], "-");
            }
            if (NULL != s_lbl_fc_hi[i]) {
                lv_label_set_text(s_lbl_fc_hi[i], "-");
            }
            if (NULL != s_lbl_fc_lo[i]) {
                lv_label_set_text(s_lbl_fc_lo[i], "-");
            }
        }
    }

    /* 人话建议（床头闭环）：当前 code + 温度出一句（雨雪优先于温度分档），
     * 温和天气为空串=隐藏；文本级 diff，数据代数变化才走到这里 */
    if (NULL != s_lbl_advice) {
        const char *adv = weather_daily_advice(d.cur_code, d.cur_temp);

        if (0 != strcmp(adv, s_last_advice)) {
            snprintf(s_last_advice, sizeof(s_last_advice), "%s", adv);
            lv_label_set_text(s_lbl_advice, adv);
        }
    }
}

/* ---------- 夜间暗色（床头场景：DIM 态压暗，半夜看时间不刺眼） ---------- */

/**
 * @brief 应用/恢复夜间样式（只在状态翻转沿调用，见 __timer_cb）
 *
 * DIM 态：大字/日期/温度换暗琥珀令牌 UI_COL_NIGHT（0x9a3412），天气行/
 * 建议行 text_opa 降至 60%；AWAKE/OFF 恢复正常（OFF 屏幕已黑，恢复无感，
 * 醒来即正常色）。只动 text_color/text_opa 两个属性，无布局变化。
 */
static void __night_apply(bool night)
{
    uint32_t big = night ? UI_COL_NIGHT : UI_COL_TEXT_HI;
    lv_opa_t opa = night ? LV_OPA_60 : LV_OPA_COVER;

    if (NULL != s_lbl_time) {
        lv_obj_set_style_text_color(s_lbl_time, lv_color_hex(big), 0);
    }
    if (NULL != s_lbl_date) {
        lv_obj_set_style_text_color(s_lbl_date, lv_color_hex(big), 0);
    }
    if (NULL != s_lbl_temp) {
        lv_obj_set_style_text_color(s_lbl_temp, lv_color_hex(big), 0);
    }
    if (NULL != s_lbl_cond) {
        lv_obj_set_style_text_opa(s_lbl_cond, opa, 0);
    }
    if (NULL != s_lbl_extra) {
        lv_obj_set_style_text_opa(s_lbl_extra, opa, 0);
    }
    if (NULL != s_lbl_advice) {
        lv_obj_set_style_text_opa(s_lbl_advice, opa, 0);
    }
}

/* ---------- 1s 定时器 ---------- */

static const char *__week_cn(int wday)
{
    /* POSIX tm_wday: 0=周日 */
    static const char *tbl[7] = {"星期日", "星期一", "星期二", "星期三", "星期四", "星期五",
                                 "星期六"};

    if (wday < 0 || wday > 6) {
        return "";
    }
    return tbl[wday];
}

static void __timer_cb(lv_timer_t *t)
{
    WEATHER_DATA_T d;
    POSIX_TM_S tm;
    char buf[48];

    (void)t;

    if (!s_visible) {
        return; /* 页面不可见不干活，省 CPU（LVGL 对象都还在，回来即恢复） */
    }

    /* 1. 时钟：每秒比对文本，变了才 set（避免无谓 invalidate 大字） */
    if (NULL != s_lbl_time && NULL != s_lbl_date) {
        if (!weather_client_snapshot(&d)) {
            return;
        }
        if (__local_tm(d.utc_off_sec, &tm)) {
            snprintf(buf, sizeof(buf), "%02d:%02d", tm.tm_hour, tm.tm_min);
            if (0 != strcmp(buf, s_last_hhmm)) {
                snprintf(s_last_hhmm, sizeof(s_last_hhmm), "%s", buf);
                lv_label_set_text(s_lbl_time, buf);
            }
            snprintf(buf, sizeof(buf), "%d月%d日 %s", tm.tm_mon + 1, tm.tm_mday,
                     __week_cn(tm.tm_wday));
            if (0 != strcmp(buf, s_last_date)) {
                snprintf(s_last_date, sizeof(s_last_date), "%s", buf);
                lv_label_set_text(s_lbl_date, buf);
            }
        } else {
            if (0 != strcmp("--:--", s_last_hhmm)) {
                snprintf(s_last_hhmm, sizeof(s_last_hhmm), "--:--");
                lv_label_set_text(s_lbl_time, "--:--");
                lv_label_set_text(s_lbl_date, "时间未同步");
                s_last_date[0] = '\0';
            }
        }
    }

    /* 2. 天气数据：代数号变了才整块重绘 */
    if (weather_client_seq() != s_data_seq) {
        s_data_seq = weather_client_seq();
        __weather_refresh();
    }

    /* 3. 状态行：每秒比对，内容变了才 set（网络状态/失败原因变化时生效） */
    __status_refresh();

    /* 4. 夜间暗色（床头闭环）：ui_power 状态沿才重设样式——每秒读一次状态
     * （LVGL 线程内读，与 ui_power tick 同线程无竞争），只在 AWAKE/DIM 翻转
     * 沿应用/恢复一次，省每秒重刷样式；OFF 不算夜间（屏幕已黑，醒来即恢复） */
    {
        bool night = (UI_POWER_DIM == ui_power_state());

        if (night != s_night) {
            s_night = night;
            __night_apply(night);
        }
    }
}

/* ---------- 页面生命周期 ---------- */

void ui_weather_on_show(void)
{
    WEATHER_DATA_T d;

    s_visible = true;
    s_last_hhmm[0] = '\0'; /* 强制下个 tick 重写时间与日期 */
    s_last_date[0] = '\0';

    /* 数据从未拿到或超龄（30min 正常刷新 + 5min 余量）：请求线程尽快刷。
     * 年龄判断只在系统时间可信时做（未对时时 last_ok/当前时刻都不可比）；
     * force 插队不受线程退避拦截，故 UI 侧另有 30s 最小间隔（见下），
     * 反复进出页面不会连环插队打爆免费接口 */
    if (weather_client_snapshot(&d)) {
        bool stale;

        if (!d.valid) {
            stale = true;
        } else if (!weather_time_synced() || 0 == d.last_ok) {
            stale = false; /* 没有可信时钟，不判龄（有数据显示就行） */
        } else {
            stale = (weather_time_posix() - d.last_ok) > (TIME_T)(WUI_REFRESH_AGE_MS / 1000);
        }

        if (stale) {
            /* force 也加 30s 最小间隔：线程侧把 force 当插队请求、不做限流，
             * 节流只能放 UI 侧——反复进出页面每次 on_show 都判 stale，
             * 无间隔会连环插队打爆免费接口（无符号差值比较，回绕安全） */
            uint32_t now_ms = (uint32_t)tal_system_get_millisecond();

            if (0 == s_last_force_ms || (now_ms - s_last_force_ms) >= WUI_FORCE_GAP_MS) {
                s_last_force_ms = now_ms;
                weather_client_force_refresh();
            }
        }
    }

    /* 息屏：桌面时钟 1 分钟不用就暗下去（DIM 再 1 分钟 OFF）。
     * M2 用页面级覆盖（ui_power_set_page_idle_override）：只改内存不写 KV，
     * 全局 idle_min 不受影响，on_hide 恢复——消除了 wip 版写 KV 的副作用。
     * 覆盖期间无视全局 idle_min（含 0=关闭）：时钟页桌面化由本页自定节奏。
     * ui_power 的豁免（录音/VNC 活跃不息屏）在其 tick 内部生效，无需本页处理。 */
    ui_power_set_page_idle_override(WUI_IDLE_OVERRIDE_S);
}

void ui_weather_on_hide(void)
{
    s_visible = false;
    ui_power_set_page_idle_override(0); /* 恢复用户的全局息屏设置 */
}

int ui_weather_selftest(char *note, int note_len)
{
    return weather_selftest_probe(note, note_len);
}

/* ---------- 构建 ---------- */

lv_obj_t *ui_weather_create(lv_obj_t *parent)
{
    lv_obj_t *page = parent;
    int i = 0;

    /* 页面 = 一根竖向弹性列：时钟 / 日期 / 天气卡片 /（弹性留白）/ 提醒 / 状态行。
     * 全部交给布局排，不写坐标；间距取全局令牌 */
    lv_obj_t *col = lv_obj_create(page);

    lv_obj_remove_style_all(col);
    lv_obj_set_size(col, lv_pct(100), lv_pct(100));
    lv_obj_set_style_pad_left(col, UI_PAD_PAGE, 0);
    lv_obj_set_style_pad_right(col, UI_PAD_PAGE, 0);
    lv_obj_set_style_pad_top(col, UI_PAD_BLOCK, 0);
    lv_obj_set_style_pad_bottom(col, UI_PAD_BLOCK, 0);
    lv_obj_set_style_pad_row(col, UI_GAP, 0);
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(col, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(col, LV_OBJ_FLAG_SCROLLABLE);

    /* 时间大字 + 日期行（列的交叉轴居中对齐，二者自然居中） */
    s_lbl_time = __label(col, "--:--", WUI_FONT_BIG, UI_COL_TEXT_HI);
    s_lbl_date = __label(col, "时间未同步", UI_FONT_BODY, UI_COL_TEXT_LO);

    /* 天气卡片：图标、温度、现象、风速湿度、三天预报都收在这一张卡里 */
    lv_obj_t *card = lv_obj_create(col);

    lv_obj_remove_style_all(card);
    lv_obj_set_size(card, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(card, lv_color_hex(UI_COL_CARD), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(UI_COL_BORDER), 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_radius(card, UI_RADIUS, 0);
    lv_obj_set_style_pad_all(card, UI_PAD_BLOCK, 0);
    lv_obj_set_style_pad_row(card, UI_GAP, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    /* 卡内第一行：图标 | 温度+单位 |（弹性留白）| 天气现象 */
    lv_obj_t *top = lv_obj_create(card);

    lv_obj_remove_style_all(top);
    lv_obj_set_size(top, lv_pct(100), WUI_BIG_LINE);
    lv_obj_set_style_pad_column(top, UI_GAP, 0);
    lv_obj_set_flex_flow(top, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(top, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(top, LV_OBJ_FLAG_SCROLLABLE);

    /* 图标 canvas：48x48 RGB565，buffer 常驻 PSRAM（4.5KB） */
    {
        uint16_t *buf = (uint16_t *)tal_psram_malloc((size_t)WUI_ICON_SIZE * WUI_ICON_SIZE * 2);

        if (NULL != buf) {
            s_canvas = lv_canvas_create(top);
            lv_canvas_set_buffer(s_canvas, buf, WUI_ICON_SIZE, WUI_ICON_SIZE,
                                 LV_COLOR_FORMAT_RGB565);
            lv_obj_set_style_border_width(s_canvas, 0, 0);
            lv_obj_set_style_radius(s_canvas, 0, 0);
            lv_obj_set_style_pad_all(s_canvas, 0, 0);
            lv_obj_set_style_bg_opa(s_canvas, LV_OPA_TRANSP, 0);
            __icon_draw(3); /* 初始画一个阴图标，避免首帧花屏 */
        } else {
            /* 降级：PSRAM 不足就不画图标（温度/描述文字照常），功能不残缺 */
            PR_ERR("weather: icon psram alloc failed");
        }
    }

    /* 温度数字 + 单位。字表里没有 U+00B0（°），所以单位用"度"。数字与单位放进一个
     * 不参与弹性布局的小盒子：__place_unit 靠对齐把"度"贴到数字右下侧，盒子里的
     * 坐标不会被布局器改写。盒子宽 104：容得下 "-15" + "度"，又给右侧现象留足位置 */
    lv_obj_t *tbox = lv_obj_create(top);

    lv_obj_remove_style_all(tbox);
    lv_obj_set_size(tbox, 104, WUI_BIG_LINE);
    lv_obj_remove_flag(tbox, LV_OBJ_FLAG_SCROLLABLE);

    s_lbl_temp = __label(tbox, "--", WUI_FONT_BIG, UI_COL_TEXT_HI);
    lv_obj_set_pos(s_lbl_temp, 0, 0);
    lv_obj_set_width(s_lbl_temp, LV_SIZE_CONTENT);

    s_lbl_unit = __label(tbox, "度", UI_FONT_BODY, UI_COL_TEXT_LO);
    __place_unit();

    /* 弹性留白：把天气现象推到卡片右侧 */
    lv_obj_t *sp = lv_obj_create(top);

    lv_obj_remove_style_all(sp);
    lv_obj_set_size(sp, 0, 1);
    lv_obj_set_flex_grow(sp, 1);

    /* 天气现象（阴 / 多云 …）用 24px 标题字体，是卡片里的第二眼信息 */
    s_lbl_cond = __label(top, "等待数据…", UI_FONT_TITLE, UI_COL_TEXT_HI);

    /* 风速湿度：卡片里的小字说明 */
    s_lbl_extra = __label(card, "", UI_FONT_BODY, UI_COL_TEXT_MID);
    lv_obj_set_width(s_lbl_extra, lv_pct(100));

    /* 细分隔线 */
    lv_obj_t *div = lv_obj_create(card);

    lv_obj_remove_style_all(div);
    lv_obj_set_size(div, lv_pct(100), 1);
    lv_obj_set_style_bg_color(div, lv_color_hex(UI_COL_BORDER), 0);
    lv_obj_set_style_bg_opa(div, LV_OPA_COVER, 0);

    /* 3 天简报：三个等分列（flex_grow=1 各占三分之一），每列四行：
     * 天名 / 现象 / 高温 / 低温（高=警告黄 / 低=浅蓝）。
     * 高低温同排的旧做法折行：列宽仅 ~84px，两个 grow 标签各分 ~42px，
     * "低 -10/-12" 一侧就要 ~44px，必然折成两行（r2 真机树 hl 高 40 即证据） */
    lv_obj_t *fc = lv_obj_create(card);

    lv_obj_remove_style_all(fc);
    lv_obj_set_size(fc, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_style_pad_column(fc, UI_GAP, 0);
    lv_obj_set_flex_flow(fc, LV_FLEX_FLOW_ROW);
    lv_obj_remove_flag(fc, LV_OBJ_FLAG_SCROLLABLE);

    for (i = 0; i < 3; i++) {
        lv_obj_t *c = lv_obj_create(fc);

        lv_obj_remove_style_all(c);
        lv_obj_set_flex_grow(c, 1);
        /* 高度必须显式 LV_SIZE_CONTENT：remove_style_all 后裸 lv_obj 没有任何
         * 尺寸样式，宽高回落到类默认 lv_obj_class.height_def = LV_DPI_DEF = 130
         * （lv_obj_style.c get_prop_core）。flex 的 cross 轴不管非 grow 子项
         * （find_track_end 只读子项当前 coords，children_repos 只摆位置不拉伸），
         * 这个 130 就原样顶进 track，再经 fc/card 的 LV_SIZE_CONTENT 一路上推，
         * 卡片多出 ~60px。显式 CONTENT 后 flex_update 收尾（lv_flex.c
         * `h_set == LV_SIZE_CONTENT → lv_obj_refr_size`）按内容收敛 */
        lv_obj_set_height(c, LV_SIZE_CONTENT);
        lv_obj_set_style_pad_row(c, 2, 0);
        lv_obj_set_flex_flow(c, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(c, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_remove_flag(c, LV_OBJ_FLAG_SCROLLABLE);

        s_lbl_fc[i] = __label(c, "-", UI_FONT_BODY, UI_COL_TEXT_MID);
        s_lbl_fc_desc[i] = __label(c, "-", UI_FONT_BODY, UI_COL_TEXT_HI);

        /* 高 / 低各占一行（四行方案），自然宽度不再折行 */
        s_lbl_fc_hi[i] = __label(c, "-", UI_FONT_BODY, UI_COL_WARN);
        s_lbl_fc_lo[i] = __label(c, "-", UI_FONT_BODY, UI_COL_ACCENT);
    }

    /* 弹性留白：把提醒和状态行推到页面底部 */
    lv_obj_t *fill = lv_obj_create(col);

    lv_obj_remove_style_all(fill);
    lv_obj_set_size(fill, lv_pct(100), 0);
    lv_obj_set_flex_grow(fill, 1);

    /* 人话建议行（床头闭环）：简报下方一句出门提示（雨雪带伞/温度穿衣，
     * WARN 黄显眼但不刺眼）；无建议时为空串 */
    s_lbl_advice = __label(col, "", UI_FONT_BODY, UI_COL_WARN);
    lv_obj_set_width(s_lbl_advice, lv_pct(100));

    /* 状态行：页底 */
    s_lbl_status = __label(col, "等待数据…", UI_FONT_BODY, UI_COL_TEXT_LO);
    lv_obj_set_width(s_lbl_status, lv_pct(100));

    /* 数据客户端：幂等，首次调用创建常驻线程（只建线程/锁，不碰 LVGL 对象） */
    weather_client_init();

    /* 1s 心跳：时间 + 数据 + 状态行（文本级 diff，无变化不重绘） */
    lv_timer_create(__timer_cb, 1000, NULL);

    PR_NOTICE("weather page built (big font line=%d)", WUI_BIG_LINE);

    return page;
}
