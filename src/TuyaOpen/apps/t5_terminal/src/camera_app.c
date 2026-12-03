/**
 * @file camera_app.c
 * @brief P3 相机实现：240x240@15fps，JPEG+YUV422 双输出
 *
 * YUV422 帧在 SDK 的 raw 帧任务回调里拷入 PSRAM 双缓冲；
 * 拍照 JPEG 在 encoded 帧任务回调里落盘或拷入 PSRAM。
 * 两个回调都不调用 LVGL。
 */

#include "camera_app.h"
#include "fs_app.h"
#include "tal_api.h"
#include "fs_posix_shim.h"
#include "tdl_camera_manage.h"
#include "tal_image_yuv422_to_rgb.h"

#include <stdio.h>
#include <string.h>

#ifndef CAMERA_NAME
#define CAMERA_NAME "camera"
#endif

#define CAMERA_YUV_BYTES (CAMERA_APP_W * CAMERA_APP_H * 2)
#define CAMERA_FPS_TARGET 15

static TDL_CAMERA_HANDLE_T s_cam_hdl = NULL;
static MUTEX_HANDLE s_lock = NULL;

static uint8_t *s_yuv_buf[2] = {NULL, NULL};
static volatile uint8_t s_pub_idx = 0;  /* 最新一帧所在缓冲下标 */
static volatile uint32_t s_frame_seq = 0;
static uint32_t s_consumed_seq = 0;     /* 已被 snapshot 消费的帧号 */
static volatile bool s_running = false;
static TUYA_YUV422_ORDER_E s_yuv_order = TUYA_YUV422_UYVY;

static uint32_t s_start_ms = 0;
static volatile bool s_first_frame_ok = false;
static volatile uint32_t s_first_frame_ms = 0;
static volatile uint32_t s_fps_start_ms = 0;
static volatile uint32_t s_fps_frames = 0;
static volatile uint32_t s_fps = 0;
static volatile uint32_t s_last_jpeg_size = 0;

/* 拍照请求：dir 由 camera_app_shoot 写入，pending 置位后由编码回调取走 */
static char s_shot_dir[100];
static volatile bool s_shot_pending = false;
static CAMERA_SHOT_T s_shot_result;
static uint8_t *s_shot_psram = NULL;

/**
 * @brief 媒体文件只允许写 TF 卡，内部 LittleFS 仅 8 KB，绝不下发
 */
static bool __camera_dir_usable(const char *dir)
{
    const char *root = fs_app_root();

    if (NULL == dir || '\0' == dir[0] || NULL == root) {
        return false;
    }
    if (FS_APP_STORAGE_TF != fs_app_storage()) {
        return false;
    }

    return (0 == strncmp(dir, root, strlen(root)));
}

/* ---------- 录像：MJPEG AVI（无第三方库，帧直接落盘） ---------- */

#define CAMERA_REC_MAX_FRAMES 600
#define CAMERA_REC_HDR_SIZE   224
#define CAMERA_MOVI_POS       220 /* 固定头结束后 'movi' 四字符码的文件偏移 */

typedef struct {
    bool active;
    TUYA_FILE file;
    char path[100];
    uint32_t frames;
    uint32_t max_frames;
    uint32_t fps;
    uint32_t start_ms;
    uint32_t bytes;
    uint32_t *offs;  /* 每帧 chunk 偏移（相对 'movi'） */
    uint32_t *sizes; /* 每帧 JPEG 字节数 */
} CAMERA_REC_T;

static CAMERA_REC_T s_rec;

static void __wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
    p[2] = (uint8_t)((v >> 16) & 0xff);
    p[3] = (uint8_t)((v >> 24) & 0xff);
}

static void __wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
}

