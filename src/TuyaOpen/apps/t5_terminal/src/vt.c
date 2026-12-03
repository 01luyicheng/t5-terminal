/**
 * @file vt.c
 * @brief VT100/ANSI 子集：字符网格、CSI 解析、脏行渲染
 *
 * 支持：CR LF BS TAB、CUP/HVP、CUU/CUD/CUF/CUB、ED/EL、SGR(0/1/4/7/22/24/27/
 * 30-37/39/40-47/49/90-97/100-107)、DECSTBM、?25h/l、?1049h/l；
 * 其它 CSI/OSC/DCS 序列安全跳过，不会卡在解析状态。
 */

#include "vt.h"
#include "font8x16.h"

#include <string.h>

#define VT_ATTR_BOLD      0x01
#define VT_ATTR_UNDERLINE 0x02
#define VT_ATTR_REVERSE   0x04

#define VT_PAL_ANSI_N      16
#define VT_PAL_DEFAULT_FG  16
#define VT_PAL_DEFAULT_BG  17
#define VT_PAL_N           18

#define VT_MAX_PAR 8

typedef struct {
    uint8_t ch;   /* 0x20-0x7E，空白为 ' ' */
    uint8_t attr; /* VT_ATTR_* 位或 */
    uint8_t fg;   /* 调色板索引 */
    uint8_t bg;   /* 调色板索引 */
} vt_cell_t;

/* 解析状态 */
enum {
    PS_GROUND = 0,
    PS_ESC,     /* 收到 ESC */
    PS_CSI,     /* ESC [ */
    PS_OSC,     /* ESC ] 或 ESC P，吞到 BEL / ST */
    PS_OSC_ESC, /* OSC 内收到 ESC */
    PS_ESC_ONE, /* ESC ( ) * + # % 等，再吞一个字节 */
};

static vt_cell_t s_cells[VT_ROWS][VT_COLS];
static uint16_t s_pal[VT_PAL_N];

static int s_cx;
static int s_cy;
static uint8_t s_fg = VT_PAL_DEFAULT_FG;
static uint8_t s_bg = VT_PAL_DEFAULT_BG;
static uint8_t s_attr = 0;
static int s_top = 0;
static int s_bot = VT_ROWS - 1;
static bool s_cursor_on = true;
static bool s_wrap = false;

static uint32_t s_dirty = 0; /* bit y 表示第 y 行需要重画 */
static bool s_updated = false;

static uint8_t s_ps = PS_GROUND;
static int s_par[VT_MAX_PAR];
static int s_npar = 0;
static int s_cur_par = 0;
static bool s_par_active = false;
static bool s_priv = false;

/* ---------- 脏行 ---------- */

static void mark_rows(int y0, int y1)
{
    int y = 0;

    if (y0 < 0) {
        y0 = 0;
    }
    if (y1 > VT_ROWS - 1) {
        y1 = VT_ROWS - 1;
    }
    for (y = y0; y <= y1; y++) {
        s_dirty |= (uint32_t)1u << y;
    }
    s_updated = true;
}

static void mark_row(int y)
{
    mark_rows(y, y);
}

static void mark_all(void)
{
    s_dirty = ((uint32_t)1u << VT_ROWS) - 1u;
    s_updated = true;
}

/* ---------- 调色板 ---------- */

static void palette_init(void)
{
    /* 16 色 ANSI 标准配色（已换算成 RGB565） */
    static const uint16_t ansi[VT_PAL_ANSI_N] = {
        0x0000, /* 0 黑 */
        0xA800, /* 1 红 */
        0x0540, /* 2 绿 */
        0xAAA0, /* 3 黄 */
        0x0015, /* 4 蓝 */
        0xA815, /* 5 品红 */
        0x0555, /* 6 青 */
        0xAD55, /* 7 浅灰 */
        0x52AA, /* 8 深灰 */
        0xFAAA, /* 9 亮红 */
        0x57EA, /* 10 亮绿 */
        0xFFEA, /* 11 亮黄 */
        0x52BF, /* 12 亮蓝 */
        0xFABF, /* 13 亮品红 */
        0x57FF, /* 14 亮青 */
        0xFFFF, /* 15 白 */
    };

    memcpy(s_pal, ansi, sizeof(ansi));
    s_pal[VT_PAL_DEFAULT_FG] = 0xD69A; /* 默认前景：#D0D0D0 浅灰 */
    s_pal[VT_PAL_DEFAULT_BG] = 0x0882; /* 默认背景：#0B1014 近黑 */
}

