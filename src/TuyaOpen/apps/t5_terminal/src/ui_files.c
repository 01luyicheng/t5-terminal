/**
 * @file ui_files.c
 * @brief P3 FILES 页（设计系统 v2 R7b 布局收敛版）：列出当前存储根目录，
 *        点行弹操作面板（重命名/复制/导出/删除），底部"新建文件夹/更多"，
 *        "更多"面板收敛安全弹出/扩展清单
 *
 * R7b 改版说明：
 * - 骨架：ui_ds_page_shell(BACK_LAUNCHER)——本页是启动器进入的 RESIDENT 页，
 *   右上"返回"（→ 启动器，对象仍常驻，"建一次反复显隐"语义不变）；页头
 *   主操作槽放"刷新"（primary_cb 无参签名，经 files_primary_refresh 转发
 *   原刷新逻辑）；status0="点文件名进行操作"；
 * - 内容区（body 320x332 无内边距）：列表 (12,0) 296x276；底部一行两钮
 *   y=284："新建文件夹" (12,284) 143x40 PRIMARY、"更多" (165,284) 143x40
 *   SECONDARY；原 8 个常驻操作钮全部撤出内容区；
 * - 点行 → 内容区型操作面板：title=条目名（组件按宽截断），content_h=116
 *   内首行说明行（ui_ds_status_line：文件="文件 · 大小"照行副文本、文件夹
 *   ="文件夹（暂不支持进入）"，content 型弹窗不渲染 msg 故放内容区）+ 两行
 *   ui_ds_btn_at（y28/76）——文件：重命名/复制 + 导出/删除(DANGER)；文件夹：
 *   重命名 + 删除(DANGER)；底部组件自动"关闭"，点遮罩/返回键只关面板不执行
 *   任何操作；
 * - "更多"面板（content_h=40）："安全弹出" + "扩展清单"（再开只读清单
 *   弹窗，组件防重入先关本面板）；底部"关闭"；
 * - 先关面板再执行（R7b2）：重命名/删除/复制/导出/安全弹出五个回调开头
 *   ui_ds_modal_close 本面板句柄（s_act_m/s_more_m，幂等）——复制/导出/
 *   安全弹出的结果提示不再被面板挡住；句柄在 on_cancel 沿（关闭钮/遮罩/
 *   返回键）与防重入沿同步清空，防悬垂；
 * - 容量/卸载提示从独立 status_line 改挂列表内建副头行（head_text 组件
 *   设计用途即"路径/容量"，几何让位给列表 (12,0) 起排）；
 * - 刷新不再回写状态行（原"共 N 项，点一下选择"随选中交互一并删除），
 *   操作结果文案（已创建/已重命名/已删除/已复制/已导出）不再被冲掉。
 *
 * 保留的既有修复（波 2b/2c 成果，一条不丢）：
 * - 按名快照执行（G2 教训，R7b 扩展到全部四个操作）：点行时把条目名与
 *   "是不是文件夹"快照进 s_act_name/s_act_dir，面板四钮一律按快照名执行，
 *   不再依赖选中下标；弹窗期间热插拔巡检可能重建列表，按名操作不会错行；
 * - "名称不能为空"校验（输入弹窗）；无子目录导航（面板不提供"进入"）；
 * - 1 s 热插拔巡检：只在页面可见且存储状态真变化时刷新（防无谓重绘），
 *   插拔卡自动恢复列表；
 * - 安全弹出/恢复自动检测语义（弹出暂停巡检，点页头"刷新"恢复）；
 * - 扩展清单只读（外部写入，设备只读）。
 *
 * 组件库化后的行为差异（设计文档模板收敛项，非回归）：
 * - 页头标题固定"文件"（原"文件 TF"动态标签删除，存储 tag 信息由列表
 *   副头行"TF 总/可用"与状态行覆盖）；
 * - 列表行主文本统一组件样式（目录/文件字色差异为组件收敛项，目录仍带"/"）；
 * - 删除确认弹窗 danger 红描边（§4.1 列表型规范）；
 * - 弹窗挂载从 screen 归一到 page 容器（M1 规矩组件化）。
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
static lv_obj_t *s_empty_ph = NULL;  /* 无卡两行空态（ui_ds_empty2 盖 body） */

