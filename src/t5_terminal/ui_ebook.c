/**
 * @file ui_ebook.c
 * @brief 电子书页实现：书库（列表/刷新）与阅读视图（翻页热区/滑动进度/页码）
 *
 * M1 按需页规矩落地（同 ui_memo.c）：全部对象含弹层挂自身 s_root；timer 在
 * create 建、destroy 删；on_hide 只存进度不关书（返回书库/切页续读）；
 * destroy 关书释放页表、全部 static 置 NULL。
 *
 * 阅读页布局精确推导（内容区 320x412，16px 字体）：
 *   每行字数 = (320 - 2×24 边距) / 16px = 17 字  ← 与引擎 EBOOK_COLS_PER_ROW 一致
 *   每页行数 = 文本区 264px / 行高 24px（16 字高 + 8 line_space）= 11 行
 *   y 0..26   顶栏：返回书库按钮 + 书名（DOT 截断）
 *   y 30..294 文本 label（x24，手动 '\n' 断行；label 宽 280 故意比 17 汉字的
 *             272px 宽 8px：防个别字形 advance 测量误差触发 LVGL 自动二次
 *             折行破坏 11 行版式；引擎已按 17 字/行插 '\n'，纯 ASCII 行更窄，
 *             均不会触到 wrap）
 *   y 300..316 页码 "12/345 页" 居中
 *   y 322..342 滑动进度条（lv_slider，粗略跳页）
 *   y 30..294 左右半区透明热区（左=上页 右=下页，单手拇指方向）
 */

#include "ui_ebook.h"
#include "ebook.h"
#include "ui_font.h"
#include "ui_text.h"
#include "ui_theme.h" /* 波 2c：设计令牌（按钮语义色收编） */
#include "ui_app.h"
#include "fs_app.h"

#include "tal_api.h"
#include "fs_posix_shim.h"

#include <stdio.h>
#include <string.h>

#define BOOK_LIST_MAX 64
#define BOOK_NAME_LEN 64

/* 前向声明：书库行构建引用下方回调 */
static void row_open_cb(lv_event_t *e);

static lv_obj_t *s_root = NULL;
static lv_obj_t *s_view_lib = NULL;   /* 书库视图容器 */
static lv_obj_t *s_view_read = NULL;  /* 阅读视图容器 */
static lv_obj_t *s_lib_status = NULL;
static lv_obj_t *s_lib_list = NULL;
static lv_obj_t *s_read_title = NULL; /* 书名 */
static lv_obj_t *s_read_text = NULL;  /* 正文 label */
static lv_obj_t *s_read_page = NULL;  /* 页码 */
static lv_obj_t *s_read_slider = NULL;
static lv_obj_t *s_read_hint = NULL;  /* 状态/提示行 */

static lv_obj_t *s_rows[BOOK_LIST_MAX];
static char s_names[BOOK_LIST_MAX][BOOK_NAME_LEN];
static uint32_t s_sizes[BOOK_LIST_MAX];
static int s_count = 0;

static lv_timer_t *s_timer = NULL;
static bool s_visible = false;
static bool s_in_read = false;        /* 当前显示阅读视图 */
static bool s_resume_shown = false;   /* "已回到上次阅读位置"只提示一次：
                                       * s_resumed 是整次开书期间恒真的标志，
                                       * 不加门控会每页都重复提示、盖掉后续 hint */

static int s_opening = -1;            /* 正在打开的书目索引，-1 无 */
static int s_slider_req = -1;         /* slider 待跳转页（timer 消费，避免拖动期频繁渲染） */
static int s_shown_page = -1;         /* 已渲染到 UI 的页号 */
static int s_saved_page = -1;         /* 上次 pos_save 的页号（节流保存） */
static uint32_t s_last_save_ms = 0;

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

