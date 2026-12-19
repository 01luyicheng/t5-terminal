/**
 * @file ui_app.h
 * @brief M2 主界面：状态栏 / 5 固定标签栏 / 应用注册表 / 自测
 * （v0.12：注册表 14 应用 = 7 RESIDENT + 7 ON_DEMAND（下载/番茄钟/备忘录/
 *   电子书/留言机/睡眠盒/厨房计时器，尾部两批 wip_wave3b））
 *
 * M1 重构：页面管理由硬编码 if 链改为 s_apps[] 注册表；close 走"请求-执行"
 * （任意线程置标志，1s 心跳在 LVGL 线程执行 hide/destroy）。
 *
 * M2 收敛：
 *   - 标签栏固定 5 个 tab：时钟 / 终端 / 远程 / 应用 / 配置（tab 页容器只有 5 个）；
 *   - 原 HOME 换壳为时钟页（天气时钟，见 ui_weather.c）；媒体、文件降级为启动器
 *     格子入口，但对象保持 RESIDENT 常驻——相机 YUV 双缓冲 230KB 等大块内存的
 *     "建一次反复显隐"语义不可破坏；它们建在独立常驻容器（不占 tab 槽，HIDDEN）；
 *   - 新增启动器页（ui_launcher.c，tab 3"应用"）；
 *   - 出现"没有旧页的应用"：desc.legacy_page = -1，进入只能走 ui_app_launch()。
 *
 * 两套索引语义（M2 起分叉，调用方别混用）：
 *   - UI_PAGE_* / ui_app_current_page()：可见 tab 索引 [0, UI_PAGE_COUNT)；
 *     前台是无 tab 应用（媒体/文件/按需）时返回 -1。
 *   - ui_app_id_t / ui_app_current_app()：注册表 id [0, UI_APP_ID_COUNT)。
 *   - ui_app_switch_page() 只吃 tab 索引（tab 点击/soak 轮切）；
 *     ui_app_launch() 只吃注册表 id（启动器/自测/程序化入口）。
 *
 * 按需应用生命周期规矩（v0.10 DL/POMO 首批注册 ON_DEMAND，v0.11 追加
 * MEMO/BOOK/NOTE 三项，v0.12 追加 SLEEP/KITCHEN 两项）：
 *   __app_ensure_built 建到独立内容容器（不占 tab 槽）；close 走请求-执行；
 *   destroy 回调幂等/static 置 NULL/禁长阻塞（见 ui_app_desc_t 注释）。
 */

#ifndef __UI_APP_H__
#define __UI_APP_H__

#include <stdbool.h>

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------- tab 索引（3 个固定标签栏，数值 = 标签栏从左到右位置） ----------------
 * 顶栏只有 首页 / 应用 / 设置 三个入口。SSH、VNC 不再占标签：它们是启动器
 * "远程"分组里的普通应用（注册表 legacy_page = -1，对象 RESIDENT 常驻在独立
 * 容器，经 ui_app_launch 进入，与相机/文件同一条路）。 */
#define UI_PAGE_CLOCK    0
#define UI_PAGE_LAUNCHER 1
#define UI_PAGE_SETTINGS 2
#define UI_PAGE_COUNT    3

/* ---------------- 应用注册表 ---------------- */

/**
 * 注册表 id。与 tab 的关系：CLOCK/TERM/VNC/LAUNCHER/SETTINGS 5 个 RESIDENT
 * 各占用一个固定 tab（desc.legacy_page = tab 索引）；MEDIA/FILES 2 个 RESIDENT
 * 无 tab（desc.legacy_page = -1），由启动器格子经 ui_app_launch 进入。
 * v0.10 追加：DL/POMO 2 个 ON_DEMAND；v0.11 尾部追加（不动既有值）：
 * MEMO/BOOK/NOTE 3 个 ON_DEMAND，同走 -1（无 tab，launch 建、close 销毁），
 * 入口在启动器"工具"/"生活"组格子。
 */
typedef enum {
    UI_APP_ID_CLOCK = 0,    /* tab 0 "首页"（天气时钟） */
    UI_APP_ID_MEDIA = 1,    /* 无 tab：启动器格子入口，RESIDENT 独立常驻容器 */
    UI_APP_ID_FILES = 2,    /* 无 tab：同上 */
    UI_APP_ID_TERM = 3,     /* 无 tab：启动器"远程"分组入口（SSH 终端） */
    UI_APP_ID_VNC = 4,      /* 无 tab：启动器"远程"分组入口（VNC 远程） */
    UI_APP_ID_LAUNCHER = 5, /* tab 1 "应用" */
    UI_APP_ID_SETTINGS = 6, /* tab 2 "设置" */
    UI_APP_ID_DL = 7,       /* v0.10：下载（启动器"工具"组，ON_DEMAND） */
    UI_APP_ID_POMO = 8,     /* v0.10：番茄钟（启动器"生活"组，ON_DEMAND） */
    UI_APP_ID_MEMO = 9,     /* v0.11：语音备忘录（启动器"工具"组，ON_DEMAND） */
    UI_APP_ID_BOOK = 10,    /* v0.11：电子书（启动器"工具"组，ON_DEMAND） */
    UI_APP_ID_NOTE = 11,    /* v0.11：玄关留言机（启动器"生活"组，ON_DEMAND） */
    UI_APP_ID_SLEEP = 12,   /* v0.12：床头睡眠盒（启动器"生活"组，ON_DEMAND，
                             * wip_wave3b——白噪音/睡前模式/渐亮闹钟） */
    UI_APP_ID_KITCHEN = 13, /* v0.12：厨房多路计时器（启动器"工具"组，ON_DEMAND，
                             * wip_wave3b——3 路并行/响铃排队/常用时长记忆） */
    UI_APP_ID_RECORDER = 14, /* r4d：录音机（启动器"工具"组，ON_DEMAND——相机页
                              * 录音/回放/保存功能迁出的独立应用） */
    UI_APP_ID_COUNT = 15,
} ui_app_id_t;

