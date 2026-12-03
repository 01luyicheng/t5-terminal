/**
 * @file tf_check.h
 * @brief P7 TF 卡体检 / 格式化端到端自测
 */

#ifndef __TF_CHECK_H__
#define __TF_CHECK_H__

#include "tal_api.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 同步执行 TF 体检（只读，不改卡上任何内容）
 *
 * 列 /sdcard 根目录条目（[D]/文件名/字节数，最多 60 条）、对子目录递归统计
 * 文件数与总字节（一层子目录各附前 5 个文件名）、汇总文件数/总字节/容量剩余。
 * 日志前缀统一 "TF CHECK"。
 * @return 0 通过；<0 根目录不可读等失败
 */
int tf_check_run(void);

/**
 * @brief 同步执行端到端自测（写卡验证）
 *
 * mkdir /sdcard/t5_term → 写文件读回校验 → rename/delete 校验 →
 * 录音 2 s 存 WAV 读回校验头（RIFF + 44 字节头 + 数据长度）。
 * @param big_write true=写 1 MB 测速文件（格式化镜像自动跑）；
 *                  false=只写 4 KB 小文件做 rename/delete（交付形态不做 1 MB 写测）
 * @return 0 全部通过（内部打 "TF E2E PASS"）；<0 失败（内部打 "TF E2E FAIL <步骤>"）
 */
int tf_e2e_run(bool big_write);

/**
 * @brief 启动后台体检线程（幂等）
 *
 * 开机 ~15 s（UI 稳定后）体检一次；T5_TF_FORMAT_ENABLE=1 的测试镜像在体检后
 * 警告 10 s → unmount → mkfs → 重挂载 → 打新容量 → 跑全量端到端自测。
 */
void tf_check_start(void);

#ifdef __cplusplus
}
#endif

#endif /* __TF_CHECK_H__ */
