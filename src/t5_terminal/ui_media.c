/**
 * @file ui_media.c
 * @brief P3 MEDIA 页：相机 240x240 预览 + 16 kHz 录音/回放/保存 + 拍照
 *
 * v0.13 阶段 3-A：手写 btn_new/lv_label 构造迁移到 ui_ds 工厂（按钮语义 style、
 * 提示行语义色、字表核对统一由组件承担）。几何/文案/回调链路与迁移前逐字保持
 * 不变（按钮坐标尺寸、标签位置、画布 240x240 全部沿用）；相机/录音/仲裁业务
 * 调用一行未动。
 */

#include "ui_media.h"
#include "ui_app.h"
#include "ui_ds.h"     /* 阶段 3-A：按钮/提示行工厂 */
#include "ui_theme.h"  /* 令牌（画布底 UI_COL_CANVAS / 状态色） */
#include "audio_app.h"
#include "audio_arbiter.h"
#include "voice_memo.h" /* v0.11：媒体页保存的录音同步落一份进 memo/（wave2b INTEGRATION §5） */
#include "camera_app.h"
#include "fs_app.h"
#include "tal_api.h"

#include <stdio.h>
#include <string.h>

#define MEDIA_PREVIEW_X 40
#define MEDIA_PREVIEW_Y 24

static lv_obj_t *s_page = NULL;
static lv_obj_t *s_canvas = NULL;
static uint8_t *s_canvas_buf = NULL;
static lv_obj_t *s_store_lbl = NULL;
static lv_obj_t *s_cam_lbl = NULL;
static lv_obj_t *s_rec_lbl = NULL;
static lv_obj_t *s_shot_lbl = NULL;
static lv_obj_t *s_dot_lbl = NULL;

static bool s_visible = false;
static bool s_video_ui_on = false;
static lv_obj_t *s_video_btn = NULL;
static uint32_t s_next_cam_try_ms = 0;
static uint32_t s_last_fps_log_ms = 0;
static uint32_t s_frames = 0;
static uint32_t s_cam_retry = 0;
static char s_shot_text[64] = "拍照：无";

/* 存储标签跟随热插拔变化：插卡后点亮为 TF，拔卡回落为 NONE */
static FS_APP_STORAGE_E s_store_shown = FS_APP_STORAGE_NONE;

/* ---------- 错误码翻人话（波 2b：原因 + 下一步，禁止直出错误码） ----------
 * audio_app 错误源：OPRT_COM_ERROR(-1)=链路占用/未就绪，OPRT_MALLOC_FAILED(-3)
 * =PSRAM 分配失败，OPRT_NOT_SUPPORTED(-4)=格式不匹配；其余为 tdl/驱动码。 */
static void rec_err_text(int rt)
{
    switch (rt) {
    case OPRT_COM_ERROR:
        snprintf(s_shot_text, sizeof(s_shot_text), "录音失败：麦克风被占用，请稍后再试");
        break;
    case OPRT_MALLOC_FAILED:
        snprintf(s_shot_text, sizeof(s_shot_text), "录音失败：内存不足，请重启后再试");
        break;
    case OPRT_NOT_SUPPORTED:
        snprintf(s_shot_text, sizeof(s_shot_text), "录音失败：音频格式不支持");
        break;
    default:
        snprintf(s_shot_text, sizeof(s_shot_text), "录音失败，请重试");
        break;
    }
    PR_ERR("rec start failed: %d", rt);
}

/**
 * @brief 刷新录音状态文本
 */
