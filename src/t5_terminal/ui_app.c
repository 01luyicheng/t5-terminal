/**
 * @file ui_app.c
 * @brief P2/P3 主界面：状态栏 / 标签栏 / 6 应用注册表 / 自测
 *
 * M1 重构（零行为变化）：页面切换由硬编码 if 链改为 s_apps[] 注册表驱动，
 * ui_app_switch_page() 保留旧签名旧语义（接受旧 UI_PAGE_* 值，经 legacy_page
 * 映射转发）；close 走"请求-执行"模式（任意线程请求，1s 心跳在 LVGL 线程执行）。
 */

#include "ui_app.h"
#include "ui_font.h"
#include "ui_text.h"
#include "ui_kbd.h"
#include "ui_media.h"
#include "ui_files.h"
#include "ui_term.h"
#include "ui_vnc.h"
#include "ui_settings.h"
#include "ui_power.h"
#include "soak_app.h"
#include "fs_app.h"
#include "tf_check.h"
#include "audio_app.h"
#include "camera_app.h"
#include "net_app.h"
#include "ssh_client.h"
#include "vnc_client.h"
#include "key_app.h"
#include "vt.h"

#include "tal_api.h"
#include "lv_vendor.h"

#include <stdio.h>
#include <string.h>

#define SCR_W 320
#define STATUS_H 28
#define TAB_H 40
#define CONTENT_Y (STATUS_H + TAB_H)

static lv_obj_t *s_pages[UI_PAGE_COUNT];
static lv_obj_t *s_tabs[UI_PAGE_COUNT];
static lv_obj_t *s_tab_labels[UI_PAGE_COUNT];
static int s_cur = -1;

static lv_obj_t *s_home_ta = NULL;
static lv_obj_t *s_counter_lbl = NULL;
static uint32_t s_key_count = 0;

/* close 请求-执行模式（ui_app.h 注释）：任意线程只置标志，心跳在 LVGL 线程消费 */
static volatile bool s_close_pending = false;
static volatile int s_close_target = -1;

/* RESIDENT 开机建好；ON_DEMAND 由 launch 建、close 销毁（M1 全 RESIDENT） */
static bool s_built[UI_PAGE_COUNT];

/* LVGL 线程栈水位（word） */
extern unsigned int uxTaskGetStackHighWaterMark(void *xTask);
static uint16_t s_stack_wm = 0;

/* ---------- 工具 ---------- */

static lv_obj_t *label_new(lv_obj_t *parent, const char *text, const lv_font_t *font, uint32_t color)
{
    lv_obj_t *lbl = lv_label_create(parent);

    lv_label_set_text(lbl, text);
    if (font) {
        lv_obj_set_style_text_font(lbl, font, 0);
    }
    lv_obj_set_style_text_color(lbl, lv_color_hex(color), 0);

    return lbl;
}

