/**
 * @file ui_ebook.c
 * @brief 电子书页实现（设计系统 v2 M3.1 迁移：书库 ui_ds 组件库版）
 *
 * M3.1 迁移说明（设计文档 docs/design_system_v2.md §5.1 ui_ebook 行）：
 * - 骨架：ui_ds_page_shell(BACK_LAUNCHER)——页头/返回键/内容区/状态行组件
 *   拥有；书库/阅读两视图容器挂 body，显隐切换逻辑原样；
 * - 书库列表迁 ui_ds_list（行构建/空态/按下态/DOT 截断组件化，回调传 item
 *   指针）；"刷新"迁 ui_ds_btn_at（原 70x28 触控不达标 → 40 高达标）；
 * - 阅读视图保留自绘（翻页热区/正文断行/滑动进度——列表型范围外，设计文档
 *   明示保留），但全部字面量色值并入 ui_theme 令牌（本页迁移重点：
 *   0x7dd3fc/0x64748b/0x111827/0x1e293b/0x2563eb/0x93c5fd/0x475569/0x4b5f7d
 *   等全部清零）；
 * - 返回键语义升级：原阅读视图"书库"钮 (8,1) 52x24 触控不达标，迁移后删除，
 *   由页头统一返回键 (252,0) 60x40 承接——back_gate 在阅读态拦截默认导航
 *   改为"回书库"（存进度不关书），书库态放行回启动器；
 * - 标题动态：阅读态页头 = 书名（ui_ds_page_set_title，原阅读视图内书名
 *   label 删除），书库态 = "电子书"（r7a 由"书库"改名）；
 * - 打开进度占位：ebook 引擎异步扫大书（秒级），受理后在书库视图挂
 *   ui_ds_loading（"…"呼吸），timer 收尾沿摘除；
 * - 书库状态反馈（打开失败/编码不支持/共 N 本）迁 shell 状态行。
 *
 * 保留的既有修复（一条不丢）：
 * - 每次进书库都重建列表（换卡/删书自愈，规格第 8 条）；
 * - 快路径：正开着的书再点直接续读（跳过整本重扫）；
 * - slider 拖动只记目标页，timer 消费（避免拖动期连续 seek 读卡）；
 * - 断点节流保存（10s 节流，tal_kv 擦写成本）；
 * - on_hide 只存进度不关书（页表保留，回页续读）；
 * - 正文宽 280 > 17 汉字 272px 防 LVGL 二次折行（文件头布局推导保留）；
 * - 热区显式清 SCROLLABLE（防吃滑动手势）；
 * - destroy 关书释放页表、全部 static 置 NULL、timer 先摘后删页。
 */

#include "ui_ebook.h"
#include "ebook.h"
#include "ui_font.h"
#include "ui_theme.h" /* 设计令牌（阅读视图自绘区直接引用） */
#include "ui_app.h"
#include "ui_ds.h" /* M3.1：设计系统组件库 */
#include "fs_app.h"

#include "tal_api.h"
#include "fs_posix_shim.h"

#include <stdio.h>
#include <string.h>

#define BOOK_LIST_MAX 64
#define BOOK_NAME_LEN 64

/* 前向声明 */
static void back_to_lib(void);
static void open_book_name(const char *name);

/* ---------- 页对象（骨架由 ui_ds 拥有，destroy 删页根即可） ---------- */

static ui_ds_page_t *s_pg = NULL;    /* 页骨架（shell） */
static ui_ds_list_t *s_lib = NULL;   /* 书库列表组件 */
static lv_obj_t *s_view_lib = NULL;  /* 书库视图容器（挂 body） */
static lv_obj_t *s_view_read = NULL; /* 阅读视图容器（挂 body，自绘保留） */
static lv_obj_t *s_lib_loading = NULL; /* 打开过程加载态（ui_ds_loading 挂点） */
static lv_obj_t *s_read_text = NULL; /* 正文 label */
static lv_obj_t *s_read_page = NULL; /* 页码 */
static lv_obj_t *s_read_slider = NULL;
static lv_obj_t *s_read_hint = NULL; /* 状态/提示行（阅读视图内） */