/* 固定 224 字节 RIFF/AVI(MJPG) 头；总帧数、长度、movi 大小留 0，收尾时回填 */
static void __rec_build_header(uint8_t hdr[CAMERA_REC_HDR_SIZE], uint32_t fps)
{
    memset(hdr, 0, CAMERA_REC_HDR_SIZE);

    memcpy(hdr + 0, "RIFF", 4);
    __wr32(hdr + 4, 0);
    memcpy(hdr + 8, "AVI ", 4);

    memcpy(hdr + 12, "LIST", 4);
    __wr32(hdr + 16, 192);
    memcpy(hdr + 20, "hdrl", 4);

    memcpy(hdr + 24, "avih", 4);
    __wr32(hdr + 28, 56);
    __wr32(hdr + 32, (0 != fps) ? (1000000u / fps) : 66666u); /* 每帧微秒 */
    __wr32(hdr + 36, 0);                                      /* max bytes/sec */
    __wr32(hdr + 40, 0);                                      /* padding */
    __wr32(hdr + 44, 0x10);                                   /* AVIF_HASINDEX */
    __wr32(hdr + 48, 0);                                      /* total frames，回填 */
    __wr32(hdr + 52, 0);
    __wr32(hdr + 56, 1);
    __wr32(hdr + 60, 0);
    __wr32(hdr + 64, CAMERA_APP_W);
    __wr32(hdr + 68, CAMERA_APP_H);

    memcpy(hdr + 88, "LIST", 4);
    __wr32(hdr + 92, 116);
    memcpy(hdr + 96, "strl", 4);

    memcpy(hdr + 100, "strh", 4);
    __wr32(hdr + 104, 56);
    memcpy(hdr + 108, "vids", 4);
    memcpy(hdr + 112, "MJPG", 4);
    __wr32(hdr + 120, 0); /* priority/language */
    __wr32(hdr + 124, 0);
    __wr32(hdr + 128, 1);                      /* scale */
    __wr32(hdr + 132, (0 != fps) ? fps : 15);  /* rate */
    __wr32(hdr + 136, 0);
    __wr32(hdr + 140, 0); /* length，回填 */
    __wr32(hdr + 144, 0);
    __wr32(hdr + 148, 0xffffffffu); /* quality 默认 */
    __wr32(hdr + 152, 0);
    __wr16(hdr + 156, 0); /* rcFrame */
    __wr16(hdr + 158, 0);
    __wr16(hdr + 160, CAMERA_APP_W);
    __wr16(hdr + 162, CAMERA_APP_H);

    memcpy(hdr + 164, "strf", 4);
    __wr32(hdr + 168, 40);
    __wr32(hdr + 172, 40); /* biSize */
    __wr32(hdr + 176, CAMERA_APP_W);
    __wr32(hdr + 180, CAMERA_APP_H);
    __wr16(hdr + 184, 1);  /* planes */
    __wr16(hdr + 186, 24); /* bitcount */
    memcpy(hdr + 188, "MJPG", 4);
    __wr32(hdr + 192, CAMERA_APP_W * CAMERA_APP_H * 3);

    memcpy(hdr + 212, "LIST", 4);
    __wr32(hdr + 216, 0); /* movi 大小，回填 */
    memcpy(hdr + 220, "movi", 4);
}

/**
 * @brief 收尾：回填 RIFF/avih/strh/movi 大小，写 idx1
 *
 * 在编码回调或 LVGL 线程里调用；调用方保证 s_lock 已持有。
 */
