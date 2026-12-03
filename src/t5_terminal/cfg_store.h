/**
 * @file cfg_store.h
 * @brief 配置存储公共层：凭据类 KV 读写的唯一入口
 *
 * 阶段 2-B 范围（刻意克制）：只收口"凭据类"——密码、token、API key、私钥。
 * 普通设置（亮度/息屏/铃声音量/下载历史/留言人/模型名/服务地址等）仍由各
 * 模块直接读写 tal_kv，本阶段不动，见 docs/audit/31_修复_cfg_store.md。
 *
 * 三条铁律：
 *
 * 1) 掩码铁律（唯一口径）
 *    读出的凭据只在"展示"时掩码（cfg_store_mask / password 模式），写回时
 *    绝不把掩码字符串当值写进 KV。UI 侧正确姿势是二选一：
 *      a. 回填真值 + 控件 password 模式（视觉圆点），保存时走
 *         cfg_store_set_cred_if_changed()；用户没改就不落盘。
 *      b. 输入框留空表示"保持原值"，保存时传 NULL/空。
 *    为防误用，本层两个写入口都会识别全星号掩码并拒绝（返回
 *    CFG_STORE_ERR_MASK），从机制上保证掩码不可能落盘。
 *
 * 2) KV 初始化幂等
 *    SDK 的 tal_kv_init 不幂等：重复调用会重新派生 seed/key、重建 mutex 并
 *    二次 lfs_mount，旧句柄泄漏，且已落盘凭据在新密钥下不可读（对云服务
 *    等于启动期凭据全丢）。因此全仓只允许经 cfg_store_init() 初始化一次。
 *
 * 3) 加密收口
 *    当前凭据落盘加密由 SDK tal_kv 内部完成（seed/key 派生自固件内置常量）。
 *    这与审计 11 号 P2 的结论一致：能 dump flash 的人可解，不等于安全存储。
 *    应用层不做二次加密（des_ecb 只服务 VNC Auth 协议，不用于存储）。
 *    未来引入新的密钥来源 / 算法，只改 cfg_store.c 里的 __cred_encode /
 *    __cred_decode 两个函数——这是全仓唯一的凭据编解码入口。
 */

#ifndef __CFG_STORE_H__
#define __CFG_STORE_H__

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 返回码：0 成功，负值为具体错误 */
#define CFG_STORE_OK              0
#define CFG_STORE_ERR_NOT_FOUND  (-1) /* 该 key 无值 */
#define CFG_STORE_ERR_PARAM      (-2) /* 参数非法 */
#define CFG_STORE_ERR_MASK       (-3) /* 拒绝写入掩码字符串（铁律 1） */
#define CFG_STORE_ERR_NOSPACE    (-4) /* 调用方缓冲不足 */
#define CFG_STORE_ERR_KV         (-5) /* KV 读写/初始化失败 */

/**
 * @brief 保证 tal_kv_init 全仓只调用一次（幂等）
 *
 * 重复调用直接返回成功，不会再次 tal_kv_init。启动期应在任何可能读凭据的
 * 线程拉起前调用（见 tuya_main.c）。
 *
 * @return CFG_STORE_OK 成功；CFG_STORE_ERR_KV 初始化失败（后续读写会失败）
 */
int cfg_store_init(void);

/**
 * @brief 读一条凭据（二进制安全）
 *
 * @param key      KV key
 * @param buf      输出缓冲；可为 NULL（此时仅探测所需长度到 out_len）
 * @param cap      输出缓冲容量
 * @param out_len  实际写入长度；buf 为 NULL 时为所需长度；失败置 0；可传 NULL
 *
 * 成功时若 cap > len，会额外写 buf[len] = '\0'，方便文本调用方直接当字符串用；
 * 二进制调用方（如私钥 DER）只看 out_len。
 *
 * @return CFG_STORE_OK / ERR_NOT_FOUND / ERR_PARAM / ERR_NOSPACE / ERR_KV
 */
int cfg_store_get_cred(const char *key, void *buf, size_t cap, size_t *out_len);

/**
 * @brief 写一条凭据（二进制安全）
 *
 * len == 0 表示删除该 key（用于用户主动清空凭据）。
 * data 为全星号掩码时拒绝写入，返回 CFG_STORE_ERR_MASK。
 *
 * @return CFG_STORE_OK / ERR_PARAM / ERR_MASK / ERR_KV
 */
int cfg_store_set_cred(const char *key, const void *data, size_t len);

/**
 * @brief 仅在值确实变化时写入（掩码回填铁律的推荐入口）
 *
 * 先读旧值比较，相同则不写，避免无谓 flash 磨损；旧值不存在则写入。
 * data 为全星号掩码时拒绝写入。len == 0 时按删除处理（与 set 一致）。
 *
 * 注意：这里判定的是"字节是否相同"，不是"用户是否编辑过"。UI 回填真值后
 * 用户没改 → 字节相同 → 不落盘；用户改了 → 字节不同 → 落盘。
 *
 * @return CFG_STORE_OK / ERR_PARAM / ERR_MASK / ERR_KV
 */
int cfg_store_set_cred_if_changed(const char *key, const void *data, size_t len);

/**
 * @brief 生成展示用掩码
 *
 * 非空凭据返回固定 "********"；空/NULL 返回 ""。只用于标签、状态行等
 * "已设置/未设置"的视觉表达，绝不能把返回值填进输入框再保存。
 *
 * @return 静态字符串，调用方只读、勿 free
 */
const char *cfg_store_mask(const char *cred);

#ifdef __cplusplus
}
#endif

#endif /* __CFG_STORE_H__ */