/**
 * @file ui_files.c
 * @brief P3 FILES 页：列出当前存储根目录，支持新建/重命名/删除
 */

#include "ui_files.h"
#include "ui_font.h"
#include "ui_text.h"
#include "ui_kbd.h"
#include "fs_app.h"
#include "tal_api.h"

#include <stdio.h>
#include <string.h>

#define FILES_MAX_ITEMS 64
#define FILES_NAME_LEN  64
#define FILES_EXPORT_DIR "/sdcard/t5_term/export"

static lv_obj_t *s_page = NULL;
static lv_obj_t *s_head_lbl = NULL;
static lv_obj_t *s_path_lbl = NULL;
static lv_obj_t *s_list = NULL;
static lv_obj_t *s_status_lbl = NULL;

static lv_obj_t *s_rows[FILES_MAX_ITEMS];
static char s_names[FILES_MAX_ITEMS][FILES_NAME_LEN];
static BOOL_T s_isdir[FILES_MAX_ITEMS];
static int s_count = 0;
static int s_sel = -1;

/* 页面可见时按 1 s 巡检一次存储状态：插拔卡后自动刷新，兑现"无需重启"的提示 */
static FS_APP_STORAGE_E s_shown_store = FS_APP_STORAGE_NONE;

/* 弹窗状态 */
static lv_obj_t *s_dlg = NULL;
static lv_obj_t *s_dlg_ta = NULL;
static int s_dlg_mode = 0; /* 0=新建 1=重命名 2=删除确认 */

static void fmt_size(char *out, size_t n, uint64_t bytes);

static void status_set(const char *text, uint32_t color)
{
    if (NULL == s_status_lbl) {
        return;
    }
    lv_label_set_text(s_status_lbl, text);
    lv_obj_set_style_text_color(s_status_lbl, lv_color_hex(color), 0);
}

static void dlg_close(void)
{
    if (NULL != s_dlg) {
        lv_obj_delete(s_dlg);
        s_dlg = NULL;
        s_dlg_ta = NULL;
    }
    ui_kbd_hide();
}

static void dialog_ok_cb(lv_event_t *e)
{
    const char *root = fs_app_root();
    char name[FILES_NAME_LEN] = {0};
    int rt = 0;

    (void)e;

    if (NULL == root) {
        dlg_close();
        return;
    }

    if (2 == s_dlg_mode) {
        if (s_sel >= 0 && s_sel < s_count) {
            rt = fs_app_delete(root, s_names[s_sel]);
            if (rt != 0) {
                status_set("删除失败", 0xf87171);
                PR_ERR("delete %s failed: %d", s_names[s_sel], rt);
            } else {
                status_set("已删除", 0x4ade80);
                PR_NOTICE("deleted %s", s_names[s_sel]);
            }
            s_sel = -1;
        }
        dlg_close();
        ui_files_refresh();
        return;
    }

    const char *text = (NULL != s_dlg_ta) ? lv_textarea_get_text(s_dlg_ta) : "";

    if (strlen(text) == 0) {
        status_set("名称不能为空", 0xf87171);
        dlg_close();
        return;
    }
    snprintf(name, sizeof(name), "%s", text);

    if (0 == s_dlg_mode) {
        rt = fs_app_mkdir(root, name);
        if (rt != 0) {
            status_set("新建文件夹失败", 0xf87171);
        } else {
            status_set("文件夹已创建", 0x4ade80);
        }
    } else if (1 == s_dlg_mode) {
        if (s_sel < 0 || s_sel >= s_count) {
            status_set("请先选择一个文件", 0xfbbf24);
        } else {
            rt = fs_app_rename(root, s_names[s_sel], name);
            if (rt != 0) {
                status_set("重命名失败", 0xf87171);
            } else {
                status_set("已重命名", 0x4ade80);
            }
        }
    }

    dlg_close();
    ui_files_refresh();
}

static void dialog_cancel_cb(lv_event_t *e)
{
    (void)e;
    dlg_close();
}

/**
 * @brief 创建确认/输入弹窗（覆盖层 + 面板，键盘会被提到最前）
 */
