/**
 * @file t5_remote.c
 * @brief t5_terminal 开发机遥控真机通路
 *
 * 组成：
 *  1. UART0 CLI（115200 8N1，/dev/ttyACM0）：tal_cli_init_with_uart(TUYA_UART_NUM_0)。
 *  2. t5_shot：把"当前正在扫描输出的那一帧"（全帧缓冲池中的 node->disp_fb，
 *     即玻璃上真实像素，含状态栏/顶层/键盘全部图层）整帧拷到 PSRAM，再
 *     RLE + base64 分块输出，每块带 CRC16-CCITT，PC 端可校验坏块。
 *  3. t5_down/t5_move/t5_up/t5_tap：触摸注入。做法是包住既有触摸 indev 的
 *     read 回调（lv_indev_get_read_cb / lv_indev_set_read_cb），有注入事件时
 *     返回注入坐标与按下态，否则回落原回调——手势/滚动/长按走的与真实触摸
 *     完全同一条 LVGL 路径。
 *  4. 延迟测量：注入按下到 read 回调消费、按下到之后第一帧 flush 完成
 *     （包装 display 的 flush_cb，以"最后一块 flush 完成"记一帧刷完），
 *     抬起后同口径。超时上限 1 s，超时如实报告。
 *
 * 线程模型：
 *  - CLI 命令在 cli 线程执行；对 LVGL 状态的访问（截图取帧、indev/flush 包装）
 *    全部走 lv_vendor_disp_lock()/unlock()（与 lv_task_handler 同一把
 *    g_disp_mutex）。触摸注入状态仅是 32 位 volatile 变量，写侧同样在
 *    disp lock 内短临界区完成。
 *  - read 回调 / flush 回调都在 LVGL 线程（已在 disp lock 内）执行，只写
 *    时间戳 volatile，不拿任何新锁，无死锁路径。
 *  - 300 KB 截图缓冲与编码缓冲全部静态分配在 PSRAM，栈上无大对象
 *    （cli 线程栈仅 3072 B）。
 */

#include "tal_api.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Kconfig 宏（CONFIG_ENABLE_SERIAL_CLI_CMD 等）在构建生成的 tuya_kconfig.h */
#include "tuya_kconfig.h"

#if defined(ENABLE_SERIAL_CLI_CMD) && (ENABLE_SERIAL_CLI_CMD == 1)

#include "tal_cli.h"
#include "tal_uart.h"
#include "tal_system.h"
#include "tal_memory.h"
#include "tuya_cloud_types.h"

#include "lvgl.h"
#include "lv_vendor.h"
#include "lv_port_disp.h"
/* 读 display->flush_cb 原回调（LVGL 9.1 无公共 getter），路径相对 lvgl 源根 */
#include "src/display/lv_display_private.h"

#include "tdl_display_manage.h"

#include "ui_app.h"
#include "key_app.h"

#include "t5_remote.h"

/***********************************************************
************************macro define************************
***********************************************************/

#define T5_REMOTE_UART          TUYA_UART_NUM_0

/* 截图尺寸上限：3.5" 480x320 RGB565 竖屏 = 320*480*2 = 307200 */
#define T5_SHOT_MAX_BYTES       (320 * 480 * 2)
/* RLE 分块：每块原始字节数（块数 = ceil(total / RAW_PER_CHUNK)） */
#define T5_RLE_CHUNK_RAW        2048
/* RLE 最坏膨胀：每 2 字节像素 -> (count,lo,hi) 3 字节 = 1.5x */
#define T5_RLE_CHUNK_MAX        (T5_RLE_CHUNK_RAW / 2 * 3 + 4)
/* base64 输出 = 4/3 * 输入，行缓冲留裕量 */
#define T5_LINE_MAX             ((T5_RLE_CHUNK_MAX * 4 / 3) + 64)

/* 延迟测量超时上限 */
#define T5_LAT_TIMEOUT_MS       1000

/***********************************************************
***********************type define**************************
***********************************************************/

typedef void (*t5_frame_done_cb_t)(void);

/***********************************************************
********************function declaration********************
***********************************************************/

/* lv_port_disp.c 中新增的只读接口：取当前正在输出的一帧（disp lock 内调用） */
extern TDL_DISP_FRAME_BUFF_T *lv_port_disp_get_cur_fb(lv_display_t *disp);

