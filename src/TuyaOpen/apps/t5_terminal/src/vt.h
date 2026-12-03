/**
 * @file vt.h
 * @brief VT100/ANSI 子集终端缓冲：40x21 字符网格 + 脏行位图渲染成 RGB565
 *
 * 纯 C 实现，不依赖 LVGL / tal；调用者负责把点阵字体和 RGB565 缓冲接上。
 * vt_feed() 可在任意线程调用，vt_render()/vt_take_update() 只在渲染线程调用。
 */

#ifndef __VT_H__
#define __VT_H__

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VT_COLS   40
#define VT_ROWS   21 /* 波 2b：22→21（信息条 20→32 高规范，canvas 让位 16px） */
#define VT_CELL_W 8
#define VT_CELL_H 16

/* 重置到初始状态：清屏、光标回左上、默认属性 */
void vt_init(void);
void vt_reset(void);

/* 喂入原始字节流（SSH 收包回调里调用），会置位“有更新” */
void vt_feed(const uint8_t *data, uint32_t len);

/* 有更新返回 true 并清除“有更新”标志；脏行位图留给 vt_render 消费 */
bool vt_take_update(void);

/**
 * @brief 把脏行渲染到 RGB565 缓冲
 * @param dst          缓冲起始地址（宽 VT_COLS*VT_CELL_W，高 VT_ROWS*VT_CELL_H）
 * @param stride_bytes 每行像素跨过的字节数（320 宽 RGB565 传 640）
 */
void vt_render(uint16_t *dst, uint32_t stride_bytes);

/**
 * @brief 把可见网格导出成文本（自测/日志用），行间用 '|' 分隔，去掉行尾空白
 * @return 写入的字符数（不含结尾 0）
 */
int vt_dump_text(char *out, int cap);

#ifdef __cplusplus
}
#endif

#endif /* __VT_H__ */