static void rec_text_update(void)
{
    char buf[64];
    AUDIO_APP_STATE_E st = audio_app_state();

    if (!audio_app_ready()) {
        lv_label_set_text(s_rec_lbl, "录音：不可用");
        return;
    }

    switch (st) {
    case AUDIO_APP_RECORDING:
        snprintf(buf, sizeof(buf), "录音 %u.%us  %uKB / 10.0s", (unsigned)(audio_app_ms() / 1000),
                 (unsigned)((audio_app_ms() / 100) % 10), (unsigned)(audio_app_bytes() / 1024));
        break;
    case AUDIO_APP_READY:
        snprintf(buf, sizeof(buf), "已录 %u.%us  %uKB", (unsigned)(audio_app_ms() / 1000),
                 (unsigned)((audio_app_ms() / 100) % 10), (unsigned)(audio_app_bytes() / 1024));
        break;
    case AUDIO_APP_PLAYING:
        snprintf(buf, sizeof(buf), "回放 %u.%us", (unsigned)(audio_app_ms() / 1000),
                 (unsigned)((audio_app_ms() / 100) % 10));
        break;
    default:
        snprintf(buf, sizeof(buf), "空闲  最长 10.0s / %uKB", (unsigned)(AUDIO_APP_MAX_BYTES / 1024));
        break;
    }

    lv_label_set_text(s_rec_lbl, buf);
    ui_ds_status_line_set(s_shot_lbl, s_shot_text, UI_DS_ST_DIM);

    /* 录制中显示红点，其余状态隐藏，避免误以为一直在录 */
    if (NULL != s_dot_lbl) {
        if (AUDIO_APP_RECORDING == st) {
            lv_obj_remove_flag(s_dot_lbl, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_dot_lbl, LV_OBJ_FLAG_HIDDEN);
        }
    }
    audio_app_idle_close();
}

/* ---------- 按钮回调（ui_ds_btn_cb_t: void(*)(void*) 统一签名） ---------- */

static void rec_cb(void *ud)
{
    (void)ud;

    int rt = audio_app_start_rec();

    if (rt != 0) {
        rec_err_text(rt);
    }
    rec_text_update();
}

static void stop_cb(void *ud)
{
    (void)ud;
    audio_app_stop_rec();
    rec_text_update();
}

static void play_cb(void *ud)
{
    (void)ud;

    if (ARB_SRC_RECPLAY == arb_owner()) {
        arb_release(ARB_SRC_RECPLAY); /* 正在播本页录音：只停自己 */
    } else {
        uint32_t len = 0;
        const uint8_t *pcm = audio_app_pcm(&len);
        int rt;

        if (NULL == pcm || 0 == len) {
            snprintf(s_shot_text, sizeof(s_shot_text), "还没有录音，先录音再回放");
        } else {
            /* v0.13 整改 2-C：就地回放录音缓冲（pcm == audio_app_pcm()，不拷贝、
             * 不破坏未落盘录音），按媒体优先级交给统一仲裁。白噪音更低会被
             * 抢占；等权/更高在播则 BUSY，提示稍后再试 */
            rt = arb_request(ARB_SRC_RECPLAY, ARB_PRIO_MEDIA, pcm, len, 100, NULL, NULL);
            if (ARB_OK != rt) {
                snprintf(s_shot_text, sizeof(s_shot_text), "回放失败：音频被占用，请稍后再试");
                PR_ERR("play submit failed: %d", rt);
            }
        }
    }
    rec_text_update();
}

static void save_cb(void *ud)
{
    (void)ud;

    char path[128] = {0};
    uint32_t size = 0;
    uint32_t ms = 0;
    int rt = 0;

    if (FS_APP_STORAGE_TF != fs_app_storage()) {
        snprintf(s_shot_text, sizeof(s_shot_text), "未插 TF 卡，录音只在内存里");
        rec_text_update();
        return;
    }

    ms = (uint32_t)tal_system_get_millisecond();
    rt = audio_app_save_wav(fs_app_root(), path, sizeof(path), &size);
    ms = (uint32_t)tal_system_get_millisecond() - ms;

    if (rt != 0) {
        snprintf(s_shot_text, sizeof(s_shot_text), "保存失败：存储写入出错，请重试");
        PR_ERR("wav save failed: %d", rt);
    } else {
        const char *name = strrchr(path, '/');

        name = (name != NULL) ? name + 1 : path;
        /* v0.11（wave2b INTEGRATION §5）：保存的录音同步复制一份进 memo/（时间戳
         * 改名）。失败只打日志（函数内部 PR_WARN），不影响媒体页保存本身；无卡时
         * 内部直接拒绝。备忘录列表下次刷新即可看到这条 */
        (void)voice_memo_import_from_root(name);
        snprintf(s_shot_text, sizeof(s_shot_text), "%s %uKB，用时 %ums", name, (unsigned)(size / 1024),
                 (unsigned)ms);
        PR_NOTICE("wav saved: %s (%u bytes, %u ms)", path, (unsigned)size, (unsigned)ms);
    }
    rec_text_update();
}