/* ---------- 网格操作 ---------- */

static void cell_blank(vt_cell_t *c)
{
    c->ch = ' ';
    c->attr = 0;
    c->fg = s_fg;
    c->bg = s_bg;
}

static void clear_lines(int y0, int y1)
{
    int x = 0;
    int y = 0;

    if (y0 < 0) {
        y0 = 0;
    }
    if (y1 > VT_ROWS - 1) {
        y1 = VT_ROWS - 1;
    }
    for (y = y0; y <= y1; y++) {
        for (x = 0; x < VT_COLS; x++) {
            cell_blank(&s_cells[y][x]);
        }
    }
    mark_rows(y0, y1);
}

static void scroll_up(int n)
{
    int i = 0;
    int y = 0;
    int x = 0;

    if (n <= 0) {
        return;
    }
    if (n > s_bot - s_top + 1) {
        n = s_bot - s_top + 1;
    }
    for (i = 0; i < n; i++) {
        for (y = s_top; y < s_bot; y++) {
            memcpy(&s_cells[y][0], &s_cells[y + 1][0], sizeof(s_cells[0]));
        }
        for (x = 0; x < VT_COLS; x++) {
            cell_blank(&s_cells[s_bot][x]);
        }
    }
    mark_rows(s_top, s_bot);
}

static void cursor_goto(int x, int y)
{
    if (x < 0) {
        x = 0;
    }
    if (x > VT_COLS - 1) {
        x = VT_COLS - 1;
    }
    if (y < 0) {
        y = 0;
    }
    if (y > VT_ROWS - 1) {
        y = VT_ROWS - 1;
    }
    if (x == s_cx && y == s_cy) {
        return;
    }
    mark_row(s_cy);
    mark_row(y);
    s_cx = x;
    s_cy = y;
}

static void line_feed(void)
{
    s_wrap = false;

    if (s_cy == s_bot) {
        scroll_up(1);
    } else if (s_cy < VT_ROWS - 1) {
        mark_row(s_cy);
        mark_row(s_cy + 1);
        s_cy++;
    }
}

static void put_char(uint8_t ch)
{
    vt_cell_t *c = NULL;

    if (s_wrap) {
        s_wrap = false;
        s_cx = 0;
        line_feed();
    }

    c = &s_cells[s_cy][s_cx];
    c->ch = ch;
    c->attr = s_attr;
    c->fg = s_fg;
    c->bg = s_bg;
    mark_row(s_cy);

    if (s_cx < VT_COLS - 1) {
        s_cx++;
    } else {
        s_wrap = true; /* 写满一列，下一个字符自动换行 */
    }
}

static void tab_forward(void)
{
    int nx = (s_cx / 8 + 1) * 8;

    if (nx > VT_COLS - 1) {
        nx = VT_COLS - 1;
    }
    s_wrap = false;
    cursor_goto(nx, s_cy);
}

/* ---------- CSI 动作 ---------- */

static int par_get(int idx, int def)
{
    if (idx < 0 || idx >= s_npar) {
        return def;
    }
    return s_par[idx];
}

static void erase_display(int mode)
{
    int y = 0;
    int x = 0;

    s_wrap = false;

    if (mode == 0) {
        for (x = s_cx; x < VT_COLS; x++) {
            cell_blank(&s_cells[s_cy][x]);
        }
        mark_row(s_cy);
        clear_lines(s_cy + 1, VT_ROWS - 1);
    } else if (mode == 1) {
        clear_lines(0, s_cy - 1);
        for (x = 0; x <= s_cx && x < VT_COLS; x++) {
            cell_blank(&s_cells[s_cy][x]);
        }
        mark_row(s_cy);
    } else {
        /* 2/3：整屏（没有回滚缓冲，3 等同于 2） */
        for (y = 0; y < VT_ROWS; y++) {
            for (x = 0; x < VT_COLS; x++) {
                cell_blank(&s_cells[y][x]);
            }
        }
        mark_all();
    }
}

