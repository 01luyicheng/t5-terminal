/**
 * @file ui_files.c
 * @brief P3 FILES 页（设计系统 v2 M3.1 迁移：ui_ds 组件库版）：列出当前存储
 *        根目录，支持新建/重命名/删除/复制/导出/安全弹出/扩展清单
 *
 * M3.1 迁移说明（设计文档 docs/design_system_v2.md §5.1 ui_files 行）：
 * - 骨架：ui_ds_page_shell(BACK_CLOSE)——本页是启动器进入的 RESIDENT 页，
 *   右上新增"关闭"（→ 启动器，对象仍常驻，"建一次反复显隐"语义不变），
 *   补上原"无退出钮"的交互洞；页头/内容区/状态行组件拥有；
 * - 列表迁 ui_ds_list（行构建/按下态/DOT 截断组件化，回调传 item 指针）；
 * - 八钮迁 ui_ds_btn_at（两行重排保持；原 0x0891b2/0x7c3aed 等散底全部清零，
 *   收编语义档：新建=PRIMARY、删除=DANGER、其余次操作=SECONDARY）；
 * - 弹窗迁 ui_ds_modal：新建/重命名=prompt 型（键盘避让几何组件内定，输入框
 *   聚焦自动 bind、on_hide 统一收）、删除确认=danger 型（红描边红确认钮）；
 *   弹窗挂载从 screen 归一到 page 容器（M1 规矩组件化，几何同屏无差异）；
 * - 扩展清单弹窗迁 ui_ds_modal content 型（内容用户区挂 ui_ds_list 只读展示）；
 * - 无卡空态两行文案迁 ui_ds_empty2（铺 body 盖列表）。
 *
 * 保留的既有修复（波 2b/2c 成果，一条不丢）：
 * - 删除/重命名按名快照（s_dlg_name，G2 教训）：弹窗期间热插拔巡检可能
 *   重建列表（s_sel 清零），按名操作不会错行——原实现靠"refresh 即取消
 *   选中"防御，迁移后升级为显式按名快照（组件回调纪律）；
 * - "名称不能为空"校验、目录行点击说明（仅支持根目录）；
 * - 1 s 热插拔巡检：只在页面可见且存储状态真变化时刷新（防无谓重绘与
 *   选中项丢失），插拔卡自动恢复列表；
 * - 安全弹出/恢复自动检测语义（弹出暂停巡检，点刷新恢复）；
 * - 扩展清单只读（外部写入，设备只读）。
 *
 * 组件库化后的行为差异（设计文档模板收敛项，非回归）：
 * - 页头标题固定"文件"+右上"关闭"（原"文件 TF"动态标签删除，存储 tag 信息
 *   由路径行"TF 总/可用"与状态行覆盖）；
 * - 状态行从 y382 移到 shell 恒 y380（§6.2-B4）；
 * - 列表行主文本统一组件样式（目录/文件字色差异为组件收敛项，目录仍带"/"）；
 * - 删除确认弹窗升级 danger 红描边（§4.1 列表型规范）；
 * - 复制/导出/弹出按钮底色收编 SECONDARY（原青蓝/紫/暖橙散值）。
 */

#include "ui_files.h"
#include "ui_ds.h" /* M3.1：设计系统组件库（含 ui_theme 令牌） */
#include "fs_app.h"
#include "tal_api.h"

#include <stdio.h>
#include <string.h>

#define FILES_MAX_ITEMS 64
#define FILES_NAME_LEN  64
#define FILES_EXPORT_DIR "/sdcard/t5_term/export"

/* 扩展清单（只读） */
#define FILES_EXT_MAX 16

/* ---------- 页对象（骨架由 ui_ds 拥有） ---------- */

static lv_obj_t *s_page = NULL;      /* 注册表 page 容器（热插拔判活用） */
static ui_ds_page_t *s_pg = NULL;    /* 页骨架（shell） */
static ui_ds_list_t *s_list = NULL;  /* 列表组件 */
static lv_obj_t *s_path_lbl = NULL;  /* 目录/容量行（body 顶部） */
static lv_obj_t *s_empty_ph = NULL;  /* 无卡两行空态（ui_ds_empty2 盖 body） */

