/**
 * @file ui_launcher.c
 * @brief M2 应用启动器页：分组滚动网格（LVGL v9 lv_obj scroll + flex）
 *
 * 结构：
 *   page（320x412，ui_app 的"应用"tab 内容容器，不滚动）
 *     └─ scroll（整页竖向滚动，flex 列）
 *          ├─ 分组标题（cjk_16，如"工具"）
 *          ├─ 格子行（flex row wrap，每格 100x72：图标 + 16px 中文名）
 *
 * 分组/格子用静态表驱动：后续批次加格子（"生活"组、按需应用等）只需往
 * k_groups / k_cell 数组追加条目，渲染与点击逻辑零改动。
 * 点击只调 ui_app_launch(id)：RESIDENT 应用切显隐；按需应用建后进入——
 * 两种生命周期对启动器透明（弹层规矩：格子事件不产生任何 screen 级对象）。
 *
 * 字体：格子中文名与分组标题全部经 lv_font_cjk_16 字表核对（工具/媒体/文件
 * 为 M2 核对；v0.10 追加的 生活/下载/番茄钟 静态脚本核对通过）；
 * 图标用 LV_SYMBOL_*（FontAwesome 区段，随 montserrat 24px 字模编译进固件，
 * 24px 来自 Fonts_Kconfig 的 CONFIG_LV_FONT_MONTSERRAT_24 default y，
 * app_default.config 未显式列出——v0.12 审查纠正原"config 已开 24px"失实表述）。
 */

#include "ui_launcher.h"

#include "ui_app.h"
#include "ui_font.h"

#include "lvgl.h"

#include "tal_api.h"

#include <stddef.h>
#include <stdint.h>

/* ---------- 视觉参数（对齐全局深色主题） ---------- */

#define LCH_COL_BG      0x0b111a /* 页底色（与 screen 一致） */
#define LCH_COL_CARD    0x1e293b /* 格子底 */
#define LCH_COL_BORDER  0x334155 /* 格子描边 */
#define LCH_COL_ICON    0x7dd3fc /* 图标（状态栏标题同款天蓝） */
#define LCH_COL_TEXT    0xe5e7eb /* 格子名 */
#define LCH_COL_DIM     0x64748b /* 分组标题 */

#define LCH_CELL_W 100 /* 任务规格：格子 ≥100x72 */
#define LCH_CELL_H 72

#define LCH_PAD_SIDE 4 /* 左右留白：320-8=312 内可横排 3 格（300+2x6 gap） */
#define LCH_PAD_TOP  8
#define LCH_GAP_COL  6
#define LCH_GAP_ROW  8

/* ---------- 分组/格子静态表 ---------- */

typedef struct {
    const char *icon;  /* LV_SYMBOL_*（FontAwesome 区段，montserrat_24 含字形） */
    const char *name;  /* 中文显示名（lv_font_cjk_16 字表内，写码前核对） */
    int app_id;        /* ui_app_id_t 注册表 id */
} lch_cell_t;

typedef struct {
    const char *title; /* 分组标题（中文，字表内核对） */
    const lch_cell_t *cells;
    int cell_n;
} lch_group_t;

/* 工具组 5 格：媒体/文件为 M2 降级入口（对象仍 RESIDENT 常驻）；
 * v0.10 追加"下载"（ON_DEMAND，UI_APP_ID_DL）；
 * v0.11 追加"备忘录"/"电子书"（ON_DEMAND，UI_APP_ID_MEMO/BOOK）；
 * v0.12 追加"计时器"（ON_DEMAND，UI_APP_ID_KITCHEN，wip_wave3b）。
 * 图标：LV_SYMBOL_AUDIO（0xF001）/ LV_SYMBOL_FILE（0xF158）均确认在
 * montserrat_24 的 FontAwesome 区段 unicode 表内（静态核对）；
 * v0.12 的 LV_SYMBOL_BELL（0xF0F3，lv_symbol_def.h:206，到点响铃语义）同区段
 * 已核对（v9 无 LV_SYMBOL_TIMER 字形，备选 REFRESH 语义不合） */
static const lch_cell_t k_tool_cells[] = {
    {LV_SYMBOL_VIDEO,     "媒体", UI_APP_ID_MEDIA},
    {LV_SYMBOL_DIRECTORY, "文件", UI_APP_ID_FILES},
    {LV_SYMBOL_DOWNLOAD,  "下载", UI_APP_ID_DL},
    {LV_SYMBOL_AUDIO,     "备忘录", UI_APP_ID_MEMO},
    {LV_SYMBOL_FILE,      "电子书", UI_APP_ID_BOOK},
    {LV_SYMBOL_BELL,      "计时器", UI_APP_ID_KITCHEN},
};

/* v0.10 新增"生活"组：番茄钟（ON_DEMAND，UI_APP_ID_POMO）。
 * 图标 LV_SYMBOL_STOP（0xF04D，montserrat_24 FontAwesome 区段含此字形）；
 * v0.11 追加"留言机"（ON_DEMAND，UI_APP_ID_NOTE），图标 LV_SYMBOL_ENVELOPE
 * （0xF0E0，同区段已核对）；
 * v0.12 追加"睡眠盒"（ON_DEMAND，UI_APP_ID_SLEEP，wip_wave3b），图标
 * LV_SYMBOL_POWER（0xF011，lv_symbol_def.h:54，床头息屏/助眠语义，
 * 任务书候选 OK/POWER 类中取语义更贴的 POWER，同区段已核对）
 */