static void erase_line(int mode)
{
    int x = 0;

    s_wrap = false;

    if (mode == 0) {
        for (x = s_cx; x < VT_COLS; x++) {
            cell_blank(&s_cells[s_cy][x]);
        }
    } else if (mode == 1) {
        for (x = 0; x <= s_cx && x < VT_COLS; x++) {
            cell_blank(&s_cells[s_cy][x]);
        }
    } else {
        for (x = 0; x < VT_COLS; x++) {
            cell_blank(&s_cells[s_cy][x]);
        }
    }
    mark_row(s_cy);
}

static void sgr_apply(void)
{
    int i = 0;

    if (s_npar == 0) {
        s_attr = 0;
        s_fg = VT_PAL_DEFAULT_FG;
        s_bg = VT_PAL_DEFAULT_BG;
        return;
    }

    for (i = 0; i < s_npar; i++) {
        int p = s_par[i];

        /* 38/48 扩展色（含 5;n 或 2;r;g;b）不支持，整段跳过 */
        if (p == 38 || p == 48) {
            if (i + 1 < s_npar && s_par[i + 1] == 5) {
                i += 2;
            } else if (i + 1 < s_npar && s_par[i + 1] == 2) {
                i += 4;
            }
            continue;
        }
        if (p == 0) {
            s_attr = 0;
            s_fg = VT_PAL_DEFAULT_FG;
            s_bg = VT_PAL_DEFAULT_BG;
        } else if (p == 1) {
            s_attr |= VT_ATTR_BOLD;
        } else if (p == 4) {
            s_attr |= VT_ATTR_UNDERLINE;
        } else if (p == 7) {
            s_attr |= VT_ATTR_REVERSE;
        } else if (p == 22) {
            s_attr &= (uint8_t)~VT_ATTR_BOLD;
        } else if (p == 24) {
            s_attr &= (uint8_t)~VT_ATTR_UNDERLINE;
        } else if (p == 27) {
            s_attr &= (uint8_t)~VT_ATTR_REVERSE;
        } else if (p >= 30 && p <= 37) {
            s_fg = (uint8_t)(p - 30);
        } else if (p == 39) {
            s_fg = VT_PAL_DEFAULT_FG;
        } else if (p >= 40 && p <= 47) {
            s_bg = (uint8_t)(p - 40);
        } else if (p == 49) {
            s_bg = VT_PAL_DEFAULT_BG;
        } else if (p >= 90 && p <= 97) {
            s_fg = (uint8_t)(p - 90 + 8);
        } else if (p >= 100 && p <= 107) {
            s_bg = (uint8_t)(p - 100 + 8);
        } else {
            /* 其它 SGR（斜体 / 闪烁 / 字体选择等）忽略 */
        }
    }
    mark_row(s_cy);
}

static void set_dec_mode(bool on)
{
    bool handled = false;

    for (int i = 0; i < s_npar; i++) {
        int p = s_par[i];

        if (p == 25) {
            s_cursor_on = on;
            mark_row(s_cy);
            handled = true;
        } else if (p == 1049 || p == 1047) {
            /* 备用屏：只做清屏 + 光标回左上，不保存主屏内容 */
            s_attr = 0;
            s_fg = VT_PAL_DEFAULT_FG;
            s_bg = VT_PAL_DEFAULT_BG;
            s_cx = 0;
            s_cy = 0;
            s_wrap = false;
            clear_lines(0, VT_ROWS - 1);
            handled = true;
        } else {
            /* 其它私有模式忽略 */
        }
    }
    (void)handled;
}

static void set_scroll_region(void)
{
    int top = par_get(0, 1) - 1;
    int bot = par_get(1, VT_ROWS) - 1;

    if (s_npar == 0) {
        s_top = 0;
        s_bot = VT_ROWS - 1;
    } else {
        if (top < 0) {
            top = 0;
        }
        if (bot > VT_ROWS - 1) {
            bot = VT_ROWS - 1;
        }
        if (bot <= top) {
            return; /* 非法范围，保持原滚动区 */
        }
        s_top = top;
        s_bot = bot;
    }
    cursor_goto(0, 0);
}