/***********************************************************
***********************variable define**********************
***********************************************************/

static const char *s_b64_tab =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

/* ---- 截图缓冲（PSRAM，init 时分配） ---- */
static uint8_t *s_snap_buf   = NULL;    /* 整帧快照 307200 B */
static uint8_t *s_rle_buf    = NULL;    /* 单块 RLE 输出 */
static char    *s_line_buf   = NULL;    /* 单行 base64 输出 */

/* ---- 触摸注入状态（读：LVGL 线程 read 回调；写：cli 线程，均 32 位对齐） ---- */
static volatile bool     s_inj_pressed    = false; /* 注入按下持续态 */
static volatile bool     s_inj_pend_down  = false; /* 有 down 待 read 消费 */
static volatile bool     s_inj_up_pending = false; /* 有 up 待 read 消费 */
static volatile int32_t  s_inj_x          = 0;
static volatile int32_t  s_inj_y          = 0;

/* ---- 延迟测量时间戳（volatile 32 位毫秒） ---- */
static volatile uint32_t s_ts_inject_down = 0;
static volatile uint32_t s_ts_read_down   = 0;
static volatile uint32_t s_ts_inject_up   = 0;
static volatile uint32_t s_ts_read_up     = 0;
static volatile uint32_t s_ts_frame_flush = 0;    /* 每帧最后一块 flush 完成 */

/* ---- indev / flush 包装 ---- */
static lv_indev_t          *s_wrapped_indev   = NULL;
static lv_indev_read_cb_t   s_orig_read_cb    = NULL;
static lv_display_t        *s_disp            = NULL;
static lv_display_flush_cb_t s_orig_flush_cb  = NULL;

/***********************************************************
*********************static function***********************
***********************************************************/

static uint32_t t5_now_ms(void)
{
    return (uint32_t)tal_system_get_millisecond();
}

static void t5_out_line(const char *s, uint32_t len)
{
    tal_uart_write(T5_REMOTE_UART, (const uint8_t *)s, len);
}

static void t5_out_str(const char *s)
{
    t5_out_line(s, strlen(s));
}

/* CRC16-CCITT-FALSE：poly 0x1021, init 0xFFFF, 不反射，无异或输出 */
static uint16_t t5_crc16(const uint8_t *data, uint32_t len)
{
    uint16_t crc = 0xFFFF;
    uint32_t i;
    int b;

    for (i = 0; i < len; i++) {
        crc ^= (uint16_t)((uint16_t)data[i] << 8);
        for (b = 0; b < 8; b++) {
            if (crc & 0x8000) {
                crc = (uint16_t)((crc << 1) ^ 0x1021);
            } else {
                crc = (uint16_t)(crc << 1);
            }
        }
    }
    return crc;
}

/* ---- base64：in 长度任意，输出到 out，返回写出的字节数 ---- */
static uint32_t t5_base64_encode(const uint8_t *in, uint32_t in_len, char *out)
{
    uint32_t i = 0, o = 0;

    while (i + 3 <= in_len) {
        uint32_t v = ((uint32_t)in[i] << 16) | ((uint32_t)in[i + 1] << 8) | in[i + 2];
        out[o++] = s_b64_tab[(v >> 18) & 0x3F];
        out[o++] = s_b64_tab[(v >> 12) & 0x3F];
        out[o++] = s_b64_tab[(v >> 6) & 0x3F];
        out[o++] = s_b64_tab[v & 0x3F];
        i += 3;
    }
    if (i + 1 == in_len) {
        uint32_t v = (uint32_t)in[i] << 16;
        out[o++] = s_b64_tab[(v >> 18) & 0x3F];
        out[o++] = s_b64_tab[(v >> 12) & 0x3F];
        out[o++] = '=';
        out[o++] = '=';
    } else if (i + 2 == in_len) {
        uint32_t v = ((uint32_t)in[i] << 16) | ((uint32_t)in[i + 1] << 8);
        out[o++] = s_b64_tab[(v >> 18) & 0x3F];
        out[o++] = s_b64_tab[(v >> 12) & 0x3F];
        out[o++] = s_b64_tab[(v >> 6) & 0x3F];
        out[o++] = '=';
    }
    return o;
}