static void lib_status_set(const char *text, uint32_t color)
{
    if (NULL == s_lib_status) {
        return;
    }
    lv_label_set_text(s_lib_status, text);
    lv_obj_set_style_text_color(s_lib_status, lv_color_hex(color), 0);
}

static void hint_set(const char *text, uint32_t color)
{
    if (NULL == s_read_hint) {
        return;
    }
    lv_label_set_text(s_read_hint, text);
    lv_obj_set_style_text_color(s_read_hint, lv_color_hex(color), 0);
}

/* ---------- 书库 ---------- */

static void refresh_lib(void)
{
    TUYA_DIR dir = NULL;
    int rt = 0;

    if (NULL == s_lib_list) {
        return;
    }

    s_count = 0;
    s_opening = -1;
    lv_obj_clean(s_lib_list);
    memset(s_rows, 0, sizeof(s_rows));

    /* 规格第 8 条：书删了/换卡，每次列表打开都重建（这里在 on_show 与刷新按钮
     * 两个入口都会调到） */
    rt = tal_dir_open(EBOOK_BOOKS_DIR, &dir);
    if (OPRT_OK != rt || NULL == dir) {
        lib_status_set("无 TF 卡或书库目录不存在", 0xfbbf24);
        label_new(s_lib_list, "暂无书籍", 0x64748b);
        return;
    }

    while (1) {
        TUYA_FILEINFO info = NULL;
        const char *name = NULL;
        BOOL_T is_dir = FALSE;
        size_t len = 0;
        int fsize = 0;
        char path[EBOOK_PATH_MAX];

        if (OPRT_OK != tal_dir_read(dir, &info) || NULL == info) {
            break;
        }
        if (OPRT_OK != tal_dir_name(info, &name) || NULL == name) {
            continue;
        }
        if (OPRT_OK != tal_dir_is_directory(info, &is_dir)) {
            is_dir = FALSE;
        }

        len = strlen(name);
        if (TRUE == is_dir || len < 4 || len >= BOOK_NAME_LEN ||
            ('.' != name[len - 4]) || ('t' != name[len - 3] && 'T' != name[len - 3]) ||
            ('x' != name[len - 2] && 'X' != name[len - 2]) ||
            ('t' != name[len - 1] && 'T' != name[len - 1])) {
            continue; /* 只收 .txt（大小写兼容，手动比较不引 strings.h） */
        }

        snprintf(path, sizeof(path), "%s/%s", EBOOK_BOOKS_DIR, name);
        fsize = tal_fgetsize(path);
        if (fsize <= 0) {
            continue; /* 读不到大小的坏项跳过 */
        }

        if (s_count < BOOK_LIST_MAX) {
            lv_obj_t *row = NULL;
            lv_obj_t *lbl = NULL;
            char text[96];
            char fit[96];
            char sz[16];

            snprintf(s_names[s_count], BOOK_NAME_LEN, "%s", name);
            s_sizes[s_count] = (uint32_t)fsize;

            snprintf(sz, sizeof(sz), "%uK", (unsigned)(((uint32_t)fsize + 1023) / 1024));
            snprintf(text, sizeof(text), "%s", name);
            ui_text_fit(fit, sizeof(fit), text, &lv_font_cjk_16, 200);

            row = lv_button_create(s_lib_list);
            lv_obj_set_size(row, 296, 34);
            lv_obj_set_style_bg_color(row, lv_color_hex(0x1e293b), 0);
            lv_obj_set_style_radius(row, 4, 0);
            lv_obj_set_style_border_width(row, 0, 0);
            lv_obj_set_style_shadow_width(row, 0, 0);
            lv_obj_set_style_pad_all(row, 4, 0);
            lv_obj_add_event_cb(row, row_open_cb, LV_EVENT_CLICKED, (void *)(intptr_t)s_count);

            lbl = label_new(row, fit, 0xe5e7eb);
            lv_obj_set_width(lbl, 200);
            lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
            lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 0, 0);

            lbl = label_new(row, sz, 0x94a3b8);
            lv_obj_align(lbl, LV_ALIGN_RIGHT_MID, 0, 0);

            s_rows[s_count] = row;
            s_count++;
        }
    }

    tal_dir_close(dir);

    if (0 == s_count) {
        label_new(s_lib_list, "暂无书籍", 0x64748b);
        lib_status_set("把 .txt（UTF-8）放到 /t5_term/books/ 后点刷新", 0x64748b);
    } else {
        char buf[48];

        snprintf(buf, sizeof(buf), "共 %d 本，点书名打开", s_count);
        lib_status_set(buf, 0x64748b);
    }
}