static char s_names[FILES_MAX_ITEMS][FILES_NAME_LEN];
static char s_disp[FILES_MAX_ITEMS][FILES_NAME_LEN + 2]; /* 行主文本（目录尾加'/'） */
static char s_size_txt[FILES_MAX_ITEMS][24];             /* 行大小副文本 */
static BOOL_T s_isdir[FILES_MAX_ITEMS];
static ui_ds_list_item_t s_rows_ui[FILES_MAX_ITEMS];
static int s_count = 0;

/* 页面可见时按 1 s 巡检一次存储状态：插拔卡后自动刷新，兑现"无需重启"的提示 */
static FS_APP_STORAGE_E s_shown_store = FS_APP_STORAGE_NONE;

/* 弹窗状态（ui_ds_modal 拥有几何/遮罩/按钮；本页持有句柄与快照） */
static int s_dlg_mode = 0;                /* 0=新建 1=重命名 2=删除确认 */
static char s_dlg_name[FILES_NAME_LEN];   /* 重命名/删除对象按名快照（G2） */
static char s_dlg_msg[96];                /* 删除确认弹窗次行（弹窗期间引用） */

/* 操作面板按名快照（R7b：点行时定格，面板四钮一律按快照执行，G2 延伸）。
 * title/说明行均为引用语义（组件不拷贝字符串），必须指向静态存储 */
static char s_act_name[FILES_NAME_LEN];   /* 条目名 */
static BOOL_T s_act_dir = FALSE;          /* 是否文件夹 */
static char s_act_msg[48];                /* 面板说明行（类型+大小，照行副文本） */

/* 面板句柄（R7b2：先关面板再执行——copy/export/eject 的结果提示不再被面板
 * 挡住；on_cancel 沿（关闭钮/遮罩/返回键）清空，防重入裸 close 沿在打开方
 * 同步清空，防悬垂。ui_ds_modal_close 幂等，重复关无害） */
static ui_ds_modal_t *s_act_m = NULL;     /* 操作面板 */
static ui_ds_modal_t *s_more_m = NULL;    /* "更多"面板 */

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
        /* s_dlg_name 是打开弹窗那一刻的快照：弹窗期间热插拔巡检可能重建列表，
         * 按名重命名不会错行（G2 教训，见文件头） */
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

/* ---------- 列表（组件回调：item 指针本体，禁 index；条目按名查找） ---------- */

/** 按名字找条目下标（只用于同步回调内读取类型/大小等静态字段；
 * 操作本身一律走按名快照，不依赖选中态） */
static int idx_of_name(const char *name)
{
    for (int i = 0; i < s_count; i++) {
        if (0 == strcmp(s_names[i], name)) {
            return i;
        }
    }
    return -1;
}

/* ---------- 操作面板四钮（按名快照执行，R7b；先关面板再执行，R7b2） ---------- */

static void act_ren_cb(void *user_data)
{
    (void)user_data;
    if (NULL != s_act_m) {
        ui_ds_modal_close(s_act_m); /* 先关面板再执行（幂等，重复关无害） */
        s_act_m = NULL;
    }
    snprintf(s_dlg_name, sizeof(s_dlg_name), "%s", s_act_name); /* 按名快照（G2） */
    dialog_create(1, "重命名为");
}

static void act_del_cb(void *user_data)
{
    (void)user_data;
    if (NULL != s_act_m) {
        ui_ds_modal_close(s_act_m); /* 先关面板再执行（幂等，重复关无害） */
        s_act_m = NULL;
    }
    snprintf(s_dlg_name, sizeof(s_dlg_name), "%s", s_act_name); /* 按名快照（G2） */
    snprintf(s_dlg_msg, sizeof(s_dlg_msg), "%s  (%s)", s_dlg_name,
             (TRUE == s_act_dir) ? "目录" : "文件");
    dialog_create(2, "确认删除");
}