static lv_obj_t *page_new(lv_obj_t *parent)
{
    lv_obj_t *page = lv_obj_create(parent);

    lv_obj_remove_style_all(page);
    lv_obj_set_size(page, lv_pct(100), lv_pct(100));
    lv_obj_set_style_bg_opa(page, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(page, 0, 0);
    lv_obj_remove_flag(page, LV_OBJ_FLAG_SCROLLABLE);

    return page;
}

static lv_obj_t *textarea_create(lv_obj_t *parent, int x, int y, int w, int h, const char *placeholder)
{
    lv_obj_t *ta = lv_textarea_create(parent);

    lv_obj_set_pos(ta, x, y);
    lv_obj_set_size(ta, w, h);
    lv_obj_set_style_bg_color(ta, lv_color_hex(0x111827), 0);
    lv_obj_set_style_bg_opa(ta, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(ta, lv_color_hex(0xe5e7eb), 0);
    lv_obj_set_style_border_color(ta, lv_color_hex(0x2563eb), 0);
    lv_obj_set_style_border_width(ta, 1, 0);
    lv_obj_set_style_radius(ta, 6, 0);
    lv_obj_set_style_pad_all(ta, 8, 0);
    lv_obj_set_style_text_font(ta, &lv_font_cjk_16, 0);
    lv_textarea_set_placeholder_text(ta, placeholder);

    return ta;
}

/* ---------- 事件 ---------- */

static void __app_close_exec(void); /* close 请求-执行：实现在注册表段 */

static void __ui_1s_cb(lv_timer_t *t)
{
    uint16_t wm = (uint16_t)uxTaskGetStackHighWaterMark(NULL);

    (void)t;

    if (0 == s_stack_wm || wm < s_stack_wm) {
        s_stack_wm = wm;
    }
    net_app_tick();       /* Wi-Fi 断线自愈 */
    ui_power_tick();      /* 息屏状态机 */
    soak_app_tick();      /* 浸泡工具页切换请求（未启用时为空函数） */
    __app_close_exec();   /* close 请求-执行（无请求时立即返回） */
}

uint16_t ui_app_stack_watermark(void)
{
    return s_stack_wm;
}

static void tab_cb(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);

    ui_app_switch_page(idx);
}

static void edit_cb(lv_event_t *e)
{
    (void)e;
    ui_kbd_bind(s_home_ta);
}

static void ta_focus_cb(lv_event_t *e)
{
    lv_obj_t *ta = (lv_obj_t *)lv_event_get_target(e);

    ui_kbd_bind(ta);
}

static void scr_pressed_cb(lv_event_t *e)
{
    (void)e;

    lv_indev_t *indev = lv_indev_active();
    lv_point_t p;

    /* 任何触摸都算"人在用"，立即点亮 */
    ui_power_activity();

    if (indev == NULL) {
        return;
    }
    lv_indev_get_point(indev, &p);
    PR_DEBUG("TOUCH press %d %d", p.x, p.y);
}

/* ---------- 页面 ---------- */

static void build_home(lv_obj_t *page)
{
    lv_obj_t *title = label_new(page, "T5 随身终端", &lv_font_cjk_16, 0xe5e7eb);

    lv_obj_set_pos(title, 16, 10);

    lv_obj_t *hint = label_new(page, "点「编辑」弹出键盘，输入后自动保留", &lv_font_cjk_16, 0x64748b);

    lv_obj_set_pos(hint, 16, 44);

    s_home_ta = textarea_create(page, 16, 70, 288, 96, "点「编辑」开始输入");
    lv_obj_add_event_cb(s_home_ta, ta_focus_cb, LV_EVENT_FOCUSED, NULL);

    lv_obj_t *btn = lv_button_create(page);

    lv_obj_set_pos(btn, 16, 180);
    lv_obj_set_size(btn, 88, 36);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x2563eb), 0);
    lv_obj_set_style_radius(btn, 6, 0);
    lv_obj_add_event_cb(btn, edit_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbl = label_new(btn, "编辑", &lv_font_cjk_16, 0xffffff);

    lv_obj_center(lbl);

    s_counter_lbl = label_new(page, "按键: 0", &lv_font_cjk_16, 0x94a3b8);
    lv_obj_set_pos(s_counter_lbl, 120, 188);

    lv_obj_t *l1 = label_new(page, "可输入 字母 数字 符号 空格 回车", &lv_font_cjk_16, 0x64748b);

    lv_obj_set_pos(l1, 16, 236);
    lv_obj_t *l2 = label_new(page, "Flash 8MB / PSRAM 16MB / 320x480", &lv_font_cjk_16, 0x64748b);

    lv_obj_set_pos(l2, 16, 258);

    char store_buf[64];

    snprintf(store_buf, sizeof(store_buf), "存储: %s  根目录: %s", fs_app_tag(),
             (fs_app_root() != NULL) ? fs_app_root() : "-");
    lv_obj_t *l3 = label_new(page, store_buf, &lv_font_cjk_16,
                             (FS_APP_STORAGE_TF == fs_app_storage()) ? 0x4ade80 : 0xfbbf24);

    lv_obj_set_pos(l3, 16, 280);
    lv_obj_set_width(l3, 288);
    lv_label_set_long_mode(l3, LV_LABEL_LONG_DOT);

    lv_obj_t *l4 = label_new(page, "媒体页可录音拍照，文件页管理存储", &lv_font_cjk_16, 0x64748b);

    lv_obj_set_pos(l4, 16, 302);
}

static void build_term(lv_obj_t *page)
{
    ui_term_create(page);
}

static void build_files(lv_obj_t *page)
{
    ui_files_create(page);
}

static void build_media(lv_obj_t *page)
{
    ui_media_create(page);
}

static void build_settings(lv_obj_t *page)
{
    ui_settings_create(page);
}

static void build_vnc(lv_obj_t *page)
{
    ui_vnc_create(page);
}

/* ---------- 应用注册表（M1：6 应用全 RESIDENT，与旧 UI_PAGE_* 一一对应） ---------- */

/* name 全部经 lv_font_cjk_16 字表核对（首/页/媒/体/文/件/终/端/远/程/配/置 均在字表内），
 * 与重构前 s_tab_text 文本一致，标签显示零变化 */
static const ui_app_desc_t s_apps[UI_APP_ID_COUNT] = {
    [UI_APP_ID_HOME]     = {"首页", UI_PAGE_HOME,     APP_FLAGS_RESIDENT, 0,
                            build_home,     NULL,               NULL,              NULL},
    [UI_APP_ID_MEDIA]    = {"媒体", UI_PAGE_MEDIA,    APP_FLAGS_RESIDENT, 0,
                            build_media,    ui_media_on_show,   ui_media_on_hide,  NULL},
    [UI_APP_ID_FILES]    = {"文件", UI_PAGE_FILES,    APP_FLAGS_RESIDENT, 0,
                            build_files,    ui_files_on_show,   NULL,              NULL},
    [UI_APP_ID_TERM]     = {"终端", UI_PAGE_TERM,     APP_FLAGS_RESIDENT, 0,
                            build_term,     ui_term_on_show,    ui_term_on_hide,   NULL},
    [UI_APP_ID_VNC]      = {"远程", UI_PAGE_VNC,      APP_FLAGS_RESIDENT, 0,
                            build_vnc,      ui_vnc_on_show,     ui_vnc_on_hide,    NULL},
    [UI_APP_ID_SETTINGS] = {"配置", UI_PAGE_SETTINGS, APP_FLAGS_RESIDENT, 0,
                            build_settings, ui_settings_on_show, NULL,             NULL},
};

/* 编译期保证注册表条数与旧 tab 数一致，且逐值顺序一致（M1 首版曾把
 * UI_PAGE_TERM/FILES 抄反，运行时断言才发现；逐值断言把这类错位挡在编译期） */