static void dialog_create(int mode, const char *title)
{
    lv_obj_t *panel = NULL;
    lv_obj_t *lbl = NULL;

    dlg_close();

    s_dlg_mode = mode;

    s_dlg = lv_obj_create(lv_screen_active());
    lv_obj_remove_style_all(s_dlg);
    lv_obj_set_size(s_dlg, 320, 480);
    lv_obj_set_pos(s_dlg, 0, 0);
    lv_obj_set_style_bg_color(s_dlg, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_dlg, LV_OPA_60, 0);
    lv_obj_remove_flag(s_dlg, LV_OBJ_FLAG_SCROLLABLE);

    panel = lv_obj_create(s_dlg);
    lv_obj_set_size(panel, 300, 150);
    lv_obj_set_pos(panel, 10, 80);
    lv_obj_set_style_bg_color(panel, lv_color_hex(0x111827), 0);
    lv_obj_set_style_border_color(panel, lv_color_hex(0x2563eb), 0);
    lv_obj_set_style_border_width(panel, 1, 0);
    lv_obj_set_style_radius(panel, 8, 0);
    lv_obj_remove_flag(panel, LV_OBJ_FLAG_SCROLLABLE);

    lbl = lv_label_create(panel);
    lv_label_set_text(lbl, title);
    lv_obj_set_style_text_font(lbl, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xe5e7eb), 0);
    lv_obj_set_pos(lbl, 10, 8);

    if (2 == mode) {
        if (s_sel >= 0 && s_sel < s_count) {
            char buf[96];

            snprintf(buf, sizeof(buf), "%s  (%s)", s_names[s_sel],
                     (TRUE == s_isdir[s_sel]) ? "目录" : "文件");
            lbl = lv_label_create(panel);
            lv_label_set_text(lbl, buf);
            lv_obj_set_style_text_font(lbl, &lv_font_cjk_16, 0);
            lv_obj_set_style_text_color(lbl, lv_color_hex(0xf87171), 0);
            lv_obj_set_pos(lbl, 10, 46);
            lv_obj_set_width(lbl, 280);
            lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
        }
    } else {
        s_dlg_ta = lv_textarea_create(panel);
        lv_obj_set_pos(s_dlg_ta, 10, 36);
        lv_obj_set_size(s_dlg_ta, 280, 48);
        lv_obj_set_style_text_font(s_dlg_ta, &lv_font_cjk_16, 0);
        lv_obj_set_style_bg_color(s_dlg_ta, lv_color_hex(0x0b111a), 0);
        lv_obj_set_style_text_color(s_dlg_ta, lv_color_hex(0xe5e7eb), 0);
        lv_textarea_set_one_line(s_dlg_ta, true);
        lv_textarea_set_max_length(s_dlg_ta, FILES_NAME_LEN - 1);

        if (1 == mode && s_sel >= 0 && s_sel < s_count) {
            lv_textarea_set_text(s_dlg_ta, s_names[s_sel]);
        }
        ui_kbd_bind(s_dlg_ta);
    }

    lv_obj_t *ok = lv_button_create(panel);
    lv_obj_set_pos(ok, 130, 100);
    lv_obj_set_size(ok, 72, 36);
    lv_obj_set_style_bg_color(ok, lv_color_hex(0x2563eb), 0);
    lv_obj_set_style_radius(ok, 6, 0);
    lv_obj_add_event_cb(ok, dialog_ok_cb, LV_EVENT_CLICKED, NULL);
    lbl = lv_label_create(ok);
    lv_label_set_text(lbl, "确定");
    lv_obj_set_style_text_font(lbl, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xffffff), 0);
    lv_obj_center(lbl);

    lv_obj_t *cancel = lv_button_create(panel);
    lv_obj_set_pos(cancel, 210, 100);
    lv_obj_set_size(cancel, 80, 36);
    lv_obj_set_style_bg_color(cancel, lv_color_hex(0x475569), 0);
    lv_obj_set_style_radius(cancel, 6, 0);
    lv_obj_add_event_cb(cancel, dialog_cancel_cb, LV_EVENT_CLICKED, NULL);
    lbl = lv_label_create(cancel);
    lv_label_set_text(lbl, "取消");
    lv_obj_set_style_text_font(lbl, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xffffff), 0);
    lv_obj_center(lbl);
}

/* ---------- 列表 ---------- */

static void row_click_cb(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);

    s_sel = idx;

    for (int i = 0; i < s_count; i++) {
        lv_obj_set_style_bg_color(s_rows[i], lv_color_hex(i == s_sel ? 0x1d4ed8 : 0x1e293b), 0);
    }

    status_set(s_names[idx], 0x94a3b8);
}

