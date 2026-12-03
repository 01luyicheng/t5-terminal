/**
 * @file http_dl.h
 * @brief 局域网 HTTP 文件下载引擎：设备做明文 HTTP 客户端，流式写入 TF 卡
 *
 * 设计底线：只做客户端，绝不含任何监听服务端（安全审计见 FINAL_FORM.md §10）。
 * 线程约定：工作线程只写共享状态（带锁）；UI 的 lv_timer 里用 http_dl_status()
 * 取快照显示，绝不跨界碰 LVGL。
 */

#ifndef __HTTP_DL_H__
#define __HTTP_DL_H__

#include "tal_api.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 下载目录固定，v1 不开放改路径（不带尾斜杠，拼接时显式加 /） */
#define HTTP_DL_DIR "/sdcard/t5_term/dl"
#define HTTP_DL_URL_MAX 256

typedef enum {
    HTTP_DL_IDLE = 0,     /* 空闲，无任务 */
    HTTP_DL_CONNECT,      /* 解析域名 / 建链 / 发请求 / 收响应头 */
    HTTP_DL_RUN,          /* 正在收体写卡 */
    HTTP_DL_DONE,         /* 完成，.part 已改名 */
    HTTP_DL_ABORTED,      /* 用户停止或断连：保留 .part */
    HTTP_DL_ERROR,        /* 失败：错误文案在 err 里 */
} HTTP_DL_STATE_E;

/* UI 读取的状态快照（http_dl_status 拷贝返回，无指针外泄） */
typedef struct {
    HTTP_DL_STATE_E state;
    char name[64];       /* 目标文件名（不含目录） */
    char err[96];        /* 失败原因（中文，可直接显示） */
    uint64_t total;      /* 总字节；0 = 服务器未告知（显示"已收 KB"）（建议6：支持 4GB+） */
    uint64_t got;        /* 已收字节 */
    uint32_t rate_bps;   /* 瞬时速率 字节/秒（每秒刷新一次） */
} HTTP_DL_STATUS_T;

/**
 * @brief 初始化：建共享锁 + 启动常驻下载线程（幂等）
 *
 * G3 修正 @return：原注释"OPRT_MALLOC_FAILED 缓冲分配失败（下载不可用）"不实——
 * 收包缓冲是每任务在 worker 里现取现还的（失败只报单次任务），init 只建
 * 锁/信号量/线程，失败返回对应错误码。
 *
 * @return OPRT_OK 成功；其他 = 互斥/信号量/线程创建失败的错误码（引擎不可用，
 *         UI 应提示；后续 http_dl_start 会因未初始化返回 OPRT_COM_ERROR）
 */
int http_dl_init(void);

/**
 * @brief 发起一次下载（异步）：URL 只收 http:// 明文，长度 <= HTTP_DL_URL_MAX
 * @return OPRT_OK 已受理；OPRT_INVALID_PARM 参数非法；OPRT_COM_ERROR 忙/未初始化/无网络
 */
int http_dl_start(const char *url);

/* 请求停止：工作线程在下一个收包周期退出，保留 .part 文件 */
void http_dl_stop(void);

/* 取状态快照（带锁拷贝，UI 定时器调用） */
bool http_dl_status(HTTP_DL_STATUS_T *out);

/* 是否有任务在跑（CONNECT/RUN） */
bool http_dl_busy(void);

/* ---- "完成未看"簿记（M3.4 总审决策，启动器红点 dl 源） ----
 * 下载完成沿（引擎线程 __st 进 DONE 时）置位；UI 在 DL 页观察到 DONE 后调
 * mark_done_seen 清除（用户在页看到"完成"=已看，每秒 tick 幂等清除）。
 * 用途：DL 是 ON_DEMAND 页（launch 建、close 销毁，见 ui_app.h 口径），用户
 * 挂后台的下载完成时页面已不存在，ui_notify post 只覆盖页面存活期——启动器
 * "下载"格红点是后台完成的唯一补报面（设计文档 §5.1 M3.4 行 note/dl 两源
 * 的另一半）。纯内存不落 KV：重启即清，完成后文件页本就可查，"未看"是
 * 瞬时事件语义，与留言未听（KV 簿记持久状态）刻意不同口径。 */

/* 是否有已完成且用户未在 DL 页看过的下载（带锁读，启动器 1s 心跳直调） */
bool http_dl_has_unseen_done(void);

/* 清除"完成未看"标志（ui_dl tick 的 DONE 支路调用；带锁写，幂等） */
void http_dl_mark_done_seen(void);

#ifdef __cplusplus
}
#endif

#endif /* __HTTP_DL_H__ */
