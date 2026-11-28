/**
 * @file camera_app.h
 * @brief P3 相机：GC2145 DVP，240x240@15fps，YUV422 预览 + JPEG 拍照
 */

#ifndef __CAMERA_APP_H__
#define __CAMERA_APP_H__

#include "tal_api.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CAMERA_APP_W 240
#define CAMERA_APP_H 240

typedef struct {
    bool valid;       /* 有新的拍照结果 */
    bool saved;       /* true=已写盘，false=仅在 PSRAM */
    uint32_t size;    /* JPEG 字节数 */
    char path[100];
    int err;
} CAMERA_SHOT_T;

int camera_app_start(void);
int camera_app_stop(void);
bool camera_app_ready(void);

/* 把最新一帧 YUV422 转成 RGB565 写入 rgb565（w*h*2 字节），返回 0 表示有新帧 */
int camera_app_snapshot(uint8_t *rgb565, uint16_t w, uint16_t h, uint32_t *frame_seq, uint32_t *convert_ms);

/* 发起拍照：dir 非空且有存储则落盘，否则只保留在 PSRAM */
int camera_app_shoot(const char *dir);

/**
 * @brief 开始录像（MJPEG AVI，直接落 TF）：dir 必须是 TF 根目录
 * @return 0 成功；<0 相机未就绪 / 无 TF / 文件打不开
 */
int camera_app_rec_start(const char *dir);

/* 停止录像并收尾（写 idx1、回填大小）；结果通过 camera_app_take_result 取走 */
int camera_app_rec_stop(void);

bool camera_app_rec_active(void);
uint32_t camera_app_rec_frames(void);
uint32_t camera_app_rec_ms(void);

/* 取走一次拍照结果（取走后清空） */
bool camera_app_take_result(CAMERA_SHOT_T *out);

uint32_t camera_app_preview_fps(void);   /* 实测 fps（整数） */
uint32_t camera_app_first_frame_ms(void);/* 首帧耗时 */
uint32_t camera_app_last_jpeg_size(void);

#ifdef __cplusplus
}
#endif

#endif /* __CAMERA_APP_H__ */