/* ---- RGB565 RLE：像素流 (count<=255, lo, hi) 三元组，返回输出长度 ---- */
static uint32_t t5_rle_rgb565(const uint8_t *in, uint32_t in_bytes, uint8_t *out)
{
    uint32_t ip = 0, op = 0;
    uint32_t npix = in_bytes / 2;

    while (ip < npix) {
        uint16_t cur = (uint16_t)(in[ip * 2] | ((uint16_t)in[ip * 2 + 1] << 8));
        uint32_t run = 1;
        while (run < 255 && (ip + run) < npix) {
            uint16_t nx = (uint16_t)(in[(ip + run) * 2] | ((uint16_t)in[(ip + run) * 2 + 1] << 8));
            if (nx != cur) {
                break;
            }
            run++;
        }
        out[op++] = (uint8_t)run;           /* count: 1..255 */
        out[op++] = (uint8_t)(cur & 0xFF);  /* lo 字节 */
        out[op++] = (uint8_t)(cur >> 8);    /* hi 字节 */
        ip += run;
    }
    return op;
}

/* ---- 等待某个时间戳变为非 0（超时返回 0） ---- */
static uint32_t t5_wait_ts(volatile uint32_t *ts, uint32_t timeout_ms)
{
    uint32_t waited = 0;

    while (*ts == 0) {
        if (waited >= timeout_ms) {
            return 0;
        }
        tal_system_sleep(1);
        waited++;
    }
    return *ts;
}

/* ---- 等待一帧 flush 完成：要求帧时间戳严格晚于 t_after（带回绕比较） ---- */
static uint32_t t5_wait_frame_after(uint32_t t_after, uint32_t timeout_ms)
{
    uint32_t waited = 0;

    while ((int32_t)(s_ts_frame_flush - t_after) <= 0) {
        if (waited >= timeout_ms) {
            return 0;
        }
        tal_system_sleep(1);
        waited++;
    }
    return s_ts_frame_flush;
}

/* ---- 包装后的 indev read 回调（LVGL 线程，处于 disp lock 内） ---- */
static void t5_indev_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    if (s_inj_up_pending) {
        s_ts_read_up = t5_now_ms();
        s_inj_up_pending = false;
        s_inj_pressed = false;
        data->state = LV_INDEV_STATE_RELEASED;
        data->point.x = (lv_coord_t)s_inj_x;
        data->point.y = (lv_coord_t)s_inj_y;
        return;
    }

    if (s_inj_pressed) {
        if (s_inj_pend_down) {
            s_inj_pend_down = false;
            s_ts_read_down = t5_now_ms();
        }
        data->state = LV_INDEV_STATE_PRESSED;
        data->point.x = (lv_coord_t)s_inj_x;
        data->point.y = (lv_coord_t)s_inj_y;
        return;
    }

    if (s_orig_read_cb) {
        s_orig_read_cb(indev, data);
    }
}

/* ---- 包装后的 flush 回调（LVGL 线程）：记录每帧最后一块完成时刻 ---- */
static void t5_flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    bool last = lv_display_flush_is_last(disp);

    if (s_orig_flush_cb) {
        s_orig_flush_cb(disp, area, px_map);
    }

    if (last) {
        s_ts_frame_flush = t5_now_ms();
    }
}

/* ---- 触摸注入：写侧（cli 线程），短临界区持有 disp lock ---- */
static void t5_inject_down(int32_t x, int32_t y)
{
    uint32_t t = t5_now_ms();

    lv_vendor_disp_lock();
    s_ts_read_down = 0;
    s_ts_read_up = 0;
    s_inj_x = x;
    s_inj_y = y;
    s_inj_up_pending = false;
    s_ts_inject_down = t;
    s_inj_pend_down = true;
    s_inj_pressed = true;
    lv_vendor_disp_unlock();
}

static void t5_inject_move(int32_t x, int32_t y)
{
    lv_vendor_disp_lock();
    if (s_inj_pressed) {
        s_inj_x = x;
        s_inj_y = y;
    }
    lv_vendor_disp_unlock();
}

static void t5_inject_up(void)
{
    uint32_t t = t5_now_ms();

    lv_vendor_disp_lock();
    s_ts_read_up = 0;
    s_ts_inject_up = t;
    s_inj_up_pending = true;
    lv_vendor_disp_unlock();
}