static char s_names[FILES_MAX_ITEMS][FILES_NAME_LEN];
static char s_disp[FILES_MAX_ITEMS][FILES_NAME_LEN + 2]; /* 行主文本（目录尾加'/'） */
static char s_size_txt[FILES_MAX_ITEMS][24];             /* 行大小副文本 */
static BOOL_T s_isdir[FILES_MAX_ITEMS];
static ui_ds_list_item_t s_rows_ui[FILES_MAX_ITEMS];
static int s_count = 0;
static int s_sel = -1;

/* 页面可见时按 1 s 巡检一次存储状态：插拔卡后自动刷新，兑现"无需重启"的提示 */
static FS_APP_STORAGE_E s_shown_store = FS_APP_STORAGE_NONE;

/* 弹窗状态（ui_ds_modal 拥有几何/遮罩/按钮；本页持有句柄与快照） */
static int s_dlg_mode = 0;                /* 0=新建 1=重命名 2=删除确认 */
static char s_dlg_name[FILES_NAME_LEN];   /* 重命名/删除对象按名快照（G2） */
static char s_dlg_msg[96];                /* 删除确认弹窗次行（弹窗期间引用） */

/* 扩展清单弹窗 */
static ui_ds_list_t *s_ext_list = NULL;   /* content 型弹窗内的只读列表 */
static char s_ext_disp[FILES_EXT_MAX][FILES_NAME_LEN + 24];
static ui_ds_list_item_t s_ext_rows[FILES_EXT_MAX];
static int s_ext_n = 0;

/* ---------- 小工具 ---------- */

/** 空态覆盖层摘除（ui_ds_empty2 铺 body 盖列表，有数据时必须摘） */
static void empty_ph_hide(void)
{
    if (NULL != s_empty_ph) {
        lv_obj_delete(s_empty_ph);
        s_empty_ph = NULL;
    }
}

/** 把字节数格式化成 G/M/K，整数运算避免拉入浮点格式化 */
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

/* ---------- 弹窗（ui_ds_modal：新建/重命名 prompt 型 + 删除 danger 型） ---------- */

/** prompt 型确定（组件在关弹窗前把输入文本传入，见 ui_ds.h on_ok_text 注） */
static void dialog_ok_text(const char *text, void *ud)
{
    const char *root = fs_app_root();
    char name[FILES_NAME_LEN] = {0};
    int rt = 0;

    (void)ud;

    if (NULL == root) {
        return;
    }

    snprintf(name, sizeof(name), "%s", (NULL != text) ? text : "");
    if ('\0' == name[0]) {
        ui_ds_page_status(s_pg, "名称不能为空", UI_DS_ST_ERR);
        return;
    }

    if (0 == s_dlg_mode) {
        rt = fs_app_mkdir(root, name);
        if (rt != 0) {
            ui_ds_page_status(s_pg, "新建文件夹失败", UI_DS_ST_ERR);
        } else {
            ui_ds_page_status(s_pg, "文件夹已创建", UI_DS_ST_OK);
        }
    } else if (1 == s_dlg_mode) {
        /* s_dlg_name 是打开弹窗那一刻的快照：弹窗期间热插拔巡检可能重建列表
         * （s_sel 已清零），按名重命名不会错行（G2 教训，见文件头） */
        rt = fs_app_rename(root, s_dlg_name, name);
        if (rt != 0) {
            ui_ds_page_status(s_pg, "重命名失败", UI_DS_ST_ERR);
        } else {
            ui_ds_page_status(s_pg, "已重命名", UI_DS_ST_OK);
        }
    }

    ui_files_refresh();
}

/** 删除确认确定（danger 弹窗，按名快照删） */
static void dialog_del_ok(void *ud)
{
    const char *root = fs_app_root();
    int rt = 0;

    (void)ud;

    if (NULL != root && '\0' != s_dlg_name[0]) {
        rt = fs_app_delete(root, s_dlg_name);
        if (rt != 0) {
            ui_ds_page_status(s_pg, "删除失败", UI_DS_ST_ERR);
            PR_ERR("delete %s failed: %d", s_dlg_name, rt);
        } else {
            ui_ds_page_status(s_pg, "已删除", UI_DS_ST_OK);
            PR_NOTICE("deleted %s", s_dlg_name);
        }
        s_sel = -1;
    }
    s_dlg_name[0] = '\0';
    ui_files_refresh();
}