static void __rec_finalize(void)
{
    CAMERA_SHOT_T result;
    int64_t idx_start = 0;
    int64_t riff_size = 0;
    uint32_t n = 0;
    uint32_t i = 0;
    uint32_t movi_size = 0;
    int64_t end = 0;

    if (!s_rec.active) {
        return;
    }
    s_rec.active = false;
    n = s_rec.frames;

    memset(&result, 0, sizeof(result));

    if (0 == n || NULL == s_rec.file) {
        goto __empty;
    }

    idx_start = tal_ftell(s_rec.file);
    if (idx_start <= 0) {
        goto __empty;
    }

    {
        uint8_t idx_hdr[8];

        memcpy(idx_hdr, "idx1", 4);
        __wr32(idx_hdr + 4, n * 16);
        if (8 != tal_fwrite(idx_hdr, 8, s_rec.file)) {
            goto __empty;
        }
    }

    for (i = 0; i < n; i++) {
        uint8_t ent[16];

        memcpy(ent, "00dc", 4);
        __wr32(ent + 4, s_rec.sizes[i]);
        __wr32(ent + 8, s_rec.offs[i]);
        __wr32(ent + 12, 0);
        if (16 != tal_fwrite(ent, 16, s_rec.file)) {
            goto __empty;
        }
    }

    end = idx_start + 8 + (int64_t)n * 16;
    riff_size = end - 8;
    movi_size = (uint32_t)(idx_start - CAMERA_MOVI_POS);

    /* 回填四处大小/计数 */
    if (0 == tal_fseek(s_rec.file, 4, 0)) {
        uint8_t b[4];

        __wr32(b, (uint32_t)riff_size);
        (void)tal_fwrite(b, 4, s_rec.file);
    }
    if (0 == tal_fseek(s_rec.file, 48, 0)) {
        uint8_t b[4];

        __wr32(b, n);
        (void)tal_fwrite(b, 4, s_rec.file);
    }
    if (0 == tal_fseek(s_rec.file, 140, 0)) {
        uint8_t b[4];

        __wr32(b, n);
        (void)tal_fwrite(b, 4, s_rec.file);
    }
    if (0 == tal_fseek(s_rec.file, 216, 0)) {
        uint8_t b[4];

        __wr32(b, movi_size);
        (void)tal_fwrite(b, 4, s_rec.file);
    }

    (void)tal_fseek(s_rec.file, end, 0);
    (void)tal_fsync(s_rec.file);
    tal_fclose(s_rec.file);
    s_rec.file = NULL;

    result.valid = true;
    result.saved = true;
    result.size = s_rec.bytes;
    result.err = OPRT_OK;
    snprintf(result.path, sizeof(result.path), "%s", s_rec.path);

    if (NULL != s_rec.offs) {
        tal_psram_free(s_rec.offs);
        s_rec.offs = NULL;
    }
    if (NULL != s_rec.sizes) {
        tal_psram_free(s_rec.sizes);
        s_rec.sizes = NULL;
    }

    PR_NOTICE("rec stop: %u frames, %u bytes, %s", (unsigned)n, (unsigned)s_rec.bytes,
              s_rec.path);

    s_shot_result = result;
    return;

__empty:
    if (NULL != s_rec.file) {
        tal_fclose(s_rec.file);
        s_rec.file = NULL;
    }
    if ('\0' != s_rec.path[0]) {
        tal_fs_remove(s_rec.path);
    }
    if (NULL != s_rec.offs) {
        tal_psram_free(s_rec.offs);
        s_rec.offs = NULL;
    }
    if (NULL != s_rec.sizes) {
        tal_psram_free(s_rec.sizes);
        s_rec.sizes = NULL;
    }

    result.valid = true;
    result.saved = false;
    result.err = OPRT_COM_ERROR;
    s_shot_result = result;
    PR_ERR("rec aborted: no usable frames");
}

/* 编码回调里写一帧；达到上限自动收尾 */
static void __rec_write_frame(const uint8_t *data, uint32_t len)
{
    uint8_t chunk[8];
    int64_t pos = 0;

    if (!s_rec.active || NULL == s_rec.file || 0 == len) {
        return;
    }

    pos = tal_ftell(s_rec.file);
    if (pos <= 0) {
        return;
    }

    memcpy(chunk, "00dc", 4);
    __wr32(chunk + 4, len);
    if (8 != tal_fwrite(chunk, 8, s_rec.file) || (int)len != tal_fwrite((void *)data, (int)len, s_rec.file)) {
        PR_ERR("rec write failed at frame %u", (unsigned)s_rec.frames);
        __rec_finalize();
        return;
    }
    if (len & 1u) {
        uint8_t pad = 0;

        (void)tal_fwrite(&pad, 1, s_rec.file);
    }

    s_rec.offs[s_rec.frames] = (uint32_t)(pos - CAMERA_MOVI_POS);
    s_rec.sizes[s_rec.frames] = len;
    s_rec.frames++;
    s_rec.bytes += len;

    if (s_rec.frames >= s_rec.max_frames) {
        __rec_finalize();
    }
}

/**
 * @brief YUV422 帧回调（SDK raw 帧任务上下文，禁止 LVGL）
 */
