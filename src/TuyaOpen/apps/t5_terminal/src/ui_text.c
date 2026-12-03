/**
 * @file ui_text.c
 * @brief 界面文案工具实现
 */

#include "ui_text.h"
#include "ui_font.h"

#include "tal_api.h"

#include <stdio.h>
#include <string.h>

/* ---------- 状态 / 错误中文化 ---------- */

const char *ui_text_net_state(const char *raw)
{
    if (NULL == raw) {
        return "-";
    }
    if (0 == strcmp(raw, "CONNECTING")) {
        return "连接中";
    }
    if (0 == strcmp(raw, "ONLINE")) {
        return "已联网";
    }
    if (0 == strcmp(raw, "FAIL")) {
        return "连接失败";
    }
    if (0 == strcmp(raw, "IDLE")) {
        return "未连接";
    }

    return raw;
}

const char *ui_text_ssh_state(const char *raw)
{
    if (NULL == raw) {
        return "-";
    }
    if (0 == strcmp(raw, "CONNECTING")) {
        return "连接中";
    }
    if (0 == strcmp(raw, "HANDSHAKE")) {
        return "握手中";
    }
    if (0 == strcmp(raw, "AUTH")) {
        return "认证中";
    }
    if (0 == strcmp(raw, "SHELL")) {
        return "已登录";
    }
    if (0 == strcmp(raw, "ERROR")) {
        return "出错";
    }
    if (0 == strcmp(raw, "IDLE")) {
        return "空闲";
    }

    return raw;
}

const char *ui_text_vnc_state(const char *raw)
{
    if (NULL == raw) {
        return "-";
    }
    if (0 == strcmp(raw, "CONNECT")) {
        return "连接中";
    }
    if (0 == strcmp(raw, "HELLO")) {
        return "握手中";
    }
    if (0 == strcmp(raw, "READY")) {
        return "已连接";
    }
    if (0 == strcmp(raw, "RETRY")) {
        return "重试中";
    }
    if (0 == strcmp(raw, "ERROR")) {
        return "出错";
    }
    if (0 == strcmp(raw, "IDLE")) {
        return "空闲";
    }

    return raw;
}

const char *ui_text_err(const char *raw)
{
    if (NULL == raw || '\0' == raw[0]) {
        return "未知错误";
    }
    if (NULL != strstr(raw, "timeout")) {
        return "连接超时";
    }
    if (NULL != strstr(raw, "resolve")) {
        return "找不到主机";
    }
    if (NULL != strstr(raw, "auth failed")) {
        return "认证失败，请检查密码";
    }
    if (NULL != strstr(raw, "requires password")) {
        return "服务器要密码，请在配置里填写";
    }
    if (NULL != strstr(raw, "refused")) {
        return "服务器拒绝连接";
    }
    if (NULL != strstr(raw, "peer closed") || NULL != strstr(raw, "closed")) {
        return "连接被服务器断开";
    }
    if (NULL != strstr(raw, "not a RFB")) {
        return "对方不是 VNC 服务";
    }
    if (NULL != strstr(raw, "security")) {
        return "服务器加密方式不支持";
    }
    if (NULL != strstr(raw, "not supported") || NULL != strstr(raw, "unsupported")) {
        return "服务器算法不支持";
    }
    if (NULL != strstr(raw, "host key")) {
        return "主机密钥校验失败";
    }
    if (NULL != strstr(raw, "tcp connect") || NULL != strstr(raw, "tcp send") ||
        NULL != strstr(raw, "socket")) {
        return "无法连接服务器";
    }
    if (NULL != strstr(raw, "remote size")) {
        return "远端分辨率异常";
    }

    return "连接失败";
}

/* ---------- UTF-8 安全截断 ---------- */

/* 读一个 UTF-8 字符，返回码点并给出字节数（非法字节按 1 字节吞掉） */
static uint32_t __utf8_next(const char *s, uint32_t *len)
{
    unsigned char c = (unsigned char)s[0];

    if (c < 0x80) {
        *len = 1;
        return c;
    }
    if ((c & 0xE0) == 0xC0 && ((unsigned char)s[1] & 0xC0) == 0x80) {
        *len = 2;
        return (uint32_t)((c & 0x1F) << 6) | ((unsigned char)s[1] & 0x3F);
    }
    if ((c & 0xF0) == 0xE0 && ((unsigned char)s[1] & 0xC0) == 0x80 &&
        ((unsigned char)s[2] & 0xC0) == 0x80) {
        *len = 3;
        return (uint32_t)((c & 0x0F) << 12) | (uint32_t)(((unsigned char)s[1] & 0x3F) << 6) |
               ((unsigned char)s[2] & 0x3F);
    }
    if ((c & 0xF8) == 0xF0 && ((unsigned char)s[1] & 0xC0) == 0x80 &&
        ((unsigned char)s[2] & 0xC0) == 0x80 && ((unsigned char)s[3] & 0xC0) == 0x80) {
        *len = 4;
        return (uint32_t)((c & 0x07) << 18) | (uint32_t)(((unsigned char)s[1] & 0x3F) << 12) |
               (uint32_t)(((unsigned char)s[2] & 0x3F) << 6) | ((unsigned char)s[3] & 0x3F);
    }

    *len = 1;
    return 0xFFFD;
}