/** 打开弹窗（mode：0=新建 1=重命名 2=删除确认；对象名由调用方先快照） */
static void dialog_create(int mode, const char *title)
{
    static const ui_ds_modal_cfg_t k_del = {
        .title = NULL, /* 运行时填（见下） */
        .msg = s_dlg_msg, /* 点删时先写快照，弹窗读的是同一缓冲 */
        .ok_text = "确定",
        .danger = true, /* 删除一律 danger 型（§4.1 列表型规范） */
        .on_ok = dialog_del_ok,
        .on_cancel = NULL,
        .ud = NULL,
    };

    s_dlg_mode = mode;

    if (2 == mode) {
        ui_ds_modal_cfg_t dlg = k_del;

        dlg.title = title;
        ui_ds_modal_open(s_pg, &dlg); /* 防重入组件内建（先关旧弹窗） */
        return;
    }

    {
        ui_ds_modal_cfg_t dlg = {0};

        dlg.title = title;
        dlg.prompt_max = FILES_NAME_LEN - 1;
        dlg.on_ok_text = dialog_ok_text;
        if (1 == mode) {
            dlg.prompt_prefill = s_dlg_name; /* 重命名预填快照名（组件键盘避让布局） */
        }
        ui_ds_modal_open(s_pg, &dlg);
    }
}

/* ---------- 列表（组件回调：item 指针本体，禁 index） ---------- */

/** 从 item 的 ud（=s_names[i] 指针）反查行索引（仅同步回调内使用） */
static int idx_of_ud(const void *ud)
{
    for (int i = 0; i < s_count; i++) {
        if ((const void *)s_rows_ui[i].ud == ud) {
            return i;
        }
    }
    return -1;
}

static void row_click_cb(const ui_ds_list_item_t *it)
{
    int idx = idx_of_ud(it->ud);

    if (idx < 0 || idx >= s_count) {
        return;
    }
    s_sel = idx;
    ui_ds_list_set_active(s_list, it);

    /* 目录行点击说明（波 2b 保留）：子目录导航需 cwd 状态+按钮重排+复制/导出
     * 路径审计，本波只加说明；fs_app_list 本身已支持子目录，后续波次要接的
     * 话从 s_cwd 开始 */
    if (TRUE == s_isdir[idx]) {
        ui_ds_page_status(s_pg, "目录仅支持根目录，不能进入查看", UI_DS_ST_INFO);
        return;
    }
    ui_ds_page_status(s_pg, s_names[idx], UI_DS_ST_INFO);
}

static int list_cb(const char *name, BOOL_T is_dir, uint32_t size, void *arg)
{
    (void)arg;

    if (s_count >= FILES_MAX_ITEMS) {
        return 1;
    }

    snprintf(s_names[s_count], FILES_NAME_LEN, "%s", name);
    s_isdir[s_count] = is_dir;
    if (is_dir) {
        snprintf(s_disp[s_count], sizeof(s_disp[s_count]), "%s/", name);
        s_size_txt[s_count][0] = '\0';
    } else {
        snprintf(s_disp[s_count], sizeof(s_disp[s_count]), "%s", name);
        snprintf(s_size_txt[s_count], sizeof(s_size_txt[s_count]), "%uK",
                 (unsigned)((size + 1023) / 1024));
    }
    s_rows_ui[s_count].text = s_disp[s_count];
    s_rows_ui[s_count].right = (s_size_txt[s_count][0] != '\0') ? s_size_txt[s_count] : NULL;
    s_rows_ui[s_count].danger_del = false;
    s_rows_ui[s_count].ud = s_names[s_count];
    s_count++;

    return 0;
}