static OPERATE_RET __camera_raw_cb(TDL_CAMERA_HANDLE_T hdl, TDL_CAMERA_FRAME_T *frame)
{
    uint32_t now = 0;
    uint32_t need = 0;
    uint8_t idx = 0;

    (void)hdl;

    if (NULL == frame || NULL == frame->data || 0 == frame->data_len) {
        return OPRT_INVALID_PARM;
    }

    need = (uint32_t)frame->width * frame->height * 2;
    if (CAMERA_YUV_BYTES != need) {
        return OPRT_INVALID_PARM;
    }

    tal_mutex_lock(s_lock);

    if (!s_running || NULL == s_yuv_buf[0] || NULL == s_yuv_buf[1]) {
        tal_mutex_unlock(s_lock);
        return OPRT_OK;
    }

    /* 写入与已发布缓冲不同的另一块，拷完再切换发布下标 */
    idx = (uint8_t)(s_pub_idx ^ 1);
    memcpy(s_yuv_buf[idx], frame->data, need);
    s_pub_idx = idx;
    s_frame_seq++;

    now = (uint32_t)tal_system_get_millisecond();

    /* 首帧耗时 */
    if (!s_first_frame_ok) {
        s_first_frame_ok = true;
        s_first_frame_ms = now - s_start_ms;
    }

    /* 1 秒窗口统计实测帧率 */
    if (0 == s_fps_start_ms) {
        s_fps_start_ms = now;
        s_fps_frames = 0;
    }
    s_fps_frames++;
    if ((now - s_fps_start_ms) >= 1000) {
        uint32_t elapsed = now - s_fps_start_ms;

        s_fps = (uint32_t)(((uint64_t)s_fps_frames * 1000) / elapsed);
        s_fps_start_ms = now;
        s_fps_frames = 0;
    }

    tal_mutex_unlock(s_lock);

    return OPRT_OK;
}

/**
 * @brief 拍照 JPEG 回调（SDK encoded 帧任务上下文，禁止 LVGL）
 *
 * dir 非空且存储可用时自行 fopen/fwrite 落盘；
 * dir 为空（或存储不可用）时仅 memcpy 到 PSRAM 并标记 saved=false。
 */
static OPERATE_RET __camera_jpeg_cb(TDL_CAMERA_HANDLE_T hdl, TDL_CAMERA_FRAME_T *frame)
{
    char dir[100];
    bool do_save = false;
    bool pending = false;
    CAMERA_SHOT_T result;
    uint8_t *psram_buf = NULL;
    uint8_t *old_psram = NULL;

    (void)hdl;

    if (NULL == frame || NULL == frame->data || 0 == frame->data_len) {
        return OPRT_OK;
    }

    s_last_jpeg_size = frame->data_len;

    memset(&result, 0, sizeof(result));
    memset(dir, 0, sizeof(dir));

    /* 录像与拍照在锁内串行：写帧可能触发自动收尾，避免与停止/拍照抢文件 */
    tal_mutex_lock(s_lock);
    if (s_rec.active && s_running) {
        __rec_write_frame(frame->data, frame->data_len);
    }
    if (s_shot_pending && s_running) {
        pending = true;
        memcpy(dir, s_shot_dir, sizeof(dir) - 1);
        s_shot_pending = false;
    }
    tal_mutex_unlock(s_lock);

    if (!pending) {
        return OPRT_OK;
    }

    do_save = __camera_dir_usable(dir);

    if (do_save) {
        char path[180];
        TUYA_FILE file = NULL;

        if (OPRT_OK == fs_app_new_path(dir, "img", "jpg", path, sizeof(path)) &&
            NULL != (file = tal_fopen(path, "w"))) {
            int wrote = tal_fwrite(frame->data, (int)frame->data_len, file);

            tal_fclose(file);

            if ((uint32_t)wrote == frame->data_len) {
                result.valid = true;
                result.saved = true;
                result.size = frame->data_len;
                result.err = OPRT_OK;
                snprintf(result.path, sizeof(result.path), "%s", path);
            } else {
                tal_fs_remove(path);
                result.valid = true;
                result.saved = false;
                result.size = frame->data_len;
                result.err = OPRT_COM_ERROR;
            }
        } else {
            result.valid = true;
            result.saved = false;
            result.size = frame->data_len;
            result.err = OPRT_FILE_OPEN_FAILED;
        }
    } else {
        /* 仅保留在 PSRAM，saved 固定为 false */
        psram_buf = (uint8_t *)tal_psram_malloc(frame->data_len);
        if (NULL == psram_buf) {
            result.valid = true;
            result.saved = false;
            result.size = frame->data_len;
            result.err = OPRT_MALLOC_FAILED;
        } else {
            memcpy(psram_buf, frame->data, frame->data_len);
            result.valid = true;
            result.saved = false;
            result.size = frame->data_len;
            result.err = OPRT_OK;
        }
    }

    tal_mutex_lock(s_lock);
    if (s_running) {
        old_psram = s_shot_psram;
        s_shot_psram = psram_buf;
        s_shot_result = result;
        result.valid = false; /* 已移入全局结果，防止本地区块重复使用 */
    } else {
        old_psram = psram_buf;
        psram_buf = NULL;
    }
    tal_mutex_unlock(s_lock);

    if (NULL != old_psram) {
        tal_psram_free(old_psram);
    }
    if (NULL != psram_buf) {
        tal_psram_free(psram_buf);
    }

    return OPRT_OK;
}