static void act_copy_cb(void *user_data)
{
    const char *root = fs_app_root();
    char out[FILES_NAME_LEN] = {0};
    int rt = 0;

    (void)user_data;

    if (NULL != s_act_m) {
        ui_ds_modal_close(s_act_m); /* 先关面板再执行（结果提示不被面板挡住） */
        s_act_m = NULL;
    }

    if (TRUE == s_act_dir) {
        ui_ds_page_status(s_pg, "目录不支持该操作", UI_DS_ST_WARN);
        return;
    }
    if (NULL == root || !fs_app_writable()) {
        ui_ds_page_status(s_pg, "无可用存储", UI_DS_ST_ERR);
        return;
    }

    rt = fs_app_copy(root, s_act_name, out, sizeof(out));
    if (0 != rt) {
        ui_ds_page_status(s_pg, "复制失败（空间不足或文件被占用）", UI_DS_ST_ERR);
    } else {
        char buf[96];

        snprintf(buf, sizeof(buf), "已复制为 %s", out);
        ui_ds_page_status(s_pg, buf, UI_DS_ST_OK);
    }
    ui_files_refresh();
}

static void act_export_cb(void *user_data)
{
    const char *root = fs_app_root();
    char out[FILES_NAME_LEN] = {0};
    int rt = 0;

    (void)user_data;

    if (NULL != s_act_m) {
        ui_ds_modal_close(s_act_m); /* 先关面板再执行（结果提示不被面板挡住） */
        s_act_m = NULL;
    }

    if (TRUE == s_act_dir) {
        ui_ds_page_status(s_pg, "目录不支持该操作", UI_DS_ST_WARN);
        return;
    }
    if (NULL == root || !fs_app_writable()) {
        ui_ds_page_status(s_pg, "无可用存储", UI_DS_ST_ERR);
        return;
    }

    rt = fs_app_copy_to(root, s_act_name, FILES_EXPORT_DIR, out, sizeof(out));
    if (0 != rt) {
        ui_ds_page_status(s_pg, "导出失败（空间不足或文件被占用）", UI_DS_ST_ERR);
    } else {
        ui_ds_page_status(s_pg, "已导出到 /t5_term/export/，插卡到 PC 可取", UI_DS_ST_OK);
        PR_NOTICE("FILES export %s -> %s", s_act_name, out);
    }
    ui_files_refresh();
}

/** 操作面板关闭沿（关闭钮/遮罩/返回键走 on_cancel）：摘句柄（R7b2） */
static void act_closed_cb(void *ud)
{
    (void)ud;
    s_act_m = NULL;
}

/** 点行 → 操作面板（content 型：标题=条目名，说明行+两行钮，底部"关闭"） */
static void files_open_act_panel(void)
{
    ui_ds_modal_cfg_t dlg = {0};
    ui_ds_modal_t *m = NULL;
    lv_obj_t *content = NULL;

    dlg.title = s_act_name; /* 静态缓冲（组件按面板宽截断） */
    dlg.content_h = 116;
    dlg.on_cancel = act_closed_cb;
    m = ui_ds_modal_open(s_pg, &dlg); /* 防重入组件内建（先关旧弹窗） */
    s_act_m = m;

    content = ui_ds_modal_content(m);
    if (NULL == content) {
        return; /* 理论不达（刚打开成功）：防御 */
    }

    /* 说明行（content 型弹窗不渲染 msg，R7b2 放进内容区首行）：
     * 类型+大小照列表行副文本，点行时已定格进 s_act_msg */
    (void)ui_ds_status_line(content, 0, 0, 280, s_act_msg, UI_DS_ST_INFO);

    if (TRUE == s_act_dir) {
        (void)ui_ds_btn_at(content, 0, 28, 280, "重命名", UI_DS_BTN_SECONDARY, act_ren_cb);
        (void)ui_ds_btn_at(content, 0, 76, 280, "删除", UI_DS_BTN_DANGER, act_del_cb);
    } else {
        (void)ui_ds_btn_at(content, 0, 28, 136, "重命名", UI_DS_BTN_SECONDARY, act_ren_cb);
        (void)ui_ds_btn_at(content, 144, 28, 136, "复制", UI_DS_BTN_SECONDARY, act_copy_cb);
        (void)ui_ds_btn_at(content, 0, 76, 136, "导出", UI_DS_BTN_SECONDARY, act_export_cb);
        (void)ui_ds_btn_at(content, 144, 76, 136, "删除", UI_DS_BTN_DANGER, act_del_cb);
    }
    /* 底部"关闭"组件自动；点遮罩/返回键走 on_cancel 通道（摘句柄，不执行操作） */
}