void ui_files_refresh(void)
{
    const char *root = fs_app_root();
    int rt = 0;

    if (NULL == s_list) {
        return;
    }

    empty_ph_hide();
    s_count = 0;
    s_sel = -1; /* 重建即取消选中（原防御保留：弹窗期间巡检刷新不误删，
                 * 删除/重命名另有按名快照双保险） */
    s_shown_store = fs_app_storage();

    if (NULL == root || FS_APP_STORAGE_NONE == fs_app_storage()) {
        if (fs_app_ejected()) {
            ui_ds_status_line_set(s_path_lbl, "已卸载，可安全拔卡（点「刷新」恢复检测）",
                                  UI_DS_ST_DIM);
        } else {
            ui_ds_status_line_set(s_path_lbl, "未检测到 TF 卡（需 FAT32）", UI_DS_ST_DIM);
        }
        ui_ds_list_set_items(s_list, NULL, 0);
        /* 两行空态（原样保留）：empty2 铺 body 盖住列表内建空态 */
        s_empty_ph = ui_ds_empty2(ui_ds_page_body(s_pg), "未检测到 TF 卡（需 FAT32）",
                                  "插入后自动检测，无需重启");
        ui_ds_page_status(s_pg, "存储不可用", UI_DS_ST_ERR);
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
        ui_ds_status_line_set(s_path_lbl, cap, UI_DS_ST_DIM);
    }

    rt = fs_app_list(root, list_cb, NULL);
    if (rt != 0) {
        ui_ds_list_set_items(s_list, NULL, 0);
        ui_ds_page_status(s_pg, "读取目录失败", UI_DS_ST_ERR);
        PR_ERR("list %s failed: %d", root, rt);
        return;
    }

    ui_ds_list_set_items(s_list, s_rows_ui, s_count);

    {
        char buf[48];

        snprintf(buf, sizeof(buf), "共 %d 项，点一下选择", s_count);
        ui_ds_page_status(s_pg, buf, UI_DS_ST_DIM);
    }
}

/* ---------- 按钮（组件回调 void(*)(void*)） ---------- */

static void new_cb(void *user_data)
{
    (void)user_data;
    if (!fs_app_writable()) {
        ui_ds_page_status(s_pg, "无可用存储", UI_DS_ST_ERR);
        return;
    }
    dialog_create(0, "新建文件夹名");
}

static void ren_cb(void *user_data)
{
    (void)user_data;
    if (s_sel < 0) {
        ui_ds_page_status(s_pg, "请先选择一项", UI_DS_ST_WARN);
        return;
    }
    snprintf(s_dlg_name, sizeof(s_dlg_name), "%s", s_names[s_sel]); /* 按名快照（G2） */
    dialog_create(1, "重命名为");
}

static void del_cb(void *user_data)
{
    (void)user_data;
    if (s_sel < 0) {
        ui_ds_page_status(s_pg, "请先选择一项", UI_DS_ST_WARN);
        return;
    }
    snprintf(s_dlg_name, sizeof(s_dlg_name), "%s", s_names[s_sel]); /* 按名快照（G2） */
    snprintf(s_dlg_msg, sizeof(s_dlg_msg), "%s  (%s)", s_dlg_name,
             (TRUE == s_isdir[s_sel]) ? "目录" : "文件");
    dialog_create(2, "确认删除");
}

static void ref_cb(void *user_data)
{
    (void)user_data;

    /* 安全弹出后点刷新即恢复自动检测（插卡后 2 s 内自动重新挂载） */
    if (fs_app_ejected()) {
        fs_app_remount();
        ui_ds_page_status(s_pg, "已恢复自动检测，插卡后自动挂载", UI_DS_ST_WARN);
    }
    ui_files_refresh();
}

static bool selected_file_ok(void)
{
    if (s_sel < 0 || s_sel >= s_count) {
        ui_ds_page_status(s_pg, "请先选择一个文件", UI_DS_ST_WARN);
        return false;
    }
    if (TRUE == s_isdir[s_sel]) {
        ui_ds_page_status(s_pg, "目录不支持该操作", UI_DS_ST_WARN);
        return false;
    }
    if (!fs_app_writable()) {
        ui_ds_page_status(s_pg, "无可用存储", UI_DS_ST_ERR);
        return false;
    }

    return true;
}