/***********************************************************
***********************cmd: t5_info*************************
***********************************************************/

/* 不写死数组长度：条数由下方编译期断言锁定（照 ui_app.c __ui_app_cnt_check
 * 口径），新增应用漏同步名字表时编译失败 */
static const char *s_app_names[] = {
    "clock", "media", "files", "term", "vnc", "launcher", "settings",
    "dl", "pomo", "memo", "book", "note", "sleep", "kitchen", "recorder",
};
typedef char __t5_app_names_cnt_check
    [((int)(sizeof(s_app_names) / sizeof(s_app_names[0])) == UI_APP_ID_COUNT) ? 1 : -1];

static void cmd_t5_info(int argc, char *argv[])
{
    (void)argc;
    (void)argv;

    char line[160];
    int app = ui_app_current_app();
    const char *app_name = "n/a";

    if (app >= 0 && app < UI_APP_ID_COUNT && s_app_names[app]) {
        app_name = s_app_names[app];
    }

    snprintf(line, sizeof(line),
             "T5INFO uptime_ms=%u sram_free=%d psram_free=%d app_id=%d app=%s page=%d",
             (unsigned)t5_now_ms(),
             (int)tal_system_get_free_heap_size(),
             (int)tal_psram_get_free_heap_size(),
             app, app_name, (int)ui_app_current_page());
    t5_out_str(line);
    t5_out_str("\r\n");

    snprintf(line, sizeof(line),
             "T5INFO indev_wrapped=%d disp_hooked=%d s_ts_frame_flush=%u",
             (s_wrapped_indev != NULL), (s_orig_flush_cb != NULL),
             (unsigned)s_ts_frame_flush);
    t5_out_str(line);
    t5_out_str("\r\n");
}

/***********************************************************
***********************cmd: t5_tree**************************
* 把界面对象树连同实际坐标打出来。排布局用：哪个控件占了哪块地方一目了然，
* 不用靠截图量像素。每行 = 缩进 + 类名 + [x1,y1 x2,y2 宽x高] + 标签文本。
* 可选参数：最大深度（默认 9）。隐藏的子树不往下走。
***********************************************************/

/* LVGL 9.1 没有公开"取类名"的接口：按本固件用到的几种控件对号入座，
 * 其余一律当容器显示 */
static const char *t5_cls_name(lv_obj_t *obj)
{
    static const struct {
        const lv_obj_class_t *cls;
        const char *name;
    } tbl[] = {
        {&lv_label_class, "label"},
        {&lv_button_class, "button"},
        {&lv_textarea_class, "textarea"},
        {&lv_canvas_class, "canvas"},
        {&lv_slider_class, "slider"},
        {&lv_bar_class, "bar"},
    };

    for (size_t i = 0; i < sizeof(tbl) / sizeof(tbl[0]); i++) {
        if (lv_obj_check_type(obj, tbl[i].cls)) {
            return tbl[i].name;
        }
    }
    return lv_obj_check_type(obj, &lv_obj_class) ? "obj" : "widget";
}

/* 递归遍历。缓冲区必须是 static：控制台线程栈很小，第一版把 200 字节的行缓冲放在
 * 栈上，嵌套到第 7 层就把栈撑爆、整机重启。命令是串行执行的，静态缓冲没有重入问题 */
static char s_tree_line[200];
static char s_tree_ind[24];
static char s_tree_txt[32];