int camera_app_start(void)
{
    OPERATE_RET rt = OPRT_OK;
    TDL_CAMERA_CFG_T cfg;
    TDL_CAMERA_DEV_INFO_T info;

    if (s_running && NULL != s_cam_hdl) {
        return OPRT_OK;
    }

    if (NULL == s_lock) {
        rt = tal_mutex_create_init(&s_lock);
        if (OPRT_OK != rt) {
            return rt;
        }
    }

    /* 双缓冲常驻 PSRAM：停止时也不释放，避免回调线程尚未退出时的悬空指针 */
    if (NULL == s_yuv_buf[0]) {
        s_yuv_buf[0] = (uint8_t *)tal_psram_malloc(CAMERA_YUV_BYTES);
    }
    if (NULL == s_yuv_buf[1]) {
        s_yuv_buf[1] = (uint8_t *)tal_psram_malloc(CAMERA_YUV_BYTES);
    }
    if (NULL == s_yuv_buf[0] || NULL == s_yuv_buf[1]) {
        PR_ERR("camera yuv buffer malloc failed");
        return OPRT_MALLOC_FAILED;
    }

    s_cam_hdl = tdl_camera_find_dev(CAMERA_NAME);
    if (NULL == s_cam_hdl) {
        PR_ERR("camera dev %s not found", CAMERA_NAME);
        s_cam_hdl = NULL;
        return OPRT_NOT_FOUND;
    }

    memset(&info, 0, sizeof(info));
    rt = tdl_camera_dev_get_info(s_cam_hdl, &info);
    if (OPRT_OK != rt) {
        PR_ERR("camera get info failed: %d", rt);
        goto __ERR;
    }

    /* 驱动可能只上报单格式能力，这里按双输出所需的两项做能力校验 */
    if (0 != info.supported_fmts &&
        (0 == (info.supported_fmts & TDL_CAMERA_FMT_YUV422) || 0 == (info.supported_fmts & TDL_CAMERA_FMT_JPEG))) {
        PR_ERR("camera does not support jpeg+yuv422: 0x%x", (unsigned)info.supported_fmts);
        rt = OPRT_NOT_SUPPORTED;
        goto __ERR;
    }

    s_yuv_order = info.yuv_order;

    memset(&cfg, 0, sizeof(cfg));
    cfg.fps = CAMERA_FPS_TARGET;
    cfg.width = CAMERA_APP_W;
    cfg.height = CAMERA_APP_H;
    cfg.out_fmt = TDL_CAMERA_FMT_JPEG_YUV422_BOTH;
    cfg.get_frame_cb = __camera_raw_cb;
    cfg.get_encoded_frame_cb = __camera_jpeg_cb;

    s_pub_idx = 0;
    s_frame_seq = 0;
    s_consumed_seq = 0;
    s_first_frame_ok = false;
    s_first_frame_ms = 0;
    s_fps_start_ms = 0;
    s_fps_frames = 0;
    s_fps = 0;
    s_last_jpeg_size = 0;
    s_shot_pending = false;
    s_start_ms = (uint32_t)tal_system_get_millisecond();

    /* 先置运行标志，避免 open 后首批帧被回调丢弃 */
    s_running = true;

    rt = tdl_camera_dev_open(s_cam_hdl, &cfg);
    if (OPRT_OK != rt) {
        PR_ERR("camera open failed: %d", rt);
        s_running = false;
        goto __ERR;
    }

    PR_NOTICE("camera started: %dx%d@%dfps", CAMERA_APP_W, CAMERA_APP_H, CAMERA_FPS_TARGET);

    return OPRT_OK;

__ERR:
    s_running = false;
    s_cam_hdl = NULL;

    return rt;
}