static int list_cb(const char *name, BOOL_T is_dir, uint32_t size, void *arg)
{
    lv_obj_t *row = NULL;
    lv_obj_t *lbl = NULL;
    char text[96];
    char fit[96];
    char size_text[24] = "";

    (void)arg;

    if (s_count >= FILES_MAX_ITEMS) {
        return 1;
    }

    snprintf(s_names[s_count], FILES_NAME_LEN, "%s", name);
    s_isdir[s_count] = is_dir;

    if (is_dir) {
        snprintf(text, sizeof(text), "%s/", name);
    } else {
        snprintf(text, sizeof(text), "%s", name);
        snprintf(size_text, sizeof(size_text), "%uK", (unsigned)((size + 1023) / 1024));
    }

    row = lv_button_create(s_list);
    lv_obj_set_size(row, 288, 34);
    lv_obj_set_style_bg_color(row, lv_color_hex(0x1e293b), 0);
    lv_obj_set_style_radius(row, 4, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_shadow_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 4, 0);
    lv_obj_add_event_cb(row, row_click_cb, LV_EVENT_CLICKED, (void *)(intptr_t)s_count);

    lbl = lv_label_create(row);
    /* 先按像素宽度在字素边界截断（超长中文名补 …），DOT 再兜底 */
    ui_text_fit(fit, sizeof(fit), text, &lv_font_cjk_16, 210);
    lv_label_set_text(lbl, fit);
    lv_obj_set_style_text_font(lbl, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(is_dir ? 0x7dd3fc : 0xe5e7eb), 0);
    lv_obj_set_width(lbl, 210);
    /* DOT：超长中文名在字素边界截断并补省略号，不会切出半个汉字 */
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
    lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 0, 0);

    if (size_text[0] != '\0') {
        lbl = lv_label_create(row);
        lv_label_set_text(lbl, size_text);
        lv_obj_set_style_text_font(lbl, &lv_font_cjk_16, 0);
        lv_obj_set_style_text_color(lbl, lv_color_hex(0x94a3b8), 0);
        lv_obj_align(lbl, LV_ALIGN_RIGHT_MID, 0, 0);
    }

    s_rows[s_count] = row;
    s_count++;

    return 0;
}

/* 无卡时在列表区显示静态提示，不弹窗、不定时重试 */
static void list_hint_empty(void)
{
    lv_obj_t *lbl = NULL;

    lv_obj_set_style_pad_top(s_list, 72, 0);

    lbl = lv_label_create(s_list);
    lv_label_set_text(lbl, "未检测到 TF 卡（需 FAT32）");
    lv_obj_set_style_text_font(lbl, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xfbbf24), 0);
    lv_obj_set_width(lbl, 288);
    lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);

    lbl = lv_label_create(s_list);
    lv_label_set_text(lbl, "插入后自动检测，无需重启");
    lv_obj_set_style_text_font(lbl, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0x64748b), 0);
    lv_obj_set_width(lbl, 288);
    lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
}

void ui_files_refresh(void)
{
    const char *root = fs_app_root();
    char head[32];
    int rt = 0;

    if (NULL == s_list) {
        return;
    }

    s_count = 0;
    s_sel = -1;
    s_shown_store = fs_app_storage();
    lv_obj_clean(s_list);
    lv_obj_set_style_pad_top(s_list, 4, 0);

    snprintf(head, sizeof(head), "文件  %s", fs_app_tag());
    lv_label_set_text(s_head_lbl, head);
    lv_obj_set_style_text_color(s_head_lbl,
                                lv_color_hex(FS_APP_STORAGE_TF == fs_app_storage() ? 0x4ade80 : 0xfbbf24), 0);

    if (NULL == root || FS_APP_STORAGE_NONE == fs_app_storage()) {
        if (fs_app_ejected()) {
            lv_label_set_text(s_path_lbl, "已卸载，可安全拔卡（点「刷新」恢复检测）");
        } else {
            lv_label_set_text(s_path_lbl, "未检测到 TF 卡（需 FAT32）");
        }
        list_hint_empty();
        status_set("存储不可用", 0xf87171);
        return;
    }

    /* 容量：总量 / 可用（bk_vfs_statfs），查询失败不影响文件列表 */
    {
        uint64_t total = 0;
        uint64_t freeb = 0;
        char s1[16] = "-";
        char s2[16] = "-";
        char cap[64];

        if (0 == fs_app_space(&total, &freeb)) {
            fmt_size(s1, sizeof(s1), total);
            fmt_size(s2, sizeof(s2), freeb);
            snprintf(cap, sizeof(cap), "TF 总 %s / 可用 %s", s1, s2);
        } else {
            snprintf(cap, sizeof(cap), "TF 容量查询失败");
        }
        lv_label_set_text(s_path_lbl, cap);
    }

    rt = fs_app_list(root, list_cb, NULL);
    if (rt != 0) {
        status_set("读取目录失败", 0xf87171);
        PR_ERR("list %s failed: %d", root, rt);
        return;
    }

    char buf[48];

    snprintf(buf, sizeof(buf), "共 %d 项，点一下选择", s_count);
    status_set(buf, 0x64748b);
}

