/**
 * @file ui_recorder.c
 * @brief 录音机页（r4d：相机页录音功能迁出的独立 ON_DEMAND 应用）
 *
 * 迁移口径：原 ui_media.c 的录音逻辑（rec_err_text/rec_text_update/rec_cb/
 * stop_cb/play_cb/save_cb + s_shot_text 文案缓冲）原样迁入本页，并扩展长录音：
 *   - 开始录音：TF 卡可写走文件模式（audio_app_start_rec_file，边录边写卡，
 *     上限 2 小时（230.4MB），文件 /sdcard/rec_NNN.wav 开录即建）；TF 不可写或文件模式
 *     开不起来（空间不足/建文件失败）退回内存模式（20 秒上限，原行为不变）；
 *   - 回放：文件模式走 audio_app_play_file 分段读卡（支持超 640KB 的长 WAV，
 *     仲裁占用/释放不变）；内存模式仍就地播 audio_app_pcm 缓冲；
 *   - 停止：文件模式由 audio_app_stop_rec 同步收尾（回写 WAV 头/关文件后才
 *     返回），文件直接可回放；
 *   - 保存：内存模式仍 audio_app_save_wav 落盘 + 同步备忘录（原行为）；文件模式
 *     文件已落盘，本按钮改为"同步一份进备忘录"（时间戳改名，重复点不重复导入）；
 *   - 错误码翻人话四句、REC 红标、结果文案进页壳状态行（原媒体页是页面内
 *     提示行 DIM 色；本页按语义给色：保存成功 OK / 失败 ERR / 提示 WARN）。
 *
 * 布局（ui_ds_page_shell：body 屏幕范围 y112..443，坐标相对 body；r9 整块
 * 下移 60 垂直居中，body 332 高内容约 204 高）：
 *   (12,84,296) 计时 24px 居中（"分:秒.十分秒"，只放数字/冒号/小数点——
 *               cjk_24 字表仅界面词表，不放汉字；录制中变红）。
 *   (224,90)    REC 红标（录制中显示，其余隐藏）。
 *   (12,124,296) 状态行 16px 居中（空闲/录音中/已录/回放中/不可用）。
 *   (12,172,296x40) 主按钮：空闲或已录完 →"录音"DANGER；录制中 →"停止"MUTED。
 *   (12,224,144x40)/(164,224,144x40) 回放/保存：仅 READY/PLAYING 可见。
 *
 * 生命周期（照 ui_media_on_hide 口径）：on_hide 释放自己的回放占用、
 * 正在录音则 stop_rec（文件模式同步收尾落盘；内存模式缓冲保留为 READY）、
 * idle_close；100ms 定时器仅页面可见时运行（on_show 起、on_hide 停），每次
 * 刷新末尾保持原有的 audio_app_idle_close()（录满自动停后收链路，麦克风不常开）。
 */

#include "ui_recorder.h"

#include "audio_app.h"
#include "audio_arbiter.h" /* arb_request/arb_release：回放走统一仲裁（原样迁移） */
#include "voice_memo.h"    /* 保存的录音同步一份进 memo/（原 ui_media save_cb 行为） */
#include "fs_app.h"        /* fs_app_root / fs_app_storage */
#include "ui_ds.h"         /* 页壳/按钮/状态行工厂 */
#include "ui_theme.h"      /* 令牌 */
#include "ui_font.h"       /* UI_FONT_TITLE（计时用 24px） */

#include "tal_api.h"

#include <stdio.h>
#include <string.h>

/* ---------- 页对象（骨架由 ui_ds 拥有，destroy 删页根即可） ---------- */

static ui_ds_page_t *s_pg = NULL;
static lv_obj_t *s_time_lbl = NULL;  /* 计时（24px） */
static lv_obj_t *s_rec_lbl = NULL;   /* REC 红标 */
static lv_obj_t *s_state_lbl = NULL; /* 状态行（16px） */
static lv_obj_t *s_btn_main = NULL;  /* 录音/停止 */
static lv_obj_t *s_btn_play = NULL;  /* 回放/停止回放 */
static lv_obj_t *s_btn_save = NULL;  /* 保存 */

static bool s_visible = false;
static lv_timer_t *s_timer = NULL;

