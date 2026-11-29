/**
 * @file ebook.c
 * @brief 电子书分页引擎实现：常驻线程扫页表（快照+代数号交接），UI 线程
 *        seek 渲染当前页（3 槽 LRU 页缓存）
 *
 * 线程与锁的分工（为什么页表指针可以安全释放）：
 * - s_lock 保护全部共享状态（state/页表指针/页数/当前页/gen）；
 * - UI 渲染只在锁内拷贝"标量"（页偏移、文件大小、路径、gen），文件 IO 与
 *   解析在锁外做——线程 swap 页表并 free 旧表时 UI 不可能正拿着旧表；
 * - 页缓存只在 UI 线程访问（渲染只在 UI 线程发生），槽里记录 gen，换书后
 *   自然失效，无需锁。
 *
 * 引擎线程 while(1) 永不 return（本 SDK tal_thread 返回会留僵尸任务，见
 * fs_app.c 同款注释）；destroy/close 只置代数号中止扫描并释放页表。
 */

#include "ebook.h"
#include "fs_app.h"

#include "fs_posix_shim.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------- 版式常量（推导见文件头与 SELF_REVIEW.md） ----------
 * EBOOK_PAGE_TEXT_MAX / EBOOK_PATH_MAX 已在 ebook.h 公开（UI 层要用） */

#define EBOOK_PAGE_READ     1024 /* 渲染读块：一页源字节最多 ~770B（含行尾 CRLF），1KB 足够 */

#define EBOOK_SCAN_BLOCK    8192 /* 页表扫描分块读大小（不整本进内存） */
#define EBOOK_UTF8_CHECK_BYTES (32 * 1024) /* 编码校验扫描前 32KB */

#define EBOOK_TBL_PAGE_MAX  16384 /* 页表页数上限：16384 页 × 4B = 64KB PSRAM，约 800 万字 */

#define EBOOK_NAME_MAX      64

#define EBOOK_KV_PREFIX     "ebook_pos_"

#define EBOOK_SEEK_SET 0
#define EBOOK_SEEK_END 2

/* ---------- 共享状态（s_lock 保护） ---------- */

static MUTEX_HANDLE s_lock = NULL;
static SEM_HANDLE s_open_sem = NULL;
static THREAD_HANDLE s_thrd = NULL;
static bool s_inited = false;

static volatile EBOOK_ST_E s_state = EBOOK_ST_IDLE;
static volatile int s_total = 0;          /* 总页数 */
static volatile int s_cur = 0;            /* 当前页（0 基） */
static volatile uint32_t s_fsize = 0;
static volatile bool s_resumed = false;   /* 本次打开是否恢复了断点 */
static uint32_t *s_tbl = NULL;            /* 每页起始字节偏移（PSRAM） */
static char s_path[EBOOK_PATH_MAX] = {0}; /* 全路径 */
static char s_name[EBOOK_NAME_MAX] = {0}; /* 纯文件名（kv/显示） */
static volatile uint32_t s_gen = 0;       /* 代数号：换书/关书 ++，扫描中止依据 */

/* 写 s_gen 只在锁内；读（扫描中止检查）允许无锁 volatile 读：单核 M33 上
 * 32 位对齐读原子，晚一拍看到的旧值最多多扫一个 8KB 块（同 pomo.c 的
 * "volatile 标量交接"取舍） */

/* 开书请求（open 时锁内写入，线程被 sem 唤醒后取走） */
static char s_req_path[EBOOK_PATH_MAX] = {0};
static volatile uint32_t s_req_gen = 0;

/* ---------- 页缓存（仅 UI 线程访问，无需锁） ---------- */

typedef struct {
    uint32_t gen; /* 打开书的代数，换书即 miss */
    int      page;
    uint16_t len;
    bool     eof; /* 该页是否到文件尾（缓存命中路径也要给出正确 eof） */
    char     text[EBOOK_PAGE_TEXT_MAX];
} CACHE_SLOT_T;

#define EBOOK_CACHE_SLOTS 3 /* 当前页 + 上/下相邻页 */

static CACHE_SLOT_T *s_cache_ps = NULL;              /* PSRAM 3 槽 */
static CACHE_SLOT_T s_cache_fb[EBOOK_CACHE_SLOTS];   /* 降级：RAM 静态槽 */
static CACHE_SLOT_T *s_cache = NULL;
static int s_cache_n = 0; /* 可用槽数（PSRAM 3 / 降级 1） */

/* ---------- UTF-8 ---------- */