/* ---------- 按钮 ---------- */

static void new_cb(lv_event_t *e)
{
    (void)e;
    if (!fs_app_writable()) {
        status_set("无可用存储", 0xf87171);
        return;
    }
    dialog_create(0, "新建文件夹名");
}

static void ren_cb(lv_event_t *e)
{
    (void)e;
    if (s_sel < 0) {
        status_set("请先选择一项", 0xfbbf24);
        return;
    }
    dialog_create(1, "重命名为");
}

static void del_cb(lv_event_t *e)
{
    (void)e;
    if (s_sel < 0) {
        status_set("请先选择一项", 0xfbbf24);
        return;
    }
    dialog_create(2, "确认删除");
}

static void ref_cb(lv_event_t *e)
{
    (void)e;

    /* 安全弹出后点刷新即恢复自动检测（插卡后 2 s 内自动重新挂载） */
    if (fs_app_ejected()) {
        fs_app_remount();
        status_set("已恢复自动检测，插卡后自动挂载", 0xfbbf24);
    }
    ui_files_refresh();
}

/* 把字节数格式化成 G/M/K，整数运算避免拉入浮点格式化 */
static void fmt_size(char *out, size_t n, uint64_t bytes)
{
    if (bytes >= (uint64_t)1024 * 1024 * 1024) {
        uint64_t whole = bytes >> 30;
        uint64_t frac = ((bytes & (((uint64_t)1 << 30) - 1)) * 10) >> 30;

        snprintf(out, n, "%llu.%lluG", (unsigned long long)whole, (unsigned long long)frac);
    } else if (bytes >= (uint64_t)1024 * 1024) {
        uint64_t whole = bytes >> 20;
        uint64_t frac = ((bytes & (((uint64_t)1 << 20) - 1)) * 10) >> 20;

        snprintf(out, n, "%llu.%lluM", (unsigned long long)whole, (unsigned long long)frac);
    } else {
        snprintf(out, n, "%lluK", (unsigned long long)((bytes + 1023) / 1024));
    }
}

static bool selected_file_ok(void)
{
    if (s_sel < 0 || s_sel >= s_count) {
        status_set("请先选择一个文件", 0xfbbf24);
        return false;
    }
    if (TRUE == s_isdir[s_sel]) {
        status_set("目录不支持该操作", 0xfbbf24);
        return false;
    }
    if (!fs_app_writable()) {
        status_set("无可用存储", 0xf87171);
        return false;
    }

    return true;
}

static void copy_cb(lv_event_t *e)
{
    const char *root = fs_app_root();
    char out[FILES_NAME_LEN] = {0};
    int rt = 0;

    (void)e;

    if (NULL == root || !selected_file_ok()) {
        return;
    }

    rt = fs_app_copy(root, s_names[s_sel], out, sizeof(out));
    if (0 != rt) {
        status_set("复制失败（空间不足或文件被占用）", 0xf87171);
    } else {
        char buf[96];

        snprintf(buf, sizeof(buf), "已复制为 %s", out);
        status_set(buf, 0x4ade80);
    }
    ui_files_refresh();
}