static char s_names[BOOK_LIST_MAX][BOOK_NAME_LEN];
static uint32_t s_sizes[BOOK_LIST_MAX];
static ui_ds_list_item_t s_rows_ui[BOOK_LIST_MAX]; /* 列表组件显示条目 */
static char s_sz[BOOK_LIST_MAX][16];               /* 大小副文本（引用语义缓冲） */
static int s_count = 0;

static lv_timer_t *s_timer = NULL;
static bool s_visible = false;
static bool s_in_read = false;        /* 当前显示阅读视图 */
static bool s_resume_shown = false;   /* "已回到上次阅读位置"只提示一次：
                                       * s_resumed 是整次开书期间恒真的标志，
                                       * 不加门控会每页都重复提示、盖掉后续 hint */

static bool s_opening = false;        /* 正在打开书目（timer 收尾沿），原为索引 */
static int s_slider_req = -1;         /* slider 待跳转页（timer 消费，避免拖动期频繁渲染） */
static int s_shown_page = -1;         /* 已渲染到 UI 的页号 */
static int s_saved_page = -1;         /* 上次 pos_save 的页号（节流保存） */
static uint32_t s_last_save_ms = 0;

/* ---------- 阅读视图提示行（自绘区，动态色，色值全部令牌） ---------- */

static void hint_set(const char *text, uint32_t color)
{
    if (NULL == s_read_hint) {
        return;
    }
    lv_label_set_text(s_read_hint, text);
    lv_obj_set_style_text_color(s_read_hint, lv_color_hex(color), 0);
}

/* ---------- 打开加载态（ui_ds_loading 挂点） ---------- */

static void lib_loading_hide(void)
{
    if (NULL != s_lib_loading) {
        lv_obj_delete(s_lib_loading);
        s_lib_loading = NULL;
    }
}

static void lib_loading_show(const char *name)
{
    char buf[80];

    lib_loading_hide();
    snprintf(buf, sizeof(buf), "正在打开 %s", name);
    s_lib_loading = ui_ds_loading(s_view_lib, buf); /* 铺满书库视图，"…"呼吸，
                                                     * 打开期间顺带挡住列表误点 */
}

/* ---------- 书库 ---------- */

static void refresh_lib(void)
{
    TUYA_DIR dir = NULL;
    int rt = 0;

    if (NULL == s_lib) {
        return;
    }

    lib_loading_hide();
    s_count = 0;
    s_opening = false;

    /* 规格第 8 条：书删了/换卡，每次列表打开都重建（这里在 on_show 与刷新按钮
     * 两个入口都会调到） */
    rt = tal_dir_open(EBOOK_BOOKS_DIR, &dir);
    if (OPRT_OK != rt || NULL == dir) {
        ui_ds_list_set_empty_text(s_lib, "暂无书籍");
        ui_ds_list_set_items(s_lib, NULL, 0);
        ui_ds_page_status(s_pg, "无 TF 卡或书库目录不存在", UI_DS_ST_WARN);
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
            snprintf(s_names[s_count], BOOK_NAME_LEN, "%s", name);
            s_sizes[s_count] = (uint32_t)fsize;
            snprintf(s_sz[s_count], sizeof(s_sz[s_count]), "%uK",
                     (unsigned)(((uint32_t)fsize + 1023) / 1024));

            s_rows_ui[s_count].text = s_names[s_count]; /* 主文本（组件 DOT 截断） */
            s_rows_ui[s_count].right = s_sz[s_count];   /* 大小副文本 */
            s_rows_ui[s_count].danger_del = false;
            s_rows_ui[s_count].ud = s_names[s_count];   /* 回调带回名字本体 */
            s_count++;
        }
    }

    tal_dir_close(dir);

    ui_ds_list_set_items(s_lib, s_rows_ui, s_count);

    if (0 == s_count) {
        ui_ds_page_status(s_pg, "TXT 放进卡片后点刷新",
                          UI_DS_ST_DIM);
    } else {
        char buf[48];

        snprintf(buf, sizeof(buf), "共 %d 本，点书名打开", s_count);
        ui_ds_page_status(s_pg, buf, UI_DS_ST_DIM);
    }
}

