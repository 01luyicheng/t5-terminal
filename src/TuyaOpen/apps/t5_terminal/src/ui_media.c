/**
 * @file ui_media.c
 * @brief P3 MEDIA 页：相机专页（页壳 + 242x242 预览 + 拍照/录像）
 *
 * r4e：录音/回放/保存与 REC 指示已迁出到独立应用"录音机"（ui_recorder.c），
 * 本页移除录音区，套 ui_ds_page_shell 页壳（标题"相机"+右上返回+底部状态行），
 * 控件几何改按 body 坐标系排布。相机/录像业务调用链路与迁移前保持一致。
 */

#include "ui_media.h"
#include "ui_app.h"
#include "ui_ds.h"     /* 页壳 + 按钮/状态行工厂 */
#include "ui_theme.h"  /* 令牌（画布底 UI_COL_CANVAS / 状态色） */
#include "camera_app.h"
#include "fs_app.h"
#include "tal_api.h"

#include <stdio.h>
#include <string.h>

/* body 相对坐标：canvas 水平居中 (320-242)/2=39，y30（屏幕 142..383） */
#define MEDIA_PREVIEW_X 39
#define MEDIA_PREVIEW_Y 30

static ui_ds_page_t *s_pg = NULL;
static lv_obj_t *s_canvas = NULL;
static uint8_t *s_canvas_buf = NULL;
static lv_obj_t *s_store_lbl = NULL;
static lv_obj_t *s_cam_lbl = NULL;

static bool s_visible = false;
static bool s_video_ui_on = false;
static lv_obj_t *s_video_btn = NULL;
static uint32_t s_next_cam_try_ms = 0;
static uint32_t s_last_fps_log_ms = 0;
static uint32_t s_frames = 0;
static uint32_t s_cam_retry = 0;
static char s_shot_text[64] = "拍照：无";

/* r8b：相机标签状态机——"已就绪"必须以真的收到过新帧为准（snapshot 返回 0），
 * 驱动能打开但不出帧的机器不再误报。状态在 100ms 定时器里判定，
 * 经 cam_lbl_set 统一出口：状态没变就不重复 set（文案+语义色都不动） */
typedef enum {
    CAM_LBL_OFF = 0,   /* 相机已关（离开页面） */
    CAM_LBL_STARTING,  /* 正在启动相机…（start 刚成功） */
    CAM_LBL_READY,     /* 相机已就绪（收到过新帧） */
    CAM_LBL_NOFRAME,   /* 相机无画面（启动 3s 仍一帧未收） */
    CAM_LBL_ERROR,     /* 相机出错（snapshot 返回负值） */
    CAM_LBL_UNAVAIL,   /* 相机不可用（start 失败） */
} cam_lbl_st_t;

static cam_lbl_st_t s_cam_state = CAM_LBL_OFF;
static uint32_t s_cam_start_ms = 0;  /* camera_app_start 成功时刻（3s 判定基准） */
static bool s_cam_got_frame = false; /* 本轮启动后 snapshot 返回过 0 */
static bool s_cam_err = false;       /* 本轮启动后 snapshot 返回过负值 */
static bool s_page_noframe = false;  /* 页壳状态行当前挂着"无画面"排线提示 */

/* r8b：拍照超时——shoot 只是把请求挂起，结果靠轮询；5s 取不到就明示失败。
 * 底层没有取消接口，挂起请求由离开页面时底层自行清理，UI 只清自己的等待标记 */
static bool s_shot_wait = false;     /* 有拍照请求在等结果 */
static uint32_t s_shot_req_ms = 0;   /* 拍照请求发出时刻 */

/* 存储标签跟随热插拔变化：插卡后点亮为 TF，拔卡回落为 NONE */
static FS_APP_STORAGE_E s_store_shown = FS_APP_STORAGE_NONE;

/* 页壳底部状态行承载拍照/录像结果：成功 OK、失败 ERR、其余 INFO */
static void shot_status(ui_ds_st_t st)
{
    ui_ds_page_status(s_pg, s_shot_text, st);
}

/* 相机标签统一出口：状态没变（等价于文案和颜色都没变）就不重复 set */
static void cam_lbl_set(cam_lbl_st_t st, const char *text, ui_ds_st_t color)
{
    if (s_cam_state == st) {
        return;
    }
    s_cam_state = st;
    ui_ds_status_line_set(s_cam_lbl, text, color);
}