int camera_app_stop(void)
{
    uint8_t *shot_buf = NULL;

    if (NULL == s_cam_hdl) {
        return OPRT_OK;
    }

    /* 先清运行标志，回调在锁内复查后才碰缓冲 */
    tal_mutex_lock(s_lock);
    if (s_rec.active) {
        __rec_finalize(); /* 页面切走时把录像收尾成可播放 AVI */
    }
    s_running = false;
    s_shot_pending = false;
    shot_buf = s_shot_psram;
    s_shot_psram = NULL;
    tal_mutex_unlock(s_lock);

    if (NULL != shot_buf) {
        tal_psram_free(shot_buf);
    }

    tdl_camera_dev_close(s_cam_hdl);

    s_cam_hdl = NULL;

    PR_NOTICE("camera stopped");

    return OPRT_OK;
}

bool camera_app_ready(void)
{
    return s_running && NULL != s_cam_hdl;
}

int camera_app_snapshot(uint8_t *rgb565, uint16_t w, uint16_t h, uint32_t *frame_seq, uint32_t *convert_ms)
{
    TAL_IMAGE_YUV422_TO_RGB_T conv_cfg;
    OPERATE_RET rt = OPRT_OK;
    uint32_t start = 0;
    uint32_t seq = 0;

    if (NULL == rgb565 || 0 == w || 0 == h) {
        return OPRT_INVALID_PARM;
    }
    if (!camera_app_ready()) {
        return OPRT_COM_ERROR;
    }

    tal_mutex_lock(s_lock);

    if (s_consumed_seq == s_frame_seq || NULL == s_yuv_buf[s_pub_idx]) {
        tal_mutex_unlock(s_lock);
        return 1; /* 无新帧 */
    }

    seq = s_frame_seq;
    s_consumed_seq = seq;

    memset(&conv_cfg, 0, sizeof(conv_cfg));
    conv_cfg.in_buf = s_yuv_buf[s_pub_idx];
    conv_cfg.in_width = CAMERA_APP_W;
    conv_cfg.in_height = CAMERA_APP_H;
    conv_cfg.out_buf = rgb565;
    conv_cfg.out_width = w;
    conv_cfg.out_height = h;
    conv_cfg.in_order = s_yuv_order;

    start = (uint32_t)tal_system_get_millisecond();
    /* 用软件转换，避免与 LCD 抢 DMA2D */
    rt = tal_image_sw_convert_yuv422_to_rgb565(&conv_cfg);

    tal_mutex_unlock(s_lock);

    if (OPRT_OK != rt) {
        return (int)rt;
    }

    if (NULL != frame_seq) {
        *frame_seq = seq;
    }
    if (NULL != convert_ms) {
        *convert_ms = (uint32_t)tal_system_get_millisecond() - start;
    }

    return 0;
}

int camera_app_shoot(const char *dir)
{
    if (!camera_app_ready()) {
        return OPRT_COM_ERROR;
    }

    tal_mutex_lock(s_lock);

    if (s_shot_pending || s_rec.active) {
        tal_mutex_unlock(s_lock);
        return OPRT_COM_ERROR;
    }

    /* dir 为空 / 存储不可用：只保留在 PSRAM，绝不写内部 flash */
    if (!__camera_dir_usable(dir)) {
        s_shot_dir[0] = '\0';
    } else {
        snprintf(s_shot_dir, sizeof(s_shot_dir), "%s", dir);
    }

    s_shot_pending = true;

    tal_mutex_unlock(s_lock);

    return OPRT_OK;
}