static void refresh_btn_cb(lv_event_t *e)
{
    (void)e;
    refresh_lib();
}

/* ---------- 打开 / 阅读视图 ---------- */

static void show_view(bool read)
{
    if (NULL == s_view_lib || NULL == s_view_read) {
        return;
    }
    if (read) {
        lv_obj_add_flag(s_view_lib, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_view_read, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_remove_flag(s_view_lib, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_view_read, LV_OBJ_FLAG_HIDDEN);
    }
    s_in_read = read;
}

static void render_page_ui(void)
{
    EBOOK_INFO_T info;
    char text[EBOOK_PAGE_TEXT_MAX];
    char page_buf[32];
    int len = 0;
    bool eof = false;

    ebook_snapshot(&info);
    if (EBOOK_ST_READY != info.st) {
        return;
    }

    if (0 != ebook_render(text, sizeof(text), &len, &eof)) {
        hint_set("读取失败（文件或卡异常）", 0xf87171);
        return;
    }

    lv_label_set_text(s_read_text, text);
    lv_obj_invalidate(s_read_text);

    snprintf(page_buf, sizeof(page_buf), "%d/%d 页", info.cur_page + 1, info.total_pages);
    lv_label_set_text(s_read_page, page_buf);

    lv_slider_set_range(s_read_slider, 0, info.total_pages - 1);
    lv_slider_set_value(s_read_slider, info.cur_page, LV_ANIM_OFF);

    s_shown_page = info.cur_page;

    /* hint 语义：resume 提示本次开书只出现一次；"已读完"只标落点页。
     * 翻页旧提示由 goto_page 先清空，这里只在命中时重设 */
    if (info.resumed && 0 == info.cur_page) {
        /* resumed 但停在第 0 页：上次就读开头，不打扰 */
    } else if (info.resumed && !s_resume_shown) {
        s_resume_shown = true;
        hint_set("已回到上次阅读位置", 0x4ade80);
    } else if (eof) {
        hint_set("已读完", 0x64748b);
    }
}

static void goto_page(int page)
{
    if (0 == ebook_page_goto(page)) {
        hint_set("", 0x64748b); /* 翻页即清理上一页的提示（resume/读完提示见上） */
        render_page_ui();
    }
}

static void open_book(int idx)
{
    char path[160];

    if (idx < 0 || idx >= s_count) {
        return;
    }
    if (!s_visible) {
        return;
    }

    if (ebook_init() != OPRT_OK) {
        lib_status_set("引擎初始化失败", 0xf87171);
        return;
    }

    /* 快路径：这本书正开着（READY，引擎书名一致）——典型场景是回书库看了
     * 眼列表再点同一本续读。直接切回阅读视图，跳过整本重扫（大书是秒级）。
     * 书名一致即同一路径：书库固定只列 EBOOK_BOOKS_DIR 一层 */
    {
        EBOOK_INFO_T info;
        char nm[64];

        ebook_snapshot(&info);
        if (EBOOK_ST_READY == info.st && ebook_book_name(nm, sizeof(nm)) &&
            0 == strcmp(nm, s_names[idx])) {
            s_opening = -1;
            s_saved_page = -1;
            s_shown_page = -1;
            lv_label_set_text(s_read_title, nm);
            show_view(true);
            render_page_ui();
            return;
        }
    }

    snprintf(path, sizeof(path), "%s/%s", EBOOK_BOOKS_DIR, s_names[idx]);
    if (0 != ebook_open(path)) {
        lib_status_set("打开失败", 0xf87171);
        return;
    }

    s_opening = idx;
    {
        char buf[96];

        snprintf(buf, sizeof(buf), "正在打开 %s…", s_names[idx]);
        lib_status_set(buf, 0x93c5fd);
    }
}

static void row_open_cb(lv_event_t *e)
{
    open_book((int)(intptr_t)lv_event_get_user_data(e));
}

static void back_cb(lv_event_t *e)
{
    (void)e;
    /* 返回书库：存进度，不关书（再进来点同一本直接续读页表） */
    (void)ebook_pos_save(NULL);
    s_saved_page = -1;
    s_shown_page = -1;
    s_opening = -1;
    show_view(false);
    refresh_lib();
}

static void flip_cb(lv_event_t *e)
{
    int to_next = (int)(intptr_t)lv_event_get_user_data(e);
    EBOOK_INFO_T info;

    ebook_snapshot(&info);
    if (EBOOK_ST_READY != info.st) {
        return;
    }

    {
        int target = info.cur_page + (to_next ? 1 : -1);

        if (target < 0) {
            target = 0;
        }
        if (target > info.total_pages - 1) {
            target = info.total_pages - 1;
        }
        if (target != info.cur_page) {
            goto_page(target);
        }
    }
}

static void slider_cb(lv_event_t *e)
{
    (void)e;
    /* 只记录目标页，timer 里消费：拖动事件频率高于渲染需求，避免滑轨期间
     * 连续 seek 读卡 */
    s_slider_req = (int)lv_slider_get_value(s_read_slider);
}

/* ---------- 周期任务 ---------- */

static void ebook_timer_cb(lv_timer_t *t)
{
    (void)t;
    EBOOK_INFO_T info;

    if (!s_visible) {
        return;
    }

    ebook_snapshot(&info);

    /* 打开过程：READY/ERROR/UNSUPPORTED 都在这里收尾 */
    if (s_opening >= 0) {
        switch (info.st) {
        case EBOOK_ST_READY:
            s_opening = -1;
            s_saved_page = -1;
            s_shown_page = -1;
            s_resume_shown = false; /* 新开一本书：resume 提示重新有效 */
            show_view(true);
            {
                char nm[64];

                if (ebook_book_name(nm, sizeof(nm))) {
                    lv_label_set_text(s_read_title, nm);
                }
            }
            render_page_ui();
            break;
        case EBOOK_ST_ERROR:
            s_opening = -1;
            lib_status_set("打开失败（文件或卡异常）", 0xf87171);
            break;
        case EBOOK_ST_UNSUPPORTED:
            s_opening = -1;
            lib_status_set("编码不支持（仅支持 UTF-8）", 0xfbbf24);
            break;
        default:
            break; /* OPENING 继续 */
        }
    }

    /* slider 待跳转 */
    if (s_slider_req >= 0 && s_in_read && EBOOK_ST_READY == info.st) {
        int target = s_slider_req;

        s_slider_req = -1;
        if (target != info.cur_page && target < info.total_pages) {
            goto_page(target);
        }
    }

    /* 断点节流保存：页号变了且距上次保存 >= 10s（tal_kv 写有擦写成本，
     * 不能每次翻页都写） */
    if (s_in_read && EBOOK_ST_READY == info.st && info.cur_page != s_saved_page) {
        uint32_t now = (uint32_t)tal_system_get_millisecond();

        if (s_saved_page < 0 || now - s_last_save_ms >= 10000) {
            if (0 == ebook_pos_save(NULL)) {
                s_saved_page = info.cur_page;
                s_last_save_ms = now;
            }
        }
    }
}

/* ---------- 对外（M1 注册表四件套） ---------- */

void ui_ebook_create(lv_obj_t *parent)
{
    if (NULL != s_root) {
        return;
    }

    s_root = lv_obj_create(parent);
    lv_obj_remove_style_all(s_root);
    lv_obj_set_size(s_root, lv_pct(100), lv_pct(100));
    lv_obj_remove_flag(s_root, LV_OBJ_FLAG_SCROLLABLE);

    /* --- 书库视图 --- */
    s_view_lib = lv_obj_create(s_root);
    lv_obj_remove_style_all(s_view_lib);
    lv_obj_set_size(s_view_lib, lv_pct(100), lv_pct(100));
    lv_obj_remove_flag(s_view_lib, LV_OBJ_FLAG_SCROLLABLE);

    {
        lv_obj_t *title = label_new(s_view_lib, "书库", 0x7dd3fc);

        lv_obj_set_pos(title, 8, 2);
    }

    s_lib_status = label_new(s_view_lib, "-", 0x64748b);
    lv_obj_set_pos(s_lib_status, 8, 358);
    lv_obj_set_width(s_lib_status, 304);
    lv_label_set_long_mode(s_lib_status, LV_LABEL_LONG_DOT);

    s_lib_list = lv_obj_create(s_view_lib);
    lv_obj_set_pos(s_lib_list, 6, 26);
    lv_obj_set_size(s_lib_list, 308, 326);
    lv_obj_set_style_bg_color(s_lib_list, lv_color_hex(0x111827), 0);
    lv_obj_set_style_bg_opa(s_lib_list, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(s_lib_list, lv_color_hex(0x1e293b), 0);
    lv_obj_set_style_border_width(s_lib_list, 1, 0);
    lv_obj_set_style_radius(s_lib_list, 6, 0);
    lv_obj_set_style_pad_all(s_lib_list, 4, 0);
    lv_obj_set_style_pad_row(s_lib_list, 3, 0);
    lv_obj_set_flex_flow(s_lib_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_add_flag(s_lib_list, LV_OBJ_FLAG_SCROLLABLE);

    (void)btn_new(s_view_lib, 8, 380, 70, 28, "刷新", UI_COL_TEAL, refresh_btn_cb);

    /* --- 阅读视图 --- */
    s_view_read = lv_obj_create(s_root);
    lv_obj_remove_style_all(s_view_read);
    lv_obj_set_size(s_view_read, lv_pct(100), lv_pct(100));
    lv_obj_remove_flag(s_view_read, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_view_read, LV_OBJ_FLAG_HIDDEN);

    (void)btn_new(s_view_read, 8, 1, 52, 24, "书库", 0x475569, back_cb);

    s_read_title = label_new(s_view_read, "-", 0x64748b);
    lv_obj_set_pos(s_read_title, 66, 5);
    lv_obj_set_width(s_read_title, 246);
    lv_label_set_long_mode(s_read_title, LV_LABEL_LONG_DOT);

    /* 正文：手动断行不依赖自动 wrap；宽 280 > 17 汉字 272px，留测量误差余量
     * （见文件头布局推导） */
    s_read_text = label_new(s_view_read, "", 0xe5e7eb);
    lv_obj_set_pos(s_read_text, 24, 30);
    lv_obj_set_width(s_read_text, 280);
    lv_obj_set_height(s_read_text, 264);
    lv_obj_set_style_text_line_space(s_read_text, 8, 0);
    lv_label_set_long_mode(s_read_text, LV_LABEL_LONG_WRAP);

    /* 翻页热区：透明可点击层盖在文本区左右半区（创建在文本 label 之后 = 上层）。
     * lv_obj_create 默认带 SCROLLABLE，remove_style_all 不会清 flag——不显式
     * 去掉的话热区会吃掉滑动手势当滚动处理，点击判定也受影响 */
    {
        lv_obj_t *hot_l = lv_obj_create(s_view_read);
        lv_obj_t *hot_r = lv_obj_create(s_view_read);

        lv_obj_remove_style_all(hot_l);
        lv_obj_set_pos(hot_l, 0, 30);
        lv_obj_set_size(hot_l, 160, 264);
        lv_obj_remove_flag(hot_l, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(hot_l, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(hot_l, flip_cb, LV_EVENT_CLICKED, (void *)(intptr_t)0);

        lv_obj_remove_style_all(hot_r);
        lv_obj_set_pos(hot_r, 160, 30);
        lv_obj_set_size(hot_r, 160, 264);
        lv_obj_remove_flag(hot_r, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(hot_r, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(hot_r, flip_cb, LV_EVENT_CLICKED, (void *)(intptr_t)1);
    }

    s_read_page = label_new(s_view_read, "-", 0x94a3b8);
    lv_obj_set_pos(s_read_page, 0, 300);
    lv_obj_set_width(s_read_page, 320);
    lv_obj_set_style_text_align(s_read_page, LV_TEXT_ALIGN_CENTER, 0);

    s_read_slider = lv_slider_create(s_view_read);
    lv_obj_set_pos(s_read_slider, 8, 322);
    lv_obj_set_size(s_read_slider, 304, 20);
    lv_slider_set_range(s_read_slider, 0, 0);
    lv_obj_add_event_cb(s_read_slider, slider_cb, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_set_style_bg_color(s_read_slider, lv_color_hex(0x1e293b), 0);
    lv_obj_set_style_bg_color(s_read_slider, lv_color_hex(0x2563eb), LV_PART_INDICATOR);
    lv_obj_set_style_pad_all(s_read_slider, 0, LV_PART_KNOB);
    lv_obj_set_style_bg_color(s_read_slider, lv_color_hex(0x93c5fd), LV_PART_KNOB);

    s_read_hint = label_new(s_view_read, "点左右翻页，进度条跳页", 0x64748b);
    lv_obj_set_pos(s_read_hint, 8, 350);
    lv_obj_set_width(s_read_hint, 304);
    lv_label_set_long_mode(s_read_hint, LV_LABEL_LONG_DOT);

    s_timer = lv_timer_create(ebook_timer_cb, 200, NULL);

    PR_NOTICE("ui_ebook created");
}

void ui_ebook_on_show(void)
{
    s_visible = true;
    show_view(s_in_read); /* 保持上次视图 */
    if (!s_in_read) {
        refresh_lib(); /* 规格第 8 条：每次进书库都刷新（换卡/删书自愈） */
    }
}

void ui_ebook_on_hide(void)
{
    /* 只存进度不关书：页表保留（PSRAM ~KB 级），回页即续读；
     * 关书（释放页表）在 destroy 做 */
    (void)ebook_pos_save(NULL);
    s_saved_page = -1;
    s_visible = false;
}

void ui_ebook_destroy(void)
{
    ui_ebook_on_hide();

    if (NULL != s_timer) {
        lv_timer_del(s_timer);
        s_timer = NULL;
    }
    if (NULL != s_root) {
        lv_obj_del(s_root);
        s_root = NULL;
    }

    ebook_close(); /* 释放页表 + 状态回 IDLE（引擎线程常驻不销毁） */

    s_view_lib = NULL;
    s_view_read = NULL;
    s_lib_status = NULL;
    s_lib_list = NULL;
    s_read_title = NULL;
    s_read_text = NULL;
    s_read_page = NULL;
    s_read_slider = NULL;
    s_read_hint = NULL;
    memset(s_rows, 0, sizeof(s_rows));
    s_count = 0;
    s_opening = -1;
    s_slider_req = -1;
    s_shown_page = -1;
    s_saved_page = -1;
    s_resume_shown = false;
    s_in_read = false;

    PR_NOTICE("ui_ebook destroyed");
}