static void export_cb(lv_event_t *e)
{
    const char *root = fs_app_root();
    char out[FILES_NAME_LEN] = {0};
    int rt = 0;

    (void)e;

    if (NULL == root || !selected_file_ok()) {
        return;
    }

    rt = fs_app_copy_to(root, s_names[s_sel], FILES_EXPORT_DIR, out, sizeof(out));
    if (0 != rt) {
        status_set("导出失败（空间不足或文件被占用）", 0xf87171);
    } else {
        status_set("已导出到 /t5_term/export/，插卡到 PC 可取", 0x4ade80);
        PR_NOTICE("FILES export %s -> %s", s_names[s_sel], out);
    }
    ui_files_refresh();
}

static void eject_cb(lv_event_t *e)
{
    (void)e;

    if (fs_app_storage() != FS_APP_STORAGE_TF) {
        status_set("当前没有已挂载的 TF 卡", 0xfbbf24);
        return;
    }
    if (0 != fs_app_eject()) {
        status_set("安全弹出失败", 0xf87171);
        return;
    }
    ui_files_refresh();
    status_set("已卸载，可安全拔卡；点「刷新」恢复检测", 0x4ade80);
}

/* ---------- 扩展清单（只读） ---------- */

#define FILES_EXT_MAX 16

static lv_obj_t *s_ext_dlg = NULL;
static int s_ext_n = 0;

static int ext_item_cb(const char *name, BOOL_T is_dir, uint32_t size, void *arg)
{
    lv_obj_t *list = (lv_obj_t *)arg;
    char buf[96];
    char sz[16];
    lv_obj_t *lbl = NULL;

    if (s_ext_n >= FILES_EXT_MAX) {
        return 1; /* 停止遍历 */
    }
    if (TRUE == is_dir) {
        snprintf(buf, sizeof(buf), "%s/", name);
    } else {
        fmt_size(sz, sizeof(sz), size);
        snprintf(buf, sizeof(buf), "%s  %s", name, sz);
    }

    lbl = lv_label_create(list);
    lv_label_set_text(lbl, buf);
    lv_obj_set_style_text_font(lbl, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(TRUE == is_dir ? 0x7dd3fc : 0xe5e7eb), 0);
    lv_obj_set_width(lbl, 276);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
    s_ext_n++;

    return 0;
}

static void ext_close_cb(lv_event_t *e)
{
    (void)e;

    if (NULL != s_ext_dlg) {
        lv_obj_delete(s_ext_dlg);
        s_ext_dlg = NULL;
    }
}

static void ext_cb(lv_event_t *e)
{
    lv_obj_t *panel = NULL;
    lv_obj_t *list = NULL;
    lv_obj_t *lbl = NULL;
    int rt = 0;

    (void)e;

    if (NULL != s_ext_dlg) {
        return;
    }
    s_ext_n = 0;

    /* 全屏覆盖层，关闭后回到文件页；不新增页签 */
    s_ext_dlg = lv_obj_create(lv_screen_active());
    lv_obj_remove_style_all(s_ext_dlg);
    lv_obj_set_size(s_ext_dlg, 320, 412);
    lv_obj_set_pos(s_ext_dlg, 0, 0);
    lv_obj_set_style_bg_color(s_ext_dlg, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_ext_dlg, LV_OPA_60, 0);
    lv_obj_add_flag(s_ext_dlg, LV_OBJ_FLAG_CLICKABLE);

    panel = lv_obj_create(s_ext_dlg);
    lv_obj_remove_style_all(panel);
    lv_obj_set_size(panel, 300, 268);
    lv_obj_set_pos(panel, 10, 60);
    lv_obj_set_style_bg_color(panel, lv_color_hex(0x0b1220), 0);
    lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(panel, 8, 0);
    lv_obj_set_style_border_width(panel, 1, 0);
    lv_obj_set_style_border_color(panel, lv_color_hex(0x2563eb), 0);
    lv_obj_set_style_pad_all(panel, 8, 0);

    lbl = lv_label_create(panel);
    lv_label_set_text(lbl, "TF 扩展（只读） /t5_term/");
    lv_obj_set_style_text_font(lbl, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0x93c5fd), 0);
    lv_obj_set_pos(lbl, 0, 0);

    list = lv_obj_create(panel);
    lv_obj_remove_style_all(list);
    lv_obj_set_size(list, 284, 172);
    lv_obj_set_pos(list, 0, 22);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(list, 4, 0);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_AUTO);

    rt = fs_app_ext_list(ext_item_cb, list);
    if (0 != rt) {
        lbl = lv_label_create(list);
        lv_label_set_text(lbl, "未检测到 /t5_term/ 目录（需已挂载 TF 卡）");
        lv_obj_set_style_text_font(lbl, &lv_font_cjk_16, 0);
        lv_obj_set_style_text_color(lbl, lv_color_hex(0xfbbf24), 0);
        lv_obj_set_width(lbl, 276);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
    } else if (0 == s_ext_n) {
        lbl = lv_label_create(list);
        lv_label_set_text(lbl, "目录为空");
        lv_obj_set_style_text_font(lbl, &lv_font_cjk_16, 0);
        lv_obj_set_style_text_color(lbl, lv_color_hex(0x94a3b8), 0);
    }

    lbl = lv_label_create(panel);
    lv_label_set_text(lbl, "扩展文件由外部写入，设备只读");
    lv_obj_set_style_text_font(lbl, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0x94a3b8), 0);
    lv_obj_set_pos(lbl, 0, 198);

    lv_obj_t *btn = lv_button_create(panel);
    lv_obj_set_pos(btn, 190, 218);
    lv_obj_set_size(btn, 90, 32);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x334155), 0);
    lv_obj_set_style_radius(btn, 5, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lbl = lv_label_create(btn);
    lv_label_set_text(lbl, "关闭");
    lv_obj_set_style_text_font(lbl, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xffffff), 0);
    lv_obj_center(lbl);
    lv_obj_add_event_cb(btn, ext_close_cb, LV_EVENT_CLICKED, NULL);
}