static void shot_cb(void *ud)
{
    (void)ud;

    const char *dir = (FS_APP_STORAGE_TF == fs_app_storage()) ? fs_app_root() : NULL;
    int rt = camera_app_shoot(dir);

    if (rt != 0) {
        snprintf(s_shot_text, sizeof(s_shot_text), "拍照失败：相机未就绪，请稍后再试");
        PR_ERR("shot failed: %d", rt);
    } else {
        snprintf(s_shot_text, sizeof(s_shot_text), "正在拍照…");
    }
    rec_text_update();
}

static void video_cb(void *ud)
{
    (void)ud;

    if (camera_app_rec_active()) {
        camera_app_rec_stop();
        rec_text_update();
        return;
    }

    if (FS_APP_STORAGE_TF != fs_app_storage()) {
        snprintf(s_shot_text, sizeof(s_shot_text), "录像需要 TF 卡");
        rec_text_update();
        return;
    }

    int rt = camera_app_rec_start(fs_app_root());

    if (rt != 0) {
        snprintf(s_shot_text, sizeof(s_shot_text), "录像启动失败：相机未就绪，请重试");
        PR_ERR("rec start failed: %d", rt);
    } else {
        snprintf(s_shot_text, sizeof(s_shot_text), "录像中，最长 40 s…");
    }
    rec_text_update();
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
            lv_label_set_text(s_cam_lbl, "相机不可用");
            PR_ERR("camera start failed: %d (retry %u)", rt, (unsigned)s_cam_retry);
        } else {
            s_cam_retry = 0;
            s_next_cam_try_ms = now + 2000;
            lv_label_set_text(s_cam_lbl, "相机已就绪");
        }
    }

    if (camera_app_ready() && s_canvas_buf != NULL) {
        uint32_t seq = 0;
        uint32_t conv_ms = 0;

        if (0 == camera_app_snapshot(s_canvas_buf, CAMERA_APP_W, CAMERA_APP_H, &seq, &conv_ms)) {
            lv_obj_invalidate(s_canvas);
            s_frames++;
        }

        /* 波 2b：帧率调试信息移出 UI（只留日志）；标签保持"相机已就绪"静态文案 */
        if (now - s_last_fps_log_ms >= 5000) {
            s_last_fps_log_ms = now;
            PR_NOTICE("camera fps=%u, convert=%ums, first=%ums", (unsigned)camera_app_preview_fps(),
                      (unsigned)conv_ms, (unsigned)camera_app_first_frame_ms());
        }
    }

    /* 录像按钮/状态：只在状态翻转时改控件，避免 100 ms 重绘 */
    if (camera_app_rec_active() != s_video_ui_on && NULL != s_video_btn) {
        s_video_ui_on = camera_app_rec_active();
        ui_ds_btn_set_text(s_video_btn, s_video_ui_on ? "停止录像" : "录像");
        ui_ds_btn_set_style(s_video_btn,
                            s_video_ui_on ? UI_DS_BTN_DANGER : UI_DS_BTN_WARN);
    }
    if (camera_app_rec_active()) {
        uint32_t ms = camera_app_rec_ms();

        snprintf(s_shot_text, sizeof(s_shot_text), "录像 %u.%us  %u帧（上限 40s）",
                 (unsigned)(ms / 1000), (unsigned)((ms / 100) % 10),
                 (unsigned)camera_app_rec_frames());
    }

    /* 拍照结果 */
    CAMERA_SHOT_T shot;

    if (camera_app_take_result(&shot)) {
        const char *name = strrchr(shot.path, '/');

        name = (name != NULL) ? name + 1 : shot.path;

        if (shot.saved) {
            snprintf(s_shot_text, sizeof(s_shot_text), "%s %uKB（TF）", name,
                     (unsigned)(shot.size / 1024));
        } else if (shot.err == 0) {
            snprintf(s_shot_text, sizeof(s_shot_text), "已拍 %uKB（内存，无 TF）",
                     (unsigned)(shot.size / 1024));
        } else {
            snprintf(s_shot_text, sizeof(s_shot_text), "拍照失败：相机写入出错，请重试");
        }
        PR_NOTICE("shot: saved=%d size=%u err=%d path=%s", shot.saved ? 1 : 0, (unsigned)shot.size,
                  shot.err, shot.path);
    }

    rec_text_update();
}

/* ---------- 对外 ---------- */