/* ---------- 按钮回调（ui_ds_btn_cb_t: void(*)(void*) 统一签名） ---------- */

static void shot_cb(void *ud)
{
    (void)ud;

    const char *dir = (FS_APP_STORAGE_TF == fs_app_storage()) ? fs_app_root() : NULL;
    int rt = camera_app_shoot(dir);

    if (rt != 0) {
        snprintf(s_shot_text, sizeof(s_shot_text), "拍照失败：相机未就绪，请稍后再试");
        shot_status(UI_DS_ST_ERR);
        PR_ERR("shot failed: %d", rt);
    } else {
        snprintf(s_shot_text, sizeof(s_shot_text), "正在拍照…");
        shot_status(UI_DS_ST_INFO);
        s_shot_wait = true;
        s_shot_req_ms = (uint32_t)tal_system_get_millisecond();
    }
}

static void video_cb(void *ud)
{
    (void)ud;

    if (camera_app_rec_active()) {
        camera_app_rec_stop();
        shot_status(UI_DS_ST_INFO);
        return;
    }

    if (FS_APP_STORAGE_TF != fs_app_storage()) {
        snprintf(s_shot_text, sizeof(s_shot_text), "录像需要 TF 卡");
        shot_status(UI_DS_ST_INFO);
        return;
    }

    int rt = camera_app_rec_start(fs_app_root());

    if (rt != 0) {
        snprintf(s_shot_text, sizeof(s_shot_text), "录像启动失败：相机未就绪，请重试");
        shot_status(UI_DS_ST_ERR);
        PR_ERR("rec start failed: %d", rt);
    } else {
        snprintf(s_shot_text, sizeof(s_shot_text), "录像中，最长 40 s…");
        shot_status(UI_DS_ST_INFO);
    }
}

/* ---------- 周期任务 ---------- */