/* 页头主操作槽"刷新"（primary_cb 签名 void(*)(void)，r8a 自底部按钮上收）：
 * 转发到原刷新逻辑（memo/files 同款转发写法） */
static void refresh_primary_cb(void)
{
    refresh_lib();
}

static void row_click_cb(const ui_ds_list_item_t *it)
{
    if (NULL != it->ud) {
        open_book_name((const char *)it->ud);
    }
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

    /* 页头标题动态：阅读态=书名（原阅读视图内书名 label 迁到 shell 页头），
     * 书库态="电子书"（r7a：与启动器格子/注册表同名，原"书库"废止）。
     * 书名取引擎快照（未 READY 时兜底"阅读"） */
    if (read) {
        char nm[64];

        if (ebook_book_name(nm, sizeof(nm))) {
            ui_ds_page_set_title(s_pg, nm);
        } else {
            ui_ds_page_set_title(s_pg, "阅读");
        }
    } else {
        ui_ds_page_set_title(s_pg, "电子书");
    }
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
        hint_set("读取失败（文件或卡异常）", UI_COL_ERR_TEXT);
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
        hint_set("已回到上次阅读位置", UI_COL_OK);
    } else if (eof) {
        hint_set("已读完", UI_COL_TEXT_LO);
    }
}

static void goto_page(int page)
{
    if (0 == ebook_page_goto(page)) {
        hint_set("", UI_COL_TEXT_LO); /* 翻页即清理上一页的提示（resume/读完提示见上） */
        render_page_ui();
    }
}

static void open_book_name(const char *name)
{
    char path[160];

    if (NULL == name || '\0' == name[0] || !s_visible) {
        return;
    }

    if (ebook_init() != OPRT_OK) {
        ui_ds_page_status(s_pg, "引擎初始化失败", UI_DS_ST_ERR);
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
            0 == strcmp(nm, name)) {
            s_opening = false;
            lib_loading_hide();
            s_saved_page = -1;
            s_shown_page = -1;
            show_view(true);
            render_page_ui();
            return;
        }
    }

    snprintf(path, sizeof(path), "%s/%s", EBOOK_BOOKS_DIR, name);
    if (0 != ebook_open(path)) {
        ui_ds_page_status(s_pg, "打开失败", UI_DS_ST_ERR);
        return;
    }

    s_opening = true;
    lib_loading_show(name); /* ui_ds_loading 挂点：异步扫书期间"…"呼吸 + 防误点 */
    {
        char buf[96];

        snprintf(buf, sizeof(buf), "正在打开 %s…", name);
        ui_ds_page_status(s_pg, buf, UI_DS_ST_ACCENT);
    }
}

/* 返回书库：存进度，不关书（再进来点同一本直接续读页表）。
 * 阅读态返回键经 back_gate 走这里（原阅读视图"书库"钮语义，52x24 不达标
 * 小钮升级为页头 60x40 返回键） */
