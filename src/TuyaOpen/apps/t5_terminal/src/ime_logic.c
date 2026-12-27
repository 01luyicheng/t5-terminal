/**
 * @file ime_logic.c
 * @brief 云输入法纯逻辑实现（见 ime_logic.h）
 */

#include "ime_logic.h"

#include <string.h>

/* ---------- 退避状态机 ---------- */

void ime_backoff_reset(ime_backoff_t *b)
{
    if (NULL == b) {
        return;
    }
    b->next_ok_ms = 0;
    b->wait_ms = 0;
    b->fatal = 0;
}

ime_err_class_t ime_err_classify(int err_code)
{
    /* 本地 -2：未配置网关地址/地址格式错误，重试不会变好，提示用户检查设置 */
    if (-2 == err_code) {
        return IME_ERR_FATAL;
    }
    /* 401/403/404/405/410/413：令牌错/端点不存在/不支持/请求体过大 → 明确不可用 */
    if (401 == err_code || 403 == err_code || 404 == err_code || 405 == err_code ||
        410 == err_code || 413 == err_code || 501 == err_code) {
        return IME_ERR_FATAL;
    }
    /* 其余 4xx（400 参数错等）：同请求重试无意义 */
    if (err_code >= 400 && err_code < 500 && 408 != err_code && 429 != err_code) {
        return IME_ERR_FATAL;
    }
    /* 429 限流 / 408 超时 / 5xx / -1 网络超时解析失败：退避后恢复 */
    return IME_ERR_RETRY;
}

uint32_t ime_backoff_on_error(ime_backoff_t *b, int err_code, uint32_t now_ms)
{
    if (NULL == b) {
        return 0;
    }
    if (IME_ERR_FATAL == ime_err_classify(err_code)) {
        b->fatal = 1;
        b->wait_ms = 0;
        b->next_ok_ms = now_ms; /* fatal 期间 allowed 恒 false，无需再排期 */
        return 0;
    }
    if (0 == b->wait_ms) {
        b->wait_ms = IME_BACKOFF_FIRST_MS;
    } else {
        b->wait_ms *= 2;
        if (b->wait_ms > IME_BACKOFF_MAX_MS) {
            b->wait_ms = IME_BACKOFF_MAX_MS;
        }
    }
    b->next_ok_ms = now_ms + b->wait_ms;
    return b->wait_ms;
}

void ime_backoff_on_ok(ime_backoff_t *b)
{
    ime_backoff_reset(b);
}

bool ime_backoff_allowed(const ime_backoff_t *b, uint32_t now_ms)
{
    if (NULL == b || 0 != b->fatal) {
        return false;
    }
    if (0 == b->wait_ms) {
        return true; /* 未退避（不用 next_ok==0 判：uint32 回绕后 now 可能 > 0x80000000） */
    }
    /* 有符号差值：uint32 回绕时仍正确（now 未到 next_ok 时为负） */
    return (int32_t)(now_ms - b->next_ok_ms) >= 0;
}

bool ime_backoff_fatal(const ime_backoff_t *b)
{
    return (NULL != b) && (0 != b->fatal);
}

/* ---------- 候选栏排版 ---------- */

void ime_bar_fit(const int *need_w, int n, int avail_w, int gap, int max_slots, ime_bar_fit_t *out)
{
    int used = 0;

    if (NULL == out) {
        return;
    }
    out->count = 0;
    if (NULL == need_w || n <= 0 || avail_w <= 0 || max_slots <= 0) {
        return;
    }
    if (max_slots > IME_BAR_MAX_SLOTS) {
        max_slots = IME_BAR_MAX_SLOTS;
    }
    if (gap < 0) {
        gap = 0;
    }
    for (int i = 0; i < n && i < max_slots; i++) {
        int w = need_w[i];
        int add = 0;

        if (w < 1) {
            w = 1;
        }
        add = (out->count > 0) ? (gap + w) : w;
        if (used + add > avail_w) {
            if (0 == out->count) {
                /* 首个候选超宽：裁到整行可用宽并 DOT 截断，至少给一个可点候选 */
                out->width[0] = avail_w;
                out->count = 1;
            }
            break;
        }
        out->width[out->count++] = w;
        used += add;
    }
}

/* ---------- ctx 联想词环形缓冲 ---------- */

void ime_ctx_init(ime_ctx_ring_t *r)
{
    if (NULL == r) {
        return;
    }
    memset(r, 0, sizeof(*r));
}

void ime_ctx_push(ime_ctx_ring_t *r, const char *word)
{
    int idx = 0;
    char tmp[IME_CTX_WORD_MAX];

    if (NULL == r || NULL == word || '\0' == word[0]) {
        return;
    }
    if (0 == ime_utf8_copy(tmp, sizeof(tmp), word) || '\0' == tmp[0]) {
        return;
    }
    if (r->n < IME_CTX_MAX) {
        idx = (r->head + r->n) % IME_CTX_MAX;
        r->n++;
    } else {
        idx = r->head;
        r->head = (r->head + 1) % IME_CTX_MAX; /* 环形覆盖最旧 */
    }
    memcpy(r->words[idx], tmp, sizeof(r->words[idx]));
}