static void copy_cb(void *user_data)
{
    const char *root = fs_app_root();
    char out[FILES_NAME_LEN] = {0};
    int rt = 0;

    (void)user_data;

    if (NULL == root || !selected_file_ok()) {
        return;
    }

    rt = fs_app_copy(root, s_names[s_sel], out, sizeof(out));
    if (0 != rt) {
        ui_ds_page_status(s_pg, "复制失败（空间不足或文件被占用）", UI_DS_ST_ERR);
    } else {
        char buf[96];

        snprintf(buf, sizeof(buf), "已复制为 %s", out);
        ui_ds_page_status(s_pg, buf, UI_DS_ST_OK);
    }
    ui_files_refresh();
}

static void export_cb(void *user_data)
{
    const char *root = fs_app_root();
    char out[FILES_NAME_LEN] = {0};
    int rt = 0;

    (void)user_data;

    if (NULL == root || !selected_file_ok()) {
        return;
    }

    rt = fs_app_copy_to(root, s_names[s_sel], FILES_EXPORT_DIR, out, sizeof(out));
    if (0 != rt) {
        ui_ds_page_status(s_pg, "导出失败（空间不足或文件被占用）", UI_DS_ST_ERR);
    } else {
        ui_ds_page_status(s_pg, "已导出到 /t5_term/export/，插卡到 PC 可取", UI_DS_ST_OK);
        PR_NOTICE("FILES export %s -> %s", s_names[s_sel], out);
    }
    ui_files_refresh();
}

static void eject_cb(void *user_data)
{
    (void)user_data;

    if (fs_app_storage() != FS_APP_STORAGE_TF) {
        ui_ds_page_status(s_pg, "当前没有已挂载的 TF 卡", UI_DS_ST_WARN);
        return;
    }
    if (0 != fs_app_eject()) {
        ui_ds_page_status(s_pg, "安全弹出失败", UI_DS_ST_ERR);
        return;
    }
    ui_files_refresh();
    ui_ds_page_status(s_pg, "已卸载，可安全拔卡；点「刷新」恢复检测", UI_DS_ST_OK);
}

/* ---------- 扩展清单（只读，ui_ds_modal content 型 + ui_ds_list） ---------- */

static int ext_item_cb(const char *name, BOOL_T is_dir, uint32_t size, void *arg)
{
    (void)arg;

    if (s_ext_n >= FILES_EXT_MAX) {
        return 1; /* 停止遍历 */
    }
    if (TRUE == is_dir) {
        snprintf(s_ext_disp[s_ext_n], sizeof(s_ext_disp[s_ext_n]), "%s/", name);
    } else {
        char sz[16];

        fmt_size(sz, sizeof(sz), size);
        snprintf(s_ext_disp[s_ext_n], sizeof(s_ext_disp[s_ext_n]), "%s  %s", name,
                 sz); /* 大小并入主文本（原"名  大小"形态） */
    }
    s_ext_rows[s_ext_n].text = s_ext_disp[s_ext_n];
    s_ext_rows[s_ext_n].right = NULL;
    s_ext_rows[s_ext_n].danger_del = false;
    s_ext_rows[s_ext_n].ud = NULL;
    s_ext_n++;

    return 0;
}

/** 弹窗关闭沿（遮罩/关闭钮/返回键都会走）：列表结构已随弹窗销毁，摘引用 */
static void ext_closed_cb(void *ud)
{
    (void)ud;
    s_ext_list = NULL;
}

static void ext_cb(void *user_data)
{
    (void)user_data;

    ui_ds_modal_cfg_t dlg = {0};
    ui_ds_modal_t *m = NULL;
    lv_obj_t *content = NULL;
    int rt = 0;

    s_ext_n = 0;

    /* content 型弹窗（M3.1 组件增量）：标题 + 内容用户区 + 底部"关闭"。
     * content_h=200 → 面板 300x292 居中 y110（底 402 不越页），点遮罩/关闭
     * 钮/返回键都走 on_cancel 通道（摘列表引用） */
    dlg.title = "TF 扩展（只读） /t5_term/";
    dlg.content_h = 200;
    dlg.on_cancel = ext_closed_cb;
    m = ui_ds_modal_open(s_pg, &dlg); /* 防重入组件内建（先关旧弹窗） */

    content = ui_ds_modal_content(m);
    if (NULL == content) {
        return; /* 理论不达（刚打开成功）：防御 */
    }

    /* 只读列表：行构建/按下态/空态/DOT 截断组件化（无 on_click/on_del） */
    {
        ui_ds_list_cfg_t lcfg = {0};

        lcfg.empty_text = "目录为空";
        s_ext_list = ui_ds_list(s_pg, content, 0, 0, 280, 172, &lcfg);
    }

    rt = fs_app_ext_list(ext_item_cb, NULL);
    if (0 != rt) {
        ui_ds_list_set_empty_text(s_ext_list, "未检测到 /t5_term/ 目录（需已挂载 TF 卡）");
        ui_ds_list_set_items(s_ext_list, NULL, 0);
    } else {
        ui_ds_list_set_items(s_ext_list, s_ext_rows, s_ext_n);
    }

    /* 底部说明行（原样保留） */
    (void)ui_ds_hint(content, 0, 178, 280, "扩展文件由外部写入，设备只读");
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
        ui_ds_page_status(s_pg, "已检测到 TF 卡，可用", UI_DS_ST_OK);
    } else if (FS_APP_STORAGE_NONE == s_shown_store) {
        ui_ds_page_status(s_pg, "TF 卡已移除", UI_DS_ST_WARN);
    }
}