static void t5_tree_walk(lv_obj_t *obj, int depth, int max_depth)
{
    char *line = s_tree_line;
    char *ind = s_tree_ind;
    int pad = (depth * 2 < 22) ? (depth * 2) : 22;
    lv_area_t a;
    const char *cls = t5_cls_name(obj);

    memset(ind, ' ', (size_t)pad);
    ind[pad] = '\0';
    lv_obj_get_coords(obj, &a);
    snprintf(line, sizeof(s_tree_line), "%s%s%s [%d,%d %d,%d %dx%d]", ind, (NULL != cls) ? cls : "?",
             lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN) ? "(hidden)" : "", (int)a.x1, (int)a.y1,
             (int)a.x2, (int)a.y2, (int)(a.x2 - a.x1 + 1), (int)(a.y2 - a.y1 + 1));

    if (lv_obj_check_type(obj, &lv_label_class)) {
        const char *txt = lv_label_get_text(obj);
        size_t n = 0;

        /* 文本最多带 28 字节，且不截断在多字节字符中间 */
        while (NULL != txt && txt[n] != '\0' && n < 28) {
            n++;
        }
        if (NULL != txt && n > 0) {
            char *buf = s_tree_txt;
            size_t k = n;

            while (k > 0 && (txt[k] & 0xC0) == 0x80) {
                k--;
            }
            memcpy(buf, txt, k);
            buf[k] = '\0';
            if (buf[0] != '\0') {
                strcat(line, " \"");
                strcat(line, buf);
                strcat(line, "\"");
            }
        }
    }
    strcat(line, "\r\n");
    t5_out_str(line);

    if (depth >= max_depth || lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN)) {
        return;
    }
    int n_child = lv_obj_get_child_count(obj);

    for (int i = 0; i < n_child; i++) {
        t5_tree_walk(lv_obj_get_child(obj, (int32_t)i), depth + 1, max_depth);
    }
}

static void cmd_t5_tree(int argc, char *argv[])
{
    int max_depth = 9;

    if (argc > 1 && NULL != argv[1]) {
        max_depth = 0;
        for (const char *p = argv[1]; *p >= '0' && *p <= '9'; p++) {
            max_depth = max_depth * 10 + (*p - '0');
        }
        if (max_depth <= 0 || max_depth > 12) {
            max_depth = 9;
        }
    }

    lv_vendor_disp_lock();
    t5_tree_walk(lv_screen_active(), 0, max_depth);
    lv_vendor_disp_unlock();
}

/***********************************************************
***********************cmd: t5_shot*************************
***********************************************************/

static void cmd_t5_shot(int argc, char *argv[])
{
    (void)argc;
    (void)argv;

    char line[96];
    TDL_DISP_FRAME_BUFF_T *fb = NULL;
    uint16_t w = 0, h = 0;
    uint32_t total = 0, chunks = 0, idx = 0;

    if (NULL == s_disp || NULL == s_snap_buf) {
        t5_out_str("T5SHOT ERR not-ready\r\n");
        return;
    }

    /* LVGL 锁内整帧拷贝到 PSRAM，锁外慢慢编码 */
    lv_vendor_disp_lock();
    fb = lv_port_disp_get_cur_fb(s_disp);
    if (NULL == fb || NULL == fb->frame) {
        lv_vendor_disp_unlock();
        t5_out_str("T5SHOT ERR no-fb\r\n");
        return;
    }
    w = fb->width;
    h = fb->height;
    total = fb->len;
    if (total > T5_SHOT_MAX_BYTES) {
        total = T5_SHOT_MAX_BYTES;
    }
    memcpy(s_snap_buf, fb->frame, total);
    lv_vendor_disp_unlock();

    chunks = (total + T5_RLE_CHUNK_RAW - 1) / T5_RLE_CHUNK_RAW;

    snprintf(line, sizeof(line),
             "T5SHOT v=1 w=%u h=%u bpp=2 total=%u chunks=%u raw_per_chunk=%u crc=ccitt-false\r\n",
             w, h, total, chunks, T5_RLE_CHUNK_RAW);
    t5_out_str(line);

    for (idx = 0; idx < chunks; idx++) {
        uint32_t off = idx * T5_RLE_CHUNK_RAW;
        uint32_t raw_len = (total - off > T5_RLE_CHUNK_RAW) ? T5_RLE_CHUNK_RAW : (total - off);
        uint32_t rle_len = t5_rle_rgb565(s_snap_buf + off, raw_len, s_rle_buf);
        uint16_t crc = t5_crc16(s_rle_buf, rle_len);
        uint32_t b64_len = t5_base64_encode(s_rle_buf, rle_len, s_line_buf);

        /* 行格式：C<idx> <crc16 hex> <base64>\r\n */
        {
            char head[24];
            int hn = snprintf(head, sizeof(head), "C%u %04x ", (unsigned)idx, crc);
            /* 先写头，再写 b64 数据，最后 CRLF：避免大块拼接 memcpy */
            t5_out_line(head, (uint32_t)hn);
            t5_out_line(s_line_buf, b64_len);
            t5_out_str("\r\n");
        }
    }

    snprintf(line, sizeof(line), "T5SHOTEND ok=%u\r\n", (unsigned)chunks);
    t5_out_str(line);
}