void ui_text_fit(char *dst, uint32_t cap, const char *src, const lv_font_t *font, int32_t max_w)
{
    uint32_t total = 0;
    uint32_t i = 0;
    uint32_t keep = 0;
    int32_t ell_w = 0;

    if (NULL == dst || cap < 2) {
        return;
    }
    dst[0] = '\0';
    if (NULL == src || NULL == font) {
        return;
    }

    total = (uint32_t)strlen(src);
    if ((int32_t)lv_text_get_width(src, total, font, 0) <= max_w) {
        snprintf(dst, cap, "%s", src);
        return;
    }

    ell_w = lv_text_get_width("…", (uint32_t)strlen("…"), font, 0);
    if (max_w <= ell_w) {
        snprintf(dst, cap, "…");
        return;
    }

    /* 逐字累加宽度；只在完整字符之后记断点，因此不会切出半个汉字 */
    while (i < total) {
        uint32_t len = 1;
        int32_t w = 0;

        (void)__utf8_next(src + i, &len);
        i += len;
        w = lv_text_get_width(src, i, font, 0);
        if (w + ell_w > max_w) {
            break;
        }
        keep = i;
    }

    if (keep + 3 < cap) {
        memcpy(dst, src, keep);
        dst[keep] = '\0';
        strcat(dst, "…");
    } else {
        /* 容器太小，放不下省略号也放不下原文 */
        dst[0] = '\0';
    }
}

/* ---------- 启动自检 ---------- */

typedef struct {
    uint32_t labels;
    uint32_t chars;
    uint32_t missing;
    uint32_t miss_cp[8];
} font_chk_t;

static void __check_text(font_chk_t *c, const char *txt, const lv_font_t *font)
{
    uint32_t i = 0;

    if (NULL == txt || NULL == font) {
        return;
    }
    while (txt[i] != '\0') {
        uint32_t len = 1;
        uint32_t cp = __utf8_next(txt + i, &len);
        lv_font_glyph_dsc_t dsc;

        i += len;
        c->chars++;
        memset(&dsc, 0, sizeof(dsc));
        if (cp != (uint32_t)'\n' && cp != (uint32_t)'\r' && cp != (uint32_t)'\t' &&
            false == lv_font_get_glyph_dsc(font, &dsc, cp, 0)) {
            if (c->missing < 8) {
                c->miss_cp[c->missing] = cp;
            }
            c->missing++;
        }
    }
}

static lv_obj_tree_walk_res_t __walk_cb(lv_obj_t *obj, void *ud)
{
    font_chk_t *c = (font_chk_t *)ud;
    const char *txt = NULL;
    const lv_font_t *font = NULL;

    if (lv_obj_check_type(obj, &lv_label_class)) {
        txt = lv_label_get_text(obj);
    } else if (lv_obj_check_type(obj, &lv_textarea_class)) {
        txt = lv_textarea_get_text(obj);
    } else {
        return LV_OBJ_TREE_WALK_NEXT;
    }
    if (NULL == txt || '\0' == txt[0]) {
        return LV_OBJ_TREE_WALK_NEXT;
    }

    font = lv_obj_get_style_text_font(obj, LV_PART_MAIN);
    c->labels++;
    __check_text(c, txt, font);

    return LV_OBJ_TREE_WALK_NEXT;
}

void ui_text_selftest(void)
{
    font_chk_t chk;
    char out[96];
    const char *long_name = "这是一段特别长的中文文件名用来测试截断.jpeg";

    memset(&chk, 0, sizeof(chk));
    lv_obj_tree_walk(lv_screen_active(), __walk_cb, &chk);

    if (0 == chk.missing) {
        PR_NOTICE("FONT CHECK: labels=%u chars=%u missing=0 (no box glyph)",
                  (unsigned)chk.labels, (unsigned)chk.chars);
    } else {
        PR_ERR("FONT CHECK: labels=%u chars=%u missing=%u first=U+%04X", (unsigned)chk.labels,
               (unsigned)chk.chars, (unsigned)chk.missing, (unsigned)chk.miss_cp[0]);
    }

    ui_text_fit(out, sizeof(out), long_name, &lv_font_cjk_16, 210);
    int32_t w = lv_text_get_width(out, (uint32_t)strlen(out), &lv_font_cjk_16, 0);

    if (w <= 210) {
        PR_NOTICE("FONT FIT: w=%d<=210 [%s] utf8-safe", (int)w, out);
    } else {
        PR_ERR("FONT FIT: w=%d>210 [%s] overflow", (int)w, out);
    }
}