static void csi_dispatch(uint8_t final)
{
    int n = par_get(0, 1);

    if (n < 1) {
        n = 1;
    }

    switch (final) {
    case 'H':
    case 'f':
        cursor_goto(par_get(1, 1) - 1, par_get(0, 1) - 1);
        s_wrap = false;
        break;
    case 'A':
        cursor_goto(s_cx, s_cy - n);
        s_wrap = false;
        break;
    case 'B':
        cursor_goto(s_cx, s_cy + n);
        s_wrap = false;
        break;
    case 'C':
        cursor_goto(s_cx + n, s_cy);
        s_wrap = false;
        break;
    case 'D':
        cursor_goto(s_cx - n, s_cy);
        s_wrap = false;
        break;
    case 'G':
        cursor_goto(n - 1, s_cy);
        s_wrap = false;
        break;
    case 'd':
        cursor_goto(s_cx, n - 1);
        s_wrap = false;
        break;
    case 'J':
        erase_display(par_get(0, 0));
        break;
    case 'K':
        erase_line(par_get(0, 0));
        break;
    case 'm':
        sgr_apply();
        break;
    case 'r':
        set_scroll_region();
        break;
    case 'h':
        if (s_priv) {
            set_dec_mode(true);
        }
        break;
    case 'l':
        if (s_priv) {
            set_dec_mode(false);
        }
        break;
    default:
        /* 未实现的 CSI 一律忽略 */
        break;
    }
}

static void csi_reset(void)
{
    s_npar = 0;
    s_cur_par = 0;
    s_par_active = false;
    s_priv = false;
}

/* ---------- 字节解析 ---------- */

static void csi_push_param(void)
{
    if (s_npar < VT_MAX_PAR) {
        s_par[s_npar] = s_par_active ? s_cur_par : 0;
        s_npar++;
    }
    s_cur_par = 0;
    s_par_active = false;
}

static void feed_byte(uint8_t b)
{
    switch (s_ps) {
    case PS_GROUND:
        if (b == 0x1B) {
            s_ps = PS_ESC;
        } else if (b == '\r') {
            s_cx = 0;
            s_wrap = false;
            mark_row(s_cy);
        } else if (b == '\n') {
            line_feed();
        } else if (b == '\b') {
            if (s_cx > 0) {
                s_cx--;
            }
            s_wrap = false;
            mark_row(s_cy);
        } else if (b == '\t') {
            tab_forward();
        } else if (b >= 0x20 && b <= 0x7E) {
            put_char(b);
        } else {
            /* BEL / 其它控制字符 / 非 ASCII（不支持中文）忽略 */
        }
        break;

    case PS_ESC:
        if (b == '[') {
            csi_reset();
            s_ps = PS_CSI;
        } else if (b == ']' || b == 'P') {
            s_ps = PS_OSC;
        } else if (b == '(' || b == ')' || b == '*' || b == '+' || b == '#' || b == '%' || b == ' ') {
            s_ps = PS_ESC_ONE;
        } else if (b == 'D') {
            s_ps = PS_GROUND;
            line_feed();
        } else {
            /* ESC 7/8、ESC =/>、单字节 ESC 序列：直接回地面 */
            s_ps = PS_GROUND;
        }
        break;

    case PS_ESC_ONE:
        s_ps = PS_GROUND;
        break;

    case PS_CSI:
        if (b >= '0' && b <= '9') {
            if (s_cur_par > 9999) {
                s_cur_par = 9999;
            } else {
                s_cur_par = s_cur_par * 10 + (int)(b - '0');
            }
            s_par_active = true;
        } else if (b == ';') {
            csi_push_param();
        } else if (b == '?') {
            if (s_npar == 0 && !s_par_active) {
                s_priv = true;
            }
        } else if (b >= 0x40 && b <= 0x7E) {
            csi_push_param();
            csi_dispatch(b);
            s_ps = PS_GROUND;
        } else {
            /* 0x20-0x3F 的中间字节忽略，序列继续 */
        }
        break;

    case PS_OSC:
        if (b == 0x07) {
            s_ps = PS_GROUND;
        } else if (b == 0x1B) {
            s_ps = PS_OSC_ESC;
        } else {
            /* 丢弃 OSC/DCS 内容 */
        }
        break;

    case PS_OSC_ESC:
        if (b == '\\') {
            s_ps = PS_GROUND;
        } else if (b != 0x1B) {
            s_ps = PS_OSC;
        } else {
            /* 连续 ESC，保持在等 ST 状态 */
        }
        break;

    default:
        s_ps = PS_GROUND;
        break;
    }
}

/* ---------- 渲染 ---------- */

