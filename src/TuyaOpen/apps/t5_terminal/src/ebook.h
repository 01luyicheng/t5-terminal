/**
 * @file ebook.h
 * @brief 电子书分页引擎：/sdcard/t5_term/books/ 下 UTF-8 文本的 seek 分页
 *
 * 设计要点（详细推导见 SELF_REVIEW.md）：
 * - 版式固定 v1：每页 EBOOK_ROWS_PER_PAGE 行 × EBOOK_COLS_PER_ROW 字（16px
 *   中文字体，320 宽下留 24px 边距，17×16=272px 正好），字号不做菜单；
 * - 不整本进内存：页表（每页起始字节偏移数组）由常驻引擎线程开书时一次性
 *   分块扫描建立（PSRAM，增量 realloc）；翻页渲染 = seek 页偏移读 1KB 块
 *   解析，文本缓存只存当前页+相邻页（各 1KB，远小于规格的 32KB 防御上限）；
 * - UTF-8 边界：页表记录的偏移天然落在字符边界（扫描时逐字符推进）；块读
 *   用尾部续接，多字节字符跨块不切半；页首尾若发现不完整序列按字节吞掉
 *   （与 ui_text.c __utf8_next 同语义，不会死循环）；
 * - \r\n 归一：CRLF / CR / LF 都算一个换行，渲染统一输出 '\n'；
 * - 断点续读：tal_kv 键 ebook_pos_<文件名FNV-1a哈希8位十六进制>，值为页首
 *   字节偏移的十进制字符串；开书自动恢复，找不到书/偏移越界即忽略；
 * - 编码不支持：非 UTF-8（GBK 等）开书即报 EBOOK_ST_UNSUPPORTED，UI 显示
 *   "编码不支持"占位。
 */

#ifndef __EBOOK_H__
#define __EBOOK_H__

#include "tal_api.h"

#ifdef __cplusplus
extern "C" {
#endif

#define EBOOK_BOOKS_DIR       "/sdcard/t5_term/books"
#define EBOOK_ROWS_PER_PAGE   11 /* 每页行数：文本区 264px / 行高 24px（16 字高 + 8 行距） */
#define EBOOK_COLS_PER_ROW    17 /* 每行字数：320 - 2×24 边距 = 272px / 16px 字宽 */

/* 公开给 UI 层使用：路径缓冲与渲染输出缓冲大小（必须与引擎内定义一致） */
#define EBOOK_PATH_MAX        160
#define EBOOK_PAGE_TEXT_MAX   1024 /* 11 行 × 17 字 × 4B UTF-8 + 换行 < 780B，留余量 */

/* 引擎状态机 */
typedef enum {
    EBOOK_ST_IDLE = 0,     /* 未打开书 */
    EBOOK_ST_OPENING,      /* 引擎线程正在扫描页表（大书需百 ms 级） */
    EBOOK_ST_READY,        /* 页表就绪，可翻页/渲染 */
    EBOOK_ST_ERROR,        /* 打开/读取失败（无卡、文件消失等） */
    EBOOK_ST_UNSUPPORTED,  /* 非 UTF-8 编码 */
} EBOOK_ST_E;

/* 快照（UI timer 轮询；全是标量，锁内拷贝，无指针悬垂） */
typedef struct {
    EBOOK_ST_E st;
    int      total_pages;
    int      cur_page;      /* 0 基 */
    uint32_t file_size;
    uint32_t cur_page_off;  /* 当前页起始字节偏移（渲染/进度用） */
    bool     resumed;       /* 本次打开从 kv 恢复了断点 */
} EBOOK_INFO_T;

/**
 * @brief 初始化引擎（惰性建锁/信号量/常驻线程），幂等
 * @return 0 成功；<0 资源创建失败（open 会报错）
 */
int ebook_init(void);

/**
 * @brief 异步开书：置请求即返回，UI 轮询 ebook_snapshot() 看结果
 *
 * 同一时间只有一本书；重复 open 等价换书（旧书页表在新表就绪后释放）。
 * 开书成功后自动查 kv 断点，命中则直接跳到上次阅读页（resumed=1）。
 * @return 0 请求已受理；<0 引擎未初始化/路径非法
 */
int ebook_open(const char *path);

/**
 * @brief 关书：释放页表回 IDLE（保存进度由 UI 层先调 ebook_pos_save）
 */
void ebook_close(void);

/* 拷贝标量快照（任意线程可调；内部持锁，勿在持锁状态下调用本函数） */
void ebook_snapshot(EBOOK_INFO_T *out);

/**
 * @brief 跳页（0 基）。只更新引擎当前页号；渲染由 UI 调 ebook_render()
 * @return 0 成功；<0 非 READY 或页号越界
 */
int ebook_page_goto(int page);

/**
 * @brief 渲染"当前页"文本到 out（UI 线程同步做：seek+读 1KB+解析，<5ms）
 *
 * 先查页缓存（当前+相邻 3 槽），未命中才读文件；命中相邻页时零 IO。
 * 输出已按 17 字/行插入 '\n'、CRLF 归一，直接可喂 lv_label。
 * @param out_len 输出文本字节数（不含 '\0'，可 NULL）
 * @param eof     当前页是否为最后一页（可 NULL）
 * @return 0 成功；<0 非 READY 或读文件失败
 */
int ebook_render(char *out, int cap, int *out_len, bool *eof);

/**
 * @brief 断点续读：把当前页起始偏移写入 kv（key 规则见文件头注释）
 * @return 0 成功；<0 非 READY 或 kv 写失败
 */
int ebook_pos_save(const char *book_name);

/**
 * @brief 取当前书名（拷贝语义，UI 展示用）
 * @return true 有书且已拷入 out；false 未开书/参数错
 */
bool ebook_book_name(char *out, int cap);

#ifdef __cplusplus
}
#endif

#endif /* __EBOOK_H__ */