static const lch_cell_t k_life_cells[] = {
    {LV_SYMBOL_STOP,     "番茄钟", UI_APP_ID_POMO},
    {LV_SYMBOL_ENVELOPE, "留言机", UI_APP_ID_NOTE},
    {LV_SYMBOL_POWER,    "睡眠盒", UI_APP_ID_SLEEP},
};

static const lch_group_t k_groups[] = {
    {"工具", k_tool_cells, (int)(sizeof(k_tool_cells) / sizeof(k_tool_cells[0]))},
    {"生活", k_life_cells, (int)(sizeof(k_life_cells) / sizeof(k_life_cells[0]))},
};

#define LCH_GROUP_N (int)(sizeof(k_groups) / sizeof(k_groups[0]))

/* 图标字体：montserrat_24 自带 FontAwesome 图标字形（kconfig 默认开）；
 * 若将来 24 被裁掉，回退 montserrat_14（LVGL 默认字体，同样含图标区段） */
#if defined(LV_FONT_MONTSERRAT_24) && LV_FONT_MONTSERRAT_24
#define LCH_FONT_ICON (&lv_font_montserrat_24)
#elif defined(LV_FONT_MONTSERRAT_14) && LV_FONT_MONTSERRAT_14
#define LCH_FONT_ICON (&lv_font_montserrat_14)
#else
#define LCH_FONT_ICON (&lv_font_cjk_16) /* 无图标字形，格子只有文字，功能不残缺 */
#endif

/* ---------- 事件 ---------- */

static void cell_cb(lv_event_t *e)
{
    int id = (int)(intptr_t)lv_event_get_user_data(e);

    (void)ui_app_launch(id); /* id 来自静态表，恒合法；失败静默（与 tab_cb 同口径） */
}

/* ---------- 构建 ---------- */

static void cell_create(lv_obj_t *parent, const lch_cell_t *c)
{
    lv_obj_t *cell = lv_obj_create(parent);

    lv_obj_set_size(cell, LCH_CELL_W, LCH_CELL_H);
    lv_obj_set_style_bg_color(cell, lv_color_hex(LCH_COL_CARD), 0);
    lv_obj_set_style_bg_opa(cell, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(cell, lv_color_hex(LCH_COL_BORDER), 0);
    lv_obj_set_style_border_width(cell, 1, 0);
    lv_obj_set_style_radius(cell, 8, 0);
    lv_obj_set_style_pad_all(cell, 0, 0);
    lv_obj_set_style_shadow_width(cell, 0, 0);
    lv_obj_remove_flag(cell, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(cell, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(cell, cell_cb, LV_EVENT_CLICKED, (void *)(intptr_t)c->app_id);

    lv_obj_t *icon = lv_label_create(cell);

    lv_label_set_text(icon, c->icon);
    lv_obj_set_style_text_font(icon, LCH_FONT_ICON, 0);
    lv_obj_set_style_text_color(icon, lv_color_hex(LCH_COL_ICON), 0);
    lv_obj_align(icon, LV_ALIGN_TOP_MID, 0, 10);

    lv_obj_t *lbl = lv_label_create(cell);

    lv_label_set_text(lbl, c->name);
    lv_obj_set_style_text_font(lbl, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(LCH_COL_TEXT), 0);
    lv_obj_align(lbl, LV_ALIGN_BOTTOM_MID, 0, -8);
}

static void group_create(lv_obj_t *scroll, const lch_group_t *g)
{
    lv_obj_t *title = lv_label_create(scroll);

    lv_label_set_text(title, g->title);
    lv_obj_set_style_text_font(title, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(LCH_COL_DIM), 0);

    /* 格子行：flex row wrap，一行最多 3 格（312px 内），超出自动换行 */
    lv_obj_t *row = lv_obj_create(scroll);

    lv_obj_set_size(row, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_set_style_pad_column(row, LCH_GAP_COL, 0);
    lv_obj_set_style_pad_row(row, LCH_GAP_ROW, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);

    for (int i = 0; i < g->cell_n; i++) {
        cell_create(row, &g->cells[i]);
    }
}

lv_obj_t *ui_launcher_create(lv_obj_t *parent)
{
    /* 整页竖向滚动容器（lv_obj 默认可滚），flex 列排分组 */
    lv_obj_t *scroll = lv_obj_create(parent);

    lv_obj_set_size(scroll, lv_pct(100), lv_pct(100));
    lv_obj_set_pos(scroll, 0, 0);
    lv_obj_set_style_bg_color(scroll, lv_color_hex(LCH_COL_BG), 0);
    lv_obj_set_style_bg_opa(scroll, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(scroll, 0, 0);
    lv_obj_set_style_radius(scroll, 0, 0);
    lv_obj_set_style_pad_left(scroll, LCH_PAD_SIDE, 0);
    lv_obj_set_style_pad_right(scroll, LCH_PAD_SIDE, 0);
    lv_obj_set_style_pad_top(scroll, LCH_PAD_TOP, 0);
    lv_obj_set_style_pad_bottom(scroll, LCH_PAD_TOP, 0);
    lv_obj_set_style_pad_row(scroll, 10, 0); /* 分组间距 */
    lv_obj_set_flex_flow(scroll, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scrollbar_mode(scroll, LV_SCROLLBAR_MODE_AUTO);

    int cell_total = 0;

    for (int g = 0; g < LCH_GROUP_N; g++) {
        group_create(scroll, &k_groups[g]);
        cell_total += k_groups[g].cell_n;
    }

    PR_NOTICE("launcher built: %d groups, %d cells", LCH_GROUP_N, cell_total);

    return scroll;
}