/**
 * @brief 取 UTF-8 字符字节长度
 * @return 1/2/3/4 正常；0 = 数据不足（字符跨块/EOF 截断，需续数据再判）；
 *         -1 = 真非法序列（孤立续字节 0x80-0xBF、0xF8 以上非法首字节、
 *         或数据充足但续字节不合法）
 *
 * 与 ui_text.c __utf8_next 的差别：那里把非法折算为 1 字节吞掉；这里必须
 * 区分"需要更多数据"和"真非法"，否则扫描循环在块尾遇非法字节会反复
 * break-补块死循环，编码校验也会把跨块的合法字符误判为 GBK。
 */
static int __u8_len(const uint8_t *p, uint32_t avail)
{
    uint8_t c = p[0];

    if (c < 0x80) {
        return 1;
    }
    if ((c & 0xE0) == 0xC0) {
        if (avail < 2) {
            return 0;
        }
        return ((p[1] & 0xC0) == 0x80) ? 2 : -1;
    }
    if ((c & 0xF0) == 0xE0) {
        if (avail < 3) {
            return 0;
        }
        return ((p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80) ? 3 : -1;
    }
    if ((c & 0xF8) == 0xF0) {
        if (avail < 4) {
            return 0;
        }
        return ((p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80 && (p[3] & 0xC0) == 0x80) ? 4 : -1;
    }
    return -1;
}

/* 编码校验读块：4KB+4 放局部会直接顶爆引擎线程栈（init 里 stackDepth 只有
 * 4~6KB），改 static。只有引擎线程的 open 流程会进 __check_utf8（串行、
 * 无重入），无并发访问，static 安全。注意 buf 是指针后 sizeof(buf) 不再是
 * 块长，块长一律用 EBOOK_UTF8_BUF_LEN */
#define EBOOK_UTF8_BUF_LEN (4096 + 4) /* +4：块尾残余字符的续接空间 */
static uint8_t s_utf8_buf[EBOOK_UTF8_BUF_LEN];

/**
 * @brief 编码校验：扫前 32KB，出现任何非法 UTF-8 序列判非 UTF-8
 *
 * GBK 的双字节第二字节有约一半落在 0x40-0x7F（UTF-8 续字节不允许），8KB 级
 * GBK 文本几乎必然命中非法序列；反之个别 GBK 序列恰好构成合法 UTF-8 会显示
 * 乱码——v1 接受此局限（SELF_REVIEW.md 记录）。
 *
 * 读块用"尾部续接"（与页表扫描同款）：4KB 块尾的多字节字符不做二次判定，
 * 不会因块边界把合法 UTF-8 误判为 GBK。
 */
static bool __check_utf8(TUYA_FILE f, uint32_t fsize, uint32_t start)
{
    uint8_t *buf = s_utf8_buf;
    uint32_t fill = 0;
    uint32_t i = 0;
    uint32_t fpos = start; /* 已从文件读到的偏移 */

    while (1) {
        /* 补块：残余挪到块头，续读新数据 */
        if (i > 0) {
            memmove(buf, buf + i, fill - i);
            fill -= i;
            i = 0;
        }
        if (fpos < fsize && fill < EBOOK_UTF8_BUF_LEN) {
            uint32_t want = fsize - fpos;
            int got = 0;

            if (want > EBOOK_UTF8_BUF_LEN - fill) {
                want = EBOOK_UTF8_BUF_LEN - fill;
            }
            got = tal_fread(buf + fill, (int)want, f);
            if (got <= 0) {
                fpos = fsize; /* 读失败：以已读内容收尾 */
            } else {
                fill += (uint32_t)got;
                fpos += (uint32_t)got;
            }
        }

        /* 上限：前 32KB 合法即认为全文 UTF-8 */
        if (fpos - start >= EBOOK_UTF8_CHECK_BYTES) {
            return true;
        }

        while (i < fill) {
            int len = __u8_len(buf + i, fill - i);

            if (len < 0) {
                return false; /* 真非法 → GBK 等 */
            }
            if (0 == len) {
                if (fpos >= fsize) {
                    return true; /* 文件尾被截断的多字节字符：宽松放过 */
                }
                break; /* 跨块：续块后重判 */
            }
            i += (uint32_t)len;
        }

        if (i >= fill && fpos >= fsize) {
            return true; /* 全部消费完且文件读尽 */
        }
        if (i >= fill && fpos < fsize) {
            continue; /* 全部消费完但文件还有：续读 */
        }
        if (i < fill && fpos >= fsize) {
            /* EOF 但解析指针没走完：__u8_len 对 EOF 截断已在上面放过，
             * 走到这里说明有非截断残余——继续循环会死等，防御性收尾 */
            return true;
        }
    }
}

/* ---------- 页表扫描（引擎线程内执行） ---------- */

/**
 * @brief 分块扫描全文，建立每页起始偏移表
 * @param my_gen 启动时代数号；发现 s_gen 已变（换书/关书）即中止返回 -1
 * @return 0 成功（tbl/cnt 带出，调用方负责释放）；-1 中止
 *
 * 行计数规则：\r\n / \r / \n 都算一次换行；行内字符（含 ASCII）满
 * EBOOK_COLS_PER_ROW 个也算换行；满 EBOOK_ROWS_PER_PAGE 行翻页。
 * 页边界只可能落在字符边界（pos 总在完整字符之后推进）。
 */
static int __scan_pages(TUYA_FILE f, uint32_t fsize, uint32_t start, uint32_t my_gen,
                        uint32_t **tbl_out, int *cnt_out)
{
    uint32_t cap = 256;
    uint32_t *tbl = NULL;
    uint8_t *buf = NULL;
    uint32_t fill = 0;      /* buf 内有效字节数 */
    uint32_t i = 0;         /* 解析指针 */
    uint32_t fpos = start;  /* 已从文件读到的偏移 */
    uint32_t pos = start;   /* 全局解析位置 */
    int line = 0;
    int col = 0;
    int n = 0;

    buf = (uint8_t *)tal_psram_malloc(EBOOK_SCAN_BLOCK + 4);
    if (NULL == buf) {
        return -2; /* 内存不足 */
    }
    tbl = (uint32_t *)tal_psram_malloc(cap * sizeof(uint32_t));
    if (NULL == tbl) {
        tal_psram_free(buf);
        return -2;
    }
    tbl[n++] = start; /* 第 0 页 */

    while (pos < fsize) {
        /* --- 内层：解析 buf 中现有数据 --- */
        while (i < fill && pos < fsize) {
            int len = __u8_len(buf + i, fill - i);
            uint8_t c = buf[i];
            bool newline = false;

            if (len <= 0) {
                if (0 == len && fpos < fsize) {
                    break; /* 字符跨块尾（数据不足）：补块后重解析 */
                }
                len = 1; /* EOF 处不完整尾字符 / 真非法字节：按 1 字节吞，防死循环 */
            }
            /* CRLF 跨块：'\r' 是块尾最后字节且后面还有数据，补块再判 */
            if ('\r' == c && i + 1 >= fill && fpos < fsize) {
                break;
            }

            pos += (uint32_t)len;
            i += (uint32_t)len;

            if ('\r' == c) {
                if (i < fill && '\n' == buf[i]) {
                    pos += 1;
                    i += 1;
                }
                newline = true;
            } else if ('\n' == c) {
                newline = true;
            } else {
                col++;
                if (col >= EBOOK_COLS_PER_ROW) {
                    newline = true;
                }
            }

            if (newline) {
                col = 0;
                line++;
                if (line >= EBOOK_ROWS_PER_PAGE) {
                    line = 0;
                    if (pos < fsize) {
                        if (n >= EBOOK_TBL_PAGE_MAX) {
                            pos = fsize; /* 页表封顶：超出部分不可达（约 800 万字） */
                            break;
                        }
                        if (n >= (int)cap) {
                            uint32_t *grown = NULL;
                            uint32_t ncap = cap * 2;

                            if (ncap > EBOOK_TBL_PAGE_MAX + 1) {
                                ncap = EBOOK_TBL_PAGE_MAX + 1;
                            }
                            grown = (uint32_t *)tal_psram_realloc(tbl, ncap * sizeof(uint32_t));
                            if (NULL == grown) {
                                pos = fsize; /* realloc 失败：以已有页数收尾 */
                                break;
                            }
                            tbl = grown;
                            cap = ncap;
                        }
                        tbl[n++] = pos; /* 新页起点 = 下一字符偏移（字符边界） */
                    }
                }
            }
        }

        if (pos >= fsize || (i >= fill && fpos >= fsize)) {
            break;
        }

        /* --- 补块：残余挪到块头续读 --- */
        if (i > 0) {
            memmove(buf, buf + i, fill - i);
            fill -= i;
            i = 0;
        }
        {
            uint32_t want = fsize - fpos;
            int got = 0;

            if (want > EBOOK_SCAN_BLOCK) {
                want = EBOOK_SCAN_BLOCK;
            }
            if (want > 0) {
                got = tal_fread(buf + fill, (int)want, f);
                if (got <= 0) {
                    break; /* 读失败（拔卡）：以已扫页数收尾 */
                }
                fill += (uint32_t)got;
                fpos += (uint32_t)got;
            }
        }

        if (s_gen != my_gen) {
            tal_psram_free(tbl);
            tal_psram_free(buf);
            return -1; /* 换书/关书：中止 */
        }
    }

    /* 尾页防空：文件恰在页边界结束时，最后记录的页起点可能 == fsize */
    while (n > 1 && tbl[n - 1] >= fsize) {
        n--;
    }

    tal_psram_free(buf);
    *tbl_out = tbl;
    *cnt_out = n;
    return 0;
}

/* ---------- 断点续读 ---------- */

static void __pos_key(const char *name, char *out, size_t n)
{
    /* FNV-1a 32bit：碰撞概率极低；即使碰撞，最坏是跳到另一本书的旧位置，
     * 不崩溃不丢数据（SELF_REVIEW.md 有讨论） */
    uint32_t h = 2166136261u;

    for (const char *p = name; '\0' != *p; p++) {
        h ^= (uint8_t)*p;
        h *= 16777619u;
    }
    snprintf(out, n, EBOOK_KV_PREFIX "%08x", (unsigned)h);
}

/**
 * @brief 查 kv 断点（handover 锁外调用：tal_kv_get 是 flash IO，持锁做会卡住
 *        UI 快照与扫描中止检查）
 * @return true 且 *out_off 有效 = kv 有断点；false 无断点/内容非法
 *
 * tal_kv_get 返回定长字节串、不保证 NUL 结尾：限长（≤11）memcpy 进局部缓冲
 * 补 NUL 再 strtoul（对齐 llm_client.c __kv_str 的 memcpy+NUL 惯例），防止
 * 解析读越界。
 */
static bool __resume_query(const char *name, uint32_t *out_off)
{
    char key[32];
    char num[12];
    uint8_t *val = NULL;
    size_t len = 0;

    __pos_key(name, key, sizeof(key));
    if (OPRT_OK != tal_kv_get(key, &val, &len) || NULL == val ||
        0 == len || len >= sizeof(num)) {
        if (NULL != val) {
            tal_kv_free(val);
        }
        return false;
    }

    memcpy(num, val, len);
    num[len] = '\0';
    tal_kv_free(val);

    *out_off = (uint32_t)strtoul(num, NULL, 10);
    return true;
}

/**
 * @brief 断点提交（handover 锁内调用）：页表二分找落点页并更新 s_cur。
 *        只碰内存（O(log n) 二分，微秒级），不违反"锁内无 IO"分工
 */
static void __resume_apply(bool hit, uint32_t off)
{
    int lo = 0;
    int hi = 0;
    int page = 0;

    if (!hit || s_resumed || s_total <= 0) {
        return;
    }
    if (off > s_fsize) {
        return; /* 文件变了（重写/换卡）：位置无效，忽略 */
    }

    /* 页表有序：找最后一个 tbl[i] <= off 的页（二分） */
    hi = s_total - 1;
    while (lo < hi) {
        int mid = (lo + hi + 1) / 2;

        if (s_tbl[mid] <= off) {
            lo = mid;
        } else {
            hi = mid - 1;
        }
    }
    page = lo;

    if (page > 0) {
        s_cur = page;
        s_resumed = true;
        PR_NOTICE("ebook resume -> page %d (off %u)", page, (unsigned)off);
    }
}

/* ---------- 打开（引擎线程内执行） ---------- */

static void __do_open(uint32_t my_gen)
{
    TUYA_FILE f = NULL;
    uint32_t fsize = 0;
    uint32_t start = 0;
    uint8_t bom[3] = {0};
    uint32_t *tbl = NULL;
    uint32_t resume_off = 0; /* kv 断点偏移（锁外查出，锁内提交，见下） */
    bool resume_hit = false;
    int n = 0;
    int rt = 0;
    char path[EBOOK_PATH_MAX];
    char name[EBOOK_NAME_MAX];
    const char *slash = NULL;

    if (s_gen != my_gen) {
        return; /* 请求已被更新的 open/close 覆盖 */
    }

    tal_mutex_lock(s_lock);
    snprintf(path, sizeof(path), "%s", s_req_path);
    tal_mutex_unlock(s_lock);

    slash = strrchr(path, '/');
    snprintf(name, sizeof(name), "%s", (NULL != slash) ? slash + 1 : path);

    /* 文件读取全程锁外：扫大书是秒级操作，绝不能锁住 UI 快照 */
    f = tal_fopen(path, "r");
    if (NULL == f) {
        tal_mutex_lock(s_lock);
        if (s_gen == my_gen) {
            s_state = EBOOK_ST_ERROR;
        }
        tal_mutex_unlock(s_lock);
        return;
    }

    {
        int64_t end = 0;

        if (tal_fseek(f, 0, EBOOK_SEEK_END) < 0) {
            tal_fclose(f);
            tal_mutex_lock(s_lock);
            if (s_gen == my_gen) {
                s_state = EBOOK_ST_ERROR;
            }
            tal_mutex_unlock(s_lock);
            return;
        }
        end = tal_ftell(f);
        fsize = (end > 0) ? (uint32_t)end : 0;
        tal_fseek(f, 0, EBOOK_SEEK_SET);
    }

    if (fsize < 1) {
        tal_fclose(f);
        tal_mutex_lock(s_lock);
        if (s_gen == my_gen) {
            s_state = EBOOK_ST_ERROR; /* 空文件按打开失败处理 */
        }
        tal_mutex_unlock(s_lock);
        return;
    }

    /* BOM：UTF-8 BOM 跳过 3 字节 */
    if (3 == tal_fread(bom, 3, f) && 0xEF == bom[0] && 0xBB == bom[1] && 0xBF == bom[2]) {
        start = 3;
    }
    tal_fseek(f, start, EBOOK_SEEK_SET);

    if (!__check_utf8(f, fsize, start)) {
        tal_fclose(f);
        tal_mutex_lock(s_lock);
        if (s_gen == my_gen) {
            s_state = EBOOK_ST_UNSUPPORTED;
        }
        tal_mutex_unlock(s_lock);
        return;
    }
    tal_fseek(f, start, EBOOK_SEEK_SET);

    rt = __scan_pages(f, fsize, start, my_gen, &tbl, &n);
    tal_fclose(f);

    if (0 != rt) {
        if (-2 == rt) {
            tal_mutex_lock(s_lock);
            if (s_gen == my_gen) {
                s_state = EBOOK_ST_ERROR; /* 页表内存不足：按打开失败报 */
            }
            tal_mutex_unlock(s_lock);
        } /* -1 中止：状态已由 open/close 写好，不动 */
        return;
    }

    /* kv 断点查询放锁外：tal_kv_get 是 flash IO，绝不能持锁做（G5）；
     * 查出的偏移在下方 handover 锁内校验提交 */
    resume_hit = __resume_query(name, &resume_off);

    /* 交接：锁内 swap 指针与快照，锁外释放旧表（UI 只持标量，安全） */
    tal_mutex_lock(s_lock);
    if (s_gen == my_gen) {
        uint32_t *old = s_tbl;

        s_tbl = tbl;
        s_total = n;
        s_fsize = fsize;
        s_cur = 0;
        s_resumed = false;
        snprintf(s_path, sizeof(s_path), "%s", path); /* 渲染/预取用 */
        snprintf(s_name, sizeof(s_name), "%s", name);
        s_state = EBOOK_ST_READY;

        __resume_apply(resume_hit, resume_off); /* 锁内：二分 + 提交跳页 */

        tbl = old; /* 借变量传出旧表 */
    }
    tal_mutex_unlock(s_lock);

    if (NULL != tbl) {
        tal_psram_free(tbl);
    }

    PR_NOTICE("ebook open ok: %s %u bytes -> %d pages%s", name, (unsigned)fsize, n,
              s_resumed ? " (resumed)" : "");
}

/* ---------- 引擎线程 ---------- */

static void __ebook_thread(void *arg)
{
    /* 引擎线程私有：上次已完整处理的请求代数。sem 计数会把"同一请求的多次
     * post"排队（open 双击/ close 附加 post），第二轮拿到相同 req_gen 时
     * 若不拦，__do_open 会把已开好的书整本重扫一遍（秒级空转） */
    uint32_t done_gen = 0;

    (void)arg;

    /* 常驻：tal_thread 线程函数返回会留僵尸任务（fs_app.c 同款注释） */
    while (1) {
        uint32_t my_gen = 0;

        tal_semaphore_wait_forever(s_open_sem);

        tal_mutex_lock(s_lock);
        my_gen = s_req_gen;
        tal_mutex_unlock(s_lock);

        /* 重复唤醒（连点两本书 post 了两次）：第二轮 gen 相同直接跳过 */
        if (s_gen != my_gen) {
            continue;
        }
        /* 同一请求的重复 post：已处理过（含失败），不再重扫 */
        if (my_gen == done_gen) {
            continue;
        }

        __do_open(my_gen);
        done_gen = my_gen; /* 处理即记账（成败都算）：仅本线程访问，无需锁 */
    }
}

/* ---------- 页缓存工具（UI 线程） ---------- */

static CACHE_SLOT_T *cache_find(uint32_t gen, int page)
{
    for (int i = 0; i < s_cache_n; i++) {
        if (s_cache[i].gen == gen && s_cache[i].page == page) {
            return &s_cache[i];
        }
    }
    return NULL;
}

static CACHE_SLOT_T *cache_victim(void)
{
    /* 简单轮替：0 下一页预取、1 当前、2 上一页由访问顺序自然形成 */
    static int hand = 0;
    CACHE_SLOT_T *slot = &s_cache[hand];

    hand = (hand + 1) % s_cache_n;
    return slot;
}

/**
 * @brief 渲染一页到缓冲（锁外文件 IO；path 用锁内拷贝的局部副本，避免
 *        渲染期间 close 清空共享 s_path 造成悬垂）
 * @return 0 成功；-1 打不开/读失败
 */
static int __render_page(const char *path, uint32_t off, uint32_t fsize, char *out, int cap,
                         int *out_len, bool *eof)
{
    uint8_t buf[EBOOK_PAGE_READ + 4];
    uint32_t want = fsize - off;
    int got = 0;
    uint32_t i = 0;
    uint32_t pos = off;
    int line = 0;
    int col = 0;
    int olen = 0;
    TUYA_FILE f = NULL;

    if (off >= fsize) {
        if (NULL != out_len) {
            *out_len = 0;
        }
        if (NULL != eof) {
            *eof = true;
        }
        if (cap > 0) {
            out[0] = '\0';
        }
        return 0;
    }

    f = tal_fopen(path, "r");
    if (NULL == f) {
        return -1;
    }

    /* 必须 seek 到页偏移再读：tal_fopen 打开后位置在文件头，不 seek 则所有
     * 非 0 页都会从头读（页码与内容错位，且错误文本还会被写进页缓存放大）。
     * seek 失败按渲染错误处理，绝不能退化为从头读 */
    if (tal_fseek(f, (int64_t)off, EBOOK_SEEK_SET) < 0) {
        tal_fclose(f);
        return -1;
    }

    if (want > EBOOK_PAGE_READ) {
        want = EBOOK_PAGE_READ;
    }
    got = tal_fread(buf, (int)want, f);
    tal_fclose(f);
    if (got <= 0) {
        return -1;
    }

    while (i < (uint32_t)got && line < EBOOK_ROWS_PER_PAGE && pos < fsize) {
        int len = __u8_len(buf + i, (uint32_t)got - i);
        uint8_t c = buf[i];

        if (len <= 0) {
            /* 一页源字节最多 ~770B < 读块 1KB：len==0 只会是 EOF 截断；
             * len<0（非法字节）按页尾处理直接结束，两种情况都不会出现
             * 跨块半字符（页起点是页表记录的字符边界） */
            break;
        }

        pos += (uint32_t)len;
        i += (uint32_t)len;

        if ('\r' == c) {
            if (i < (uint32_t)got && '\n' == buf[i]) {
                pos += 1;
                i += 1;
            }
            if (olen < cap - 1) {
                out[olen++] = '\n';
            }
            line++;
            col = 0;
        } else if ('\n' == c) {
            if (olen < cap - 1) {
                out[olen++] = '\n';
            }
            line++;
            col = 0;
        } else {
            if (olen + len >= cap - 1) {
                break; /* 输出缓冲防御（正常不会触发，见 EBOOK_PAGE_TEXT_MAX 推导） */
            }
            memcpy(out + olen, buf + i - len, (size_t)len);
            olen += len;
            col++;
            if (col >= EBOOK_COLS_PER_ROW) {
                if (olen < cap - 1) {
                    out[olen++] = '\n';
                }
                line++;
                col = 0;
            }
        }
    }

    out[olen] = '\0';
    if (NULL != out_len) {
        *out_len = olen;
    }
    if (NULL != eof) {
        *eof = (pos >= fsize);
    }

    return 0;
}

static int __render_and_cache(const char *path, uint32_t gen, int page, uint32_t off,
                              uint32_t fsize, char *out, int cap, int *out_len, bool *eof,
                              bool fill_cache)
{
    CACHE_SLOT_T *slot = NULL;
    int rt = 0;
    int len = 0;
    bool is_eof = false;

    rt = __render_page(path, off, fsize, out, cap, &len, &is_eof);
    if (0 != rt) {
        return rt;
    }
    if (NULL != out_len) {
        *out_len = len;
    }
    if (NULL != eof) {
        *eof = is_eof;
    }

    if (fill_cache && NULL != s_cache && s_cache_n > 0) {
        slot = cache_victim();
        slot->gen = gen;
        slot->page = page;
        slot->len = (uint16_t)len;
        slot->eof = is_eof;
        memcpy(slot->text, out, (size_t)len + 1);
    }

    return 0;
}

/* 相邻页预取缓冲：仅 UI 线程使用（渲染只在 UI 线程发生），静态避免 1KB 栈占用 */
static char s_prefetch_buf[EBOOK_PAGE_TEXT_MAX];

/* ---------- 对外 ---------- */

int ebook_init(void)
{
    THREAD_CFG_T cfg;
    int rt = OPRT_OK;

    if (s_inited) {
        return OPRT_OK;
    }

    rt = tal_mutex_create_init(&s_lock);
    if (OPRT_OK != rt) {
        return rt;
    }
    rt = tal_semaphore_create_init(&s_open_sem, 0, 2);
    if (OPRT_OK != rt) {
        tal_mutex_release(s_lock);
        s_lock = NULL;
        return rt;
    }

    /* 页缓存：PSRAM 3 槽，失败降级静态 RAM 单槽（相邻页缓存少两槽，
     * 功能不受影响） */
    s_cache_ps = (CACHE_SLOT_T *)tal_psram_malloc(sizeof(CACHE_SLOT_T) * EBOOK_CACHE_SLOTS);
    if (NULL != s_cache_ps) {
        s_cache = s_cache_ps;
        s_cache_n = EBOOK_CACHE_SLOTS;
    } else {
        s_cache = s_cache_fb;
        s_cache_n = 1;
        PR_WARN("ebook cache psram alloc failed, fallback to ram (1 slot)");
    }

    memset(&cfg, 0, sizeof(cfg));
    /* 4KB→6KB：__check_utf8 的读块已挪静态（主因），但 snprintf/日志/局部
     * path 快照等仍有几百字节栈峰值，6KB 留足余量做双保险 */
    cfg.stackDepth = 1024 * 6;
    cfg.priority = THREAD_PRIO_3;
    cfg.thrdname = "ebook_scan";
    cfg.psram_mode = 1;

    rt = tal_thread_create_and_start(&s_thrd, NULL, NULL, __ebook_thread, NULL, &cfg);
    if (OPRT_OK != rt) {
        if (NULL != s_cache_ps) {
            tal_psram_free(s_cache_ps);
            s_cache_ps = NULL;
        }
        s_cache = NULL;
        s_cache_n = 0; /* 槽数与 s_cache 必须同步清零，防降级槽被当成有效缓存访问 */
        tal_semaphore_release(s_open_sem);
        s_open_sem = NULL;
        tal_mutex_release(s_lock);
        s_lock = NULL;
        return rt;
    }

    s_inited = true;
    PR_NOTICE("ebook engine ready");
    return OPRT_OK;
}

int ebook_open(const char *path)
{
    if (NULL == path || '\0' == path[0] || strlen(path) >= EBOOK_PATH_MAX) {
        return OPRT_INVALID_PARM;
    }
    if (!s_inited && OPRT_OK != ebook_init()) {
        return OPRT_COM_ERROR;
    }

    tal_mutex_lock(s_lock);
    snprintf(s_req_path, sizeof(s_req_path), "%s", path);
    s_req_gen = ++s_gen;
    s_state = EBOOK_ST_OPENING;
    tal_mutex_unlock(s_lock);

    tal_semaphore_post(s_open_sem);

    return OPRT_OK;
}

void ebook_close(void)
{
    if (!s_inited) {
        return;
    }

    tal_mutex_lock(s_lock);
    {
        uint32_t *old = s_tbl;

        s_gen++;
        s_state = EBOOK_ST_IDLE;
        s_total = 0;
        s_cur = 0;
        s_fsize = 0;
        s_resumed = false;
        s_tbl = NULL;
        s_path[0] = '\0';
        s_name[0] = '\0';

        tal_mutex_unlock(s_lock);

        if (NULL != old) {
            tal_psram_free(old);
        }
    }

    /* 唤醒线程：若正卡在扫描块间，下一拍看到新 gen 即中止 */
    tal_semaphore_post(s_open_sem);
}

void ebook_snapshot(EBOOK_INFO_T *out)
{
    if (NULL == out) {
        return;
    }

    tal_mutex_lock(s_lock);
    out->st = s_state;
    out->total_pages = s_total;
    out->cur_page = s_cur;
    out->file_size = s_fsize;
    out->cur_page_off = (NULL != s_tbl && s_total > 0) ? s_tbl[s_cur] : 0;
    out->resumed = s_resumed;
    tal_mutex_unlock(s_lock);
}

int ebook_page_goto(int page)
{
    int rt = -1;

    tal_mutex_lock(s_lock);
    if (EBOOK_ST_READY == s_state && page >= 0 && page < s_total) {
        s_cur = page;
        rt = 0;
    }
    tal_mutex_unlock(s_lock);

    return rt;
}

int ebook_render(char *out, int cap, int *out_len, bool *eof)
{
    uint32_t gen = 0;
    uint32_t off = 0;
    uint32_t fsize = 0;
    uint32_t next_off = 0;
    int page = 0;
    int total = 0;
    int rt = -1;
    char path[EBOOK_PATH_MAX];

    if (NULL == out || cap < 2) {
        return OPRT_INVALID_PARM;
    }

    /* 锁内只拷标量：路径/偏移/大小/gen/页号（渲染期间线程 swap 页表并 free
     * 旧表时，这里拿到的偏移标量已经拷出，不受影响） */
    tal_mutex_lock(s_lock);
    if (EBOOK_ST_READY == s_state && NULL != s_tbl && s_total > 0) {
        gen = s_gen;
        page = s_cur;
        total = s_total;
        off = s_tbl[page];
        fsize = s_fsize;
        next_off = (page + 1 < s_total) ? s_tbl[page + 1] : 0;
        snprintf(path, sizeof(path), "%s", s_path);
        rt = 0;
    }
    tal_mutex_unlock(s_lock);

    if (0 != rt) {
        return -1;
    }

    /* 页缓存命中：零 IO 直出（gen 匹配保证书没换，total/页表一致） */
    {
        CACHE_SLOT_T *hit = cache_find(gen, page);

        if (NULL != hit) {
            int clen = (int)hit->len;

            if (clen + 1 > cap) {
                clen = cap - 1;
            }
            memcpy(out, hit->text, (size_t)clen);
            out[clen] = '\0';
            if (NULL != out_len) {
                *out_len = clen;
            }
            if (NULL != eof) {
                *eof = hit->eof; /* 槽里记录渲染时的真实 eof，不近似 */
            }
            rt = 0;
        } else {
            rt = __render_and_cache(path, gen, page, off, fsize, out, cap, out_len, eof,
                                    true);
        }
    }

    /* 相邻页预取：当前页渲染成功后把下一页装进缓存（规格"当前页+相邻页"），
     * 失败静默（下次翻页会再试） */
    if (0 == rt && page + 1 < total && NULL == cache_find(gen, page + 1)) {
        (void)__render_and_cache(path, gen, page + 1, next_off, fsize, s_prefetch_buf,
                                 sizeof(s_prefetch_buf), NULL, NULL, true);
    }

    return rt;
}

int ebook_pos_save(const char *book_name)
{
    EBOOK_INFO_T info;
    char key[32];
    char val[12];
    char nm[EBOOK_NAME_MAX];

    ebook_snapshot(&info);
    if (EBOOK_ST_READY != info.st || info.total_pages <= 0) {
        return -1;
    }

    /* 书名锁内拷贝：s_name 由引擎线程在 open 交接时写入，锁外读有撕裂窗口 */
    tal_mutex_lock(s_lock);
    snprintf(nm, sizeof(nm), "%s", s_name);
    tal_mutex_unlock(s_lock);

    if (NULL != book_name && '\0' != book_name[0]) {
        snprintf(nm, sizeof(nm), "%s", book_name);
    }
    if ('\0' == nm[0]) {
        return -1;
    }

    __pos_key(nm, key, sizeof(key));

    snprintf(val, sizeof(val), "%u", (unsigned)info.cur_page_off);
    if (OPRT_OK != tal_kv_set(key, (const uint8_t *)val, strlen(val))) {
        PR_ERR("ebook pos save failed: %s", key);
        return -2;
    }

    return 0;
}

bool ebook_book_name(char *out, int cap)
{
    bool ok = false;

    if (NULL == out || cap < 2) {
        return false;
    }
    out[0] = '\0';

    /* 拷贝语义：不返回共享缓冲指针，UI 拿到的副本不受引擎写/清空影响 */
    tal_mutex_lock(s_lock);
    if ('\0' != s_name[0]) {
        snprintf(out, (size_t)cap, "%s", s_name);
        ok = true;
    }
    tal_mutex_unlock(s_lock);

    return ok;
}