int ime_ctx_snapshot(const ime_ctx_ring_t *r, const char **out, int max)
{
    int n = 0;

    if (NULL == r || NULL == out || max <= 0) {
        return 0;
    }
    n = (r->n < max) ? r->n : max;
    for (int i = 0; i < n; i++) {
        out[i] = r->words[(r->head + i) % IME_CTX_MAX];
    }
    return n;
}

/* ---------- UTF-8 拷贝 ---------- */

size_t ime_utf8_copy(char *dst, size_t cap, const char *src)
{
    size_t o = 0;
    size_t i = 0;

    if (NULL == dst || 0 == cap) {
        return 0;
    }
    dst[0] = '\0';
    if (NULL == src) {
        return 0;
    }
    while ('\0' != src[i] && o + 1 < cap) {
        unsigned char c = (unsigned char)src[i];
        size_t len = 1;
        bool bad = false;

        if (0 != (c & 0x80)) {
            if ((c & 0xE0) == 0xC0) {
                len = 2;
            } else if ((c & 0xF0) == 0xE0) {
                len = 3;
            } else if ((c & 0xF8) == 0xF0) {
                len = 4;
            } else {
                bad = true; /* 孤立续字节/非法首字节：不写坏 UTF-8 */
            }
        }
        if (bad) {
            break;
        }
        /* 多字节：后续必须全是 10xxxxxx 续字节，否则视为坏输入直接停 */
        if (len > 1) {
            for (size_t k = 1; k < len; k++) {
                unsigned char cc = (unsigned char)src[i + k];

                if ('\0' == src[i + k] || 0x80 != (cc & 0xC0)) {
                    bad = true;
                    break;
                }
            }
        }
        if (bad) {
            break;
        }
        /* 剩余空间不足一个完整字符：截断（避免写出半截多字节字符） */
        if (o + len > cap - 1) {
            break;
        }
        memcpy(dst + o, src + i, len);
        o += len;
        i += len;
    }
    dst[o] = '\0';
    return o;
}

/* ---------- 拼音合法音节表（与服务端 _PYLLABLES_RAW 同步） ---------- */

static const char kPySyllables[] =
    "a ai an ang ao ba bai ban bang bao bei ben beng bi bian biao bie bin bing bo bu "
    "ca cai can cang cao ce ceng cha chai chan chang chao che chen cheng chi chong chou chu "
    "chuai chuan chuang chui chun chuo ci cong cou cu cuan cui cun cuo da dai dan dang dao de "
    "deng di dia dian diao die ding diu dong dou du duan dui dun duo e en er fa fan fang fei fen "
    "feng fo fou fu ga gai gan gang gao ge gei gen geng gong gou gu gua guai guan guang gui gun "
    "guo ha hai han hang hao he hei hen heng hong hou hu hua huai huan huang hui hun huo ji jia "
    "jian jiang jiao jie jin jing jiong jiu ju juan jue jun ka kai kan kang kao ke kei ken keng "
    "kong kou ku kua kuai kuan kuang kui kun kuo la lai lan lang lao le lei leng li lia lian liang "
    "liao lie lin ling liu long lou lu lv luan lue lun luo ma mai man mang mao me mei men meng mi "
    "mian miao mie min ming miu mo mou mu na nai nan nang nao ne nei nen neng ni nian niang niao "
    "nie nin ning niu nong nu nv nuan nue nuo o ou pa pai pan pang pao pei pen peng pi pian piao "
    "pie pin ping po pou pu qi qia qian qiang qiao qie qin qing qiong qiu qu quan que qun ran rang "
    "rao re ren reng rong rou ru ruan rui run ruo sa sai san sang sao se sen seng sha shai shan "
    "shang shao she shen sheng shi shou shu shua shuai shuan shuang shui shun shuo si song sou su "
    "suan sui sun suo ta tai tan tang tao te teng ti tian tiao tie ting tong tou tu tuan tui tun "
    "tuo wa wai wan wang wei wen weng wo wu xi xia xian xiang xiao xie xin xing xiong xiu xu xuan "
    "xue xun ya yan yang yao ye yi yin ying yo yong you yu yuan yue yun za zai zan zang zao ze zei "
    "zen zeng zha zhai zhan zhang zhao zhe zhen zheng zhi zhong zhou zhu zhua zhuai zhuan zhuang "
    "zhui zhun zhuo zi zong zou zu zuan zui zun zuo";

static bool ime_syllable_is_known(const char *s, size_t len)
{
    const char *p = kPySyllables;

    while ('\0' != *p) {
        const char *tok = p;

        while ('\0' != *p && ' ' != *p) {
            p++;
        }
        if ((size_t)(p - tok) == len && 0 == memcmp(tok, s, len)) {
            return true;
        }
        if (' ' == *p) {
            p++;
        }
    }
    return false;
}

bool ime_py_ends_with_syllable(const char *py)
{
    size_t len = 0;
    size_t maxlen = 0;

    if (NULL == py || '\0' == py[0]) {
        return false;
    }
    len = strlen(py);
    /* 合法音节最长 6（zhuang/chuang/shuang）、最短 1（a/e/o） */
    maxlen = (len < 6) ? len : 6;
    for (size_t l = maxlen; l >= 1; l--) {
        if (ime_syllable_is_known(py + len - l, l)) {
            return true;
        }
    }
    return false;
}