/***********************************************************
*********************cmd: t5_tap etc************************
***********************************************************/

static void cmd_t5_down(int argc, char *argv[])
{
    int x = 0, y = 0;

    if (argc >= 3) {
        x = atoi(argv[1]);
        y = atoi(argv[2]);
    }
    if (x < 0) x = 0;
    if (y < 0) y = 0;

    t5_inject_down(x, y);

    char line[96];
    snprintf(line, sizeof(line), "T5DOWN_OK x=%d y=%d\r\n", x, y);
    t5_out_str(line);
}

static void cmd_t5_move(int argc, char *argv[])
{
    int x = 0, y = 0;

    if (argc >= 3) {
        x = atoi(argv[1]);
        y = atoi(argv[2]);
    }
    t5_inject_move(x, y);

    char line[96];
    snprintf(line, sizeof(line), "T5MOVE_OK x=%d y=%d pressed=%d\r\n", x, y, (int)s_inj_pressed);
    t5_out_str(line);
}

static void cmd_t5_up(int argc, char *argv[])
{
    (void)argc;
    (void)argv;

    t5_inject_up();
    t5_out_str("T5UP_OK\r\n");
}

static void cmd_t5_tap(int argc, char *argv[])
{
    char line[192];
    int x = 0, y = 0, hold_ms = 80;

    if (argc >= 3) {
        x = atoi(argv[1]);
        y = atoi(argv[2]);
    }
    if (argc >= 4) {
        hold_ms = atoi(argv[3]);
    }
    if (hold_ms < 0) {
        hold_ms = 0;
    }
    if (x < 0) x = 0;
    if (y < 0) y = 0;

    uint32_t t0 = t5_now_ms();
    t5_inject_down(x, y);

    /* 按下 -> read 回调消费 */
    uint32_t t_rd = t5_wait_ts(&s_ts_read_down, T5_LAT_TIMEOUT_MS);

    tal_system_sleep((uint32_t)hold_ms);

    uint32_t t1 = t5_now_ms();
    t5_inject_up();

    /* 抬起 -> read 回调消费 */
    uint32_t t_ru = t5_wait_ts(&s_ts_read_up, T5_LAT_TIMEOUT_MS);

    /* 按下 / 抬起 -> 之后第一帧刷完（flush 时间戳需严格晚于注入时刻） */
    uint32_t f1 = t5_wait_frame_after(t0, T5_LAT_TIMEOUT_MS);
    uint32_t f2 = t5_wait_frame_after(t1, T5_LAT_TIMEOUT_MS);

    int n = snprintf(line, sizeof(line),
                     "TAP_OK x=%d y=%d hold=%d"
                     " press_to_read=%s press_to_frame=%s"
                     " release_to_read=%s release_to_frame=%s\r\n",
                     x, y, hold_ms,
                     (t_rd ? "" : "timeout"),
                     (f1 ? "" : "timeout"),
                     (t_ru ? "" : "timeout"),
                     (f2 ? "" : "timeout"));
    t5_out_line(line, n);

    n = snprintf(line, sizeof(line),
                 "TAP_MS press_to_read=%u press_to_frame=%u release_to_read=%u release_to_frame=%u\r\n",
                 (unsigned)(t_rd ? t_rd - t0 : 0),
                 (unsigned)(f1 ? f1 - t0 : 0),
                 (unsigned)(t_ru ? t_ru - t1 : 0),
                 (unsigned)(f2 ? f2 - t1 : 0));
    t5_out_line(line, n);
}

/***********************************************************
***********************cmd: t5_keypub************************
* 把设备 SSH 公钥那一行（"ecdsa-sha2-nistp256 <base64> t5@board"）
* 原样打到命令串口，供 PC 端追加到服务器 authorized_keys。
* 公钥不是秘密；私钥永远不出板子。
***********************************************************/

static void cmd_t5_keypub(int argc, char *argv[])
{
    (void)argc;
    (void)argv;

    const char *line;

    if (!key_app_ready()) {
        t5_out_str("not ready\r\n");
        return;
    }

    line = key_app_pubkey_line();
    if (NULL == line) {
        t5_out_str("not ready\r\n");
        return;
    }

    t5_out_str(line);
    t5_out_str("\r\n");
}