/** 点任意一行（文件或文件夹）：按名快照后打开操作面板 */
static void row_click_cb(const ui_ds_list_item_t *it)
{
    const char *name = (const char *)it->ud;
    int idx = 0;

    if (NULL == name || '\0' == name[0]) {
        return;
    }
    idx = idx_of_name(name);
    if (idx < 0) {
        return;
    }

    /* 按名快照（G2 教训延伸）：面板生存期内热插拔巡检可能重建列表，
     * 面板四钮一律按快照名执行，不再依赖选中下标 */
    snprintf(s_act_name, sizeof(s_act_name), "%s", s_names[idx]);
    s_act_dir = s_isdir[idx];
    if (TRUE == s_act_dir) {
        snprintf(s_act_msg, sizeof(s_act_msg), "文件夹（暂不支持进入）");
    } else {
        snprintf(s_act_msg, sizeof(s_act_msg), "文件 · %s", s_size_txt[idx]);
    }

    files_open_act_panel();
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
    s_shown_store = fs_app_storage();

    if (NULL == root || FS_APP_STORAGE_NONE == fs_app_storage()) {
        if (fs_app_ejected()) {
            ui_ds_list_head_set(s_list, "已卸载，可安全拔卡（点「刷新」恢复检测）");
        } else {
            ui_ds_list_head_set(s_list, "未检测到 TF 卡（需 FAT32）");
        }
        ui_ds_list_set_items(s_list, NULL, 0);
        /* 两行空态（原样保留）：empty2 铺 body 盖住列表内建空态 */
        s_empty_ph = ui_ds_empty2(ui_ds_page_body(s_pg), "未检测到 TF 卡（需 FAT32）",
                                  "插入后自动检测，无需重启");
        ui_ds_page_status(s_pg, "存储不可用", UI_DS_ST_ERR);
        return;
    }

    /* 容量：总量 / 可用（bk_vfs_statfs），查询失败不影响文件列表；
     * R7b：提示行挂列表内建副头行（head_text），不再占 body 顶部独立行 */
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
        ui_ds_list_head_set(s_list, cap);
    }

    rt = fs_app_list(root, list_cb, NULL);
    if (rt != 0) {
        ui_ds_list_set_items(s_list, NULL, 0);
        ui_ds_page_status(s_pg, "读取目录失败", UI_DS_ST_ERR);
        PR_ERR("list %s failed: %d", root, rt);
        return;
    }

    ui_ds_list_set_items(s_list, s_rows_ui, s_count);

    /* R7b：刷新不再回写状态行——进入页面时状态行保持 status0
     * （"点文件名进行操作"），操作结果文案不被冲掉 */
}

/* ---------- 常驻入口钮（底部两钮 + 页头主操作槽） ---------- */