void ui_files_create(lv_obj_t *parent)
{
    ui_ds_page_cfg_t page_cfg = {0};
    ui_ds_list_cfg_t list_cfg = {0};
    lv_obj_t *body = NULL;

    if (NULL != s_pg) {
        return;
    }

    s_page = parent;
    lv_obj_remove_flag(s_page, LV_OBJ_FLAG_SCROLLABLE);

    /* 页骨架：RESIDENT 页用 BACK_CLOSE（右上"关闭"→ 启动器，对象仍常驻，
     * 补原"无退出钮"交互洞；不能用 ui_app_close——对 RESIDENT 是 no-op） */
    page_cfg.title = "文件";
    page_cfg.back = UI_DS_BACK_CLOSE;
    page_cfg.status0 = "就绪";
    s_pg = ui_ds_page_shell(parent, &page_cfg);
    body = ui_ds_page_body(s_pg);

    /* 目录行说明（保留）：容量/卸载提示，body 顶部 */
    s_path_lbl = ui_ds_status_line(body, 8, 0, 304, "-", UI_DS_ST_DIM);

    /* 列表：行构建/按下态/DOT 截断组件化。
     * 几何：body(320x332) 内 (8,18,304,220)；按钮两行 y244/288 各留 4px */
    list_cfg.empty_text = "未检测到 TF 卡（需 FAT32）";
    list_cfg.on_click = row_click_cb;
    s_list = ui_ds_list(s_pg, body, 8, 18, 304, 220, &list_cfg);

    /* 八钮两行（波 2c 触控整改后 40 高保持；底色收编语义档：新建=唯一主操作
     * PRIMARY、删除=DANGER、其余次操作=SECONDARY） */
    (void)ui_ds_btn_at(body, 8, 244, 70, "新建", UI_DS_BTN_PRIMARY, new_cb);
    (void)ui_ds_btn_at(body, 86, 244, 70, "重命名", UI_DS_BTN_SECONDARY, ren_cb);
    (void)ui_ds_btn_at(body, 164, 244, 70, "删除", UI_DS_BTN_DANGER, del_cb);
    (void)ui_ds_btn_at(body, 242, 244, 70, "刷新", UI_DS_BTN_SECONDARY, ref_cb);

    (void)ui_ds_btn_at(body, 8, 288, 70, "复制", UI_DS_BTN_SECONDARY, copy_cb);
    (void)ui_ds_btn_at(body, 86, 288, 70, "导出", UI_DS_BTN_SECONDARY, export_cb);
    (void)ui_ds_btn_at(body, 164, 288, 70, "弹出", UI_DS_BTN_SECONDARY, eject_cb);
    (void)ui_ds_btn_at(body, 242, 288, 70, "扩展", UI_DS_BTN_SECONDARY, ext_cb);

    lv_timer_create(hotplug_timer_cb, 1000, NULL);

    PR_NOTICE("ui_files created (ui_ds)");
}

void ui_files_on_show(void)
{
    /* shell 生命周期：状态行复位"就绪"（随后 refresh 按实际状态覆盖） */
    ui_ds_page_on_show(s_pg);
    ui_files_refresh();
}