static void render_row(uint16_t *dst, uint32_t stride_bytes, int y)
{
    uint8_t *row_base = (uint8_t *)dst + (size_t)y * VT_CELL_H * stride_bytes;
    int x = 0;
    int r = 0;
    int b = 0;

    for (x = 0; x < VT_COLS; x++) {
        const vt_cell_t *c = &s_cells[y][x];
        const uint8_t *glyph = NULL;
        uint16_t fg = 0;
        uint16_t bg = 0;
        uint32_t gidx = 0;
        uint16_t *cell_row = (uint16_t *)(row_base + (size_t)x * VT_CELL_W * 2);
        bool underline = false;

        gidx = (c->ch >= 0x20 && c->ch <= 0x7E) ? (uint32_t)(c->ch - 0x20) : 0;
        glyph = font8x16_ascii[gidx];

        fg = s_pal[c->fg < VT_PAL_N ? c->fg : VT_PAL_DEFAULT_FG];
        bg = s_pal[c->bg < VT_PAL_N ? c->bg : VT_PAL_DEFAULT_BG];
        if ((c->attr & VT_ATTR_BOLD) && c->fg < 8) {
            fg = s_pal[c->fg + 8];
        }
        if (c->attr & VT_ATTR_REVERSE) {
            uint16_t t = fg;

            fg = bg;
            bg = t;
        }
        if (s_cursor_on && x == s_cx && y == s_cy) {
            uint16_t t = fg;

            fg = bg;
            bg = t;
        }
        underline = (c->attr & VT_ATTR_UNDERLINE) ? true : false;

        for (r = 0; r < VT_CELL_H; r++) {
            uint16_t *p = (uint16_t *)((uint8_t *)cell_row + (size_t)r * stride_bytes);
            uint8_t bits = glyph[r];

            if (underline && r == 14) {
                for (b = 0; b < 8; b++) {
                    p[b] = fg;
                }
            } else if (bits == 0) {
                for (b = 0; b < 8; b++) {
                    p[b] = bg;
                }
            } else {
                for (b = 0; b < 8; b++) {
                    p[b] = (bits & (uint8_t)(0x80u >> b)) ? fg : bg;
                }
            }
        }
    }
}

/* ---------- 对外接口 ---------- */

void vt_init(void)
{
    palette_init();
    vt_reset();
}

void vt_reset(void)
{
    s_cx = 0;
    s_cy = 0;
    s_fg = VT_PAL_DEFAULT_FG;
    s_bg = VT_PAL_DEFAULT_BG;
    s_attr = 0;
    s_top = 0;
    s_bot = VT_ROWS - 1;
    s_cursor_on = true;
    s_wrap = false;
    s_ps = PS_GROUND;
    csi_reset();

    for (int y = 0; y < VT_ROWS; y++) {
        for (int x = 0; x < VT_COLS; x++) {
            cell_blank(&s_cells[y][x]);
        }
    }
    mark_all();
}

void vt_feed(const uint8_t *data, uint32_t len)
{
    if (data == NULL) {
        return;
    }
    for (uint32_t i = 0; i < len; i++) {
        feed_byte(data[i]);
    }
}

bool vt_take_update(void)
{
    if (!s_updated) {
        return false;
    }
    s_updated = false;
    return true;
}

void vt_render(uint16_t *dst, uint32_t stride_bytes)
{
    uint32_t mask = s_dirty;

    if (dst == NULL || mask == 0) {
        return;
    }

    for (int y = 0; y < VT_ROWS; y++) {
        if ((mask & ((uint32_t)1u << y)) != 0) {
            render_row(dst, stride_bytes, y);
        }
    }
    s_dirty = 0;
}

int vt_dump_text(char *out, int cap)
{
    int n = 0;

    if (NULL == out || cap <= 0) {
        return 0;
    }

    for (int y = 0; y < VT_ROWS && n < cap - 1; y++) {
        int last = VT_COLS - 1;

        while (last >= 0 && s_cells[y][last].ch == ' ') {
            last--;
        }
        for (int x = 0; x <= last && n < cap - 1; x++) {
            uint8_t ch = s_cells[y][x].ch;

            out[n++] = (ch >= 0x20 && ch <= 0x7e) ? (char)ch : ' ';
        }
        if (y != VT_ROWS - 1 && n < cap - 1) {
            out[n++] = '|';
        }
    }
    out[n] = '\0';

    return n;
}
