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
 * M3.4 收编：格子由手绘 lv_obj（ui_ds_cell 上线前的临时实现）迁到 §3.8
 * ui_ds_cell 组件——样式（CARD 底/BORDER 描边/UI_RADIUS 圆角）与按下态
 * （UI_COL_PRESSED，波 1 组件内建，原手绘格缺失）组件内定，本文件只留
 * 布局尺寸；红点徽标随之接入：留言机格注册 provider（family_note 判定），
 * 1s timer 心跳 ui_ds_badge_refresh 逐格刷新，"新留言"在启动器格子直接可见。
 *
 * 红点数据源口径（M3.4 决策，note/dl 两源收齐于 M3.4 总审）：
 * 1) note 源 provider 只调 family_note_has_unheard() 纯内存判定
 * （s_latest/s_heard），不在启动器侧调 family_note_refresh 扫 TF 目录——
 * voice_memo 目录上下文是运行期单例（s_dir），ui_memo on_show 靠"目录纠偏"
 * 防 family_note 残留，启动器若周期性把目录切回 family/ 会踩掉 ui_memo 开页
 * 中的列表刷新上下文。s_latest 的驱动沿（留言落盘/播放记账/删除）全部发生
 * 在 ui_note 页内，即"有人录了新留言"必然先经过留言机页，退出后启动器红点
 * 立即由缓存判定出现——语义闭环，无漏报窗口。
 * 2) dl 源（M3.4 总审决策补齐，设计文档 §5.1 M3.4 行"note/dl 两源"另一半）
 * provider 调 http_dl_has_unseen_done()（引擎"完成未看"簿记：完成沿在引擎
 * __st 置位、ui_dl tick 观察 DONE 清除，口径见 http_dl.h）——DL 是 ON_DEMAND
 * 页，挂后台下载完成时页面已销毁、ui_notify post 只覆盖页面存活期，红点是
 * 后台完成的唯一补报面；重启即清（瞬时事件语义，与 note 的 KV 簿记不同口径）。
 *
 * 字体：格子中文名与分组标题全部经 lv_font_cjk_16 字表核对（工具/媒体/文件
 * 为 M2 核对；v0.10 追加的 生活/下载/番茄钟 静态脚本核对通过）；
 * 图标用 LV_SYMBOL_*（FontAwesome 区段，随 montserrat 24px 字模编译进固件，
 * 24px 来自 Fonts_Kconfig 的 CONFIG_LV_FONT_MONTSERRAT_24 default y，
 * app_default.config 未显式列出——v0.12 审查纠正原"config 已开 24px"失实
 * 表述；M3.4 起图标字体选择收进 ui_ds_cell 组件，本文件不再持宏）。
 */

#include "ui_launcher.h"

#include "ui_app.h"      /* UI_APP_ID_* 注册表 id（导航由组件默认走 ui_app_launch） */
#include "ui_ds.h"       /* M3.4：ui_ds_cell 格子组件 + 红点徽标心跳 */
#include "family_note.h" /* 留言机红点数据源（未听判定，纯内存） */
#include "http_dl.h"     /* 下载红点数据源（M3.4 总审：完成未看簿记，dl 源） */
#include "ui_font.h"
#include "ui_theme.h" /* 波 2c：色值收编全局令牌（M3.4 起仅分组标题用） */

#include "lvgl.h"

#include "tal_api.h"

#include <stddef.h>
#include <stdint.h>

/* ---------- 视觉参数（格子样式/色值在 ui_ds_cell 组件内定；布局尺寸留本文件） ---------- */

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

/* ---------- 红点徽标（M3.4） ---------- */

/**
 * 留言机红点 provider：未听留言数（0/1）。判定=最新一条 != 最后已听
 * （family_note.c 单 kv 簿记）；纯内存判定可 1s 心跳频次直调。
 * 不在此刷 TF 目录的理由见文件头"红点数据源口径"。
 */
static int note_badge_provider(void)
{
    return family_note_has_unheard() ? 1 : 0;
}

/**
 * 下载红点 provider：有完成未看的下载（0/1）。判定=引擎"完成未看"簿记
 * （http_dl 锁内 bool，置位/清除口径见 http_dl.h）；纯内存判定可 1s 心跳
 * 频次直调。M3.4 总审补齐（note/dl 两源，设计文档 §5.1 口径）。
 */
static int dl_badge_provider(void)
{
    return http_dl_has_unseen_done() ? 1 : 0;
}

static void badge_timer_cb(lv_timer_t *t)
{
    (void)t;

    ui_ds_badge_refresh(); /* 按注册 provider 逐格 set_badge（组件内 diff，
                            * 状态不变时 flag/文本幂等，无重绘开销） */
}

/* ---------- 构建 ---------- */

static void group_create(lv_obj_t *scroll, const lch_group_t *g)
{
    lv_obj_t *title = lv_label_create(scroll);

    lv_label_set_text(title, g->title);
    lv_obj_set_style_text_font(title, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(UI_COL_TEXT_LO), 0);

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
        /* M3.4：格子建 ui_ds_cell（100x72/样式/按下态/点击默认导航组件内定；
         * extra_cb=NULL → cell_event_cb 走 ui_app_launch，同原 cell_cb 口径）。
         * 建格子同时向 ui_ds 徽标表登记（s_badge_cell[app_id]，provider 注册
         * 见 ui_launcher_create） */
        (void)ui_ds_cell(row, g->cells[i].icon, g->cells[i].name, g->cells[i].app_id, NULL);
    }
}

lv_obj_t *ui_launcher_create(lv_obj_t *parent)
{
    /* 红点徽标：注册留言机/下载两源 provider + 1s 心跳（组件层 diff，开销
     * 可忽略；启动器 RESIDENT 常驻只建一次，timer 随页生命周期，无悬垂）。
     * dl 源为 M3.4 总审补齐（口径见文件头"红点数据源口径"） */
    ui_ds_badge_register(UI_APP_ID_NOTE, note_badge_provider);
    ui_ds_badge_register(UI_APP_ID_DL, dl_badge_provider);
    lv_timer_create(badge_timer_cb, 1000, NULL);

    /* 整页竖向滚动容器（lv_obj 默认可滚），flex 列排分组 */
    lv_obj_t *scroll = lv_obj_create(parent);

    lv_obj_set_size(scroll, lv_pct(100), lv_pct(100));
    lv_obj_set_pos(scroll, 0, 0);
    lv_obj_set_style_bg_color(scroll, lv_color_hex(UI_COL_BG), 0);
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
