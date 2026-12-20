/**
 * @file cfg_backup.h
 * @brief 配置备份到 TF 卡 / 从 TF 卡恢复（加密，设备侧 I/O 层）
 *
 * 设计约束（与界面/README 同口径）：
 * - 只备份显式白名单里的"用户配置"键，设备运行态/缓存（TOFU 指纹、天气缓存、
 *   阅读断点、下载历史、番茄钟统计等）不导出；
 * - 文件内容全程加密（PBKDF2-HMAC-SHA256 20000 次 → AES-256-CBC + HMAC-SHA256），
 *   TF 卡可拔可换，明文存 Wi-Fi 密码/API 密钥不可接受；
 * - 口令最少 4 个字符；忘记口令无法恢复（文件里没有任何口令线索）；
 * - 写文件先写临时文件再改名，拔卡不会留下半个备份；
 * - 本模块函数是同步阻塞的（PBKDF2 + 卡读写），只允许在工作线程调用；
 *   界面线程只在操作完成后读结果快照。
 *
 * 明文结构：{"items":[{"key":"wifi_cfg","data":"<base64 原始 KV 值>"}, ...]}
 * "原始 KV 值"就是 tal_kv_get 的字节（经 tal_kv 自身加密落盘前的应用层值），
 * 恢复时原样 tal_kv_set 回去——不经过 cfg_store 的解码/掩码逻辑。
 */

#ifndef __CFG_BACKUP_H__
#define __CFG_BACKUP_H__

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CFG_BACKUP_FILE      "/sdcard/t5/config/t5-config-backup.json"
#define CFG_BACKUP_DIR       "/sdcard/t5/config"
#define CFG_BACKUP_PASS_MIN  4
#define CFG_BACKUP_PASS_MAX  64 /* 软键盘 prompt 输入上限（字节） */

/* 返回码：0 成功，负值为具体错误（界面按码给不同文案） */
#define CFG_BACKUP_OK              0
#define CFG_BACKUP_ERR_PARAM     (-1)
#define CFG_BACKUP_ERR_NO_CARD   (-2) /* 未插 TF 卡/卡不可写 */
#define CFG_BACKUP_ERR_NO_FILE   (-3) /* 卡上没有备份文件 */
#define CFG_BACKUP_ERR_BAD_FORMAT (-4) /* JSON/字段/base64 不合法 */
#define CFG_BACKUP_ERR_VERSION   (-5) /* 版本不认识 */
#define CFG_BACKUP_ERR_AUTH      (-6) /* HMAC 不符：口令错或文件被改 */
#define CFG_BACKUP_ERR_CRYPTO    (-7)
#define CFG_BACKUP_ERR_IO        (-8)
#define CFG_BACKUP_ERR_NOSPACE   (-9) /* 内容超过 64KB 文件上限 */
#define CFG_BACKUP_ERR_EMPTY     (-10) /* 白名单里没有任何可备份的键 */

/* 卡上备份的元信息（只解析文件头，不解密） */
typedef struct {
    bool card_ready; /* TF 卡已挂载 */
    bool has_file;   /* 备份文件存在 */
    bool meta_ok;    /* 文件头可解析（格式/版本对） */
    char created[32]; /* ISO8601 UTC 原文 */
    int  items;       /* 文件头声明的条目数；-1 未知 */
} cfg_backup_meta_t;

/* 一次备份/恢复的结果 */
typedef struct {
    int items;   /* 备份：写入文件头的条目数；恢复：文件里合法条目数 */
    int changed; /* 恢复：实际覆盖的键数（值相同跳过的不计） */
} cfg_backup_result_t;

/**
 * @brief 查询卡与备份文件状态（工作线程调用；读文件头，不解密）
 *
 * 无卡不算失败：card_ready=false 返回 OK，界面据此置灰。
 * @return CFG_BACKUP_OK / CFG_BACKUP_ERR_IO / CFG_BACKUP_ERR_BAD_FORMAT /
 *         CFG_BACKUP_ERR_VERSION / CFG_BACKUP_ERR_NOSPACE
 */
int cfg_backup_query(cfg_backup_meta_t *out);

/**
 * @brief 备份白名单配置到 TF 卡（工作线程调用）
 * @return CFG_BACKUP_OK / NO_CARD / IO / NOSPACE / EMPTY / CRYPTO / PARAM
 */
int cfg_backup_create(const char *pass, cfg_backup_result_t *out);

/**
 * @brief 从 TF 卡恢复并逐键覆盖（工作线程调用）
 *
 * 值相同的键跳过写入（避免无谓 flash 磨损），changed 记实际覆盖数。
 * 只接受白名单键与 hostkey_*；文件里出现其它键一律跳过（防恶意文件注入）。
 * @return CFG_BACKUP_OK / NO_CARD / NO_FILE / BAD_FORMAT / VERSION / AUTH /
 *         CRYPTO / IO / NOSPACE / PARAM
 */
int cfg_backup_restore(const char *pass, cfg_backup_result_t *out);

#ifdef __cplusplus
}
#endif

#endif /* __CFG_BACKUP_H__ */