/* 结果文案缓冲 + 语义色（原 ui_media s_shot_text 的角色，承载进页壳状态行） */
static char s_shot_text[64] = "";
static ui_ds_st_t s_shot_st = UI_DS_ST_INFO;

/* 文本 diff 缓存（文本没变不重复 set）；首字节 0x01 = 首轮必刷哨兵 */
static char s_time_buf[16] = "\x01";
static char s_state_buf[48] = "\x01";
static char s_main_buf[8] = "\x01";
static char s_shot_buf[64] = "\x01";
static ui_ds_st_t s_shot_st_last = UI_DS_ST_DIM;
static bool s_ops_shown = false; /* 回放/保存行当前显隐 */
static bool s_time_red = false;  /* 计时当前是否红色 */
static bool s_rec_shown = false; /* REC 当前显隐 */
static AUDIO_APP_STATE_E s_prev_state = AUDIO_APP_IDLE; /* 上次状态：检测 RECORDING→READY 自动停沿 */
static char s_saved_name[32] = ""; /* 文件模式已同步进备忘录的文件名（防重复导入） */

static void rec_text_update(void); /* 回调先于定义使用（刷新器在后） */

/* ---------- 错误码翻人话（原 ui_media rec_err_text 原样迁移） ----------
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
    s_shot_st = UI_DS_ST_ERR;
    PR_ERR("rec start failed: %d", rt);
}

/* ---------- 按钮回调（ui_ds_btn_cb_t: void(*)(void*)，原样迁移） ---------- */

static void rec_cb(void *ud)
{
    (void)ud;

    int rt = 0;

    s_saved_name[0] = '\0'; /* 新录音：清上一条"已同步备忘录"记录 */
    if (FS_APP_STORAGE_TF == fs_app_storage()) {
        /* 文件模式优先（长录音边录边写卡）；开不起来（空间不足/建文件失败）
         * 退回内存模式，保证至少能录 20 秒 */
        rt = audio_app_start_rec_file(fs_app_root());
        if (0 != rt) {
            rt = audio_app_start_rec();
            if (0 == rt) {
                /* 文件模式开不起来（卡空间不足/建文件失败）：明确告知已退回内存模式 */
                snprintf(s_shot_text, sizeof(s_shot_text), "文件模式不可用，已改用内存录音");
                s_shot_st = UI_DS_ST_WARN;
            }
        }
    } else {
        rt = audio_app_start_rec(); /* 无 TF：内存模式（20s，原行为） */
    }

    if (rt != 0) {
        rec_err_text(rt);
    }
    rec_text_update();
}

static void stop_cb(void *ud)
{
    (void)ud;

    (void)audio_app_stop_rec(); /* 文件模式：等写线程回写头/关文件后返回 */
    if (audio_app_rec_is_file_mode() && AUDIO_APP_REC_STOP_USER == audio_app_rec_stop_reason()) {
        const char *p = audio_app_rec_file();
        const char *n = (NULL != p) ? strrchr(p, '/') : NULL;

        if (NULL != n && audio_app_bytes() > 0) {
            snprintf(s_shot_text, sizeof(s_shot_text), "已保存到卡：%s", n + 1);
            s_shot_st = UI_DS_ST_OK;
        }
    }
    rec_text_update();
}

/* 主按钮：按状态分流（录制中=停止，其余=开始录音，原 rec_cb/stop_cb 逻辑） */
static void main_cb(void *ud)
{
    (void)ud;

    if (AUDIO_APP_RECORDING == audio_app_state()) {
        stop_cb(NULL);
    } else {
        rec_cb(NULL);
    }
}