bool camera_app_take_result(CAMERA_SHOT_T *out)
{
    bool valid = false;

    if (NULL == out || NULL == s_lock) {
        return false;
    }

    tal_mutex_lock(s_lock);

    if (s_shot_result.valid) {
        *out = s_shot_result;
        memset(&s_shot_result, 0, sizeof(s_shot_result));
        valid = true;
    } else {
        memset(out, 0, sizeof(*out));
    }

    tal_mutex_unlock(s_lock);

    return valid;
}

int camera_app_rec_start(const char *dir)
{
    char path[180];
    uint8_t hdr[CAMERA_REC_HDR_SIZE];
    uint32_t *offs = NULL;
    uint32_t *sizes = NULL;
    TUYA_FILE file = NULL;

    if (!camera_app_ready()) {
        return OPRT_COM_ERROR;
    }
    if (!__camera_dir_usable(dir)) {
        return OPRT_COM_ERROR; /* 录像必须落 TF，内存放不下 */
    }
    if (s_rec.active) {
        return OPRT_COM_ERROR;
    }

    if (OPRT_OK != fs_app_new_path(dir, "vid", "avi", path, sizeof(path))) {
        return OPRT_COM_ERROR;
    }
    file = tal_fopen(path, "w");
    if (NULL == file) {
        return OPRT_FILE_OPEN_FAILED;
    }

    /* 600 帧 × 8 字节索引走 PSRAM，内部堆不负担 */
    offs = (uint32_t *)tal_psram_malloc(CAMERA_REC_MAX_FRAMES * sizeof(uint32_t));
    sizes = (uint32_t *)tal_psram_malloc(CAMERA_REC_MAX_FRAMES * sizeof(uint32_t));
    if (NULL == offs || NULL == sizes) {
        if (NULL != offs) {
            tal_psram_free(offs);
        }
        if (NULL != sizes) {
            tal_psram_free(sizes);
        }
        tal_fclose(file);
        tal_fs_remove(path);
        return OPRT_COM_ERROR;
    }

    __rec_build_header(hdr, CAMERA_FPS_TARGET);
    if (CAMERA_REC_HDR_SIZE != tal_fwrite(hdr, CAMERA_REC_HDR_SIZE, file)) {
        tal_psram_free(offs);
        tal_psram_free(sizes);
        tal_fclose(file);
        tal_fs_remove(path);
        return OPRT_COM_ERROR;
    }

    tal_mutex_lock(s_lock);
    memset(&s_rec, 0, sizeof(s_rec));
    s_rec.file = file;
    snprintf(s_rec.path, sizeof(s_rec.path), "%s", path);
    s_rec.frames = 0;
    s_rec.max_frames = CAMERA_REC_MAX_FRAMES;
    s_rec.fps = CAMERA_FPS_TARGET;
    s_rec.start_ms = (uint32_t)tal_system_get_millisecond();
    s_rec.offs = offs;
    s_rec.sizes = sizes;
    s_rec.active = true;
    tal_mutex_unlock(s_lock);

    PR_NOTICE("rec start: %s (max %u frames)", path, (unsigned)CAMERA_REC_MAX_FRAMES);

    return OPRT_OK;
}

int camera_app_rec_stop(void)
{
    if (NULL == s_lock || !s_rec.active) {
        return OPRT_COM_ERROR;
    }

    tal_mutex_lock(s_lock);
    __rec_finalize();
    tal_mutex_unlock(s_lock);

    return OPRT_OK;
}

bool camera_app_rec_active(void)
{
    return s_rec.active;
}

uint32_t camera_app_rec_frames(void)
{
    return s_rec.frames;
}

uint32_t camera_app_rec_ms(void)
{
    if (!s_rec.active) {
        return 0;
    }

    return (uint32_t)tal_system_get_millisecond() - s_rec.start_ms;
}

uint32_t camera_app_preview_fps(void)
{
    return s_fps;
}

uint32_t camera_app_first_frame_ms(void)
{
    return s_first_frame_ms;
}

uint32_t camera_app_last_jpeg_size(void)
{
    return s_last_jpeg_size;
}