typedef enum {
    APP_FLAGS_NONE = 0,
    APP_FLAGS_RESIDENT = 1 << 0,  /* 常驻：开机建好，只显隐（media/files 独立容器同理） */
    APP_FLAGS_ON_DEMAND = 1 << 1, /* 按需：进入建、退出销毁（v0.10：DL/POMO 首批接入） */
    APP_FLAGS_EXEMPT = 1 << 2,    /* 豁免：不参与默认息屏豁免逻辑变更（暂无人用） */
} ui_app_flags_t;

/**
 * 应用描述项。
 *
 * 弹层规矩（M1 立规矩，M2 强制执行）：
 *   按需应用的一切对象（含弹层）只能挂自身 page 容器下；
 *   screen 级弹层只允许 settings / 键盘使用。
 *   M2 现状安全：wifi/bt/chat 等弹层都挂在常驻 settings 页之下；
 *   启动器格子的所有对象都挂在启动器自身 tab 容器下。
 *
 * destroy 回调规矩（ON_DEMAND 销毁路径启用时必须遵守）：
 *   1) 内部禁止网络关闭等长阻塞操作——先停业务线程，资源释放异步完成；
 *   2) 必须幂等：重复调用不得崩溃；
 *   3) 销毁完成后本应用所有 static 对象指针必须置 NULL，避免悬垂。
 */
typedef struct {
    const char *name;      /* 中文显示名（必须都在 lv_font_cjk_16 字表内，写码前核对） */
    int legacy_page;       /* tab 归属：>=0 = 本应用占用该 tab（UI_PAGE_* 值）；
                            * -1 = 纯注册表应用（无 tab，仅启动器/launch 入口） */
    ui_app_flags_t flags;
    int mem_estimate_kb;   /* 按需页预计峰值内存（常驻页填 0） */
    void (*create)(lv_obj_t *parent); /* 建页：RESIDENT 开机调用一次；ON_DEMAND launch 时调用 */
    void (*on_show)(void);
    void (*on_hide)(void);
    void (*destroy)(void); /* 按需页销毁回调（RESIDENT 恒 NULL） */
} ui_app_desc_t;

/* ---------------- 对外 API ---------------- */

void ui_app_create(void);

/**
 * 切换到指定 tab（tab 点击 / soak 轮切入口）。@param idx 为 tab 索引
 * [0, UI_PAGE_COUNT)，不是注册表 id。目标 tab 没有归属应用时忽略；
 * 当前已在同一 tab 时 no-op（保持旧行为）。
 */
void ui_app_switch_page(int idx);

/**
 * 按注册表 id 启动应用并置为前台。
 * RESIDENT 应用：已建好，切可见容器（tab 应用等价 switch_page(legacy_page)；
 * media/files 等 -1 应用直接显隐独立常驻容器）。
 * ON_DEMAND 应用（v0.10：DL/POMO）：未建时先建到独立内容容器再显示。
 * @return 0 成功；-1 id 非法或应用未注册
 */
int ui_app_launch(int id);

/**
 * 请求关闭应用（请求-执行模式）：本函数只置请求标志并记录目标 id，
 * 实际 hide/destroy 由 LVGL 线程的 1s 心跳（__ui_1s_cb 内消费）执行。
 * 线程规矩：可在任意线程调用；同一时刻只保留一个 pending 请求（后到覆盖先到）。
 * M2 全部 RESIDENT：close 不走 destroy、对象不消失，心跳只确认链路。
 * @return 0 请求已记录；-1 id 非法或应用未注册
 */
int ui_app_close(int id);

/**
 * @return 当前前台应用的注册表 id（UI 未建好时 -1）。
 * 注意与 ui_app_current_page() 的分叉：媒体/文件在前台时本函数返回
 * UI_APP_ID_MEDIA/UI_APP_ID_FILES，而 ui_app_current_page() 返回 -1（无 tab）。
 */
int ui_app_current_app(void);

/**
 * @return 可见 tab 索引 [0, UI_PAGE_COUNT)；前台是无 tab 应用（媒体/文件/
 * 按需）时返回 -1（此时标签栏无高亮项）。
 */
int ui_app_current_page(void);

/* 自测/诊断用：应用可见容器已建为 true（RESIDENT 开机建好恒 true；
 * 按需页 launch 后 true、close 销毁后 false）。只读 LVGL 线程维护的指针，
 * 请在 lv_vendor_disp_lock 内调用。@param id 用注册表 id。 */
bool ui_app_page_alive(int id);

/* 自测/诊断用：true 表示还有未被心跳消费的 close 请求 */
bool ui_app_close_pending(void);

/* 板上自测：切 tab + 键盘输入序列 + 全屏刷新帧率 + P3 硬件探测 + TF CHECK
 * + P6 天气探针 + P8 注册表断言（含 8.4 ON_DEMAND 销毁路径）+ P9 备忘录/电子书
 * + P9b 留言机端到端探针 + P9c 睡眠盒探针 + P9d 厨房计时探针（均数据层，
 * TF 不可用时 PARTIAL） */
void ui_selftest(void);

/* LVGL 线程栈水位（word），供浸泡日志采集 */
uint16_t ui_app_stack_watermark(void);

#ifdef __cplusplus
}
#endif

#endif /* __UI_APP_H__ */