static void back_to_lib(void)
{
    (void)ebook_pos_save(NULL);
    s_saved_page = -1;
    s_shown_page = -1;
    s_opening = false;
    lib_loading_hide();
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

/* 返回键拦截器（shell 返回语义前的闸门）：阅读态按返回 = 回书库（不导航），
 * 书库态放行（→ 启动器，on_hide 由注册表链自然执行） */
static bool back_gate_cb(void)
{
    if (s_in_read) {
        back_to_lib();
        return false; /* 已处理：拦截默认导航 */
    }
    return true;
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

    /* 打开过程：READY/ERROR/UNSUPPORTED 都在这里收尾（加载态摘除同沿） */
    if (s_opening) {
        switch (info.st) {
        case EBOOK_ST_READY:
            s_opening = false;
            lib_loading_hide();
            s_saved_page = -1;
            s_shown_page = -1;
            s_resume_shown = false; /* 新开一本书：resume 提示重新有效 */
            show_view(true);
            render_page_ui();
            break;
        case EBOOK_ST_ERROR:
            s_opening = false;
            lib_loading_hide();
            ui_ds_page_status(s_pg, "打开失败（文件或卡异常）", UI_DS_ST_ERR);
            break;
        case EBOOK_ST_UNSUPPORTED:
            s_opening = false;
            lib_loading_hide();
            ui_ds_page_status(s_pg, "编码不支持（仅支持 UTF-8）", UI_DS_ST_WARN);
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
    ui_ds_page_cfg_t page_cfg = {0};
    ui_ds_list_cfg_t list_cfg = {0};
    lv_obj_t *body = NULL;

    if (NULL != s_pg) {
        return;
    }

    /* 页骨架：标题/右上返回/内容区/底部状态行全部组件拥有。
     * back_gate 承接"阅读态返回=回书库"（书库态返回=启动器） */
    page_cfg.title = "电子书";
    page_cfg.back = UI_DS_BACK_LAUNCHER;
    page_cfg.back_gate = back_gate_cb;
    page_cfg.primary_text = "刷新"; /* 页头主操作槽：底部"刷新"钮上收（r8a） */
    page_cfg.primary_cb = refresh_primary_cb;
    page_cfg.status0 = "";
    s_pg = ui_ds_page_shell(parent, &page_cfg);
    body = ui_ds_page_body(s_pg);

    /* --- 书库视图（组件化） --- */
    s_view_lib = lv_obj_create(body);
    lv_obj_remove_style_all(s_view_lib);
    lv_obj_set_size(s_view_lib, 320, 332);
    lv_obj_remove_flag(s_view_lib, LV_OBJ_FLAG_SCROLLABLE);

    /* 列表：行高/按下态/空态/DOT 截断组件化。
     * 几何：body(320x332) 内 (8,0,304,320)——r8a 底部"刷新"钮迁页头主操作槽，
     * 原 y290 钮位让给列表（282→320），内容区底部留 12px */
    list_cfg.empty_text = "暂无书籍";
    list_cfg.on_click = row_click_cb;
    s_lib = ui_ds_list(s_pg, s_view_lib, 8, 0, 304, 320, &list_cfg);

    /* --- 阅读视图（自绘保留，色值并入令牌） ---
     * 布局（body 320x332，16px 字体，推导同原文件头）：
     *   每行字数 = (320 - 2×24 边距) / 16px = 17 字 ← 与引擎 EBOOK_COLS_PER_ROW 一致
     *   每页行数 = 文本区 264px / 行高 24px = 11 行
     *   y 0..264   文本 label（x24；宽 280 故意比 17 汉字的 272px 宽 8px：防
     *              个别字形 advance 测量误差触发 LVGL 自动二次折行破坏 11 行
     *              版式；引擎已按 17 字/行插 '\n'）
     *   y 268..284 页码 "12/345 页" 居中
     *   y 290..310 滑动进度条（lv_slider，粗略跳页）
     *   y 312..328 提示行
     *   y 0..264   左右半区透明热区（左=上页 右=下页，单手拇指方向）
     *   页头返回键=回书库（back_gate 拦截），原"书库"52x24 小钮删除 */
    s_view_read = lv_obj_create(body);
    lv_obj_remove_style_all(s_view_read);
    lv_obj_set_size(s_view_read, 320, 332);
    lv_obj_remove_flag(s_view_read, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_view_read, LV_OBJ_FLAG_HIDDEN);

    /* 正文：手动断行不依赖自动 wrap；宽 280 > 17 汉字 272px，留测量误差余量 */
    s_read_text = lv_label_create(s_view_read);
    lv_label_set_text(s_read_text, "");
    lv_obj_set_style_text_font(s_read_text, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(s_read_text, lv_color_hex(UI_COL_TEXT_HI), 0);
    lv_obj_remove_flag(s_read_text, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(s_read_text, 24, 0);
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
        lv_obj_set_pos(hot_l, 0, 0);
        lv_obj_set_size(hot_l, 160, 264);
        lv_obj_remove_flag(hot_l, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(hot_l, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(hot_l, flip_cb, LV_EVENT_CLICKED, (void *)(intptr_t)0);

        lv_obj_remove_style_all(hot_r);
        lv_obj_set_pos(hot_r, 160, 0);
        lv_obj_set_size(hot_r, 160, 264);
        lv_obj_remove_flag(hot_r, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(hot_r, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(hot_r, flip_cb, LV_EVENT_CLICKED, (void *)(intptr_t)1);
    }

    s_read_page = lv_label_create(s_view_read);
    lv_label_set_text(s_read_page, "-");
    lv_obj_set_style_text_font(s_read_page, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(s_read_page, lv_color_hex(UI_COL_TEXT_MID), 0);
    lv_obj_remove_flag(s_read_page, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(s_read_page, 0, 268);
    lv_obj_set_width(s_read_page, 320);
    lv_obj_set_style_text_align(s_read_page, LV_TEXT_ALIGN_CENTER, 0);

    s_read_slider = lv_slider_create(s_view_read);
    lv_obj_set_pos(s_read_slider, 8, 290);
    lv_obj_set_size(s_read_slider, 304, 20);
    lv_slider_set_range(s_read_slider, 0, 0);
    lv_obj_add_event_cb(s_read_slider, slider_cb, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_set_style_bg_color(s_read_slider, lv_color_hex(UI_COL_CARD), 0);
    lv_obj_set_style_bg_color(s_read_slider, lv_color_hex(UI_COL_PRIMARY), LV_PART_INDICATOR);
    lv_obj_set_style_pad_all(s_read_slider, 0, LV_PART_KNOB);
    lv_obj_set_style_bg_color(s_read_slider, lv_color_hex(UI_COL_ACCENT), LV_PART_KNOB);

    s_read_hint = lv_label_create(s_view_read);
    lv_label_set_text(s_read_hint, "点左右翻页，进度条跳页");
    lv_obj_set_style_text_font(s_read_hint, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(s_read_hint, lv_color_hex(UI_COL_TEXT_LO), 0);
    lv_obj_remove_flag(s_read_hint, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(s_read_hint, 8, 312);
    lv_obj_set_width(s_read_hint, 304);
    lv_label_set_long_mode(s_read_hint, LV_LABEL_LONG_DOT);

    s_timer = lv_timer_create(ebook_timer_cb, 200, NULL);

    PR_NOTICE("ui_ebook created (ui_ds)");
}

void ui_ebook_on_show(void)
{
    s_visible = true;

    /* shell 生命周期：状态行复位（本页无输入框/弹窗，on_hide 由 shell 兜底） */
    ui_ds_page_on_show(s_pg);

    show_view(s_in_read); /* 保持上次视图（页头标题随视图切换） */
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

    /* shell 生命周期：清状态行（本页无输入框/弹窗，no-op 防御） */
    ui_ds_page_on_hide(s_pg);
}

void ui_ebook_destroy(void)
{
    ui_ebook_on_hide();

    if (NULL != s_timer) {
        lv_timer_del(s_timer);
        s_timer = NULL;
    }
    /* 删页根即整页回收：两视图/列表/按钮/加载态全是页根子孙件 */
    ui_ds_page_delete(s_pg);
    s_pg = NULL;
    s_lib = NULL;
    s_view_lib = NULL;
    s_view_read = NULL;
    s_lib_loading = NULL;
    s_read_text = NULL;
    s_read_page = NULL;
    s_read_slider = NULL;
    s_read_hint = NULL;
    memset(s_rows_ui, 0, sizeof(s_rows_ui));
    s_count = 0;
    s_opening = false;
    s_slider_req = -1;
    s_shown_page = -1;
    s_saved_page = -1;
    s_resume_shown = false;
    s_in_read = false;

    ebook_close(); /* 释放页表 + 状态回 IDLE（引擎线程常驻不销毁） */

    PR_NOTICE("ui_ebook destroyed (ui_ds)");
}