typedef char __ui_app_registry_size_check[(UI_APP_ID_COUNT == UI_PAGE_COUNT) ? 1 : -1];
typedef char __ui_app_ord_home_check[(UI_PAGE_HOME == UI_APP_ID_HOME) ? 1 : -1];
typedef char __ui_app_ord_media_check[(UI_PAGE_MEDIA == UI_APP_ID_MEDIA) ? 1 : -1];
typedef char __ui_app_ord_files_check[(UI_PAGE_FILES == UI_APP_ID_FILES) ? 1 : -1];
typedef char __ui_app_ord_term_check[(UI_PAGE_TERM == UI_APP_ID_TERM) ? 1 : -1];
typedef char __ui_app_ord_vnc_check[(UI_PAGE_VNC == UI_APP_ID_VNC) ? 1 : -1];
typedef char __ui_app_ord_settings_check[(UI_PAGE_SETTINGS == UI_APP_ID_SETTINGS) ? 1 : -1];

static const ui_app_desc_t *app_desc_by_page(int page)
{
    if (page < 0 || page >= UI_PAGE_COUNT) {
        return NULL;
    }
    for (int i = 0; i < UI_APP_ID_COUNT; i++) {
        if (s_apps[i].legacy_page == page) {
            return &s_apps[i];
        }
    }
    return NULL;
}