static void media_timer_cb(lv_timer_t *t)
{
    uint32_t now = (uint32_t)tal_system_get_millisecond();

    (void)t;

    if (!s_visible) {
        return;
    }

    /* 存储状态变化即时反映（插拔卡无需切页） */
    if (fs_app_storage() != s_store_shown && NULL != s_store_lbl) {
        s_store_shown = fs_app_storage();
        {
            char buf[32];

            snprintf(buf, sizeof(buf), "存储：%s", fs_app_tag());
            ui_ds_status_line_set(s_store_lbl, buf,
                                  FS_APP_STORAGE_TF == s_store_shown ? UI_DS_ST_OK
                                                                     : UI_DS_ST_WARN);
        }
    }

    /* 相机按需启动；失败 3 次后改为每分钟重试，避免无相机时空转发热 */
    if (!camera_app_ready() && now >= s_next_cam_try_ms) {
        int rt = camera_app_start();

        if (rt != 0) {
            s_cam_retry++;
            s_next_cam_try_ms = now + ((s_cam_retry < 3) ? 2000 : 60000);
            cam_lbl_set(CAM_LBL_UNAVAIL, "相机不可用", UI_DS_ST_DIM);
            PR_ERR("camera start failed: %d (retry %u)", rt, (unsigned)s_cam_retry);
        } else {
            s_cam_retry = 0;
            s_next_cam_try_ms = now + 2000;
            /* start 返回 0 只是驱动打开成功：先报"正在启动"，帧到了才升"已就绪" */
            s_cam_start_ms = now;
            s_cam_got_frame = false;
            s_cam_err = false;
            cam_lbl_set(CAM_LBL_STARTING, "正在启动相机…", UI_DS_ST_INFO);
        }
    }

    if (camera_app_ready() && s_canvas_buf != NULL) {
        uint32_t seq = 0;
        uint32_t conv_ms = 0;
        int snap = camera_app_snapshot(s_canvas_buf, CAMERA_APP_W, CAMERA_APP_H, &seq, &conv_ms);

        if (0 == snap) {
            lv_obj_invalidate(s_canvas);
            s_frames++;
            s_cam_got_frame = true;
        } else if (snap < 0) {
            s_cam_err = true;
        }

        /* 波 2b：帧率调试信息移出 UI（只留日志）；标签文案见下方状态机 */
        if (now - s_last_fps_log_ms >= 5000) {
            s_last_fps_log_ms = now;
            PR_NOTICE("camera fps=%u, convert=%ums, first=%ums", (unsigned)camera_app_preview_fps(),
                      (unsigned)conv_ms, (unsigned)camera_app_first_frame_ms());
        }
    }

    /* r8b 相机标签状态机：帧 > 出错 > 3s 无帧。
     * "无画面"→"有画面"沿上把页壳状态行的排线提示清空 */
    if (camera_app_ready()) {
        if (s_cam_got_frame) {
            if (s_page_noframe) {
                s_page_noframe = false;
                ui_ds_page_status(s_pg, "", UI_DS_ST_INFO);
            }
            cam_lbl_set(CAM_LBL_READY, "相机已就绪", UI_DS_ST_OK);
        } else if (s_cam_err) {
            cam_lbl_set(CAM_LBL_ERROR, "相机出错", UI_DS_ST_ERR);
        } else if (now - s_cam_start_ms >= 3000) {
            if (!s_page_noframe) {
                s_page_noframe = true;
                ui_ds_page_status(s_pg, "相机没有送出画面，请检查排线后重新进入",
                                  UI_DS_ST_WARN);
            }
            cam_lbl_set(CAM_LBL_NOFRAME, "相机无画面", UI_DS_ST_WARN);
        }
    }

    /* 录像按钮/状态：只在状态翻转时改控件，避免 100 ms 重绘 */
    if (camera_app_rec_active() != s_video_ui_on && NULL != s_video_btn) {
        s_video_ui_on = camera_app_rec_active();
        ui_ds_btn_set_text(s_video_btn, s_video_ui_on ? "停止录像" : "录像");
        ui_ds_btn_set_style(s_video_btn,
                            s_video_ui_on ? UI_DS_BTN_DANGER : UI_DS_BTN_SECONDARY);
    }
    if (camera_app_rec_active()) {
        uint32_t ms = camera_app_rec_ms();

        snprintf(s_shot_text, sizeof(s_shot_text), "录像 %u.%us  %u帧（上限 40s）",
                 (unsigned)(ms / 1000), (unsigned)((ms / 100) % 10),
                 (unsigned)camera_app_rec_frames());
        shot_status(UI_DS_ST_INFO);
    }

    /* r8b 拍照超时：请求发出 5s 仍未取到结果 → 清等待标记并明示失败。
     * 不调任何取消接口（底层没有），挂起请求由离开页面时底层自行清理；
     * 若结果随后又到，由下方 take_result 轮询按原成功/失败文案覆盖显示 */
    if (s_shot_wait && now - s_shot_req_ms >= 5000) {
        s_shot_wait = false;
        snprintf(s_shot_text, sizeof(s_shot_text),
                 "拍照失败：相机没有送出画面，请退出重进");
        shot_status(UI_DS_ST_ERR);
        PR_WARN("shot timeout: no encoded frame in 5s");
    }

    /* 拍照结果 */
    CAMERA_SHOT_T shot;

    if (camera_app_take_result(&shot)) {
        const char *name = strrchr(shot.path, '/');

        name = (name != NULL) ? name + 1 : shot.path;

        if (shot.saved) {
            snprintf(s_shot_text, sizeof(s_shot_text), "%s %uKB（TF）", name,
                     (unsigned)(shot.size / 1024));
            shot_status(UI_DS_ST_OK);
        } else if (shot.err == 0) {
            snprintf(s_shot_text, sizeof(s_shot_text), "已拍 %uKB（内存，无 TF）",
                     (unsigned)(shot.size / 1024));
            shot_status(UI_DS_ST_OK);
        } else {
            snprintf(s_shot_text, sizeof(s_shot_text), "拍照失败：相机写入出错，请重试");
            shot_status(UI_DS_ST_ERR);
        }
        PR_NOTICE("shot: saved=%d size=%u err=%d path=%s", shot.saved ? 1 : 0, (unsigned)shot.size,
                  shot.err, shot.path);
    }
}

/* ---------- 对外 ---------- */

