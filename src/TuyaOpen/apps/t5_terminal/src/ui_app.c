/**
 * @file ui_app.c
 * @brief M2 主界面：状态栏 / 5 固定标签栏 / 15 应用注册表 / 启动器 / 自测
 * （v0.12：注册表追加 睡眠盒/厨房计时器 2 个 ON_DEMAND（wip_wave3b）。
 *   波 1（UI 打磨）：v0.12 的 sleepbox 专用响铃弹回钩子迁入全局提示层
 *   ui_notify（__ui_1s_cb 消费事件：RING/ALARM 亮屏+弹回，见 ui_notify.c）；
 *   状态栏重排为 标题(左)/时钟(中)/存储徽标+事件区(右)，内存信息移至
 *   配置页底部）
 *
 * M1 重构：页面切换改为 s_apps[] 注册表驱动，close 走"请求-执行"模式。
 * M2 收敛：标签栏 5 个固定 tab（时钟/终端/远程/应用/配置），原 HOME 换壳为
 * 时钟页；媒体/文件降级为启动器入口但保持 RESIDENT——建进独立常驻容器
 * （HIDDEN，不占 tab 槽），进入走 ui_app_launch()。建页循环按注册表条数跑、
 * tab 容器只建 UI_PAGE_COUNT 个，扩注册表不会越界写 tab 槽（M2 警告项收口）。
 */

#include "ui_app.h"
#include "ui_notify.h" /* 波 1：全局提示层（状态栏事件区 + 响铃亮屏弹回） */
#include "ui_theme.h"  /* 波 1：设计令牌（状态栏色值收编，见 ui_theme.h） */
#include "ui_font.h"
#include "ui_text.h"
#include "ui_kbd.h"
#include "ui_media.h"
#include "ui_files.h"
#include "ui_term.h"
#include "ui_vnc.h"
#include "ui_settings.h"
#include "ui_weather.h"
#include "weather_client.h" /* P6 天气探针：WEATHER_DATA_T/snapshot/time_synced */
#include "ui_launcher.h"
#include "ui_dl.h"   /* v0.10：下载页（启动器"工具"组，ON_DEMAND） */
#include "ui_pomo.h" /* v0.10：专注页（启动器"生活"组，ON_DEMAND） */
#include "ui_memo.h" /* v0.11：语音备忘录页（启动器"工具"组，ON_DEMAND） */
#include "ui_ebook.h"/* v0.11：电子书页（启动器"工具"组，ON_DEMAND） */
#include "ui_note.h" /* v0.11：玄关留言机页（启动器"生活"组，ON_DEMAND） */
#include "ui_sleep.h" /* v0.12：睡眠盒页（启动器"生活"组，ON_DEMAND，wip_wave3b） */
#include "ui_kitchen.h"/* r5：计时器页（启动器"生活"组，ON_DEMAND；原名厨房计时页，
                        * v0.12 wip_wave3b 引入，r5 更名并移组） */
#include "ui_recorder.h"/* r4d：录音机页（启动器"工具"组，ON_DEMAND——相机页
                         * 录音/回放/保存功能迁出的独立应用） */
#include "sleepbox.h" /* v0.12：睡眠盒数据层（P9c 探针；原心跳弹回钩子已迁
                       * ui_notify——sleepbox.c __goto_ring 置沿 post ALARM） */
#include "kitchen.h"  /* v0.12：厨房计时数据层（P9d 探针，stats_mute 包裹） */
#include "voice_memo.h" /* v0.11 P9 探针：备忘录数据层 */
#include "ebook.h"      /* v0.11 P9 探针：电子书引擎 */
#include "family_note.h"/* v0.11 P9b 探针：留言机数据层 */
#include "ui_power.h"
#include "soak_app.h"
#include "fs_app.h"
#include "tf_check.h"
#include "audio_app.h"
#include "http_dl.h" /* W2 探针：下载引擎活性与状态快照 */
#include "pomo.h"    /* W2 探针：番茄钟状态机（stats_mute 包裹） */
#include "camera_app.h"
#include "net_app.h"
#include "ssh_client.h"
#include "cfg_store.h" /* r12：P4 自测直读全局 "ssh_cfg" KV（设置页 SSH 子页已删） */
#include "vnc_client.h"
#include "key_app.h"
#include "vt.h"

#include "tal_api.h"
#include "fs_posix_shim.h"
#include "tkl_fs.h" /* W2 探针：tkl_fs_mkdir_r 建 dl 目录 */
#include "lv_vendor.h"

#include <stdio.h>
#include <string.h>

#define SCR_W 320
#define STATUS_H 28
#define TAB_H 40
#define CONTENT_Y (STATUS_H + TAB_H)

/* 5 个 tab 内容页（按 UI_PAGE_* 索引）；扩注册表不再扩 tab（M2 收口） */
static lv_obj_t *s_pages[UI_PAGE_COUNT];
static lv_obj_t *s_tabs[UI_PAGE_COUNT];
static lv_obj_t *s_tab_labels[UI_PAGE_COUNT];

/* 每应用的可见容器：tab 应用 = 对应 s_pages[tab]；无 tab 常驻应用（媒体/文件）
 * = 开机建好的独立容器（HIDDEN）；按需应用 = launch 建出、close 销毁置 NULL */
static lv_obj_t *s_app_page[UI_APP_ID_COUNT];
static lv_obj_t *s_content = NULL; /* 内容区父容器（按需页的建页父对象） */
static int s_cur = -1;             /* 当前前台应用的注册表 id（-1 = UI 未就绪） */

/* 状态栏中部时钟（与时钟页共用数据源，见 ui_weather_status_time） */
static lv_obj_t *s_clock_lbl = NULL;

/* 状态栏左侧网络标记：联网绿 / 连接中橙 / 其余暗灰，1s 心跳按状态变化刷新 */
static lv_obj_t *s_net_lbl = NULL;
static int s_net_last = -1;
static char s_clock_last[8] = {0}; /* 文本级 diff：相同内容不 set_text，省无谓重绘 */

/* close 请求-执行模式（ui_app.h 注释）：任意线程只置标志，心跳在 LVGL 线程消费 */
static volatile bool s_close_pending = false;
static volatile int s_close_target = -1;

/* RESIDENT 开机建好；ON_DEMAND 由 launch 建、close 销毁 */
static bool s_built[UI_APP_ID_COUNT];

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
    /* LVGL v9 冒泡要求事件命中对象的祖先链都持有 EVENT_BUBBLE：
     * 只在 scr 上挂是无效的（scr 是根节点，且 PRESSED 停在深层可点对象）。
     * 页面容器这里冒泡给 s_content，s_content 再冒泡给 scr 的打点回调 */
    lv_obj_add_flag(page, LV_OBJ_FLAG_EVENT_BUBBLE);

    return page;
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
    ui_notify_tick();     /* 波 1：全局事件消费（事件区显示 + RING/ALARM 亮屏
                           * 弹回）。v0.12 的 sleepbox 专用弹回钩子已迁入此
                           * 通用机制（sleepbox.c __goto_ring 置沿 post ALARM，
                           * 亮屏/launch 本函数同为 LVGL 线程，语义不变） */

    /* 状态栏中部时钟：与时钟页同一数据源（SNTP 时刻 + 天气响应时区偏移），
     * 直接现算不缓存；文本 diff 避免每秒无谓重绘 */
    if (s_clock_lbl != NULL) {
        char hhmm[8];

        ui_weather_status_time(hhmm, (int)sizeof(hhmm));
        if (0 != strcmp(hhmm, s_clock_last)) {
            snprintf(s_clock_last, sizeof(s_clock_last), "%s", hhmm);
            lv_label_set_text(s_clock_lbl, hhmm);
        }
    }

    if (s_net_lbl != NULL) {
        NET_APP_STATE_E ns = net_app_state();
        uint32_t col = UI_COL_TEXT_LO;

        if (NET_APP_ONLINE == ns) {
            col = UI_COL_OK;
        } else if (NET_APP_CONNECTING == ns) {
            col = UI_COL_WARN;
        }
        if ((int)ns != s_net_last) {
            s_net_last = (int)ns;
            lv_obj_set_style_text_color(s_net_lbl, lv_color_hex(col), 0);
        }
    }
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

/* ---------- 页面构建（注册表 create 回调） ---------- */

