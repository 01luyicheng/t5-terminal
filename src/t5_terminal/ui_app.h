/**
 * @file ui_app.h
 * @brief P2/P3 主界面：状态栏 / 标签栏 / 6 应用注册表 / 自测
 *
 * M1 重构（零行为变化）说明：
 * - 页面管理由硬编码 if 链改为 ui_app_desc_t 注册表：M1 阶段 6 个应用全部
 *   APP_FLAGS_RESIDENT（开机建好、切换只显隐），create 即原 build_*()，
 *   on_show/on_hide 即原 switch_page if 链里调用的同名函数。
 * - ui_app_switch_page(int page) 保留旧签名与旧语义：接受旧 UI_PAGE_* 枚举值，
 *   内部经 desc 的 legacy_page 映射转发到注册表机制；旧调用点（soak_app /
 *   ui_selftest / ui_media 等）零修改。
 * - 新增按注册表 id 的 ui_app_launch() / ui_app_current_app() / ui_app_close()。
 */

#ifndef __UI_APP_H__
#define __UI_APP_H__

#include <stdbool.h>

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------- 旧页面枚举（历史值：与旧 s_tab_text / soak_app.c 页名顺序一致） ----------------
 * 顺序即旧标签栏顺序：首页/媒体/文件/终端/远程/配置（soak_app.c s_nocard_pages 注释可证，
 * 且 P4 自测 switch_page(UI_PAGE_TERM) 历史上切的是终端页——FILES 必须在 TERM 之前）。
 * M1 首版曾误抄为 TERM=2/FILES=3，与注册表序错位，导致 P4/P8 断言失败，已按历史值修正。 */

#define UI_PAGE_HOME 0
#define UI_PAGE_MEDIA 1
#define UI_PAGE_FILES 2
#define UI_PAGE_TERM 3
#define UI_PAGE_VNC 4
#define UI_PAGE_SETTINGS 5
#define UI_PAGE_COUNT 6

/* ---------------- 应用注册表 ---------------- */

/**
 * 注册表 id。M1 阶段与旧 UI_PAGE_* 数值一一对应（见 s_apps 各项 legacy_page）。
 * M2 引入启动器后可出现没有旧页的新应用：legacy_page 填 -1，标签栏不再一一对应。
 */
typedef enum {
    UI_APP_ID_HOME = 0,
    UI_APP_ID_MEDIA = 1,
    UI_APP_ID_FILES = 2,
    UI_APP_ID_TERM = 3,
    UI_APP_ID_VNC = 4,
    UI_APP_ID_SETTINGS = 5,
    UI_APP_ID_COUNT = 6,
} ui_app_id_t;

typedef enum {
    APP_FLAGS_NONE = 0,
    APP_FLAGS_RESIDENT = 1 << 0,  /* 常驻：开机建好，只显隐 */
    APP_FLAGS_ON_DEMAND = 1 << 1, /* 按需：进入建、退出销毁（M1 暂无人用，机制先立） */
    APP_FLAGS_EXEMPT = 1 << 2,    /* 豁免：不参与默认息屏豁免逻辑变更（M1 暂无人用） */
} ui_app_flags_t;

/**
 * 应用描述项。
 *
 * 弹层规矩（M1 立规矩，M2 落地时强制执行）：
 *   按需应用的一切对象（含弹层）只能挂自身 page 容器下；
 *   screen 级弹层只允许 settings / 键盘使用。
 *   M1 现状安全：wifi/bt/chat 等弹层都挂在常驻 settings 页之下。
 *
 * destroy 回调规矩（M2 启用 ON_DEMAND 销毁路径时必须遵守）：
 *   1) 内部禁止网络关闭等长阻塞操作——先停业务线程，资源释放异步完成；
 *   2) 必须幂等：重复调用不得崩溃；
 *   3) 销毁完成后本应用所有 static 对象指针必须置 NULL，避免悬垂。
 */
typedef struct {
    const char *name;      /* 中文显示名（必须都在 lv_font_cjk_16 字表内，写码前核对） */
    int legacy_page;       /* 对应旧 UI_PAGE_* 枚举值（M1 一一对应；无旧页则 -1） */
    ui_app_flags_t flags;
    int mem_estimate_kb;   /* 按需页预计峰值内存（M1 填 0） */
    void (*create)(lv_obj_t *parent); /* 建页：RESIDENT 开机调用一次 */
    void (*on_show)(void);
    void (*on_hide)(void);
    void (*destroy)(void); /* 按需页销毁回调（M1 全 NULL） */
} ui_app_desc_t;

/* ---------------- 对外 API ---------------- */

void ui_app_create(void);

/**
 * 旧接口（保留旧签名与旧语义）：接受旧 UI_PAGE_* 枚举值，内部经 legacy_page
 * 映射转发到注册表机制。重复切当前页为 no-op、越界忽略（保持旧行为）。
 */
void ui_app_switch_page(int idx);

/**
 * 按注册表 id 启动应用并置为可见。
 * RESIDENT 应用等价于 switch_page(legacy_page)；ON_DEMAND 应用未建时先 create
 * 再显示（M1 机制先立，暂无 ON_DEMAND 应用）。
 * @return 0 成功；-1 id 非法或应用未注册
 */
int ui_app_launch(int id);

/**
 * 请求关闭应用（请求-执行模式）：本函数只置请求标志并记录目标 id，
 * 实际 hide/destroy 由 LVGL 线程的 1s 心跳（__ui_1s_cb 内消费）执行。
 * 线程规矩：可在任意线程调用；同一时刻只保留一个 pending 请求（后到覆盖先到）。
 * M1 所有应用 RESIDENT：close 不走 destroy、页面不消失，心跳只确认链路。
 * @return 0 请求已记录；-1 id 非法或应用未注册
 */
int ui_app_close(int id);

/**
 * @return 当前可见应用的注册表 id（M1 与旧 UI_PAGE_* 值相同；UI 未建好时 -1）。
 */
int ui_app_current_app(void);

/**
 * @return 可见 tab 索引，值域为旧 UI_PAGE_* 枚举 [0, UI_PAGE_COUNT)。
 * 语义注意：这是"可见 tab 索引"而非注册表 id——M1 两者一一对应；
 * M2 标签栏收敛为 5 个固定 tab 后，本函数仍返回 tab 索引，
 * 而 ui_app_current_app() 返回注册表 id，两者不再一一对应。
 */
int ui_app_current_page(void);

/* 自测/诊断用：RESIDENT 页建好后恒为 true；M2 按需页销毁后为 false。
 * 只读 LVGL 线程维护的指针，请在 lv_vendor_disp_lock 内调用。 */
bool ui_app_page_alive(int id);

/* 自测/诊断用：true 表示还有未被心跳消费的 close 请求 */
bool ui_app_close_pending(void);

lv_obj_t *ui_app_home_textarea(void);

/* 软键盘每次按键后调用，用于刷新按键计数 */
void ui_app_on_key_pressed(void);

/* 板上自测：切页 + 键盘输入序列 + 全屏刷新帧率 + P3 硬件探测 + P8 注册表断言 */
void ui_selftest(void);

/* LVGL 线程栈水位（word），供浸泡日志采集 */
uint16_t ui_app_stack_watermark(void);

#ifdef __cplusplus
}
#endif

#endif /* __UI_APP_H__ */