void ui_media_create(lv_obj_t *parent)
{
    s_page = parent;

    lv_obj_remove_flag(s_page, LV_OBJ_FLAG_SCROLLABLE);

    s_store_shown = fs_app_storage();
    {
        char buf[32];

        snprintf(buf, sizeof(buf), "存储：%s", fs_app_tag());
        s_store_lbl = ui_ds_status_line(s_page, 8, 0, 184, buf,
                                        FS_APP_STORAGE_TF == s_store_shown ? UI_DS_ST_OK
                                                                           : UI_DS_ST_WARN);
    }

    s_cam_lbl = ui_ds_status_line(s_page, 200, 0, 120, "相机已关", UI_DS_ST_DIM);

    s_canvas_buf = (uint8_t *)tal_psram_malloc(CAMERA_APP_W * CAMERA_APP_H * 2);
    if (NULL != s_canvas_buf) {
        s_canvas = lv_canvas_create(s_page);
        lv_canvas_set_buffer(s_canvas, s_canvas_buf, CAMERA_APP_W, CAMERA_APP_H, LV_COLOR_FORMAT_RGB565);
        lv_obj_set_pos(s_canvas, MEDIA_PREVIEW_X, MEDIA_PREVIEW_Y);
        lv_obj_set_style_border_width(s_canvas, 1, 0);
        lv_obj_set_style_border_color(s_canvas, lv_color_hex(UI_COL_PRIMARY), 0);
        lv_canvas_fill_bg(s_canvas, lv_color_hex(UI_COL_CANVAS), LV_OPA_COVER);
    } else {
        PR_ERR("media preview buffer malloc failed");
    }

    /* 波 2c 触控整改：六钮 36 → 40（UI_TOUCH_MIN）。行 1 y272..312、行 2
     * y316..356，行距 4px，REC 点 y=358 不重叠——两行原位放得下，无需重排。
     * 阶段 3-A：改走 ui_ds_btn_at（高度恒 40/按下态/白字/字表核对组件内建），
     * 坐标尺寸与迁移前逐字一致；语义映射：
     *   录音=DANGER、停止=MUTED（可点灰钮，事件仍通）、回放=PRIMARY、
     *   保存=TEAL、拍照=PURPLE（与原 0x7c3aed 同值，语义见报告豁免说明）、
     *   录像=WARN（录制中切 DANGER，见 media_timer_cb）。 */
    ui_ds_btn_at(s_page, 8, 272, 70, "录音", UI_DS_BTN_DANGER, rec_cb);
    ui_ds_btn_at(s_page, 86, 272, 70, "停止", UI_DS_BTN_MUTED, stop_cb);
    ui_ds_btn_at(s_page, 164, 272, 70, "回放", UI_DS_BTN_PRIMARY, play_cb);
    ui_ds_btn_at(s_page, 242, 272, 70, "保存", UI_DS_BTN_TEAL, save_cb);
    ui_ds_btn_at(s_page, 8, 316, 148, "拍照(JPEG)", UI_DS_BTN_PURPLE, shot_cb);
    s_video_btn = ui_ds_btn_at(s_page, 164, 316, 148, "录像", UI_DS_BTN_WARN, video_cb);

    s_dot_lbl = ui_ds_status_line(s_page, 264, 358, 56, "REC", UI_DS_ST_ERR);
    lv_obj_add_flag(s_dot_lbl, LV_OBJ_FLAG_HIDDEN);

    s_rec_lbl = ui_ds_status_line(s_page, 8, 358, 248, "空闲  最长 10.0s", UI_DS_ST_INFO);

    s_shot_lbl = ui_ds_status_line(s_page, 8, 380, 304, s_shot_text, UI_DS_ST_DIM);

    lv_timer_create(media_timer_cb, 100, NULL);

    rec_text_update();
}

void ui_media_on_show(void)
{
    s_visible = true;
    s_next_cam_try_ms = (uint32_t)tal_system_get_millisecond();
    lv_label_set_text_fmt(s_store_lbl, "存储：%s", fs_app_tag());
}

void ui_media_on_hide(void)
{
    /* 只停本页自己占着的回放/录音，不误杀他声（白噪音/铃声） */
    arb_release(ARB_SRC_RECPLAY);
    if (AUDIO_APP_RECORDING == audio_app_state()) {
        audio_app_stop_rec();
    }
    audio_app_idle_close();

    /* 切走页面前把录像收尾，留下可播放的 AVI */
    if (camera_app_rec_active()) {
        camera_app_rec_stop();
    }

    s_visible = false;
    s_cam_retry = 0;
    camera_app_stop();
    lv_label_set_text(s_cam_lbl, "相机已关");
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