static void build_clock(lv_obj_t *page)
{
    ui_weather_create(page); /* 原 HOME 换壳：大字时间 + 日期星期 + 天气行 + 简报 */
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

static void build_launcher(lv_obj_t *page)
{
    ui_launcher_create(page); /* tab 3"应用"：分组滚动网格 */
}

/* v0.10：两个 ON_DEMAND 应用（引擎/线程懒起在各自 create 内，均幂等） */
static void build_dl(lv_obj_t *page)
{
    ui_dl_create(page);
}

static void build_pomo(lv_obj_t *page)
{
    ui_pomo_create(page);
}

/* v0.11：三个 ON_DEMAND 应用（备忘录/电子书/留言机，wip_wave2b + wave3 交付） */
static void build_memo(lv_obj_t *page)
{
    ui_memo_create(page);
}

static void build_book(lv_obj_t *page)
{
    ui_ebook_create(page);
}

static void build_note(lv_obj_t *page)
{
    ui_note_create(page);
}

/* v0.12：两个 ON_DEMAND 应用（wip_wave3b 审查闭环交付）。
 * sleepbox：常驻线程/128KB 噪音块懒起在 sleepbox_init（ui_sleep_create 内调，
 * 幂等；豁免注册在 LVGL 线程上下文）；kitchen：模块级 1s lv_timer 懒起在
 * kitchen_init（跨页豁免条款见 wip_wave3b INTEGRATION §4.3——ui_kitchen_destroy
 * 仅 !kitchen_busy() 才回收 timer/铃缓冲） */
static void build_sleep(lv_obj_t *page)
{
    ui_sleep_create(page);
}

static void build_kitchen(lv_obj_t *page)
{
    ui_kitchen_create(page);
}

static void build_recorder(lv_obj_t *page)
{
    ui_recorder_create(page);
}

/* ---------- 应用注册表（M2 7 应用 + v0.10 DL/POMO + v0.11 MEMO/BOOK/NOTE + v0.12 SLEEP/KITCHEN） ----------

 * name 全部经 lv_font_cjk_16 字表核对（时/钟/终/端/远/程/应/用/配/置/媒/体/
 * 文/件 + v0.10 的 下/载/番/茄/钟 + v0.11 的 备/忘/录/电/子/书/留/言/机 +
 * v0.12 的 睡/眠 + r5 的 计/时/器——"计时器"原名"厨房"，r5 应用更名，
 * 三字已在启动器格子文案里核对过）。legacy_page：>=0 = 占用该 tab；-1 = 纯
 * 注册表应用（启动器格子进入）。
 * 媒体/文件保持 RESIDENT：相机 YUV 双缓冲 230KB 等大块内存"建一次反复显隐"
 * 的语义不可破坏，只是前台入口从 tab 换成了启动器格子。
 * DL/POMO/MEMO/BOOK/NOTE/SLEEP/KITCHEN 为 ON_DEMAND：launch 建、close 销毁；
 * dl 的 8KB 收包缓冲按任务现取现还（平时 0），pomo 的铃声 32KB 随会话常驻，
 * memo 的回放装载 PCM 按需 ≤320KB（PSRAM，destroy 释放），book 的页表 ≤64KB
 * （PSRAM）+ 3KB 页缓存，note 峰值 = 回放 PCM ≤320KB + 提示音 9.6KB
 * （family_note_deinit 全部释放）——sleep 峰值 = 128KB 噪音块 + 铃 32KB×2 +
 * UI ~30KB + 8KB 线程栈（噪声块/铃常驻不 free，归属 sleepbox 模块进程级，
 * 见 sleepbox.h），kitchen 峰值 = 铃 32KB + UI ~25KB（无活动会话时 destroy
 * 全回收）——mem_estimate_kb 按 UI + 常驻块峰值估（wave2b/wave3/wave3b
 * INTEGRATION §4 口径）。destroy 四件套由 wip 提供幂等实现。 */
static const ui_app_desc_t s_apps[UI_APP_ID_COUNT] = {
    [UI_APP_ID_CLOCK]    = {"首页", UI_PAGE_CLOCK,    APP_FLAGS_RESIDENT, 0,
                            build_clock,    ui_weather_on_show,  ui_weather_on_hide, NULL},
    [UI_APP_ID_MEDIA]    = {"相机", -1,               APP_FLAGS_RESIDENT, 0,
                            build_media,    ui_media_on_show,    ui_media_on_hide,   NULL},
    [UI_APP_ID_FILES]    = {"文件", -1,               APP_FLAGS_RESIDENT, 0,
                            build_files,    ui_files_on_show,    NULL,               NULL},
    [UI_APP_ID_TERM]     = {"SSH 终端", -1,           APP_FLAGS_RESIDENT, 0,
                            build_term,     ui_term_on_show,     ui_term_on_hide,    NULL},
    [UI_APP_ID_VNC]      = {"VNC 远程", -1,            APP_FLAGS_RESIDENT, 0,
                            build_vnc,      ui_vnc_on_show,      ui_vnc_on_hide,     NULL},
    [UI_APP_ID_LAUNCHER] = {"应用", UI_PAGE_LAUNCHER, APP_FLAGS_RESIDENT, 0,
                            build_launcher, NULL,                NULL,               NULL},
    [UI_APP_ID_SETTINGS] = {"设置", UI_PAGE_SETTINGS, APP_FLAGS_RESIDENT, 0,
                            build_settings, ui_settings_on_show, ui_settings_on_hide, NULL},
    [UI_APP_ID_DL]       = {"下载", -1,               APP_FLAGS_ON_DEMAND, 40,
                            build_dl,       ui_dl_on_show,       ui_dl_on_hide,      ui_dl_destroy},
    [UI_APP_ID_POMO]     = {"番茄钟", -1,             APP_FLAGS_ON_DEMAND, 60,
                            build_pomo,     ui_pomo_on_show,     ui_pomo_on_hide,    ui_pomo_destroy},
    [UI_APP_ID_MEMO]     = {"备忘录", -1,             APP_FLAGS_ON_DEMAND, 380,
                            build_memo,     ui_memo_on_show,     ui_memo_on_hide,    ui_memo_destroy},
    [UI_APP_ID_BOOK]     = {"电子书", -1,             APP_FLAGS_ON_DEMAND, 160,
                            build_book,     ui_ebook_on_show,    ui_ebook_on_hide,   ui_ebook_destroy},
    [UI_APP_ID_NOTE]     = {"留言机", -1,             APP_FLAGS_ON_DEMAND, 380,
                            build_note,     ui_note_on_show,     ui_note_on_hide,    ui_note_destroy},
    [UI_APP_ID_SLEEP]    = {"睡眠盒", -1,             APP_FLAGS_ON_DEMAND, 260,
                            build_sleep,    ui_sleep_on_show,    ui_sleep_on_hide,   ui_sleep_destroy},
    [UI_APP_ID_KITCHEN]  = {"计时器", -1,             APP_FLAGS_ON_DEMAND, 120,
                            build_kitchen,  ui_kitchen_on_show,  ui_kitchen_on_hide, ui_kitchen_destroy},
    [UI_APP_ID_RECORDER] = {"录音机", -1,             APP_FLAGS_ON_DEMAND, 60,
                            build_recorder, ui_recorder_on_show, ui_recorder_on_hide, ui_recorder_destroy},
};

/* 编译期锁定两套索引的取值布局（M1 教训：值错位只有运行时断言才发现）：
 * tab 序 0..2 = 首页/应用/设置；只有这 3 个应用占 tab，其余（相机/文件/SSH/
 * VNC 常驻，下载等按需）都从启动器进入。结构映射（每个 tab 恰有一个归属应用、
 * 顺序与标签栏一致）在 P8 自测段做运行时断言。 */
typedef char __ui_page_cnt_check[(UI_PAGE_COUNT == 3) ? 1 : -1];
typedef char __ui_app_cnt_check[(UI_APP_ID_COUNT == 15) ? 1 : -1];
typedef char __ui_tab_clock_check[(UI_PAGE_CLOCK == 0) ? 1 : -1];
typedef char __ui_tab_lch_check[(UI_PAGE_LAUNCHER == 1) ? 1 : -1];
typedef char __ui_tab_set_check[(UI_PAGE_SETTINGS == 2) ? 1 : -1];
typedef char __ui_app_clock_check[(UI_APP_ID_CLOCK == 0) ? 1 : -1];
typedef char __ui_app_media_check[(UI_APP_ID_MEDIA == 1) ? 1 : -1];
typedef char __ui_app_files_check[(UI_APP_ID_FILES == 2) ? 1 : -1];
typedef char __ui_app_term_check[(UI_APP_ID_TERM == 3) ? 1 : -1];
typedef char __ui_app_vnc_check[(UI_APP_ID_VNC == 4) ? 1 : -1];
typedef char __ui_app_lch_check[(UI_APP_ID_LAUNCHER == 5) ? 1 : -1];
typedef char __ui_app_set_check[(UI_APP_ID_SETTINGS == 6) ? 1 : -1];

/* tab 索引 -> 归属应用 id；无归属（不该发生，P8 兜底断言）返回 -1 */
static int app_id_by_tab(int tab)
{
    if (tab < 0 || tab >= UI_PAGE_COUNT) {
        return -1;
    }
    for (int i = 0; i < UI_APP_ID_COUNT; i++) {
        if (s_apps[i].legacy_page == tab) {
            return i;
        }
    }
    return -1;
}

/* obj 是否 root 的后代（含自身）：close 销毁按需页前判断键盘绑定是否悬垂用 */
static bool __obj_is_descendant(lv_obj_t *obj, lv_obj_t *root)
{
    for (lv_obj_t *p = obj; p != NULL; p = lv_obj_get_parent(p)) {
        if (p == root) {
            return true;
        }
    }
    return false;
}

/* 按需页拆解（UI 部分，幂等）：解键盘绑定 → destroy → 删页根 → 复位簿记。
 * 状态归属（28 号修复报告枚举表）：会话/下载/进度等跨页状态都在业务模块
 * （http_dl/pomo/voice_memo/ebook/sleepbox/kitchen/family_note），destroy 只拆
 * UI——离开即销毁不丢业务状态。由 __app_switch_to（离开即销毁）与
 * __app_close_exec（心跳消费 close 请求）两条路径共用，不得另有第二份拆解逻辑。 */
static void __app_teardown_on_demand(int id)
{
    if (id < 0 || id >= UI_APP_ID_COUNT) {
        return;
    }
    if (!(s_apps[id].flags & APP_FLAGS_ON_DEMAND) || !s_built[id]) {
        return;
    }
    {
        lv_obj_t *page = s_app_page[id];
        lv_obj_t *bound = ui_kbd_active_ta();

        /* 键盘绑定若指向本页对象，先解绑防悬垂（M2 键盘规矩）。
         * raw 回调模式（TERM/VNC 式，s_ta==NULL）也要按属主清理：
         * 审查一般项 2——raw_cb 指向按需页回调时销毁页即悬垂 */
        if (bound != NULL && page != NULL && __obj_is_descendant(bound, page)) {
            ui_kbd_unbind();
        } else if (bound == NULL && page != NULL && ui_kbd_raw_owner_in(page)) {
            ui_kbd_unbind(); /* raw 模式归属本页：一并解绑 */
        }
        if (s_apps[id].destroy != NULL) {
            s_apps[id].destroy(); /* 幂等；static 指针由应用自己置 NULL */
        }
        if (s_app_page[id] != NULL) {
            lv_obj_delete(s_app_page[id]);
            s_app_page[id] = NULL;
        }
        s_built[id] = false;
    }
}

/* 切前台核心：先 on_hide 旧应用，再显隐容器/tab 高亮，最后 on_show 新应用
 * （顺序与 M1 一致：先 hide、再显隐、后 show）。id 为注册表 id：
 * tab 应用显 s_pages[tab] 并点亮对应 tab；无 tab 应用显独立容器、全 tab 熄灭。 */
static void __app_switch_to(int id)
{
    const ui_app_desc_t *out = (s_cur >= 0 && s_cur < UI_APP_ID_COUNT) ? &s_apps[s_cur] : NULL;
    int prev = s_cur; /* 拆解用：离开即销毁发生在 s_cur 改写之前 */

    /* 离开 MEDIA 时停相机/录音，离开时钟页时恢复息屏覆盖，避免后台耗电 */
    if (out != NULL && out->on_hide != NULL) {
        out->on_hide();
    }

    /* 全部 tab 页隐藏 + 全部 tab 熄灭（无 tab 应用在前台时标签栏无高亮） */
    for (int t = 0; t < UI_PAGE_COUNT; t++) {
        lv_obj_add_flag(s_pages[t], LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_style_bg_color(s_tabs[t], lv_color_hex(UI_COL_TAB_BG), 0);
        lv_obj_set_style_text_color(s_tabs[t], lv_color_hex(UI_COL_TEXT_MID), 0);
        lv_obj_set_style_text_color(s_tab_labels[t], lv_color_hex(UI_COL_TEXT_MID), 0);
    }
    /* 旧前台若是无 tab 应用，藏它的独立容器 */
    if (out != NULL && out->legacy_page < 0 && s_app_page[s_cur] != NULL) {
        lv_obj_add_flag(s_app_page[s_cur], LV_OBJ_FLAG_HIDDEN);
    }

    /* 按需页离开即销毁（P1 生命周期修复）：返回键/通知弹回/浸泡切页等一切
     * 前台切换都会经过本函数，此处统一收口，不再有"只 HIDDEN 不销毁"的
     * 按需页。跨页状态归属见 __app_teardown_on_demand 注释与 28 号报告枚举表。 */
    if (out != NULL && (out->flags & APP_FLAGS_ON_DEMAND)) {
        __app_teardown_on_demand(prev);
    }

    /* 显目标应用 */
    if (s_apps[id].legacy_page >= 0) {
        int t = s_apps[id].legacy_page;

        lv_obj_remove_flag(s_pages[t], LV_OBJ_FLAG_HIDDEN);
        /* 切页 120ms 淡入（惊艳包 B；30fps 实测卡可降 80ms——只此一处
         * duration，改时同步本注释） */
        lv_obj_fade_in(s_pages[t], 120, 0);
        lv_obj_set_style_bg_color(s_tabs[t], lv_color_hex(UI_COL_TAB_ACT_BG), 0);
        lv_obj_set_style_text_color(s_tabs[t], lv_color_hex(UI_COL_TAB_ACT_FG), 0);
        lv_obj_set_style_text_color(s_tab_labels[t], lv_color_hex(UI_COL_TAB_ACT_FG), 0);
    } else if (s_app_page[id] != NULL) {
        lv_obj_remove_flag(s_app_page[id], LV_OBJ_FLAG_HIDDEN);
        /* 按需页同款淡入（启动器格子进入的页） */
        lv_obj_fade_in(s_app_page[id], 120, 0);
    }
    s_cur = id;

    if (s_apps[id].on_show != NULL) {
        s_apps[id].on_show();
    }
}

/* 未建则建（ON_DEMAND 路径，本批无注册者；机制先立）：
 * 建到独立内容容器（不占 tab 槽）——M2 架构定稿。RESIDENT 开机已建，恒走早退。 */
static void __app_ensure_built(int id)
{
    if (id < 0 || id >= UI_APP_ID_COUNT || NULL == s_apps[id].create) {
        return;
    }
    if (s_built[id]) {
        return;
    }
    if (s_apps[id].legacy_page >= 0 && NULL != s_pages[s_apps[id].legacy_page]) {
        s_app_page[id] = s_pages[s_apps[id].legacy_page];
    } else if (NULL == s_app_page[id]) {
        s_app_page[id] = page_new(s_content); /* 按需应用：独立容器，弹层规矩见 ui_app.h */
    }
    s_apps[id].create(s_app_page[id]);
    s_built[id] = true;
    PR_NOTICE("P8 APP ensure built id=%d (%s)", id, s_apps[id].name);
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
        if (s_built[id]) {
            if (s_cur == id) {
                __app_switch_to(UI_APP_ID_CLOCK); /* 内部 on_hide + 统一拆页 */
            } else {
                /* 隐藏态关闭：补一次 on_hide 停业务，再走统一拆解 */
                if (s_apps[id].on_hide != NULL) {
                    s_apps[id].on_hide();
                }
                __app_teardown_on_demand(id);
            }
        }
    } else {
        /* RESIDENT：close 不走 destroy，页面保持原状，只确认链路存活 */
        PR_DEBUG("P8 APP close exec id=%d resident no-op", id);
    }
}

/* ---------- 对外 ---------- */

void ui_app_switch_page(int idx)
{
    int id;

    if (idx < 0 || idx >= UI_PAGE_COUNT) {
        return;
    }
    id = app_id_by_tab(idx);
    if (id < 0) {
        return;
    }
    if (s_cur == id) {
        return;
    }

    __app_switch_to(id);
}

int ui_app_launch(int id)
{
    if (id < 0 || id >= UI_APP_ID_COUNT || NULL == s_apps[id].create) {
        return -1;
    }

    __app_ensure_built(id);
    if (s_cur == id) {
        return 0; /* 已在前台：与 M1 重复切当前页 no-op 的行为一致 */
    }

    __app_switch_to(id);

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
    /* tab 索引与注册表 id 分叉：前台是 tab 应用时返回其 tab，无 tab 应用返回 -1 */
    if (s_cur < 0 || s_cur >= UI_APP_ID_COUNT) {
        return -1;
    }
    return s_apps[s_cur].legacy_page;
}

bool ui_app_page_alive(int id)
{
    if (id < 0 || id >= UI_APP_ID_COUNT) {
        return false;
    }
    return s_app_page[id] != NULL;
}

bool ui_app_close_pending(void)
{
    return s_close_pending;
}

void ui_app_create(void)
{
    lv_obj_t *scr = lv_screen_active();

    lv_obj_set_style_bg_color(scr, lv_color_hex(UI_COL_BG), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    /* 状态栏：左网络标记，中时钟，右存储徽标 */
    lv_obj_t *status = lv_obj_create(scr);
    /* 冒泡：状态栏内点按也要触达 scr 的触摸打点（息屏唤醒），见 page_new 注释 */
    lv_obj_add_flag(status, LV_OBJ_FLAG_EVENT_BUBBLE);

    lv_obj_remove_style_all(status);
    lv_obj_set_size(status, SCR_W, STATUS_H);
    lv_obj_set_pos(status, 0, 0);
    lv_obj_set_style_bg_color(status, lv_color_hex(UI_COL_PANEL), 0);
    lv_obj_set_style_bg_opa(status, LV_OPA_COVER, 0);
    lv_obj_remove_flag(status, LV_OBJ_FLAG_SCROLLABLE);

    /* 左侧网络标记：文字固定 "Wi-Fi"，靠颜色表意（原为开发板名标题） */
    s_net_lbl = label_new(status, "Wi-Fi", &lv_font_cjk_16, UI_COL_TEXT_LO);

    lv_obj_align(s_net_lbl, LV_ALIGN_LEFT_MID, UI_PAD_PAGE, 0);
    s_net_last = -1; /* 强制下一次心跳按当前状态上色 */

    /* 中部时钟：数据源与时钟页一致（ui_weather_status_time），1s 心跳刷新 */
    s_clock_lbl = label_new(status, "--:--", &lv_font_cjk_16, UI_COL_TEXT_HI);
    lv_obj_align(s_clock_lbl, LV_ALIGN_CENTER, 0, 0);

    /* 波 1 布局重排：状态栏 = 标题(左) + 时钟(中) + 存储徽标(最右) + 事件区
     * （事件区在徽标左侧，ui_notify_ui_create 内对齐 -46px）。原左侧存储
     * 徽标与右侧"内存 %dk/%dk"让位事件区：内存信息移到配置页底部只读行
     * （ui_settings.c），存储徽标语义不变（TF 绿 / INT 黄） */
    lv_obj_t *store = label_new(status, fs_app_tag(), &lv_font_cjk_16,
                                (FS_APP_STORAGE_TF == fs_app_storage()) ? UI_COL_OK : UI_COL_WARN);

    lv_obj_align(store, LV_ALIGN_RIGHT_MID, -UI_PAD_PAGE, 0);

    /* 全局事件区（波 1 基建）：显示最近一条事件（图标+短文本，语义色），
     * 10s 自动淡出；RING/ALARM 类事件由心跳亮屏+弹回对应页，见 ui_notify.c */
    ui_notify_ui_create(status);

    /* 标签栏：5 个固定 tab（时钟/终端/远程/应用/配置），文字取注册表归属应用名 */
    lv_obj_t *tabbar = lv_obj_create(scr);
    /* 冒泡：tab 点击之外的区域（标签栏空白处）点按同样触达打点回调 */
    lv_obj_add_flag(tabbar, LV_OBJ_FLAG_EVENT_BUBBLE);

    lv_obj_remove_style_all(tabbar);
    lv_obj_set_size(tabbar, SCR_W, TAB_H);
    lv_obj_set_pos(tabbar, 0, STATUS_H);
    lv_obj_set_style_bg_opa(tabbar, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(tabbar, 4, 0);
    lv_obj_set_style_pad_column(tabbar, 2, 0);
    lv_obj_set_flex_flow(tabbar, LV_FLEX_FLOW_ROW);
    lv_obj_remove_flag(tabbar, LV_OBJ_FLAG_SCROLLABLE);

    for (int t = 0; t < UI_PAGE_COUNT; t++) {
        int app = app_id_by_tab(t);

        lv_obj_t *btn = lv_button_create(tabbar);

        /* tab 钮高 = TAB_H - 8 = 32：标签栏总高 40（状态栏 28 + 标签栏 40 的
         * 全局框架尺寸），M2 存量布局，触控高度豁免（波 2c 审查口径） */
        lv_obj_set_height(btn, TAB_H - 6);
        lv_obj_set_width(btn, 0);
        lv_obj_set_flex_grow(btn, 1);
        lv_obj_set_style_radius(btn, UI_RADIUS, 0);
        lv_obj_set_style_pad_all(btn, 0, 0);
        lv_obj_set_style_border_width(btn, 0, 0);
        lv_obj_set_style_shadow_width(btn, 0, 0);
        lv_obj_add_event_cb(btn, tab_cb, LV_EVENT_CLICKED, (void *)(intptr_t)t);

        s_tabs[t] = btn;
        /* 标签用 24px 标题字体：三个入口一眼分清，也和页面里的 16px 正文拉开层级 */
        s_tab_labels[t] = label_new(btn, (app >= 0) ? s_apps[app].name : "?", UI_FONT_TITLE,
                                    UI_COL_TEXT_MID);
        lv_obj_center(s_tab_labels[t]);
    }

    /* 内容区 */
    s_content = lv_obj_create(scr);
    /* 冒泡：页面容器（page_new）→ s_content → scr，整条链都要持标志 */
    lv_obj_add_flag(s_content, LV_OBJ_FLAG_EVENT_BUBBLE);

    lv_obj_remove_style_all(s_content);
    lv_obj_set_size(s_content, SCR_W, 480 - CONTENT_Y);
    lv_obj_set_pos(s_content, 0, CONTENT_Y);
    lv_obj_set_style_bg_opa(s_content, LV_OPA_TRANSP, 0);
    lv_obj_remove_flag(s_content, LV_OBJ_FLAG_SCROLLABLE);

    /* 5 个 tab 页容器：只按 tab 数建，扩注册表不会越界（M2 警告项收口） */
    for (int t = 0; t < UI_PAGE_COUNT; t++) {
        s_pages[t] = page_new(s_content);
    }

    /* 按注册表建页：tab 应用建进 s_pages[legacy_page]；无 tab 的 RESIDENT
     * （媒体/文件）建进独立常驻容器并 HIDDEN——不占 tab 槽、只显隐；
     * ON_DEMAND 应用不在开机建（launch 时 ensure_built）。 */
    for (int i = 0; i < UI_APP_ID_COUNT; i++) {
        if (s_apps[i].legacy_page >= 0) {
            s_app_page[i] = s_pages[s_apps[i].legacy_page];
        } else if (s_apps[i].flags & APP_FLAGS_RESIDENT) {
            s_app_page[i] = page_new(s_content);
            lv_obj_add_flag(s_app_page[i], LV_OBJ_FLAG_HIDDEN);
        } else {
            s_app_page[i] = NULL;
            continue;
        }
        s_apps[i].create(s_app_page[i]);
        s_built[i] = true;
    }

    /* 触摸打点（调试级 + 息屏唤醒）：scr 是冒泡终点，事件来自
     * status/tabbar/s_content/各页面容器上的 EVENT_BUBBLE（v9 冒泡要求
     * 命中对象的祖先链持标志，只在 scr 挂是无效的——审查严重项 1） */
    lv_obj_add_event_cb(scr, scr_pressed_cb, LV_EVENT_PRESSED, NULL);

    ui_kbd_create();
    ui_power_init();

    /* 开机默认页 = 时钟页（tab 0） */
    ui_app_switch_page(UI_PAGE_CLOCK);

    /* 1 s 心跳：Wi-Fi 自愈 + 息屏 + 浸泡切页 + close 消费 + 全局事件
     * （事件区/RING 弹回） + 状态栏时钟 */
    lv_timer_create(__ui_1s_cb, 1000, NULL);

    PR_NOTICE("P2 UI built: 320x480, %d tabs / %d apps (M2), kbd hidden", UI_PAGE_COUNT,
              UI_APP_ID_COUNT);

    /* 逐字查字形 + 中文截断验证（结果打在串口，见 FINAL_FORM.md §8.2） */
    ui_text_selftest();
}

/* ---------- 板上自测 ---------- */

/* P4 自测读全局 "ssh_cfg"（host\nport\nuser\npass\nuse_key）。
 * r12：设置页 SSH 子页删除、ui_settings_apply_cfg 撤销，自测改为直接经
 * cfg_store 读 KV 拆行（语义同旧 apply_cfg：端口空/越界 → 22；host 空 → -1） */
static int selftest_ssh_cfg_load(SSH_CFG_T *cfg)
{
    char buf[257];
    char *p = buf;
    char *nl = NULL;
    long port = 0;

    if (NULL == cfg) {
        return -1;
    }
    memset(cfg, 0, sizeof(*cfg));
    if (CFG_STORE_OK != cfg_store_get_cred("ssh_cfg", buf, sizeof(buf) - 1, NULL) ||
        '\0' == buf[0]) {
        return -1;
    }
    buf[sizeof(buf) - 1] = '\0';

    /* host */
    nl = strchr(p, '\n');
    if (NULL != nl) {
        *nl = '\0';
    }
    snprintf(cfg->host, sizeof(cfg->host), "%s", p);
    if (NULL == nl) {
        return ('\0' != cfg->host[0]) ? 0 : -1;
    }
    p = nl + 1;

    /* port */
    nl = strchr(p, '\n');
    if (NULL != nl) {
        *nl = '\0';
    }
    port = ('\0' != p[0]) ? atol(p) : 0;
    if (port < 1 || port > 65535) {
        port = 22;
    }
    cfg->port = (uint16_t)port;
    if (NULL == nl) {
        return 0;
    }
    p = nl + 1;

    /* user */
    nl = strchr(p, '\n');
    if (NULL != nl) {
        *nl = '\0';
    }
    snprintf(cfg->user, sizeof(cfg->user), "%s", p);
    if (NULL == nl) {
        return 0;
    }
    p = nl + 1;

    /* password */
    nl = strchr(p, '\n');
    if (NULL != nl) {
        *nl = '\0';
    }
    snprintf(cfg->password, sizeof(cfg->password), "%s", p);
    if (NULL == nl) {
        return 0;
    }
    p = nl + 1;

    /* use_key */
    cfg->use_key = (0 != atoi(p));
    return 0;
}

static int selftest_count_cb(const char *name, BOOL_T is_dir, uint32_t size, void *arg)
{
    (void)name;
    (void)is_dir;
    (void)size;
    *(int *)arg += 1;

    return 0;
}

/* P9/P9b 探针共用的备忘录/留言条目列表缓冲（VOICE_MEMO_ITEM_T 数组 2.5KB，
 * P3 自测线程栈 4KB 放不下——放静态区；P9/P9b 顺序执行，各段只快照条数） */
static VOICE_MEMO_ITEM_T s_probe_items[64];

void ui_selftest(void)
{
    int ok = 1;
    char line[128];
    size_t n = 0;

    lv_vendor_disp_lock();

    /* 1. 逐个点 5 个 tab（s_tabs[i]==NULL 防御：扩表/收口时此断言兜底） */
    for (int t = 0; t < UI_PAGE_COUNT; t++) {
        if (s_tabs[t] == NULL) {
            ok = 0;
            PR_ERR("P2 TAB %d FAIL tab=NULL", t);
            continue;
        }
        lv_obj_send_event(s_tabs[t], LV_EVENT_CLICKED, NULL);
        if (ui_app_current_page() != t) {
            ok = 0;
            PR_ERR("P2 TAB %d FAIL cur=%d", t, ui_app_current_page());
        } else {
            PR_NOTICE("P2 TAB %d OK", t);
        }
    }
    /* 收尾切回时钟页（tab 0） */
    if (s_tabs[UI_PAGE_CLOCK] != NULL) {
        lv_obj_send_event(s_tabs[UI_PAGE_CLOCK], LV_EVENT_CLICKED, NULL);
    }

    /* 2. 键盘输入序列：a SHIFT b 1 123 ! DEL SPACE ENTER HIDE
     * HOME 输入框 M2 已删（产品决策）；r12 起 SSH host 框随设置页子页删除，
     * 改借配置页 Wi-Fi SSID 输入框（常驻创建），测完恢复原文本，
     * 不污染 KV（KV 只在用户点"保存"时写） */
    {
        lv_obj_t *ta = ui_settings_wifi_ssid_ta();

        if (ta == NULL) {
            ok = 0;
            PR_ERR("P2 INPUT FAIL wifi ssid ta=NULL");
        } else {
            char saved[128]; /* SSID 框允许 63 字符，64 会截断恢复文本（审查建议 8） */

            snprintf(saved, sizeof(saved), "%s", lv_textarea_get_text(ta));
            /* SSID 框平时是单行模式（lv_textarea_set_one_line(true)），回车断言
             * 需临时放开多行；测完恢复单行并回填原文本 */
            lv_textarea_set_one_line(ta, false);
            lv_textarea_set_text(ta, "");
            ui_kbd_bind(ta);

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

            const char *txt = lv_textarea_get_text(ta);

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

            lv_textarea_set_text(ta, saved); /* 恢复 SSID 字段原文本 */
            lv_textarea_set_one_line(ta, true);
        }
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

    /* 恢复 UI：键盘隐藏、停在时钟页 */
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

    /* 相机：launch MEDIA 触发启动（M2：媒体页不再是 tab，走注册表 launch），
     * 等 3 秒后取一帧 */
    lv_vendor_disp_lock();
    ui_app_launch(UI_APP_ID_MEDIA);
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
    ui_app_launch(UI_APP_ID_CLOCK);
    lv_vendor_disp_unlock();

    PR_NOTICE("P3 MEM sram_free=%d psram_free=%d", tal_system_get_free_heap_size(),
              tal_psram_get_free_heap_size());

    PR_NOTICE("P3 SELFTEST %s (code=%s, hw_missing=%d)", !p3ok ? "FAIL" : (hw_missing ? "PARTIAL" : "PASS"),
              p3ok ? "ok" : "fail", hw_missing);

    /* ================= P7 W2 探针（下载引擎 + 番茄钟 + 铃声通道） =================
     * wip_wave2 INTEGRATION §7 方案适配（标签沿用 §7 的 W2 前缀，避免与既有
     * "TF CHECK"（注释 P7）日志撞名）。全程不持 lv_vendor_disp_lock（有 sleep）。
     * 下载探针不依赖网络：引擎活性 + "内存缓冲->TF 落卡"写路径（下载管线的
     * 后半段）；真下载（网->卡）按 §9 人工路径验证。番茄钟探针用
     * pomo_stats_mute 包裹，真实统计数据零污染；铃声探针直呼
     * audio_app_play_extern 验证 v0.10 新通道与 rec_pending 语义。
     * 环境缺件（无 TF/无网/PSRAM 低）降级 PARTIAL，不算代码失败。 */
    {
        int w2ok = 1;  /* 代码链路是否正常 */
        int w2env = 0; /* 环境缺件计数 */

        /* --- 7.1 DL：引擎活性（init 幂等，与 ui_dl_create 的拉起互容） --- */
        {
            HTTP_DL_STATUS_T dst;

            if (0 != http_dl_init()) {
                w2ok = 0;
                PR_ERR("W2 DL FAIL init");
            } else if (!http_dl_status(&dst)) {
                w2ok = 0;
                PR_ERR("W2 DL FAIL status snapshot");
            } else {
                PR_NOTICE("W2 DL busy=%d state=%d", http_dl_busy() ? 1 : 0, (int)dst.state);
                if (http_dl_busy()) {
                    /* 人工在跑下载时手打自测会命中：不是代码故障，只提示 */
                    PR_WARN("W2 DL job already running, write probe may contend");
                }
            }
        }

        /* --- 7.2 DL：内存缓冲 -> TF 落卡写路径 + 读回比对 --- */
        if (FS_APP_STORAGE_TF == fs_app_storage()) {
            static uint8_t probe_buf[4096];
            char path[96];
            TUYA_FILE f;

            tkl_fs_mkdir_r(HTTP_DL_DIR); /* 与 http_dl 引擎同一目录建法（幂等） */
            snprintf(path, sizeof(path), "%s/p7probe.bin", HTTP_DL_DIR);
            for (int i = 0; i < (int)sizeof(probe_buf); i++) {
                probe_buf[i] = (uint8_t)(i & 0xFF);
            }
            f = tal_fopen(path, "w");
            if (NULL == f) {
                w2ok = 0;
                PR_ERR("W2 DL FAIL open %s", path);
            } else {
                int wn = tal_fwrite(probe_buf, (int)sizeof(probe_buf), f);

                tal_fclose(f);

                if (wn != (int)sizeof(probe_buf)) {
                    w2ok = 0;
                    PR_ERR("W2 DL FAIL write 4KB wn=%d", wn);
                } else {
                    uint8_t back[256];
                    int rn = 0;

                    f = tal_fopen(path, "r");
                    if (NULL == f) {
                        w2ok = 0;
                        PR_ERR("W2 DL FAIL reopen for readback");
                    } else {
                        rn = tal_fread(back, (int)sizeof(back), f);
                        tal_fclose(f);
                        if (rn != (int)sizeof(back) || 0 != memcmp(back, probe_buf, sizeof(back))) {
                            w2ok = 0;
                            PR_ERR("W2 DL FAIL readback cmp rn=%d", rn);
                        }
                    }
                }
                tal_fs_remove(path); /* 探针文件不留卡 */
                PR_NOTICE("W2 DL mem->TF write/readback %s",
                          w2ok ? "OK" : "FAIL (see above)");
            }
        } else {
            w2env++;
            PR_NOTICE("W2 DL mem->TF SKIP (no TF card)");
        }
        if (NET_APP_ONLINE != net_app_state()) {
            w2env++;
        }
        PR_NOTICE("W2 DL net=%s (real net->TF download: manual per INTEGRATION sec9)",
                  net_app_state_text());

        /* --- 7.3 POMO：3 秒级迷你专注（mute 包裹，giveup 不记账不写盘） --- */
        {
            POMO_STATUS_T ps;

            if (0 != pomo_init()) {
                w2ok = 0;
                PR_ERR("W2 POMO FAIL init");
            } else {
                PR_NOTICE("W2 POMO busy=%d", pomo_busy() ? 1 : 0);
                pomo_stats_mute(true); /* 探针期间统计静默：不记账不写盘 */
                pomo_start();
                tal_system_sleep(2500);
                (void)pomo_status(&ps);
                PR_NOTICE("W2 POMO st=%d phase=%d remain=%us today=%u", (int)ps.st, (int)ps.phase,
                          (unsigned)ps.remain_s, (unsigned)ps.today_ok);
                if (POMO_ST_RUN != ps.st || POMO_PHASE_FOCUS != ps.phase || 0 == ps.remain_s) {
                    w2ok = 0;
                    PR_ERR("W2 POMO FAIL run state st=%d phase=%d remain=%u", (int)ps.st,
                           (int)ps.phase, (unsigned)ps.remain_s);
                }
                pomo_giveup(); /* mute 中不记账；JSON 写盘路径由真实放弃人工验证 */
                /* giveup 是异步请求标志（worker 200ms 一拍消化）：固定 sleep 有
                 * 竞态——该拍延迟未消化就 unmute，随后 __stats_add(false,0) 把
                 * 探针放弃记入真实统计。循环等 IDLE（带上限）再 unmute（审查一般项 2） */
                uint32_t wait_ms = 0;
                (void)pomo_status(&ps);
                while (POMO_ST_IDLE != ps.st && wait_ms < 3000) {
                    tal_system_sleep(100);
                    wait_ms += 100;
                    (void)pomo_status(&ps);
                }
                PR_NOTICE("W2 POMO after giveup busy=%d st=%d wait=%ums", pomo_busy() ? 1 : 0,
                          (int)ps.st, (unsigned)wait_ms);
                if (POMO_ST_IDLE != ps.st) {
                    w2ok = 0;
                    PR_ERR("W2 POMO FAIL giveup not idle st=%d", (int)ps.st);
                }
                pomo_stats_mute(false); /* 务必恢复：之后真实会话正常记账 */
            }
        }

        /* --- 7.4 铃声通道：audio_app_play_extern + rec_pending（v0.10 新增量） --- */
        if (audio_app_ready()) {
            /* P3 段刚录了 2s 未保存：pending 必须为 true（S3 守卫核心语义） */
            if (!audio_app_rec_pending()) {
                w2ok = 0;
                PR_ERR("W2 AUDIO FAIL rec_pending=0 (P3 rec unsaved, flag lost)");
            } else {
                PR_NOTICE("W2 AUDIO rec_pending=1 (P3 rec unsaved, guard active)");
            }

            /* 参数守卫：NULL / 超长必须拒 */
            if (OPRT_INVALID_PARM != audio_app_play_extern(NULL, 100) ||
                OPRT_INVALID_PARM != audio_app_play_extern((const uint8_t *)"x",
                                                           AUDIO_APP_MAX_BYTES + 1)) {
                w2ok = 0;
                PR_ERR("W2 AUDIO FAIL play_extern parm guard");
            }

            {
                uint8_t *pcm = (uint8_t *)tal_psram_malloc(16000); /* 0.5s 16k/16bit */

                if (NULL == pcm) {
                    w2env++;
                    PR_NOTICE("W2 AUDIO bell SKIP (psram low)");
                } else {
                    int16_t *p = (int16_t *)pcm;
                    int prt;

                    for (int i = 0; i < 8000; i++) {
                        p[i] = ((i / 16) & 1) ? -3000 : 3000; /* 500Hz 方波短哔 */
                    }
                    prt = audio_app_play_extern(pcm, 16000); /* 引擎内 memcpy，须先填充 */
                    if (OPRT_OK != prt) {
                        /* 录音/回放并发占用：环境让路（下一拍重试语义），不算代码失败 */
                        w2env++;
                        PR_NOTICE("W2 AUDIO bell busy rt=%d (recording/playback active)", prt);
                    } else {
                        uint32_t t0 = (uint32_t)tal_system_get_millisecond();

                        if (AUDIO_APP_PLAYING != audio_app_state()) {
                            w2ok = 0;
                            PR_ERR("W2 AUDIO FAIL not PLAYING after play_extern");
                        }
                        while (AUDIO_APP_PLAYING == audio_app_state() &&
                               (uint32_t)(tal_system_get_millisecond() - t0) < 3000) {
                            tal_system_sleep(50);
                        }
                        if (AUDIO_APP_PLAYING == audio_app_state()) {
                            audio_app_stop_play();
                            w2ok = 0;
                            PR_ERR("W2 AUDIO FAIL bell did not finish in 3s");
                        }
                        /* 播放（含 play_extern）不得触碰 pending 标志——S3 修复核心：
                         * 播放残留 bytes 不再让铃声永久静默 */
                        if (!audio_app_rec_pending()) {
                            w2ok = 0;
                            PR_ERR("W2 AUDIO FAIL rec_pending cleared by playback");
                        } else {
                            PR_NOTICE("W2 AUDIO bell played, rec_pending still=1 OK");
                        }
                    }
                    tal_psram_free(pcm);
                }
            }
        } else {
            w2env++;
            PR_NOTICE("W2 AUDIO SKIP (audio not ready)");
        }

        PR_NOTICE("W2 SELFTEST %s (code=%s, env_missing=%d)",
                  !w2ok ? "FAIL" : (w2env ? "PARTIAL" : "PASS"), w2ok ? "ok" : "fail", w2env);
    }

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
        ui_app_launch(UI_APP_ID_TERM);

        lv_vendor_disp_unlock();

        /* r12：改由本文件直接读 KV（selftest_ssh_cfg_load），不再依赖设置页控件 */
        int crt = selftest_ssh_cfg_load(&cfg);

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
                    /* state 仍为 CONNECTING 时 last_error 为空（20 s 自测窗口
                     * 早于内核 TCP 超时，常见于 sshd 不可达 / frp 断开），
                     * 补充 state 文本便于区分"没连上"与"连上被拒" */
                    PR_ERR("P4 SSH FAIL: %s (state=%s)", ssh_client_last_error(),
                           ssh_client_state_text());
                }

                /* 自测结束统一收掉 SSH（close 幂等：IDLE/已退出均安全）。
                 * 修复前 FAIL 路径不 close：sshd 不可达时 ssh_cli 线程带着
                 * CONNECTING 在后台阻塞式重试，残留到 P6 天气探针期间并发
                 * 抢 socket/内存，也给回归观测带来脏状态 */
                ssh_client_close();
            }
        }

        lv_vendor_disp_lock();
        ui_app_launch(UI_APP_ID_CLOCK);
        lv_vendor_disp_unlock();
    }

    PR_NOTICE("P4 MEM sram_free=%d psram_free=%d", tal_system_get_free_heap_size(),
              tal_psram_get_free_heap_size());
    PR_NOTICE("P4 SELFTEST %s", p4ok ? "PASS" : "FAIL");

    /* ================= P6 天气探针（联网才跑，同步阻塞，最坏 ~45-50s） =================
     * INTEGRATION.md §7 原方案：探针内部自己拿 weather 工作锁与工作线程互斥，
     * 严禁放在 lv_vendor_disp_lock 内（外层再持锁可能长阻塞甚至死锁）——
     * 此处 P4 段已解锁，位置安全。 */
    if (NET_APP_ONLINE == net_app_state()) {
        char wnote[96] = {0};
        WEATHER_DATA_T wd;
        int wrt = ui_weather_selftest(wnote, (int)sizeof(wnote));

        if (0 == wrt && weather_client_snapshot(&wd) && wd.valid) {
            PR_NOTICE("P6 WEATHER OK: %dC %s hum=%d%% wind=%dkm days=%d time_sync=%d",
                      wd.cur_temp, wd.cur_desc, wd.cur_hum, wd.cur_wind, wd.daily_n,
                      weather_time_synced() ? 1 : 0);
            /* 内存打点：天气链路跑一轮后的水位（对照 P4 MEM） */
            PR_NOTICE("P6 MEM sram_free=%d psram_free=%d",
                      tal_system_get_free_heap_size(), tal_psram_get_free_heap_size());
        } else {
            PR_ERR("P6 WEATHER FAIL: %s", wnote);
        }
    } else {
        PR_NOTICE("P6 WEATHER SKIP (wifi not online)");
    }

    /* ================= P8 注册表与 close 请求-执行（M2：7 应用 / 5 tab） ================= */
    {
        int p8ok = 1;
        bool req_pending;

        lv_vendor_disp_lock();

        /* 8.1 注册表完整性：desc 非空、tab 映射唯一、RESIDENT 容器已建。
         * legacy_page==-1 的应用跳过 tab/alive 断言（无 tab 是合法形态），
         * RESIDENT 的 -1 应用仍断言独立容器已建，ON_DEMAND 未建属正常。 */
        int tab_owner[UI_PAGE_COUNT] = {0};

        for (int i = 0; i < UI_APP_ID_COUNT; i++) {
            int lp = s_apps[i].legacy_page;

            if (s_apps[i].create == NULL || s_apps[i].name == NULL) {
                p8ok = 0;
                PR_ERR("P8 REGISTRY %d FAIL desc empty", i);
                continue;
            }
            if (lp >= UI_PAGE_COUNT) {
                p8ok = 0;
                PR_ERR("P8 REGISTRY %d FAIL tab out of range %d", i, lp);
                continue;
            }
            if (lp >= 0) {
                tab_owner[lp]++;
                if (s_apps[i].flags & APP_FLAGS_ON_DEMAND) {
                    p8ok = 0;
                    PR_ERR("P8 REGISTRY %d FAIL tab app must be RESIDENT", i);
                }
                if (!ui_app_page_alive(i)) {
                    p8ok = 0;
                    PR_ERR("P8 REGISTRY %d FAIL tab page not built", i);
                }
            } else if (s_apps[i].flags & APP_FLAGS_RESIDENT) {
                if (!s_built[i] || s_app_page[i] == NULL) {
                    p8ok = 0;
                    PR_ERR("P8 REGISTRY %d FAIL resident container not built", i);
                }
            } else {
                /* ON_DEMAND：开机未建属正常，只查 desc */
                PR_NOTICE("P8 REGISTRY %d (%s) on-demand, not built yet", i, s_apps[i].name);
            }
        }
        for (int t = 0; t < UI_PAGE_COUNT; t++) {
            if (tab_owner[t] != 1) {
                p8ok = 0;
                PR_ERR("P8 REGISTRY tab %d FAIL owners=%d (must be 1)", t, tab_owner[t]);
            }
        }
        PR_NOTICE("P8 REGISTRY desc check %s (%d apps / %d tabs)", p8ok ? "OK" : "FAIL",
                  UI_APP_ID_COUNT, UI_PAGE_COUNT);

        /* 8.2 launch 往返内存差值：RESIDENT 只显隐，往返后应回 0（打印数值）。
         * 先空跑一遍 warm-up（首切可能有一次性分配/缓存），测的是第二遍差值；
         * 相机/录音线程异步收尾允许 ≤1 KB 抖动，超差判 FAIL（数值已打印可诊断）。
         * 局限（审查一般项 4）：本段持 disp lock，MEDIA 的相机启动定时器不会
         * 运行，MEDIA 往返实际只测显隐路径；相机启停的内存覆盖由 P3 CAMERA
         * 段（锁外）承担 */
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
            (void)ui_app_launch(UI_APP_ID_CLOCK);
            if (0 != ui_app_launch(i)) {
                p8ok = 0;
                PR_ERR("P8 REGISTRY launch %d FAIL (2nd)", i);
                continue;
            }
            h0 = (uint32_t)tal_system_get_free_heap_size();
            p0 = tal_psram_get_free_heap_size();
            (void)ui_app_launch(UI_APP_ID_CLOCK);
            dh = (int32_t)((int)tal_system_get_free_heap_size() - (int)h0);
            dp = (int32_t)(tal_psram_get_free_heap_size() - p0);
            PR_NOTICE("P8 REGISTRY app=%d tab=%d roundtrip sram%+d psram%+d", i,
                      s_apps[i].legacy_page, dh, dp);
            if (dh > 1024 || dh < -1024 || dp > 1024 || dp < -1024) {
                p8ok = 0;
                PR_ERR("P8 REGISTRY %d FAIL leak sram%+d psram%+d", i, dh, dp);
            }
        }

        /* 8.3 close 请求-执行（RESIDENT 页）：心跳消费后容器必须还在 */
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
        if (!ui_app_page_alive(UI_APP_ID_TERM) || !lv_obj_is_valid(s_app_page[UI_APP_ID_TERM])) {
            p8ok = 0;
            PR_ERR("P8 CLOSE FAIL page gone");
        } else {
            PR_NOTICE("P8 CLOSE exec ok, page alive");
        }
        /* 心跳路径不崩：close 执行后再巡检一遍 5 个 tab */
        for (int t = 0; t < UI_PAGE_COUNT; t++) {
            if (s_tabs[t] == NULL) {
                p8ok = 0;
                PR_ERR("P8 TAB %d FAIL tab=NULL", t);
                continue;
            }
            lv_obj_send_event(s_tabs[t], LV_EVENT_CLICKED, NULL);
            if (ui_app_current_page() != t) {
                p8ok = 0;
                PR_ERR("P8 TAB %d FAIL cur=%d", t, ui_app_current_page());
            }
        }
        if (s_tabs[UI_PAGE_CLOCK] != NULL) {
            lv_obj_send_event(s_tabs[UI_PAGE_CLOCK], LV_EVENT_CLICKED, NULL);
        }
        lv_vendor_disp_unlock();

        /* 8.4 ON_DEMAND 显式销毁路径（v0.11 新增三项 + v0.12 新增两项；
         * wip_wave2b INTEGRATION §4.4 的用例按当前注册表适配）：close 请求 →
         * 心跳 destroy → 再 launch 重建。ps0 在 close 请求前取（应用仍建着）、
         * ps1 在重建并回到时钟页后取：差值覆盖 destroy（释放）+ create（重分配）
         * 整条路径，判定同 8.2 的 1KB 容差。8.2 的 launch 往返全程不经过
         * destroy（测的是复用无泄漏），本条补销毁路径；DL/POMO 的销毁路径
         * v0.10 已交付，SLEEP 的 destroy 只停噪音（128KB 噪音块/铃常驻不 free，
         * 归属模块进程级——差值恒 ≈0），KITCHEN 的 destroy 在无活动会话时
         * kitchen_deinit 释放铃缓冲、重建时重分配（差值 ≈0） */
        {
            static const int od_ids[] = {UI_APP_ID_MEMO, UI_APP_ID_BOOK, UI_APP_ID_NOTE,
                                         UI_APP_ID_SLEEP, UI_APP_ID_KITCHEN, UI_APP_ID_RECORDER};
            int i;

            for (i = 0; i < (int)(sizeof(od_ids) / sizeof(od_ids[0])); i++) {
                int id = od_ids[i];
                int32_t ps0 = 0;
                int32_t ps1 = 0;

                lv_vendor_disp_lock();
                if (0 != ui_app_close(id)) {
                    p8ok = 0;
                    PR_ERR("P8 CLOSE %d FAIL request rejected", id);
                }
                ps0 = (int32_t)tal_psram_get_free_heap_size();
                lv_vendor_disp_unlock();

                tal_system_sleep(1500); /* 等 1s 心跳消费（sleep 不持 disp_lock） */

                lv_vendor_disp_lock();
                if (ui_app_page_alive(id)) {
                    p8ok = 0;
                    PR_ERR("P8 CLOSE %d FAIL page still alive after heartbeat", id);
                }
                if (0 != ui_app_launch(id)) {
                    p8ok = 0;
                    PR_ERR("P8 CLOSE %d FAIL relaunch", id);
                }
                (void)ui_app_launch(UI_APP_ID_CLOCK);
                ps1 = (int32_t)tal_psram_get_free_heap_size();
                PR_NOTICE("P8 CLOSE app=%d (%s) destroy+relaunch psram%+d", id, s_apps[id].name,
                          ps1 - ps0);
                if (ps1 - ps0 > 1024 || ps1 - ps0 < -1024) {
                    p8ok = 0;
                    PR_ERR("P8 CLOSE %d FAIL leak psram%+d", id, ps1 - ps0);
                }
                lv_vendor_disp_unlock();
            }
        }

        PR_NOTICE("P8 SELFTEST %s", p8ok ? "PASS" : "FAIL");
    }

    /* ================= P9 wave2b 探针（备忘录 + 电子书端到端，数据层） =================
     * wip_wave2b INTEGRATION §7 方案适配（M2 后自测在 ui_app.c 内，探针纪律不变）：
     * 全程只调数据层 API（voice_memo_* / ebook_* / 文件 IO），绝不持
     * lv_vendor_disp_lock——本段有 2s sleep 与最长 5s 轮询，持锁会饿死渲染与
     * 1s 心跳（close 执行、息屏 tick 全堵死）。TF 不可用时整段 SKIP（PARTIAL，
     * 不算 FAIL，同 P3 hw_missing 口径）。探针文件/断点 kv 用完即清，不污染真机
     * 数据（备忘录列表回到基线条数，books/ 不留测试书）。
     * 前置：P8 段的 NOTE launch 可能把 voice_memo 目录上下文留在 family/，
     * P9.1 先显式纠偏回 memo/（dir_set 快路径 no-op）。 */
    {
        int p9ok = 1;
        int p9env = 0;

        if (FS_APP_STORAGE_TF != fs_app_storage() || !audio_app_ready()) {
            p9env++;
            PR_NOTICE("P9 SELFTEST SKIP (no TF or audio not ready)");
        } else {
            char name[32] = {0};
            int n0 = 0;
            int n1 = 0;
            int n2 = 0;
            uint32_t b0 = 0;
            uint32_t b1 = 0;
            int rt = 0;

            /* --- P9.1 备忘录：录 2s → 落盘 → 列表 → 回放 → 删除 全链路 --- */
            (void)voice_memo_dir_set(VOICE_MEMO_DIR_MEMO); /* 目录纠偏（见段注释） */
            (void)voice_memo_init();
            if (0 != voice_memo_refresh(s_probe_items, 64, &n0, &b0)) {
                p9ok = 0;
                PR_ERR("P9 MEMO FAIL baseline refresh");
            }
            if (0 != audio_app_start_rec()) {
                p9ok = 0;
                PR_ERR("P9 MEMO FAIL rec start");
            }
            tal_system_sleep(2000);
            rt = voice_memo_rec_stop_save(name, sizeof(name));
            if (0 != rt || '\0' == name[0]) {
                p9ok = 0;
                PR_ERR("P9 MEMO FAIL rec_stop_save rt=%d name='%s'", rt, name);
            } else {
                PR_NOTICE("P9 MEMO saved %s", name);
                rt = voice_memo_refresh(s_probe_items, 64, &n1, &b1);
                if (0 != rt || n1 != n0 + 1 || b1 <= b0) {
                    p9ok = 0;
                    PR_ERR("P9 MEMO FAIL list n0=%d n1=%d b0=%u b1=%u", n0, n1, (unsigned)b0,
                           (unsigned)b1);
                }
                rt = voice_memo_play_open(name);
                if (0 != rt || AUDIO_APP_PLAYING != audio_app_state()) {
                    p9ok = 0;
                    PR_ERR("P9 MEMO FAIL play_open rt=%d st=%d", rt, (int)audio_app_state());
                } else {
                    tal_system_sleep(500); /* 播 0.5s 后停 */
                    voice_memo_play_stop();
                    PR_NOTICE("P9 MEMO play/stop ok");
                }
                rt = voice_memo_delete(name);
                if (0 != rt) {
                    p9ok = 0;
                    PR_ERR("P9 MEMO FAIL delete rt=%d", rt);
                }
                (void)voice_memo_refresh(s_probe_items, 64, &n2, NULL);
                if (n2 != n0) {
                    p9ok = 0;
                    PR_ERR("P9 MEMO FAIL cleanup n0=%d n2=%d", n0, n2);
                } else {
                    PR_NOTICE("P9 MEMO chain ok (baseline n=%d)", n0);
                }
            }

            /* --- P9.2 电子书：生成测试书 → 分页边界 → 断点续读 --- */
            {
                static char s_probe_page[EBOOK_PAGE_TEXT_MAX]; /* 渲染输出缓冲（1KB，放静态防栈溢） */
                char path[160];
                TUYA_FILE fb = NULL;
                EBOOK_INFO_T info;
                int k = 0;
                int nl = 0;
                int len = 0;
                bool eof = false;

                tkl_fs_mkdir_r(EBOOK_BOOKS_DIR);
                snprintf(path, sizeof(path), "%s/p9_probe.txt", EBOOK_BOOKS_DIR);

                /* 测试书（~29KB，内容按用例分段）：
                 *  a. 前 22 行 = 两个"17 汉字 × 11 行"整页（列满+行满同时触发的页
                 *     边界；断言第 1 页渲染出 11 行 = 11 个 '\n'）
                 *  b. 8191 字节 ASCII 前缀 + 3 字节汉字：多字节字符恰跨 8KB 扫描
                 *     块边界（__u8_len 数据不足 → 补块续判路径）
                 *  c. CRLF / 行内 LF / 孤立 CR 混排 + 4 字节 UTF-8 emoji 行
                 *  d. 中文 \r\n 尾段填充到 ~29KB（>6 页，供断点续读跳页用例） */
                fb = tal_fopen(path, "w");
                if (NULL == fb) {
                    p9ok = 0;
                    PR_ERR("P9 BOOK FAIL open %s", path);
                } else {
                    char ln[56];

                    /* a 段：'页'(U+9875, 3B) × 17 + '\n' = 52B/行 × 22 行 */
                    for (k = 0; k < EBOOK_COLS_PER_ROW; k++) {
                        memcpy(ln + k * 3, "\xE9\xA1\xB5", 3);
                    }
                    ln[EBOOK_COLS_PER_ROW * 3] = '\n';
                    for (k = 0; k < 22; k++) {
                        tal_fwrite(ln, EBOOK_COLS_PER_ROW * 3 + 1, fb);
                    }

                    /* b 段：填到 8191 字节（22×52=1144 起，写 7047 个 'a'） */
                    {
                        static char abuf[256];

                        int left = 8191 - 22 * (EBOOK_COLS_PER_ROW * 3 + 1);

                        memset(abuf, 'a', sizeof(abuf));
                        while (left > 0) {
                            int chunk = (left > (int)sizeof(abuf)) ? (int)sizeof(abuf) : left;

                            tal_fwrite(abuf, chunk, fb);
                            left -= chunk;
                        }
                    }
                    /* 汉(U+6C49, 3B)：起点恰为 8191 → 跨 8192 块界 + 行尾 '\n' */
                    tal_fwrite("\xE6\xB1\x89\n", 4, fb);

                    /* c 段：换行混排 + 4 字节 emoji(U+1F600) */
                    tal_fwrite("短句一\r\n短句二\n短句三\r短句四\xF0\x9F\x98\x80收\n", 48, fb);

                    /* d 段：11 汉字 + \r\n = 35B/行 × 600 行 */
                    for (k = 0; k < 600; k++) {
                        tal_fwrite("中文内容行，测试分页。\r\n", 35, fb);
                    }
                    tal_fclose(fb);

                    /* 开书 → 等 READY（引擎线程扫页表，最多等 5s） */
                    if (0 != ebook_open(path)) {
                        p9ok = 0;
                        PR_ERR("P9 BOOK FAIL open req");
                    } else {
                        for (k = 0; k < 50; k++) {
                            ebook_snapshot(&info);
                            if (EBOOK_ST_READY == info.st || EBOOK_ST_ERROR == info.st ||
                                EBOOK_ST_UNSUPPORTED == info.st) {
                                break;
                            }
                            tal_system_sleep(100);
                        }
                        if (EBOOK_ST_READY != info.st || info.total_pages <= 1) {
                            p9ok = 0;
                            PR_ERR("P9 BOOK FAIL ready st=%d pages=%d", (int)info.st,
                                   info.total_pages);
                        } else {
                            PR_NOTICE("P9 BOOK ready %u bytes -> %d pages", (unsigned)info.file_size,
                                      info.total_pages);
                            /* 分页边界：第 1 页 = 第二个整页，渲染 11 行 = 11 个 '\n' */
                            if (0 != ebook_page_goto(1) ||
                                0 != ebook_render(s_probe_page, sizeof(s_probe_page), &len, &eof)) {
                                p9ok = 0;
                                PR_ERR("P9 BOOK FAIL render page 1");
                            } else {
                                for (nl = 0, k = 0; s_probe_page[k] != '\0'; k++) {
                                    if ('\n' == s_probe_page[k]) {
                                        nl++;
                                    }
                                }
                                if (11 != nl || eof || len != 11 * (EBOOK_COLS_PER_ROW * 3 + 1)) {
                                    p9ok = 0;
                                    PR_ERR("P9 BOOK FAIL page boundary nl=%d eof=%d len=%d", nl, eof,
                                           len);
                                }
                            }
                            /* 尾页渲染不越界且 eof */
                            if (0 != ebook_page_goto(info.total_pages - 1) ||
                                0 != ebook_render(s_probe_page, sizeof(s_probe_page), &len, &eof) ||
                                !eof) {
                                p9ok = 0;
                                PR_ERR("P9 BOOK FAIL last page eof=%d", eof);
                            }
                            /* 断点续读：跳第 5 页存断点 → 关书 → 重开恢复 */
                            if (0 != ebook_page_goto(5) || 0 != ebook_pos_save(NULL)) {
                                p9ok = 0;
                                PR_ERR("P9 BOOK FAIL goto/pos_save page 5");
                            }
                            (void)ebook_close();
                            if (0 != ebook_open(path)) {
                                p9ok = 0;
                                PR_ERR("P9 BOOK FAIL reopen req");
                            } else {
                                for (k = 0; k < 50; k++) {
                                    ebook_snapshot(&info);
                                    if (EBOOK_ST_READY == info.st || EBOOK_ST_ERROR == info.st) {
                                        break;
                                    }
                                    tal_system_sleep(100);
                                }
                                if (EBOOK_ST_READY != info.st || !info.resumed || 5 != info.cur_page) {
                                    p9ok = 0;
                                    PR_ERR("P9 BOOK FAIL resume st=%d resumed=%d page=%d",
                                           (int)info.st, info.resumed, info.cur_page);
                                } else {
                                    PR_NOTICE("P9 BOOK resume ok -> page 5");
                                }
                            }
                            (void)ebook_close();
                        }
                    }
                }

                /* 清理：删测试书 + 删断点 kv（key 规则 = ebook_pos_<书名
                 * FNV-1a 32bit 8 位十六进制>，与 ebook.c __pos_key 一致）。
                 * 放在 open 的 if-else 之外：首开失败时也不能把 p9_probe.txt
                 * 留在用户书库里（审查一般项 1，对齐 P9.3 的自清纪律） */
                tal_fs_remove(path);
                {
                    const char *bn = "p9_probe.txt";
                    char key[32];
                    uint32_t h = 2166136261u;

                    for (; *bn != '\0'; bn++) {
                        h ^= (uint8_t)*bn;
                        h *= 16777619u;
                    }
                    snprintf(key, sizeof(key), "ebook_pos_%08x", (unsigned)h);
                    (void)tal_kv_del(key);
                }

                /* --- P9.3 编码不支持：GBK 字节串开书必须报 UNSUPPORTED --- */
                snprintf(path, sizeof(path), "%s/p9_gbk.txt", EBOOK_BOOKS_DIR);
                fb = tal_fopen(path, "w");
                if (NULL == fb) {
                    p9ok = 0;
                    PR_ERR("P9 BOOK FAIL open %s", path);
                } else {
                    static uint8_t gbk[4] = {0xC4, 0xE3, 0xBA, 0xC3}; /* "你好" GBK（tal_fwrite 收 void*，不能 const） */

                    for (k = 0; k < 512; k++) {
                        tal_fwrite(gbk, 4, fb);
                    }
                    tal_fclose(fb);

                    if (0 != ebook_open(path)) {
                        p9ok = 0;
                        PR_ERR("P9 BOOK FAIL gbk open req");
                    } else {
                        for (k = 0; k < 30; k++) {
                            ebook_snapshot(&info);
                            if (EBOOK_ST_UNSUPPORTED == info.st || EBOOK_ST_READY == info.st ||
                                EBOOK_ST_ERROR == info.st) {
                                break;
                            }
                            tal_system_sleep(100);
                        }
                        if (EBOOK_ST_UNSUPPORTED != info.st) {
                            p9ok = 0;
                            PR_ERR("P9 BOOK FAIL gbk st=%d (expect UNSUPPORTED)", (int)info.st);
                        } else {
                            PR_NOTICE("P9 BOOK gbk unsupported ok");
                        }
                        (void)ebook_close();
                    }
                    tal_fs_remove(path);
                }
            }

            PR_NOTICE("P9 SELFTEST %s (code=%s, env_missing=%d)",
                      !p9ok ? "FAIL" : (p9env ? "PARTIAL" : "PASS"), p9ok ? "ok" : "fail", p9env);
        }
    }

    /* ================= P9b wave3 探针（留言机数据层 + 目录隔离） =================
     * wip_wave3 INTEGRATION §11 方案适配，纪律同 P9（全程数据层 API、不持
     * lv_vendor_disp_lock、TF 不可用整段 SKIP）。收听簿记会写未听标记 kv
     * "family_heard_last"：探针前备份、结束后恢复，真实红点状态零污染。
     * P9b.2 的断言按审查修复后的实现语义锁定（§5.4）：删除 last-heard 条目
     * kv 不改指 → 对"只剩听过的条目"误报一次红点（已接受语义，非 bug）。 */
    {
        int p9bok = 1;
        int p9benv = 0;

        if (FS_APP_STORAGE_TF != fs_app_storage() || !audio_app_ready()) {
            p9benv++;
            PR_NOTICE("P9b SELFTEST SKIP (no TF or audio not ready)");
        } else {
            char nA[32] = {0};
            char nB[32] = {0};
            int n0 = 0;
            int n1 = 0;
            int mn0 = -1;
            int mn = -1;
            uint32_t b0 = 0;
            uint32_t b1 = 0;
            int rt = 0;
            bool had_kv = false;
            char h0[32] = {0};

            /* 备份未听标记 kv（探针不污染真实红点状态，见段注释） */
            {
                uint8_t *hv = NULL;
                size_t hn = 0;

                had_kv = (0 == tal_kv_get("family_heard_last", &hv, &hn));
                if (had_kv) {
                    size_t cp = (hn < sizeof(h0) - 1) ? hn : (sizeof(h0) - 1);

                    memcpy(h0, hv, cp);
                    h0[cp] = '\0';
                }
                if (NULL != hv) {
                    tal_kv_free(hv);
                }
            }

            /* P9b.3 目录隔离的对照基线：memo/ 条数（先纠偏回 memo/ 再计数，
             * dir_set 录音中会拒绝——本段起点必不在录音） */
            (void)voice_memo_dir_set(VOICE_MEMO_DIR_MEMO);
            (void)voice_memo_init();
            (void)voice_memo_refresh(s_probe_items, 64, &mn0, NULL);

            /* --- P9b.1 录 2s → 落盘（含提示音） → 红点 → 回放清红点 → 删除 --- */
            if (0 != family_note_init()) {
                p9bok = 0;
                PR_ERR("P9b NOTE FAIL init");
            } else if (0 != family_note_refresh(s_probe_items, 64, &n0, &b0)) {
                p9bok = 0;
                PR_ERR("P9b NOTE FAIL baseline refresh");
            } else if (0 != audio_app_start_rec()) {
                p9bok = 0;
                PR_ERR("P9b NOTE FAIL rec start");
            } else {
                tal_system_sleep(2000);
                rt = family_note_rec_stop_save(nA, sizeof(nA));
                if (0 != rt || '\0' == nA[0]) {
                    p9bok = 0;
                    PR_ERR("P9b NOTE FAIL rec_stop_save rt=%d name='%s'", rt, nA);
                } else {
                    /* 提示音 0.3s：等它播完再收听，避免 play_open 撞 PLAYING
                     * （20/40ms 退避 < 0.3s，靠 sleep 让路比重试次数堆叠直观） */
                    tal_system_sleep(400);
                    rt = family_note_refresh(s_probe_items, 64, &n1, &b1);
                    if (0 != rt || n1 != n0 + 1 || b1 <= b0) {
                        p9bok = 0;
                        PR_ERR("P9b NOTE FAIL list n0=%d n1=%d b0=%u b1=%u", n0, n1, (unsigned)b0,
                               (unsigned)b1);
                    }
                    if (!family_note_has_unheard()) {
                        p9bok = 0;
                        PR_ERR("P9b NOTE FAIL unheard=0 (new note should flag)");
                    }
                    rt = family_note_play_open(nA);
                    if (0 != rt || AUDIO_APP_PLAYING != audio_app_state()) {
                        p9bok = 0;
                        PR_ERR("P9b NOTE FAIL play_open rt=%d st=%d", rt, (int)audio_app_state());
                    } else {
                        tal_system_sleep(500);
                        family_note_play_stop();
                        if (family_note_has_unheard()) {
                            p9bok = 0;
                            PR_ERR("P9b NOTE FAIL unheard=1 after listen");
                        } else {
                            PR_NOTICE("P9b NOTE rec/flag/listen/clear ok");
                        }
                    }
                    rt = family_note_delete(nA);
                    if (0 != rt) {
                        p9bok = 0;
                        PR_ERR("P9b NOTE FAIL delete rt=%d", rt);
                    }
                    (void)family_note_refresh(s_probe_items, 64, &n1, NULL);
                    if (n1 != n0) {
                        p9bok = 0;
                        PR_ERR("P9b NOTE FAIL cleanup n0=%d n1=%d", n0, n1);
                    }
                }
            }

            /* --- P9b.2 未听标记簿记：录 A、B 两条，单 kv 无条件记账语义 --- */
            if (p9bok && 0 == audio_app_start_rec()) {
                tal_system_sleep(2000);
                rt = family_note_rec_stop_save(nA, sizeof(nA));
                if (0 != rt) {
                    p9bok = 0;
                    PR_ERR("P9b NOTE FAIL save A rt=%d", rt);
                } else {
                    tal_system_sleep(400); /* 提示音让路（同 P9b.1） */
                    (void)family_note_refresh(s_probe_items, 64, NULL, NULL);
                    if (!family_note_has_unheard()) {
                        p9bok = 0;
                        PR_ERR("P9b NOTE FAIL A unheard=0");
                    }
                    if (0 != family_note_play_open(nA)) {
                        p9bok = 0;
                        PR_ERR("P9b NOTE FAIL play A");
                    } else {
                        tal_system_sleep(500);
                        family_note_play_stop();
                        if (family_note_has_unheard()) {
                            p9bok = 0;
                            PR_ERR("P9b NOTE FAIL heard A not cleared");
                        }
                    }
                    /* 录第二条 B：最新=B != heard=A → 红点亮（听旧的不清最新） */
                    if (0 != audio_app_start_rec()) {
                        p9bok = 0;
                        PR_ERR("P9b NOTE FAIL rec start B");
                    } else {
                        tal_system_sleep(2000);
                        rt = family_note_rec_stop_save(nB, sizeof(nB));
                        if (0 != rt) {
                            p9bok = 0;
                            PR_ERR("P9b NOTE FAIL save B rt=%d", rt);
                        } else {
                            tal_system_sleep(400);
                            (void)family_note_refresh(s_probe_items, 64, NULL, NULL);
                            if (!family_note_has_unheard()) {
                                p9bok = 0;
                                PR_ERR("P9b NOTE FAIL B unheard=0 (latest B != heard A)");
                            }
                            if (0 != family_note_play_open(nB)) {
                                p9bok = 0;
                                PR_ERR("P9b NOTE FAIL play B");
                            } else {
                                tal_system_sleep(500);
                                family_note_play_stop();
                                if (family_note_has_unheard()) {
                                    p9bok = 0;
                                    PR_ERR("P9b NOTE FAIL heard B not cleared");
                                }
                            }
                            /* 删 last-heard(B)：kv 不改指 → latest=A != heard=B →
                             * 红点误报一次（§5.4 已接受语义，断言锁定实现行为） */
                            if (0 != family_note_delete(nB)) {
                                p9bok = 0;
                                PR_ERR("P9b NOTE FAIL delete B");
                            } else if (!family_note_has_unheard()) {
                                p9bok = 0;
                                PR_ERR("P9b NOTE FAIL stale-kv semantics changed (expect one "
                                       "misreport)");
                            }
                            /* 删 A → 目录空：latest 清空短路 → 红点灭 */
                            if (0 != family_note_delete(nA)) {
                                p9bok = 0;
                                PR_ERR("P9b NOTE FAIL delete A");
                            }
                            (void)family_note_refresh(s_probe_items, 64, &n1, NULL);
                            if (n1 != n0 || family_note_has_unheard()) {
                                p9bok = 0;
                                PR_ERR("P9b NOTE FAIL cleanup n0=%d n1=%d unheard=%d", n0, n1,
                                       family_note_has_unheard() ? 1 : 0);
                            } else {
                                PR_NOTICE("P9b NOTE bookkeeping ok (baseline n=%d)", n0);
                            }
                        }
                    }
                }
            } else if (p9bok) {
                p9bok = 0;
                PR_ERR("P9b NOTE FAIL rec start A");
            }

            /* --- P9b.3 目录隔离：留言机录过之后 memo/ 零串扰 ---
             * 先 voice_memo_init（dir_set 复位 s_inited，memo/ 若本次开机从未建过
             * 则补建，否则 refresh 读不到目录误报），再比对基线条数 */
            (void)voice_memo_dir_set(VOICE_MEMO_DIR_MEMO);
            (void)voice_memo_init();
            (void)voice_memo_refresh(s_probe_items, 64, &mn, NULL);
            if (mn != mn0) {
                p9bok = 0;
                PR_ERR("P9b NOTE FAIL dir cross: memo n0=%d now=%d", mn0, mn);
            } else {
                PR_NOTICE("P9b NOTE dir isolation ok (memo n=%d)", mn);
            }
            /* 收尾回到 family/ 上下文（wave3 §11 意图；family_note_init 在 s_inited
             * 已置位时早退不切目录，这里显式 dir_set + init） */
            (void)voice_memo_dir_set(FAMILY_NOTE_DIR);
            (void)voice_memo_init();
            (void)family_note_refresh(s_probe_items, 64, &n1, NULL);
            if (n1 != n0) {
                p9bok = 0;
                PR_ERR("P9b NOTE FAIL family n0=%d now=%d", n0, n1);
            }

            /* 探针收尾：恢复未听标记 kv + 复位留言机数据层（清内存 heard 缓存/
             * 释放提示音与回放缓冲，下次进留言机页从恢复后的 kv 重建） */
            if (had_kv) {
                (void)tal_kv_set("family_heard_last", (const uint8_t *)h0, strlen(h0));
            } else {
                (void)tal_kv_del("family_heard_last");
            }
            family_note_deinit();

            PR_NOTICE("P9b SELFTEST %s (code=%s, env_missing=%d)",
                      !p9bok ? "FAIL" : (p9benv ? "PARTIAL" : "PASS"), p9bok ? "ok" : "fail",
                      p9benv);
        }
    }

    /* ================= P9c wave3b 探针（睡眠盒：白噪音 0.5s 合成块提交+撤） =================
     * wip_wave3b INTEGRATION §8 P9c 方案适配（v0.12 收窄为数据层链路探针）：
     * 全程只调数据层 API、不持 lv_vendor_disp_lock（有 500ms sleep，持锁会饿死
     * 渲染与 1s 心跳）。音频忙（录音/回放/未落盘录音）属环境让路 = PARTIAL
     * （守卫语义成立即通过，不算代码失败）；本段无文件 IO，TF 门控不适用。
     * 渐亮/响铃/睡前模式涉及背光与真机听感，留人工回归（见 v0.12 回归清单），
     * 探针不碰闹钟 KV（防 RAMP 突然爬背光/污染用户晨闹钟）。 */
    {
        int p9cok = 1;
        int p9cenv = 0;

        if (!audio_app_ready()) {
            p9cenv++;
            PR_NOTICE("P9c SELFTEST SKIP (audio not ready)");
        } else {
            SLP_STATUS_T st;
            SLP_NOISE_TYPE_E saved_type = SLP_NOISE_RAIN;

            if (0 != sleepbox_init()) { /* 幂等（P8 8.2/8.4 可能已建） */
                p9cok = 0;
                PR_ERR("P9c SLP FAIL init");
            } else if (!sleepbox_status(&st) || SLP_ST_IDLE != st.st) {
                /* 真实闹钟恰在渐亮/响铃中：噪音请求会被线程拒收（闹钟优先），
                 * 探针结果不可判——按环境让路 PARTIAL */
                p9cenv++;
                PR_NOTICE("P9c SLP SKIP (alarm session active st=%d)",
                          sleepbox_status(&st) ? (int)st.st : -1);
            } else {
                saved_type = st.noise_type; /* 探针后恢复用户的白噪音类型 KV */

                /* P9c.1 雨声 0.5s：提交（128KB 合成块经 play_extern 出声）→ 撤 */
                sleepbox_noise_start(SLP_NOISE_RAIN);
                tal_system_sleep(500);
                (void)sleepbox_status(&st);
                if (!st.noise_on) {
                    p9cok = 0;
                    PR_ERR("P9c SLP FAIL noise_on=0 (start request lost)");
                } else if (st.noise_blocked) {
                    p9cenv++; /* 音频被录音/回放/未落盘录音占用：让路重试语义成立 */
                    PR_NOTICE("P9c SLP noise blocked (audio busy), guard ok");
                } else if (AUDIO_APP_PLAYING != audio_app_state()) {
                    p9cok = 0;
                    PR_ERR("P9c SLP FAIL submitted but st=%d", (int)audio_app_state());
                } else {
                    PR_NOTICE("P9c SLP noise submit ok (PLAYING)");
                }
                sleepbox_noise_stop();
                tal_system_sleep(300); /* 请求标志线程下一拍（100ms）消化 */
                (void)sleepbox_status(&st);
                if (st.noise_on) {
                    p9cok = 0;
                    PR_ERR("P9c SLP FAIL noise still on after stop");
                } else {
                    PR_NOTICE("P9c SLP noise withdraw ok");
                }

                sleepbox_set_noise_type(saved_type); /* 恢复 slp_noise KV */
            }
            PR_NOTICE("P9c SELFTEST %s (code=%s, env_missing=%d)",
                      !p9cok ? "FAIL" : (p9cenv ? "PARTIAL" : "PASS"), p9cok ? "ok" : "fail",
                      p9cenv);
        }
    }

    /* ================= P9d wave3b 探针（厨房计时：双路并行 + 取消 + 记账静默） =================
     * wip_wave3b INTEGRATION §8 P9d 方案适配：响铃要等 60s+、留给人工回归，
     * 探针跑 3s 快速计时——双路启动、剩余秒反算递减、取消回 IDLE。
     * kitchen 原无记账静默机制，v0.12 集成时新增 kitchen_stats_mute（pomo_
     * stats_mute 同款，见 kitchen.h）：常用时长 KV（ktc_h0..2）跨重启持久化，
     * "探针后清理"要同时回滚内存与 KV 两条路，mute 一处开关更省且与 pomo
     * 模式对齐——探针后比对常用时长记忆零变化。锁区外（有 3s sleep）；
     * 本段无文件 IO，TF 门控不适用。 */
    {
        int p9dok = 1;
        int p9denv = 0;

        kitchen_init(); /* 幂等；若页面已建（P8 8.4 relaunch 过）模块必已 init */
        {
            KTC_TIMER_T lanes[KTC_TIMER_MAX];
            /* v0.12 审查建议项：快照缓冲先清零。kitchen_recent 现行实现全量
             * 填 KTC_RECENT_N（kitchen.c，非报告所称"只填前 n 项"），但探针
             * (void) 忽略返回值——防御其提前 return -1 或未来改为只填 n 项时
             * memcmp(sizeof) 读未初始化尾 */
            uint32_t rec0[KTC_RECENT_N] = {0};
            uint32_t rec1[KTC_RECENT_N] = {0};
            int rec0_n = 0;
            int rec1_n = 0;

            if (kitchen_busy()) {
                /* 用户真实计时/响铃进行中：探针不掺和 */
                p9denv++;
                PR_NOTICE("P9d KTC SKIP (busy session running)");
            } else {
                (void)kitchen_recent(0, rec0, &rec0_n); /* 基线快照 */

                kitchen_stats_mute(true); /* 探针期间不记账不写 KV */
                kitchen_start(0, 1, "探针A");
                kitchen_start(1, 2, "探针B");
                tal_system_sleep(3000); /* 3s：模块级 1s tick 跑 3 拍 */
                (void)kitchen_status(lanes);
                if (KTC_ST_RUN != lanes[0].st || KTC_ST_RUN != lanes[1].st) {
                    p9dok = 0;
                    PR_ERR("P9d KTC FAIL st0=%d st1=%d", (int)lanes[0].st, (int)lanes[1].st);
                } else if (lanes[0].remain_s > 59 || lanes[1].remain_s > 119) {
                    /* 剩余 = ceil((end_ms-now)/1000) 反算：3s 后必须已递减 */
                    p9dok = 0;
                    PR_ERR("P9d KTC FAIL remain0=%u remain1=%u (expect decreased)",
                           (unsigned)lanes[0].remain_s, (unsigned)lanes[1].remain_s);
                } else {
                    PR_NOTICE("P9d KTC dual-run ok remain0=%us remain1=%us",
                              (unsigned)lanes[0].remain_s, (unsigned)lanes[1].remain_s);
                }
                kitchen_cancel(1);
                (void)kitchen_status(lanes);
                if (KTC_ST_IDLE != lanes[1].st) {
                    p9dok = 0;
                    PR_ERR("P9d KTC FAIL cancel st1=%d", (int)lanes[1].st);
                }
                kitchen_cancel(0);
                (void)kitchen_status(lanes);
                if (KTC_ST_IDLE != lanes[0].st || kitchen_busy() ||
                    0 != kitchen_ring_count()) {
                    p9dok = 0;
                    PR_ERR("P9d KTC FAIL cleanup st0=%d busy=%d ring=%d", (int)lanes[0].st,
                           kitchen_busy() ? 1 : 0, kitchen_ring_count());
                } else {
                    PR_NOTICE("P9d KTC cancel/cleanup ok");
                }

                (void)kitchen_recent(0, rec1, &rec1_n);
                kitchen_stats_mute(false); /* 务必恢复：真实计时正常记账 */
                if (rec1_n != rec0_n || 0 != memcmp(rec0, rec1, sizeof(rec0))) {
                    p9dok = 0;
                    PR_ERR("P9d KTC FAIL recent polluted n0=%d n1=%d", rec0_n, rec1_n);
                } else {
                    PR_NOTICE("P9d KTC recent untouched ok (n=%d)", rec0_n);
                }
                /* 收尾不 kitchen_deinit：kitchen 页此时已建（P8 8.4 relaunch），
                 * 模块 timer 属"页面在用"状态，deinit 会让已建页失去 tick；
                 * 0 会话的空转 timer 与"页面开着但没计时"的正常态一致 */
            }
        }
        PR_NOTICE("P9d SELFTEST %s (code=%s, env_missing=%d)",
                  !p9dok ? "FAIL" : (p9denv ? "PARTIAL" : "PASS"), p9dok ? "ok" : "fail",
                  p9denv);
    }

    /* P5 不再在开机时自动连接：VNC 目标由用户在配置页 CFG 里填写并存 tal_kv，
     * 需要时手动点 CONN 发起。这样正式固件不带任何硬编码凭据。 */
}