/* 切页核心：显隐循环与 on_hide/on_show 顺序与重构前完全一致（先 hide、再显隐、后 show） */
static void __app_switch_to(int id)
{
    const ui_app_desc_t *out = (s_cur >= 0 && s_cur < UI_APP_ID_COUNT) ? &s_apps[s_cur] : NULL;

    /* 离开 MEDIA 时停相机/录音，避免后台耗电发热 */
    if (out != NULL && out->on_hide != NULL) {
        out->on_hide();
    }

    for (int i = 0; i < UI_PAGE_COUNT; i++) {
        if (i == id) {
            lv_obj_remove_flag(s_pages[i], LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_style_bg_color(s_tabs[i], lv_color_hex(0x2563eb), 0);
            lv_obj_set_style_text_color(s_tabs[i], lv_color_hex(0xffffff), 0);
            lv_obj_set_style_text_color(s_tab_labels[i], lv_color_hex(0xffffff), 0);
        } else {
            lv_obj_add_flag(s_pages[i], LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_style_bg_color(s_tabs[i], lv_color_hex(0x1e293b), 0);
            lv_obj_set_style_text_color(s_tabs[i], lv_color_hex(0x94a3b8), 0);
            lv_obj_set_style_text_color(s_tab_labels[i], lv_color_hex(0x94a3b8), 0);
        }
    }
    s_cur = id;

    if (s_apps[id].on_show != NULL) {
        s_apps[id].on_show();
    }
}

/* ON_DEMAND 进入建（M1 全 RESIDENT，开机已建，此处恒走早退） */
static void __app_ensure_built(int id)
{
    if (id < 0 || id >= UI_APP_ID_COUNT || NULL == s_apps[id].create) {
        return;
    }
    if (s_built[id]) {
        return;
    }
    s_apps[id].create(s_pages[id]);
    s_built[id] = true;
}

/* close 请求-执行：只在 LVGL 线程心跳里跑（见 ui_app.h 的 destroy 回调规矩） */
static void __app_close_exec(void)
{
    int id;

    if (!s_close_pending) {
        return;
    }
    s_close_pending = false;
    id = s_close_target;
    s_close_target = -1;

    if (id < 0 || id >= UI_APP_ID_COUNT) {
        return;
    }

    if (s_apps[id].flags & APP_FLAGS_ON_DEMAND) {
        /* M2 启用：先 on_hide 停业务，再 destroy 异步释放资源（规矩见 ui_app.h 注释） */
        if (s_built[id]) {
            if (s_apps[id].on_hide != NULL) {
                s_apps[id].on_hide();
            }
            if (s_apps[id].destroy != NULL) {
                s_apps[id].destroy();
            }
            s_built[id] = false;
        }
    } else {
        /* RESIDENT：close 不走 destroy，页面保持原状，只确认链路存活 */
        PR_DEBUG("P8 APP close exec id=%d resident no-op", id);
    }
}

/* ---------- 对外 ---------- */

void ui_app_switch_page(int idx)
{
    const ui_app_desc_t *desc = app_desc_by_page(idx);

    if (idx < 0 || idx >= UI_PAGE_COUNT) {
        return;
    }
    if (NULL == desc) {
        return;
    }

    if (s_cur == idx) {
        return;
    }

    __app_switch_to(desc->legacy_page);
}

int ui_app_launch(int id)
{
    if (id < 0 || id >= UI_APP_ID_COUNT || NULL == s_apps[id].create) {
        return -1;
    }

    __app_ensure_built(id);
    ui_app_switch_page(s_apps[id].legacy_page);

    return 0;
}

int ui_app_close(int id)
{
    if (id < 0 || id >= UI_APP_ID_COUNT || NULL == s_apps[id].create) {
        return -1;
    }

    /* 只置请求标志+记录目标 id；实际 hide/destroy 由 1s 心跳在 LVGL 线程执行 */
    s_close_target = id;
    s_close_pending = true;

    return 0;
}

int ui_app_current_app(void)
{
    return s_cur;
}

int ui_app_current_page(void)
{
    return s_cur; /* M1：可见 tab 索引 == 注册表 id（语义区别见 ui_app.h 注释） */
}

bool ui_app_page_alive(int id)
{
    if (id < 0 || id >= UI_PAGE_COUNT) {
        return false;
    }
    return s_pages[id] != NULL;
}

bool ui_app_close_pending(void)
{
    return s_close_pending;
}

lv_obj_t *ui_app_home_textarea(void)
{
    return s_home_ta;
}

void ui_app_on_key_pressed(void)
{
    s_key_count++;
    if (s_counter_lbl) {
        lv_label_set_text_fmt(s_counter_lbl, "按键: %u", s_key_count);
    }
}

void ui_app_create(void)
{
    lv_obj_t *scr = lv_screen_active();

    lv_obj_set_style_bg_color(scr, lv_color_hex(0x0b111a), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    /* 状态栏 */
    lv_obj_t *status = lv_obj_create(scr);

    lv_obj_remove_style_all(status);
    lv_obj_set_size(status, SCR_W, STATUS_H);
    lv_obj_set_pos(status, 0, 0);
    lv_obj_set_style_bg_color(status, lv_color_hex(0x111827), 0);
    lv_obj_set_style_bg_opa(status, LV_OPA_COVER, 0);
    lv_obj_remove_flag(status, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = label_new(status, "T5 TERMINAL", &lv_font_cjk_16, 0x7dd3fc);

    lv_obj_align(title, LV_ALIGN_LEFT_MID, 8, 0);

    lv_obj_t *store = label_new(status, fs_app_tag(), &lv_font_cjk_16,
                                (FS_APP_STORAGE_TF == fs_app_storage()) ? 0x4ade80 : 0xfbbf24);

    lv_obj_align(store, LV_ALIGN_LEFT_MID, 96, 0);

    char mem_buf[48];

    snprintf(mem_buf, sizeof(mem_buf), "SRAM %dk PS %dk",
             tal_system_get_free_heap_size() / 1024, tal_psram_get_free_heap_size() / 1024);
    lv_obj_t *mem = label_new(status, mem_buf, &lv_font_cjk_16, 0x64748b);

    lv_obj_align(mem, LV_ALIGN_RIGHT_MID, -8, 0);

    /* 标签栏 */
    lv_obj_t *tabbar = lv_obj_create(scr);

    lv_obj_remove_style_all(tabbar);
    lv_obj_set_size(tabbar, SCR_W, TAB_H);
    lv_obj_set_pos(tabbar, 0, STATUS_H);
    lv_obj_set_style_bg_opa(tabbar, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(tabbar, 4, 0);
    lv_obj_set_style_pad_column(tabbar, 2, 0);
    lv_obj_set_flex_flow(tabbar, LV_FLEX_FLOW_ROW);
    lv_obj_remove_flag(tabbar, LV_OBJ_FLAG_SCROLLABLE);

    for (int i = 0; i < UI_PAGE_COUNT; i++) {
        lv_obj_t *btn = lv_button_create(tabbar);

        lv_obj_set_height(btn, TAB_H - 8);
        lv_obj_set_width(btn, 0);
        lv_obj_set_flex_grow(btn, 1);
        lv_obj_set_style_radius(btn, 6, 0);
        lv_obj_set_style_pad_all(btn, 0, 0);
        lv_obj_set_style_border_width(btn, 0, 0);
        lv_obj_set_style_shadow_width(btn, 0, 0);
        lv_obj_add_event_cb(btn, tab_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        s_tabs[i] = btn;
        s_tab_labels[i] = label_new(btn, s_apps[i].name, &lv_font_cjk_16, 0x94a3b8);
        lv_obj_center(s_tab_labels[i]);
    }

    /* 内容区 */
    lv_obj_t *content = lv_obj_create(scr);

    lv_obj_remove_style_all(content);
    lv_obj_set_size(content, SCR_W, 480 - CONTENT_Y);
    lv_obj_set_pos(content, 0, CONTENT_Y);
    lv_obj_set_style_bg_opa(content, LV_OPA_TRANSP, 0);
    lv_obj_remove_flag(content, LV_OBJ_FLAG_SCROLLABLE);

    for (int i = 0; i < UI_PAGE_COUNT; i++) {
        s_pages[i] = page_new(content);
    }
    /* 按注册表建页：顺序 0..5 与重构前 build_home→media→files→term→vnc→settings 一致 */
    for (int i = 0; i < UI_APP_ID_COUNT; i++) {
        s_apps[i].create(s_pages[i]);
        s_built[i] = true;
    }

    /* 触摸打点（调试级，仅用于确认手指点按）；开冒泡保证子控件点击也能触达息屏唤醒 */
    lv_obj_add_flag(scr, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_add_event_cb(scr, scr_pressed_cb, LV_EVENT_PRESSED, NULL);

    ui_kbd_create();
    ui_power_init();

    ui_app_switch_page(UI_PAGE_HOME);

    /* 1 s 心跳：Wi-Fi 自愈 + 息屏 + 浸泡切页 */
    lv_timer_create(__ui_1s_cb, 1000, NULL);

    PR_NOTICE("P2 UI built: 320x480, %d pages, kbd hidden", UI_PAGE_COUNT);

    /* 逐字查字形 + 中文截断验证（结果打在串口，见 FINAL_FORM.md §8.2） */
    ui_text_selftest();
}

/* ---------- 板上自测 ---------- */

static int selftest_count_cb(const char *name, BOOL_T is_dir, uint32_t size, void *arg)
{
    (void)name;
    (void)is_dir;
    (void)size;
    *(int *)arg += 1;

    return 0;
}

void ui_selftest(void)
{
    int ok = 1;
    char line[128];
    size_t n = 0;

    lv_vendor_disp_lock();

    /* 1. 切换所有页面（s_tabs[i]==NULL 防御：M2 收敛标签数时此断言兜底） */
    for (int i = 0; i < UI_PAGE_COUNT; i++) {
        if (s_tabs[i] == NULL) {
            ok = 0;
            PR_ERR("P2 TAB %d FAIL tab=NULL", i);
            continue;
        }
        lv_obj_send_event(s_tabs[i], LV_EVENT_CLICKED, NULL);
        if (ui_app_current_page() != i) {
            ok = 0;
            PR_ERR("P2 TAB %d FAIL cur=%d", i, ui_app_current_page());
        } else {
            PR_NOTICE("P2 TAB %d OK", i);
        }
    }
    if (s_tabs[UI_PAGE_HOME] != NULL) {
        lv_obj_send_event(s_tabs[UI_PAGE_HOME], LV_EVENT_CLICKED, NULL);
    }

    /* 2. 键盘输入序列：a SHIFT b 1 123 ! DEL SPACE ENTER HIDE */
    lv_textarea_set_text(s_home_ta, "");
    ui_kbd_bind(s_home_ta);

    ui_kbd_action(UI_KBD_KEY_CHAR, "a");
    ui_kbd_action(UI_KBD_KEY_SHIFT, NULL);
    ui_kbd_action(UI_KBD_KEY_CHAR, "b");
    ui_kbd_action(UI_KBD_KEY_CHAR, "1");
    ui_kbd_action(UI_KBD_KEY_SYMBOLS, NULL);
    ui_kbd_action(UI_KBD_KEY_CHAR, "!");
    ui_kbd_action(UI_KBD_KEY_DEL, NULL);
    ui_kbd_action(UI_KBD_KEY_SPACE, NULL);
    ui_kbd_action(UI_KBD_KEY_ENTER, NULL);
    ui_kbd_action(UI_KBD_KEY_HIDE, NULL);

    const char *txt = lv_textarea_get_text(s_home_ta);

    for (size_t i = 0; txt[i] != '\0' && n < sizeof(line) - 8; i++) {
        if (txt[i] == '\n') {
            n += snprintf(line + n, sizeof(line) - n, "<LF>");
        } else if (txt[i] == ' ') {
            n += snprintf(line + n, sizeof(line) - n, "<SP>");
        } else {
            n += snprintf(line + n, sizeof(line) - n, "%c", txt[i]);
        }
    }
    line[n] = '\0';

    PR_NOTICE("P2 INPUT = [%s]", line);

    if (strcmp(txt, "aB1 \n") == 0) {
        PR_NOTICE("P2 INPUT CPS OK (expect aB1<SP><LF>)");
    } else {
        ok = 0;
        PR_ERR("P2 INPUT FAIL (expect aB1<SP><LF>)");
    }

    if (ui_kbd_is_visible()) {
        ok = 0;
        PR_ERR("P2 KBD HIDE FAIL");
    } else {
        PR_NOTICE("P2 KBD HIDE OK");
    }

    /* 3. 全屏刷新帧率（同步刷 10 帧取平均） */
    lv_display_t *disp = lv_display_get_default();

    lv_obj_invalidate(lv_screen_active());
    lv_refr_now(disp); /* 预热 */

    uint32_t t0 = lv_tick_get();

    for (int i = 0; i < 10; i++) {
        lv_obj_invalidate(lv_screen_active());
        lv_refr_now(disp);
    }
    uint32_t dt = lv_tick_get() - t0;
    uint32_t fps = (dt == 0) ? 0 : (10000U / dt);

    PR_NOTICE("P2 FPS fullscreen=%u fps (%u ms / 10 frames)", fps, dt);

    /* 4. 内存 */
    PR_NOTICE("P2 MEM sram_free=%d psram_free=%d",
              tal_system_get_free_heap_size(), tal_psram_get_free_heap_size());

    /* 恢复 UI 到 HOME，键盘隐藏 */
    ui_kbd_hide();

    lv_vendor_disp_unlock();

    PR_NOTICE("P2 SELFTEST %s", ok ? "PASS" : "FAIL");

    /* ================= P3 硬件探测 ================= */
    int p3ok = 1;      /* 代码链路是否正常 */
    int hw_missing = 0;/* 缺件（TF 卡 / 相机模组）不算代码失败 */
    int items = 0;
    const char *root = fs_app_root();

    PR_NOTICE("P3 STORAGE type=%s mount=%ums root=%s", fs_app_tag(), (unsigned)fs_app_mount_ms(),
              (NULL != root) ? root : "-");

    if (FS_APP_STORAGE_NONE == fs_app_storage()) {
        hw_missing++;
        PR_ERR("P3 STORAGE: no TF card, internal LittleFS unusable (see log)");
    } else {
        if (0 == fs_app_list(root, selftest_count_cb, &items)) {
            PR_NOTICE("P3 FS list=%d items", items);
        } else {
            p3ok = 0;
            PR_ERR("P3 FS list FAIL");
        }
    }

    /* 只在 TF 上做写测试，避免动内部 LittleFS 的原厂文件 */
    if (FS_APP_STORAGE_TF == fs_app_storage()) {
        uint32_t t1 = (uint32_t)tal_system_get_millisecond();
        int rt = fs_app_mkdir(root, "p3probe");

        if (0 == rt) {
            rt = fs_app_rename(root, "p3probe", "p3probe2");
            if (0 == rt) {
                rt = fs_app_delete(root, "p3probe2");
            }
        }
        PR_NOTICE("P3 FS write-test %s (%ums)", (0 == rt) ? "OK" : "FAIL", (unsigned)(tal_system_get_millisecond() - t1));
        if (0 != rt) {
            p3ok = 0;
        }
    }

    /* ================= P7 TF 体检 + 端到端（独立段，P3 原逻辑保持不动） ================= */
    /* 只读体检：列根目录 + 递归统计 + 容量汇总，结论以 TF CHECK PASS/FAIL 单独判定。
     * 放在 P3 存储段之后、录音段之前；UI 无关的文件操作不持 lv_vendor_disp_lock */
    {
        int tfok = tf_check_run();

        PR_NOTICE("TF CHECK %s", (0 == tfok) ? "PASS" : "FAIL");
        /* 端到端并入自测：T5_TF_FORMAT_ENABLE=1 的镜像由体检线程在格式化后跑全量
         * （含 1 MB 写测），这里 big_write=false 不重复做大写测 */
        PR_NOTICE("TF E2E %s", (0 == tf_e2e_run(false)) ? "PASS" : "FAIL(see above)");
    }

    /* 录音 2 秒验证麦克风链路 */
    if (audio_app_ready()) {
        uint32_t t1 = (uint32_t)tal_system_get_millisecond();

        audio_app_start_rec();
        tal_system_sleep(2000);
        audio_app_stop_rec();

        PR_NOTICE("P3 AUDIO rec=%ums bytes=%u peak=%u frame=%ums max=%ums cost=%ums", (unsigned)audio_app_ms(),
                  (unsigned)audio_app_bytes(), (unsigned)audio_app_peak(), (unsigned)audio_app_frame_ms(),
                  (unsigned)audio_app_max_ms(), (unsigned)(tal_system_get_millisecond() - t1));
        if (audio_app_bytes() < (uint32_t)(AUDIO_APP_RATE * 2)) {
            p3ok = 0;
            PR_ERR("P3 AUDIO FAIL: too few bytes");
        }
        if (audio_app_peak() < 100) {
            /* 环境安静时麦克风电平本来就低，只提示不改判定 */
            PR_NOTICE("P3 AUDIO WARN: mic level low (%u), silent room?", (unsigned)audio_app_peak());
        }

        /* 回放刚才 2 秒：验证喇叭链路，最多等 3 秒 */
        uint32_t tp = (uint32_t)tal_system_get_millisecond();
        int prt = audio_app_start_play();

        if (0 == prt) {
            while (AUDIO_APP_PLAYING == audio_app_state() &&
                   (uint32_t)(tal_system_get_millisecond() - tp) < 3000) {
                tal_system_sleep(50);
            }
            PR_NOTICE("P3 AUDIO play=%ums state=%d", (unsigned)(tal_system_get_millisecond() - tp),
                      (int)audio_app_state());
            if (AUDIO_APP_PLAYING == audio_app_state()) {
                audio_app_stop_play();
                p3ok = 0;
                PR_ERR("P3 AUDIO FAIL: playback did not finish");
            }
        } else {
            p3ok = 0;
            PR_ERR("P3 AUDIO FAIL: play start %d", prt);
        }
    } else {
        p3ok = 0;
        PR_ERR("P3 AUDIO FAIL: not ready");
    }

    /* 相机：切到 MEDIA 触发启动，等 3 秒后取一帧 */
    lv_vendor_disp_lock();
    ui_app_switch_page(UI_PAGE_MEDIA);
    lv_vendor_disp_unlock();

    tal_system_sleep(3000);

    uint32_t cam_fps = 0;
    uint32_t cam_first = 0;
    uint32_t cam_conv = 0;
    uint32_t cam_seq = 0;
    int prc = ui_media_probe(&cam_fps, &cam_first, &cam_conv, &cam_seq);

    PR_NOTICE("P3 CAMERA probe rc=%d seq=%u first=%ums fps=%u convert=%ums", prc, (unsigned)cam_seq,
              (unsigned)cam_first, (unsigned)cam_fps, (unsigned)cam_conv);
    if (prc != 0) {
        hw_missing++;
        PR_ERR("P3 CAMERA: no frame (GC2145 not responding, module missing?)");
    }

    lv_vendor_disp_lock();
    ui_app_switch_page(UI_PAGE_HOME);
    lv_vendor_disp_unlock();

    PR_NOTICE("P3 MEM sram_free=%d psram_free=%d", tal_system_get_free_heap_size(),
              tal_psram_get_free_heap_size());

    PR_NOTICE("P3 SELFTEST %s (code=%s, hw_missing=%d)", !p3ok ? "FAIL" : (hw_missing ? "PARTIAL" : "PASS"),
              p3ok ? "ok" : "fail", hw_missing);

    /* ================= P4 联网与 SSH（有配置才连，不假装成功） ================= */
    int p4ok = 1;

    /* 自测可能早于 Wi-Fi 完成，最多等 10 秒 */
    {
        uint32_t w0 = (uint32_t)tal_system_get_millisecond();

        while (NET_APP_CONNECTING == net_app_state() &&
               (uint32_t)(tal_system_get_millisecond() - w0) < 10000) {
            tal_system_sleep(500);
        }
    }

    PR_NOTICE("P4 WIFI state=%s ssid=%s ip=%s", net_app_state_text(), net_app_ssid(), net_app_ip());
    if (NET_APP_ONLINE != net_app_state()) {
        p4ok = 0;
        PR_NOTICE("P4 SELFTEST SKIP (wifi not online)");
    } else {
        SSH_CFG_T cfg;

        memset(&cfg, 0, sizeof(cfg));

        lv_vendor_disp_lock();
        ui_app_switch_page(UI_PAGE_TERM);
        int crt = ui_settings_apply_cfg(&cfg);

        lv_vendor_disp_unlock();

        if (0 != crt || '\0' == cfg.host[0]) {
            PR_NOTICE("P4 SSH skipped: no ssh_cfg in kv");
        } else {
            uint32_t t0 = (uint32_t)tal_system_get_millisecond();
            int srt = ssh_client_open(&cfg);

            if (0 != srt) {
                p4ok = 0;
                PR_ERR("P4 SSH open failed %d", srt);
            } else {
                while (SSH_ST_SHELL != ssh_client_state() && SSH_ST_ERROR != ssh_client_state() &&
                       (uint32_t)(tal_system_get_millisecond() - t0) < 20000) {
                    tal_system_sleep(200);
                }

                PR_NOTICE("P4 SSH state=%s err=%s", ssh_client_state_text(), ssh_client_last_error());
                PR_NOTICE("P4 SSH hostkey=%s fp=%s", ssh_client_hostkey_type(), ssh_client_hostkey_fp());
                PR_NOTICE("P4 SSH kex=%s auth=%d tcp=%ums hs=%ums first=%ums rx=%u",
                          ssh_client_kex_info(), ssh_client_last_auth(), (unsigned)ssh_client_tcp_ms(),
                          (unsigned)ssh_client_handshake_ms(), (unsigned)ssh_client_first_byte_ms(),
                          (unsigned)ssh_client_rx_bytes());

                if (SSH_ST_SHELL == ssh_client_state()) {
                    /* p3_selftest 线程栈很小，1 KB 缓冲放静态区，避免栈溢出 */
                    static char dump[1024];
                    const char *cmd = "stty size; echo T5MARK_OK\n";
                    uint32_t t1 = 0;
                    uint32_t echo_ms = 0;
                    int resize_ok = 0;
                    int k;

                    /* 等 ui_term 周期任务把 40x22 的窗口尺寸发给服务端 */
                    tal_system_sleep(500);
                    t1 = (uint32_t)tal_system_get_millisecond();
                    ssh_client_send((const uint8_t *)cmd, (uint32_t)strlen(cmd));

                    for (k = 0; k < 100; k++) {
                        memset(dump, 0, sizeof(dump));
                        vt_dump_text(dump, (int)sizeof(dump) - 1);
                        if (0 == echo_ms && NULL != strstr(dump, "T5MARK_OK")) {
                            echo_ms = (uint32_t)tal_system_get_millisecond() - t1;
                        }
                        if (0 != echo_ms && NULL != strstr(dump, "22 40")) {
                            resize_ok = 1;
                            break;
                        }
                        tal_system_sleep(50);
                    }
                    if (0 == echo_ms || !resize_ok) {
                        p4ok = 0;
                        PR_ERR("P4 SSH term check failed (echo=%ums resize=%d)", (unsigned)echo_ms,
                               resize_ok);
                    }

                    {
                        size_t dl = strlen(dump);
                        const char *tail = (dl > 240) ? (dump + dl - 240) : dump;

                        PR_NOTICE("P4 TERM echo=%ums resize=%d fps=%u rx=%u tail=[%s]",
                                  (unsigned)echo_ms, resize_ok, (unsigned)ui_term_fps(),
                                  (unsigned)ui_term_rx_bytes(), tail);
                    }

                    /* 断线检测：让远端 shell 退出，客户端应离开 SHELL 状态而不是卡死 */
                    {
                        int disc_ok = 0;

                        ssh_client_send((const uint8_t *)"exit\n", 5);
                        for (k = 0; k < 60; k++) {
                            if (SSH_ST_SHELL != ssh_client_state()) {
                                disc_ok = 1;
                                break;
                            }
                            tal_system_sleep(50);
                        }
                        PR_NOTICE("P4 DISC state=%s ok=%d", ssh_client_state_text(), disc_ok);
                        if (!disc_ok) {
                            p4ok = 0;
                        }
                    }
                } else {
                    p4ok = 0;
                    PR_ERR("P4 SSH FAIL: %s", ssh_client_last_error());
                }
            }
        }

        lv_vendor_disp_lock();
        ui_app_switch_page(UI_PAGE_HOME);
        lv_vendor_disp_unlock();
    }

    PR_NOTICE("P4 MEM sram_free=%d psram_free=%d", tal_system_get_free_heap_size(),
              tal_psram_get_free_heap_size());
    PR_NOTICE("P4 SELFTEST %s", p4ok ? "PASS" : "FAIL");

    /* ================= P8 注册表与 close 请求-执行（M1 重构自测） ================= */
    {
        int p8ok = 1;
        bool req_pending;

        lv_vendor_disp_lock();

        /* 8.1 注册表完整性：desc 非空、legacy_page 映射正确、RESIDENT 页面已建 */
        for (int i = 0; i < UI_APP_ID_COUNT; i++) {
            if (s_apps[i].create == NULL || s_apps[i].name == NULL) {
                p8ok = 0;
                PR_ERR("P8 REGISTRY %d FAIL desc empty", i);
                continue;
            }
            if (s_apps[i].legacy_page != i) {
                p8ok = 0;
                PR_ERR("P8 REGISTRY %d FAIL legacy=%d", i, s_apps[i].legacy_page);
            }
            if (!ui_app_page_alive(i)) {
                p8ok = 0;
                PR_ERR("P8 REGISTRY %d FAIL page not built", i);
            }
        }
        PR_NOTICE("P8 REGISTRY desc check %s (%d apps)", p8ok ? "OK" : "FAIL", UI_APP_ID_COUNT);

        /* 8.2 launch 往返内存差值：RESIDENT 只显隐，往返后应回 0（打印数值）。
         * 先空跑一遍 warm-up（首切可能有一次性分配/缓存），测的是第二遍差值；
         * 相机/录音线程异步收尾允许 ≤1 KB 抖动，超差判 FAIL（数值已打印可诊断） */
        for (int i = 0; i < UI_APP_ID_COUNT; i++) {
            uint32_t h0 = 0;
            int32_t p0 = 0;
            int32_t dh = 0;
            int32_t dp = 0;

            if (0 != ui_app_launch(i)) {
                p8ok = 0;
                PR_ERR("P8 REGISTRY launch %d FAIL", i);
                continue;
            }
            (void)ui_app_launch(UI_APP_ID_HOME);
            if (0 != ui_app_launch(i)) {
                p8ok = 0;
                PR_ERR("P8 REGISTRY launch %d FAIL (2nd)", i);
                continue;
            }
            h0 = (uint32_t)tal_system_get_free_heap_size();
            p0 = tal_psram_get_free_heap_size();
            (void)ui_app_launch(UI_APP_ID_HOME);
            dh = (int32_t)((int)tal_system_get_free_heap_size() - (int)h0);
            dp = (int32_t)(tal_psram_get_free_heap_size() - p0);
            PR_NOTICE("P8 REGISTRY app=%d legacy=%d roundtrip sram%+d psram%+d", i,
                      s_apps[i].legacy_page, dh, dp);
            if (dh > 1024 || dh < -1024 || dp > 1024 || dp < -1024) {
                p8ok = 0;
                PR_ERR("P8 REGISTRY %d FAIL leak sram%+d psram%+d", i, dh, dp);
            }
        }

        /* 8.3 close 请求-执行（RESIDENT 页）：心跳消费后页面必须还在 */
        if (0 != ui_app_close(UI_APP_ID_TERM)) {
            p8ok = 0;
            PR_ERR("P8 CLOSE FAIL request rejected");
        }
        req_pending = ui_app_close_pending();
        if (!req_pending) {
            p8ok = 0;
            PR_ERR("P8 CLOSE FAIL request not recorded");
        } else {
            PR_NOTICE("P8 CLOSE request recorded (resident, target=%d)", UI_APP_ID_TERM);
        }

        lv_vendor_disp_unlock();

        /* 等 1s 心跳在 LVGL 线程消费 close 请求 */
        tal_system_sleep(1500);

        lv_vendor_disp_lock();
        if (ui_app_close_pending()) {
            p8ok = 0;
            PR_ERR("P8 CLOSE FAIL heartbeat did not consume request");
        }
        if (!ui_app_page_alive(UI_PAGE_TERM) || !lv_obj_is_valid(s_pages[UI_PAGE_TERM])) {
            p8ok = 0;
            PR_ERR("P8 CLOSE FAIL page gone");
        } else {
            PR_NOTICE("P8 CLOSE exec ok, page alive");
        }
        /* 心跳路径不崩：close 执行后再巡检一遍 6 页 */
        for (int i = 0; i < UI_PAGE_COUNT; i++) {
            if (s_tabs[i] == NULL) {
                p8ok = 0;
                PR_ERR("P8 TAB %d FAIL tab=NULL", i);
                continue;
            }
            lv_obj_send_event(s_tabs[i], LV_EVENT_CLICKED, NULL);
            if (ui_app_current_page() != i) {
                p8ok = 0;
                PR_ERR("P8 TAB %d FAIL cur=%d", i, ui_app_current_page());
            }
        }
        if (s_tabs[UI_PAGE_HOME] != NULL) {
            lv_obj_send_event(s_tabs[UI_PAGE_HOME], LV_EVENT_CLICKED, NULL);
        }
        lv_vendor_disp_unlock();

        PR_NOTICE("P8 SELFTEST %s", p8ok ? "PASS" : "FAIL");
    }

    /* P5 不再在开机时自动连接：VNC 目标由用户在本页 CFG 里填写并存 tal_kv，
     * 需要时手动点 CONN 发起。这样正式固件不带任何硬编码凭据。 */
}