void ui_media_create(lv_obj_t *parent)
{
    static const ui_ds_page_cfg_t cfg = {
        .title = "相机",
        .back = UI_DS_BACK_LAUNCHER,
        .status0 = "",
    };

    lv_obj_remove_flag(parent, LV_OBJ_FLAG_SCROLLABLE);

    s_pg = ui_ds_page_shell(parent, &cfg);

    lv_obj_t *body = ui_ds_page_body(s_pg);

    s_store_shown = fs_app_storage();
    {
        char buf[32];

        snprintf(buf, sizeof(buf), "存储：%s", fs_app_tag());
        s_store_lbl = ui_ds_status_line(body, 12, 4, 150, buf,
                                        FS_APP_STORAGE_TF == s_store_shown ? UI_DS_ST_OK
                                                                           : UI_DS_ST_WARN);
    }

    s_cam_lbl = ui_ds_status_line(body, 162, 4, 146, "相机已关", UI_DS_ST_DIM);
    lv_obj_set_style_text_align(s_cam_lbl, LV_TEXT_ALIGN_RIGHT, 0);

    s_canvas_buf = (uint8_t *)tal_psram_malloc(CAMERA_APP_W * CAMERA_APP_H * 2);
    if (NULL != s_canvas_buf) {
        s_canvas = lv_canvas_create(body);
        lv_canvas_set_buffer(s_canvas, s_canvas_buf, CAMERA_APP_W, CAMERA_APP_H, LV_COLOR_FORMAT_RGB565);
        lv_obj_set_pos(s_canvas, MEDIA_PREVIEW_X, MEDIA_PREVIEW_Y);
        lv_obj_set_style_border_width(s_canvas, 1, 0);
        lv_obj_set_style_border_color(s_canvas, lv_color_hex(UI_COL_PRIMARY), 0);
        lv_canvas_fill_bg(s_canvas, lv_color_hex(UI_COL_CANVAS), LV_OPA_COVER);
    } else {
        PR_ERR("media preview buffer malloc failed");
    }

    /* r4e：两钮等宽 144，y280..320（body 相对；屏幕 392..431）。
     * 拍照=SECONDARY；录像空闲=SECONDARY（r9：WARN 橙表"进行中"，空闲不用），
     * 录制中切 DANGER 并改文案"停止录像"，见 media_timer_cb。 */
    ui_ds_btn_at(body, 12, 280, 144, "拍照", UI_DS_BTN_SECONDARY, shot_cb);
    s_video_btn = ui_ds_btn_at(body, 164, 280, 144, "录像", UI_DS_BTN_SECONDARY, video_cb);

    lv_timer_create(media_timer_cb, 100, NULL);
}

void ui_media_on_show(void)
{
    ui_ds_page_on_show(s_pg);

    s_visible = true;
    s_next_cam_try_ms = (uint32_t)tal_system_get_millisecond();
    s_store_shown = fs_app_storage();
    {
        char buf[32];

        snprintf(buf, sizeof(buf), "存储：%s", fs_app_tag());
        ui_ds_status_line_set(s_store_lbl, buf,
                              FS_APP_STORAGE_TF == s_store_shown ? UI_DS_ST_OK
                                                                 : UI_DS_ST_WARN);
    }
}

void ui_media_on_hide(void)
{
    /* 切走页面前把录像收尾，留下可播放的 AVI（录音归"录音机"页管，不再处理） */
    if (camera_app_rec_active()) {
        camera_app_rec_stop();
    }

    s_visible = false;
    s_cam_retry = 0;
    s_cam_got_frame = false;
    s_cam_err = false;
    s_page_noframe = false;
    s_shot_wait = false;
    camera_app_stop();
    cam_lbl_set(CAM_LBL_OFF, "相机已关", UI_DS_ST_DIM);

    ui_ds_page_on_hide(s_pg);
}

int ui_media_probe(uint32_t *fps, uint32_t *first_ms, uint32_t *conv_ms, uint32_t *seq)
{
    uint32_t s = 0;
    uint32_t c = 0;
    int rt = 0;

    if (!camera_app_ready() || NULL == s_canvas_buf) {
        return -1;
    }

    rt = camera_app_snapshot(s_canvas_buf, CAMERA_APP_W, CAMERA_APP_H, &s, &c);

    if (fps) {
        *fps = camera_app_preview_fps();
    }
    if (first_ms) {
        *first_ms = camera_app_first_frame_ms();
    }
    if (conv_ms) {
        *conv_ms = c;
    }
    if (seq) {
        *seq = s;
    }

    return (0 == rt) ? 0 : -2;
}