static void new_cb(void *user_data)
{
    (void)user_data;
    if (!fs_app_writable()) {
        ui_ds_page_status(s_pg, "无可用存储", UI_DS_ST_ERR);
        return;
    }
    dialog_create(0, "新建文件夹名");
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

/** 页头主操作槽回调（无参签名）：转发原"刷新"逻辑 */
static void files_primary_refresh(void)
{
    ref_cb(NULL);
}

static void eject_cb(void *user_data)
{
    (void)user_data;

    if (NULL != s_more_m) {
        ui_ds_modal_close(s_more_m); /* 先关面板再执行（结果提示不被面板挡住） */
        s_more_m = NULL;
    }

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
     * 钮/返回键都走 on_cancel 通道（摘列表引用）；
     * R7b：从"更多"面板进入时组件防重入先关"更多"面板 */
    dlg.title = "TF 扩展（只读） /t5_term/";
    dlg.content_h = 200;
    dlg.on_cancel = ext_closed_cb;
    m = ui_ds_modal_open(s_pg, &dlg); /* 防重入组件内建（先关旧弹窗） */
    s_more_m = NULL; /* 防重入走裸 close 不触发 on_cancel：此处同步摘"更多"句柄 */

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

/* ---------- "更多"面板（content 型：安全弹出 + 扩展清单） ---------- */

/** "更多"面板关闭沿（关闭钮/遮罩/返回键走 on_cancel）：摘句柄（R7b2） */
static void more_closed_cb(void *ud)
{
    (void)ud;
    s_more_m = NULL;
}

static void more_cb(void *user_data)
{
    ui_ds_modal_cfg_t dlg = {0};
    ui_ds_modal_t *m = NULL;
    lv_obj_t *content = NULL;

    (void)user_data;

    dlg.title = "更多";
    dlg.content_h = 40;
    dlg.on_cancel = more_closed_cb;
    m = ui_ds_modal_open(s_pg, &dlg); /* 防重入组件内建（先关旧弹窗） */
    s_more_m = m;

    content = ui_ds_modal_content(m);
    if (NULL == content) {
        return; /* 理论不达（刚打开成功）：防御 */
    }

    (void)ui_ds_btn_at(content, 0, 0, 136, "安全弹出", UI_DS_BTN_SECONDARY, eject_cb);
    (void)ui_ds_btn_at(content, 144, 0, 136, "扩展清单", UI_DS_BTN_SECONDARY, ext_cb);
    /* 底部"关闭"组件自动；点遮罩/返回键只关面板 */
}

/* 只在页面可见且存储状态真的变化时刷新，避免无谓重绘 */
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

    /* 页骨架：RESIDENT 页用 BACK_LAUNCHER（右上"返回"→ 启动器，对象仍常驻；
     * 不能用 ui_app_close——对 RESIDENT 是 no-op）；页头主操作槽放"刷新"
     * （primary_cb 无参，经 files_primary_refresh 转发 ref_cb 逻辑） */
    page_cfg.title = "文件";
    page_cfg.back = UI_DS_BACK_LAUNCHER;
    page_cfg.primary_text = "刷新";
    page_cfg.primary_cb = files_primary_refresh;
    page_cfg.status0 = "点文件名进行操作";
    s_pg = ui_ds_page_shell(parent, &page_cfg);
    body = ui_ds_page_body(s_pg);

    /* 列表：行构建/按下态/DOT 截断组件化；容量/卸载提示走内建副头行。
     * 几何：body(320x332 无内边距) 内 (12,0,296,276)，底部留按钮行 */
    list_cfg.head_text = "-";
    list_cfg.empty_text = "未检测到 TF 卡（需 FAT32）";
    list_cfg.on_click = row_click_cb;
    s_list = ui_ds_list(s_pg, body, 12, 0, 296, 276, &list_cfg);

    /* 底部一行两钮（y=284 → 屏幕 y396..435）：新建=PRIMARY 唯一主操作、
     * 更多=SECONDARY（安全弹出/扩展清单收进面板，原 8 常驻钮撤出内容区） */
    (void)ui_ds_btn_at(body, 12, 284, 143, "新建文件夹", UI_DS_BTN_PRIMARY, new_cb);
    (void)ui_ds_btn_at(body, 165, 284, 143, "更多", UI_DS_BTN_SECONDARY, more_cb);

    lv_timer_create(hotplug_timer_cb, 1000, NULL);

    PR_NOTICE("ui_files created (ui_ds)");
}

void ui_files_on_show(void)
{
    /* shell 生命周期：状态行复位 status0（"点文件名进行操作"）；refresh 只更新
     * 列表/副头行，不回写状态行（操作结果文案不被冲掉） */
    ui_ds_page_on_show(s_pg);
    ui_files_refresh();
}