/***********************************************************
*********************cmd table / init***********************
***********************************************************/

static const cli_cmd_t s_t5_cmds[] = {
    {
        .name = "t5_shot",
        .help = "dump current full frame as RLE+base64 chunks with per-chunk CRC16",
        .func = cmd_t5_shot,
    },
    {
        .name = "t5_tap",
        .help = "t5_tap x y [hold_ms=80]: inject tap, report inject->read/flush latencies",
        .func = cmd_t5_tap,
    },
    {
        .name = "t5_down",
        .help = "t5_down x y: inject touch down",
        .func = cmd_t5_down,
    },
    {
        .name = "t5_move",
        .help = "t5_move x y: inject touch move",
        .func = cmd_t5_move,
    },
    {
        .name = "t5_up",
        .help = "t5_up: inject touch up",
        .func = cmd_t5_up,
    },
    {
        .name = "t5_info",
        .help = "t5_info: uptime, free mem, current app/page",
        .func = cmd_t5_info,
    },
    {
        .name = "t5_tree",
        .help = "t5_tree [max_depth]: dump widget tree with coords",
        .func = cmd_t5_tree,
    },
    {
        .name = "t5_keypub",
        .help = "t5_keypub: print device SSH public key line",
        .func = cmd_t5_keypub,
    },
};

void t5_remote_init(void)
{
    OPERATE_RET rt = OPRT_OK;

    /* 1. CLI：UART0 115200 8N1（SDK 写死在 tal_cli_init_with_uart 内） */
    rt = tal_cli_init_with_uart(T5_REMOTE_UART);
    if (OPRT_OK != rt) {
        PR_ERR("t5_remote: cli init failed %d", rt);
        return;
    }

    /* 2. PSRAM 缓冲（栈上不留大对象） */
    s_snap_buf = (uint8_t *)tal_psram_malloc(T5_SHOT_MAX_BYTES);
    s_rle_buf  = (uint8_t *)tal_psram_malloc(T5_RLE_CHUNK_MAX);
    s_line_buf = (char *)tal_psram_malloc(T5_LINE_MAX);
    if (NULL == s_snap_buf || NULL == s_rle_buf || NULL == s_line_buf) {
        PR_ERR("t5_remote: psram alloc failed snap=%p rle=%p line=%p",
               s_snap_buf, s_rle_buf, s_line_buf);
    }

    /* 3. 包装触摸 indev 的 read 回调：与真实触摸同一条 LVGL 路径 */
    lv_vendor_disp_lock();
    lv_indev_t *ind = NULL;
    while ((ind = lv_indev_get_next(ind)) != NULL) {
        if (lv_indev_get_type(ind) == LV_INDEV_TYPE_POINTER) {
            break;
        }
    }
    if (ind) {
        s_wrapped_indev = ind;
        s_orig_read_cb = lv_indev_get_read_cb(ind);
        lv_indev_set_read_cb(ind, t5_indev_read_cb);
    }
    lv_vendor_disp_unlock();

    /* 4. 包装 display flush 回调：记录"一帧刷完"时刻，供延迟测量 */
    lv_vendor_disp_lock();
    s_disp = lv_port_get_lv_disp_by_name(DISPLAY_NAME);
    if (s_disp) {
        s_orig_flush_cb = s_disp->flush_cb;
        lv_display_set_flush_cb(s_disp, t5_flush_cb);
    }
    lv_vendor_disp_unlock();

    /* 5. 注册 t5_* 命令组 */
    rt = tal_cli_cmd_register((cli_cmd_t *)s_t5_cmds,
                              sizeof(s_t5_cmds) / sizeof(s_t5_cmds[0]));
    if (OPRT_OK != rt) {
        PR_ERR("t5_remote: cmd register failed %d", rt);
        return;
    }

    PR_NOTICE("t5_remote ready: indev_wrap=%d disp_wrap=%d psram=%d",
              (s_wrapped_indev != NULL), (s_orig_flush_cb != NULL),
              (s_snap_buf != NULL));
}

#else /* !ENABLE_SERIAL_CLI_CMD */

#include "t5_remote.h"

void t5_remote_init(void)
{
    /* CLI 关闭：零残留 */
}

#endif /* ENABLE_SERIAL_CLI_CMD */