/* 只在页面可见且存储状态真的变化时刷新，避免无谓重绘和选中项丢失 */
static void hotplug_timer_cb(lv_timer_t *t)
{
    (void)t;

    if (NULL == s_page || lv_obj_has_flag(s_page, LV_OBJ_FLAG_HIDDEN)) {
        return;
    }
    if (fs_app_storage() == s_shown_store) {
        return;
    }

    ui_files_refresh();

    if (FS_APP_STORAGE_TF == s_shown_store) {
        status_set("已检测到 TF 卡，可用", 0x4ade80);
    } else if (FS_APP_STORAGE_NONE == s_shown_store) {
        status_set("TF 卡已移除", 0xfbbf24);
    }
}

void ui_files_create(lv_obj_t *parent)
{
    s_page = parent;
    lv_obj_remove_flag(s_page, LV_OBJ_FLAG_SCROLLABLE);

    s_head_lbl = lv_label_create(s_page);
    lv_label_set_text(s_head_lbl, "文件");
    lv_obj_set_style_text_font(s_head_lbl, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(s_head_lbl, lv_color_hex(0x7dd3fc), 0);
    lv_obj_set_pos(s_head_lbl, 8, 2);

    s_path_lbl = lv_label_create(s_page);
    lv_label_set_text(s_path_lbl, "-");
    lv_obj_set_style_text_font(s_path_lbl, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(s_path_lbl, lv_color_hex(0x64748b), 0);
    lv_obj_set_pos(s_path_lbl, 8, 22);
    lv_obj_set_width(s_path_lbl, 300);
    lv_label_set_long_mode(s_path_lbl, LV_LABEL_LONG_DOT);

    s_list = lv_obj_create(s_page);
    lv_obj_set_pos(s_list, 6, 44);
    lv_obj_set_size(s_list, 308, 246);
    lv_obj_set_style_bg_color(s_list, lv_color_hex(0x111827), 0);
    lv_obj_set_style_bg_opa(s_list, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(s_list, lv_color_hex(0x1e293b), 0);
    lv_obj_set_style_border_width(s_list, 1, 0);
    lv_obj_set_style_radius(s_list, 6, 0);
    lv_obj_set_style_pad_all(s_list, 4, 0);
    lv_obj_set_style_pad_row(s_list, 3, 0);
    lv_obj_set_flex_flow(s_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_add_flag(s_list, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *btn = lv_button_create(s_page);
    lv_obj_set_pos(btn, 8, 294);
    lv_obj_set_size(btn, 70, 32);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x2563eb), 0);
    lv_obj_set_style_radius(btn, 6, 0);
    lv_obj_add_event_cb(btn, new_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbl = lv_label_create(btn);
    lv_label_set_text(lbl, "新建");
    lv_obj_set_style_text_font(lbl, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xffffff), 0);
    lv_obj_center(lbl);

    btn = lv_button_create(s_page);
    lv_obj_set_pos(btn, 86, 294);
    lv_obj_set_size(btn, 70, 32);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x475569), 0);
    lv_obj_set_style_radius(btn, 6, 0);
    lv_obj_add_event_cb(btn, ren_cb, LV_EVENT_CLICKED, NULL);
    lbl = lv_label_create(btn);
    lv_label_set_text(lbl, "改名");
    lv_obj_set_style_text_font(lbl, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xffffff), 0);
    lv_obj_center(lbl);

    btn = lv_button_create(s_page);
    lv_obj_set_pos(btn, 164, 294);
    lv_obj_set_size(btn, 70, 32);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0xdc2626), 0);
    lv_obj_set_style_radius(btn, 6, 0);
    lv_obj_add_event_cb(btn, del_cb, LV_EVENT_CLICKED, NULL);
    lbl = lv_label_create(btn);
    lv_label_set_text(lbl, "删除");
    lv_obj_set_style_text_font(lbl, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xffffff), 0);
    lv_obj_center(lbl);

    btn = lv_button_create(s_page);
    lv_obj_set_pos(btn, 242, 294);
    lv_obj_set_size(btn, 70, 32);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x0f766e), 0);
    lv_obj_set_style_radius(btn, 6, 0);
    lv_obj_add_event_cb(btn, ref_cb, LV_EVENT_CLICKED, NULL);
    lbl = lv_label_create(btn);
    lv_label_set_text(lbl, "刷新");
    lv_obj_set_style_text_font(lbl, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xffffff), 0);
    lv_obj_center(lbl);

    /* 第二行：复制 / 导出 / 安全弹出 / 扩展清单 */
    btn = lv_button_create(s_page);
    lv_obj_set_pos(btn, 8, 330);
    lv_obj_set_size(btn, 70, 32);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x0891b2), 0);
    lv_obj_set_style_radius(btn, 6, 0);
    lv_obj_add_event_cb(btn, copy_cb, LV_EVENT_CLICKED, NULL);
    lbl = lv_label_create(btn);
    lv_label_set_text(lbl, "复制");
    lv_obj_set_style_text_font(lbl, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xffffff), 0);
    lv_obj_center(lbl);

    btn = lv_button_create(s_page);
    lv_obj_set_pos(btn, 86, 330);
    lv_obj_set_size(btn, 70, 32);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x7c3aed), 0);
    lv_obj_set_style_radius(btn, 6, 0);
    lv_obj_add_event_cb(btn, export_cb, LV_EVENT_CLICKED, NULL);
    lbl = lv_label_create(btn);
    lv_label_set_text(lbl, "导出");
    lv_obj_set_style_text_font(lbl, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xffffff), 0);
    lv_obj_center(lbl);

    btn = lv_button_create(s_page);
    lv_obj_set_pos(btn, 164, 330);
    lv_obj_set_size(btn, 70, 32);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0xb45309), 0);
    lv_obj_set_style_radius(btn, 6, 0);
    lv_obj_add_event_cb(btn, eject_cb, LV_EVENT_CLICKED, NULL);
    lbl = lv_label_create(btn);
    lv_label_set_text(lbl, "弹出");
    lv_obj_set_style_text_font(lbl, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xffffff), 0);
    lv_obj_center(lbl);

    btn = lv_button_create(s_page);
    lv_obj_set_pos(btn, 242, 330);
    lv_obj_set_size(btn, 70, 32);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x334155), 0);
    lv_obj_set_style_radius(btn, 6, 0);
    lv_obj_add_event_cb(btn, ext_cb, LV_EVENT_CLICKED, NULL);
    lbl = lv_label_create(btn);
    lv_label_set_text(lbl, "扩展");
    lv_obj_set_style_text_font(lbl, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xffffff), 0);
    lv_obj_center(lbl);

    s_status_lbl = lv_label_create(s_page);
    lv_label_set_text(s_status_lbl, "就绪");
    lv_obj_set_style_text_font(s_status_lbl, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(s_status_lbl, lv_color_hex(0x64748b), 0);
    lv_obj_set_pos(s_status_lbl, 8, 374);

    lv_timer_create(hotplug_timer_cb, 1000, NULL);
}

void ui_files_on_show(void)
{
    ui_files_refresh();
}
