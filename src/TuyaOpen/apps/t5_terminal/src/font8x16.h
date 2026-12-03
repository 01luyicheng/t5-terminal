/**
 * @file font8x16.h
 * @brief 8x16 等宽 ASCII 点阵字模（0x20-0x7E），供 VT 终端渲染使用
 */

#ifndef __FONT8X16_H__
#define __FONT8X16_H__

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 95 个字模，每个 16 字节：每字节一行，bit7 为最左像素 */
extern const uint8_t font8x16_ascii[95][16];

#ifdef __cplusplus
}
#endif

#endif /* __FONT8X16_H__ */