static void play_cb(void *ud)
{
    (void)ud;

    if (ARB_SRC_RECPLAY == arb_owner()) {
        arb_release(ARB_SRC_RECPLAY); /* 正在播本页录音：只停自己 */
    } else if (audio_app_rec_is_file_mode()) {
        /* 文件模式：整段缓冲不在 PSRAM（audio_app_pcm 返回 NULL），按文件分段
         * 流式回放（超 640KB 长 WAV 亦可；仲裁占用/释放由内部 arb_request 完成） */
        const char *path = audio_app_rec_file();
        int rt = 0;

        if (NULL == path || 0 == audio_app_bytes()) {
            snprintf(s_shot_text, sizeof(s_shot_text), "还没有录音，先录音再回放");
            s_shot_st = UI_DS_ST_WARN;
        } else {
            rt = audio_app_play_file(path);
            if (0 != rt) {
                if (OPRT_COM_ERROR == rt) {
                    snprintf(s_shot_text, sizeof(s_shot_text), "回放失败：音频被占用，请稍后再试");
                } else {
                    snprintf(s_shot_text, sizeof(s_shot_text), "回放失败：文件读取失败");
                }
                s_shot_st = UI_DS_ST_ERR;
                PR_ERR("play file failed: %d", rt);
            }
        }
    } else {
        uint32_t len = 0;
        const uint8_t *pcm = audio_app_pcm(&len);
        int rt;

        if (NULL == pcm || 0 == len) {
            snprintf(s_shot_text, sizeof(s_shot_text), "还没有录音，先录音再回放");
            s_shot_st = UI_DS_ST_WARN;
        } else {
            /* 原媒体页 v0.13 整改 2-C：就地回放录音缓冲（pcm == audio_app_pcm()，
             * 不拷贝、不破坏未落盘录音），按媒体优先级交给统一仲裁。白噪音更低
             * 会被抢占；等权/更高在播则 BUSY，提示稍后再试 */
            rt = arb_request(ARB_SRC_RECPLAY, ARB_PRIO_MEDIA, pcm, len, 100, NULL, NULL);
            if (ARB_OK != rt) {
                snprintf(s_shot_text, sizeof(s_shot_text), "回放失败：音频被占用，请稍后再试");
                s_shot_st = UI_DS_ST_ERR;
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
        s_shot_st = UI_DS_ST_WARN;
        rec_text_update();
        return;
    }

    /* 文件模式：开录时已直接落盘在 TF（fs_app_new_path 生成的 rec_NNN.wav 即
     * 最终文件），"保存"语义改为同步一份进备忘录（时间戳改名）；重复点击
     * 同一文件不重复导入 */
    if (audio_app_rec_is_file_mode()) {
        const char *fpath = audio_app_rec_file();
        const char *name = (NULL != fpath) ? strrchr(fpath, '/') : NULL;

        if (NULL == name || 0 == audio_app_bytes()) {
            snprintf(s_shot_text, sizeof(s_shot_text), "还没有录音，先录音再保存");
            s_shot_st = UI_DS_ST_WARN;
            rec_text_update();
            return;
        }
        name = name + 1;
        if (0 != strcmp(name, s_saved_name)) {
            rt = voice_memo_import_from_root(name);
            if (0 != rt) {
                snprintf(s_shot_text, sizeof(s_shot_text), "同步备忘录失败，录音已在卡上");
                s_shot_st = UI_DS_ST_ERR;
                PR_ERR("memo import failed: %d", rt);
                rec_text_update();
                return;
            }
            snprintf(s_saved_name, sizeof(s_saved_name), "%s", name);
        }
        snprintf(s_shot_text, sizeof(s_shot_text), "已存入备忘录 %s", name);
        s_shot_st = UI_DS_ST_OK;
        rec_text_update();
        return;
    }

    ms = (uint32_t)tal_system_get_millisecond();
    rt = audio_app_save_wav(fs_app_root(), path, sizeof(path), &size);
    ms = (uint32_t)tal_system_get_millisecond() - ms;

    if (rt != 0) {
        snprintf(s_shot_text, sizeof(s_shot_text), "保存失败：存储写入出错，请重试");
        s_shot_st = UI_DS_ST_ERR;
        PR_ERR("wav save failed: %d", rt);
    } else {
        const char *name = strrchr(path, '/');

        name = (name != NULL) ? name + 1 : path;
        /* 原媒体页 v0.11（wave2b INTEGRATION §5）：保存的录音同步复制一份进
         * memo/（时间戳改名）。失败只打日志（函数内部 PR_WARN），不影响保存
         * 本身；无卡时内部直接拒绝。备忘录列表下次刷新即可看到这条 */
        (void)voice_memo_import_from_root(name);
        snprintf(s_shot_text, sizeof(s_shot_text), "%s %uKB，用时 %ums", name, (unsigned)(size / 1024),
                 (unsigned)ms);
        s_shot_st = UI_DS_ST_OK;
        PR_NOTICE("wav saved: %s (%u bytes, %u ms)", path, (unsigned)size, (unsigned)ms);
    }
    rec_text_update();
}

/* ---------- 刷新（原 ui_media rec_text_update 迁移，改挂本页控件） ---------- */

static void rec_text_update(void)
{
    char buf[64];
    AUDIO_APP_STATE_E st = audio_app_state();
    bool rec = (AUDIO_APP_RECORDING == st);
    bool has_clip = (AUDIO_APP_READY == st || AUDIO_APP_PLAYING == st);
    unsigned ms = audio_app_ms();

    /* 计时 "分:秒.十分秒"：只含数字/冒号/小数点（cjk_24 字表纪律） */
    snprintf(buf, sizeof(buf), "%u:%02u.%u", ms / 60000u, (ms / 1000u) % 60u, (ms / 100u) % 10u);
    if (0 != strcmp(buf, s_time_buf)) {
        snprintf(s_time_buf, sizeof(s_time_buf), "%s", buf);
        lv_label_set_text(s_time_lbl, s_time_buf);
    }
    if (rec != s_time_red) {
        s_time_red = rec;
        lv_obj_set_style_text_color(s_time_lbl,
                                    lv_color_hex(rec ? UI_COL_ERR_TEXT : UI_COL_TEXT_HI), 0);
    }

    /* REC 红标：录制中显示，其余状态隐藏 */
    if (rec != s_rec_shown) {
        s_rec_shown = rec;
        if (rec) {
            lv_obj_remove_flag(s_rec_lbl, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_rec_lbl, LV_OBJ_FLAG_HIDDEN);
        }
    }

    /* 状态行（16px 居中） */
    if (!audio_app_ready()) {
        snprintf(buf, sizeof(buf), "录音不可用");
    } else {
        switch (st) {
        case AUDIO_APP_RECORDING:
            snprintf(buf, sizeof(buf), "录音中…");
            break;
        case AUDIO_APP_READY:
            snprintf(buf, sizeof(buf), "已录 %u KB，可回放或保存", (unsigned)(audio_app_bytes() / 1024));
            break;
        case AUDIO_APP_PLAYING:
            snprintf(buf, sizeof(buf), "回放中");
            break;
        default:
            /* 有 TF 空闲态显示文件模式上限（2 小时，整小时显示"最长 2 小时"），
             * 无卡显示内存模式上限（20 秒） */
            if (FS_APP_STORAGE_TF == fs_app_storage()) {
                unsigned max_min = (unsigned)(audio_app_file_max_ms() / 60000);

                if (0 == (max_min % 60u)) {
                    snprintf(buf, sizeof(buf), "空闲 · 最长 %u 小时", max_min / 60u);
                } else {
                    snprintf(buf, sizeof(buf), "空闲 · 最长 %u 分钟", max_min);
                }
            } else {
                snprintf(buf, sizeof(buf), "空闲 · 最长 %u 秒",
                         (unsigned)(audio_app_max_ms() / 1000));
            }
            break;
        }
    }
    if (0 != strcmp(buf, s_state_buf)) {
        snprintf(s_state_buf, sizeof(s_state_buf), "%s", buf);
        lv_label_set_text(s_state_lbl, s_state_buf);
    }

    /* 文件模式录音自动停止沿（RECORDING→READY）：按停止原因给提示；用户手动
     * 停止由 stop_cb 先写文案（原因 USER），这里不覆盖 */
    if (AUDIO_APP_RECORDING == s_prev_state && AUDIO_APP_READY == st &&
        audio_app_rec_is_file_mode()) {
        switch (audio_app_rec_stop_reason()) {
        case AUDIO_APP_REC_STOP_MAX_DUR:
            snprintf(s_shot_text, sizeof(s_shot_text), "已录满，已停止并保存");
            s_shot_st = UI_DS_ST_OK;
            break;
        case AUDIO_APP_REC_STOP_SPACE:
            snprintf(s_shot_text, sizeof(s_shot_text), "存储空间不足，已停止并保存");
            s_shot_st = UI_DS_ST_WARN;
            break;
        case AUDIO_APP_REC_STOP_IO:
            snprintf(s_shot_text, sizeof(s_shot_text), "写卡失败，已停止");
            s_shot_st = UI_DS_ST_ERR;
            break;
        case AUDIO_APP_REC_STOP_RING:
            snprintf(s_shot_text, sizeof(s_shot_text), "写入跟不上，已停止");
            s_shot_st = UI_DS_ST_ERR;
            break;
        default:
            break;
        }
    }
    s_prev_state = st;

    /* 主按钮：录制中"停止"MUTED，其余"录音"DANGER */
    if (rec != (0 == strcmp(s_main_buf, "停止"))) {
        snprintf(s_main_buf, sizeof(s_main_buf), "%s", rec ? "停止" : "录音");
        ui_ds_btn_set_text(s_btn_main, s_main_buf);
        ui_ds_btn_set_style(s_btn_main, rec ? UI_DS_BTN_MUTED : UI_DS_BTN_DANGER);
    }

    /* 回放/保存：仅存在录音内容（READY/PLAYING）时显示 */
    if (has_clip != s_ops_shown) {
        s_ops_shown = has_clip;
        if (has_clip) {
            lv_obj_remove_flag(s_btn_play, LV_OBJ_FLAG_HIDDEN);
            lv_obj_remove_flag(s_btn_save, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_btn_play, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(s_btn_save, LV_OBJ_FLAG_HIDDEN);
        }
    }

    /* 页壳状态行 = 原 s_shot_text 提示行（文本/色没变不重复 set） */
    if (0 != strcmp(s_shot_text, s_shot_buf) || s_shot_st != s_shot_st_last) {
        snprintf(s_shot_buf, sizeof(s_shot_buf), "%s", s_shot_text);
        s_shot_st_last = s_shot_st;
        ui_ds_page_status(s_pg, s_shot_text, s_shot_st);
    }

    /* 录满自动停后由 UI 周期收链路（原样保持，避免麦克风常开占 CPU） */
    audio_app_idle_close();
}

static void rec_timer_cb(lv_timer_t *t)
{
    (void)t;

    if (!s_visible) {
        return;
    }
    rec_text_update();
}

/* ---------- 对外（注册表四件套，与 ui_ebook 同形） ---------- */

void ui_recorder_create(lv_obj_t *parent)
{
    ui_ds_page_cfg_t page_cfg = {0};
    lv_obj_t *body = NULL;

    if (NULL != s_pg) {
        return;
    }

    page_cfg.title = "录音机";
    page_cfg.back = UI_DS_BACK_LAUNCHER;
    page_cfg.status0 = "";
    s_pg = ui_ds_page_shell(parent, &page_cfg);
    body = ui_ds_page_body(s_pg);

    /* 计时：ui_ds_status_line 建标后改 24px 字体/居中/一级色
     * （同 ui_settings.c 页壳标题的做法） */
    s_time_lbl = ui_ds_status_line(body, 12, 84, 296, "0:00.0", UI_DS_ST_INFO); /* r9：y24→84 整体下移 */
    lv_obj_set_style_text_font(s_time_lbl, UI_FONT_TITLE, 0);
    lv_obj_set_style_text_color(s_time_lbl, lv_color_hex(UI_COL_TEXT_HI), 0);
    lv_obj_set_style_text_align(s_time_lbl, LV_TEXT_ALIGN_CENTER, 0);

    /* REC 红标：计时右侧（计时文本居中，"0:00.0" 右缘约 body x205）；
     * 走 ui_ds_status_line（默认 cjk_16 + ERR 语义色，避免直接引用字体） */
    s_rec_lbl = ui_ds_status_line(body, 224, 90, 40, "REC", UI_DS_ST_ERR); /* r9：y30→90 */
    lv_obj_add_flag(s_rec_lbl, LV_OBJ_FLAG_HIDDEN);

    /* 状态行：16px 居中，MID 色 */
    s_state_lbl = ui_ds_status_line(body, 12, 124, 296, "空闲", UI_DS_ST_INFO); /* r9：y64→124 */
    lv_obj_set_style_text_color(s_state_lbl, lv_color_hex(UI_COL_TEXT_MID), 0);
    lv_obj_set_style_text_align(s_state_lbl, LV_TEXT_ALIGN_CENTER, 0);

    /* 主按钮（全宽）+ 操作行（回放/保存，初始隐藏） */
    s_btn_main = ui_ds_btn_at(body, 12, 172, 296, "录音", UI_DS_BTN_DANGER, main_cb); /* r9：y112→172 */
    s_btn_play = ui_ds_btn_at(body, 12, 224, 144, "回放", UI_DS_BTN_SECONDARY, play_cb); /* r9：y164→224 */
    s_btn_save = ui_ds_btn_at(body, 164, 224, 144, "保存", UI_DS_BTN_PRIMARY, save_cb); /* r9：y164→224 */
    lv_obj_add_flag(s_btn_play, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_btn_save, LV_OBJ_FLAG_HIDDEN);

    /* 缓存对齐初值（首轮只刷一遍） */
    snprintf(s_time_buf, sizeof(s_time_buf), "0:00.0");
    snprintf(s_main_buf, sizeof(s_main_buf), "录音");
    s_ops_shown = false;
    s_time_red = false;
    s_rec_shown = false;
    s_shot_st_last = UI_DS_ST_DIM;
    s_prev_state = audio_app_state();
    s_saved_name[0] = '\0';

    PR_NOTICE("ui_recorder created");
}

void ui_recorder_on_show(void)
{
    if (NULL == s_pg) {
        return;
    }
    s_visible = true;

    /* shell 生命周期：状态行复位为 status0=""；结果文案随新会话清空 */
    ui_ds_page_on_show(s_pg);
    s_shot_text[0] = '\0';
    s_shot_st = UI_DS_ST_INFO;
    s_prev_state = audio_app_state(); /* 进入页面时对齐当前状态，避免跨页误判自动停沿 */

    rec_text_update(); /* 先刷一次 */

    if (NULL == s_timer) {
        s_timer = lv_timer_create(rec_timer_cb, 100, NULL); /* 仅可见时运行 */
    }
}

void ui_recorder_on_hide(void)
{
    s_visible = false;

    /* 照 ui_media_on_hide 口径：只停自己占着的回放/录音，不误杀他声。
     * 正在录音时离开 = stop_rec（缓冲保留为 READY，回页可回放/保存）；
     * 再收一次空闲链路 */
    arb_release(ARB_SRC_RECPLAY);
    s_prev_state = audio_app_state();
    if (AUDIO_APP_RECORDING == audio_app_state()) {
        audio_app_stop_rec(); /* 文件模式：同步收尾落盘；内存模式：缓冲保留为 READY */
    }
    audio_app_idle_close();

    if (NULL != s_timer) {
        lv_timer_del(s_timer);
        s_timer = NULL;
    }

    /* shell 生命周期：收键盘/关本页弹窗/清状态行（本页无输入框，防御式） */
    ui_ds_page_on_hide(s_pg);
}

void ui_recorder_destroy(void)
{
    ui_recorder_on_hide(); /* 兜底：停回放/录音 + 停 timer（幂等） */

    /* 删页根即整页回收：计时/REC/状态行/三按钮全是页根子孙件 */
    ui_ds_page_delete(s_pg);
    s_pg = NULL;
    s_time_lbl = NULL;
    s_rec_lbl = NULL;
    s_state_lbl = NULL;
    s_btn_main = NULL;
    s_btn_play = NULL;
    s_btn_save = NULL;
    s_timer = NULL;
    s_visible = false;
    s_shot_text[0] = '\0';
    s_shot_st = UI_DS_ST_INFO;
    s_time_buf[0] = '\x01';
    s_state_buf[0] = '\x01';
    s_main_buf[0] = '\x01';
    s_shot_buf[0] = '\x01';
    s_shot_st_last = UI_DS_ST_DIM;
    s_ops_shown = false;
    s_time_red = false;
    s_rec_shown = false;
    s_prev_state = AUDIO_APP_IDLE;
    s_saved_name[0] = '\0';

    PR_NOTICE("ui_recorder destroyed");
}
