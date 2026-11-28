/**
 * @file fs_app.h
 * @brief P3 存储层：TF 卡 / 内部 LittleFS 挂载与文件操作
 */

#ifndef __FS_APP_H__
#define __FS_APP_H__

#include "tal_api.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    FS_APP_STORAGE_NONE = 0,
    FS_APP_STORAGE_TF,       /* /sdcard  FATFS */
    FS_APP_STORAGE_INTERNAL, /* /        LittleFS (usr_config) */
} FS_APP_STORAGE_E;

/* 目录遍历回调：返回非 0 可提前结束 */
typedef int (*FS_APP_LIST_CB)(const char *name, BOOL_T is_dir, uint32_t size, void *arg);

int fs_app_init(void);

/* 启动 TF 热插拔巡检线程（幂等）；首次挂载失败时由 fs_app_init() 自动调用 */
void fs_app_start_watch(void);

FS_APP_STORAGE_E fs_app_storage(void);
const char *fs_app_tag(void);  /* "TF" / "INT" / "NONE" */
const char *fs_app_root(void); /* "/sdcard" / "/" / NULL */
uint32_t fs_app_mount_ms(void); /* 挂载耗时（毫秒） */
bool fs_app_writable(void);

/* 列出 dir 下条目（不含 . / ..） */
int fs_app_list(const char *dir, FS_APP_LIST_CB cb, void *arg);

int fs_app_mkdir(const char *dir, const char *name);
int fs_app_rename(const char *dir, const char *old_name, const char *new_name);
int fs_app_delete(const char *dir, const char *name);

/* 生成不重名的路径：dir/prefix_001.ext */
int fs_app_new_path(const char *dir, const char *prefix, const char *ext, char *out, size_t out_len);

/**
 * @brief 查询 TF 卡容量（只读挂载点，依赖 SDK 的 bk_vfs_statfs）
 * @return 0 成功；-1 无卡或查询失败
 */
int fs_app_space(uint64_t *total_bytes, uint64_t *free_bytes);

/**
 * @brief 同目录复制：name -> name_copy[_n].ext，成功后回传新文件名
 * @return 0 成功；<0 失败（无卡/源文件不存在/空间不足）
 */
int fs_app_copy(const char *dir, const char *name, char *out_name, size_t out_len);

/**
 * @brief 复制到指定目录（目录不存在会先创建），成功后回传目标文件名
 *
 * "导出"用它把文件放到 /sdcard/t5_term/export/，插卡到 PC 即可取走。
 * @return 0 成功；<0 失败
 */
int fs_app_copy_to(const char *src_dir, const char *name, const char *dst_dir, char *out_name,
                   size_t out_len);

/**
 * @brief 安全弹出：卸载 TF 并暂停热插拔自动重挂，直到 fs_app_remount()
 * @return 0 成功；-1 当前没有已挂载的 TF
 */
int fs_app_eject(void);

/* 取消弹出暂停，重新检测/挂载（实际挂载由巡检线程完成，最长等 2 s） */
void fs_app_remount(void);

bool fs_app_ejected(void);

/**
 * @brief 只读列出卡上扩展目录 /sdcard/t5_term/
 * @return 0 成功；<0 目录不存在或未挂载
 */
int fs_app_ext_list(FS_APP_LIST_CB cb, void *arg);

#ifdef __cplusplus
}
#endif

#endif /* __FS_APP_H__ */
