/**
 * @file vnc_client.h
 * @brief P5 VNC(RFB 3.3/3.7/3.8) 客户端：raw/copyrect 解码 + 本地缩放 + 指针/键盘事件
 *
 * 单线程模型：open 异步，握手与收包都在内部线程完成；
 * 画面统一缩放到调用方给的显示区尺寸后写进 PSRAM 帧缓冲，
 * LVGL 线程用 vnc_client_take_frame() 取最新一帧。
 */
#ifndef __VNC_CLIENT_H__
#define __VNC_CLIENT_H__

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    VNC_ST_IDLE = 0,   /* 未连接 */
    VNC_ST_CONNECTING, /* TCP 建连中 */
    VNC_ST_HANDSHAKE,  /* 版本/认证/ServerInit 协商中 */
    VNC_ST_READY,      /* 已就绪，持续收帧 */
    VNC_ST_RETRYING,   /* 会话中断后指数退避重连中 */
    VNC_ST_ERROR       /* 出错（last_error 有原因） */
} VNC_STATE_E;

typedef struct {
    char host[64];
    uint16_t port;      /* 0 表示 5900 */
    char password[32];  /* 非空时优先 VNC auth(DES)，空则只接受 None */
    uint16_t dst_w; /* 显示区宽，0 表示 320 */
    uint16_t dst_h; /* 显示区高，0 表示 352 */
    bool shared;    /* ClientInit shared 标志 */
} VNC_CFG_T;

int vnc_client_init(void);

/**
 * @brief 发起连接（异步，内部创建 8 KB PSRAM 栈线程）
 */
int vnc_client_open(const VNC_CFG_T *cfg);

/**
 * @brief 断开并最多等 3 秒线程退出
 */
void vnc_client_close(void);

VNC_STATE_E vnc_client_state(void);
const char *vnc_client_state_text(void);
const char *vnc_client_last_error(void);

uint16_t vnc_client_remote_w(void);
uint16_t vnc_client_remote_h(void);
uint16_t vnc_client_dst_w(void);
uint16_t vnc_client_dst_h(void);
const char *vnc_client_desktop_name(void);

/**
 * @brief 使用的安全类型：1=None，2=VNC auth，0=未协商
 */
int vnc_client_security(void);

uint32_t vnc_client_tcp_ms(void);
uint32_t vnc_client_handshake_ms(void);   /* 发起 -> ServerInit 完成 */
uint32_t vnc_client_first_frame_ms(void); /* 发起 -> 首帧完整 */
uint32_t vnc_client_rx_bytes(void);
uint32_t vnc_client_frames(void);

/* ---------- 断线自愈观测 ---------- */

/* 本次会话已使用的自动重试次数（0..3），仅在"曾 READY 后断开"时增长 */
uint8_t vnc_client_retry_count(void);

/* 最近一次自愈：断线检测 -> 重新 READY 的实测毫秒数（未自愈过为 0） */
uint32_t vnc_client_recover_ms(void);

/* 最近一次断线持续时长（未恢复时随查询增长） */
uint32_t vnc_client_downtime_ms(void);

/* VNC 线程栈水位（word），由线程内 uxTaskGetStackHighWaterMark 采集 */
uint16_t vnc_client_stack_watermark(void);

/**
 * @brief 需要展示给用户的提示（非空时 UI 应显示）
 *
 * 仅在 3 次自动重试耗尽后置位："重试3次仍失败：<原因>"；用户再次发起连接时清空。
 */
const char *vnc_client_notice(void);

/**
 * @brief 显示区坐标 -> 远端坐标；落在黑边或未就绪时返回 -1
 */
int vnc_client_map_pointer(int dx, int dy, uint16_t *rx, uint16_t *ry);

/**
 * @brief 发送 PointerEvent（mask 为 RFB 按键掩码，1=左键）
 */
int vnc_client_pointer(uint8_t mask, int dx, int dy);

/**
 * @brief 发送 KeyEvent（keysym 用 X11 keysym 值）
 */
int vnc_client_key(uint32_t keysym, bool down);

/**
 * @brief 有新帧时整帧拷进 dst（LVGL 线程调用），返回 1 表示已拷贝
 *
 * dst 必须是 dst_w * dst_h * 2 字节（RGB565）。
 */
int vnc_client_take_frame(uint16_t *dst);

/**
 * @brief 页面可见时 on=true 才继续请求画面，隐藏时停止收流省流量
 */
void vnc_client_set_stream(bool on);

#ifdef __cplusplus
}
#endif

#endif /* __VNC_CLIENT_H__ */
