/**
 * @file fs_posix_shim.h
 * @brief T5 平台：tal_fs API -> tkl_fs（POSIX VFS -> FATFS）名字映射
 *
 * 背景：t5_terminal 的 TF 卡通过 tkl_fs_mount(DEV_SDCARD) 挂载为 bk_vfs/FATFS
 *（/sdcard），文件访问必须走 POSIX 路径（tkl_fs.c -> open/readdir/...）。
 *
 * tal_fs.c 有两条实现分支：
 *   - ENABLE_FILE_SYSTEM==1：tkl/POSIX 分支（正是我们需要的）
 *   - 否则：内置 littlefs 分支（面向内部 flash 的 lfs，与 /sdcard 无关）
 *
 * T5 平台的构建不定义 ENABLE_FILE_SYSTEM（官方示例也明确不用它，见
 * ipc_p2p_demo/Kconfig："Uses tkl_fs APIs ... (not tal_fs / ENABLE_FILE_SYSTEM)"），
 * 因此 tal_dir_open/tal_fopen 等全部落进 littlefs 分支，对 /sdcard 的访问
 * 100% 失败——这正是 v0.12 及之前"mount ok -> 探测失败 -> TF removed"
 * 32s 循环、TF CHECK 永远 FAIL、E2E 永不执行的根本原因。卡与板子硬件
 * （SDIO/FATFS）完全正常：tkl_fs_mount 一直成功，板上 bk_vfs_mkfs 也成功。
 *
 * 不能通过全局定义 ENABLE_FILE_SYSTEM=1 来启用 tal_fs 的 POSIX 分支：
 * 该宏同时切换 tal_kv 的存储后端（flash littlefs -> 文件系统），会丢失
 * 全部 KV 数据（WiFi 配置/会话/设置）。故在应用层做名字映射，调用点零改动。
 */
#pragma once

#include "tkl_fs.h"

#define tal_fs_mkdir            tkl_fs_mkdir
#define tal_fs_remove           tkl_fs_remove
#define tal_fs_mode             tkl_fs_mode
#define tal_fs_is_exist         tkl_fs_is_exist
#define tal_fs_rename           tkl_fs_rename

#define tal_dir_open            tkl_dir_open
#define tal_dir_close           tkl_dir_close
#define tal_dir_read            tkl_dir_read
#define tal_dir_name            tkl_dir_name
#define tal_dir_is_directory    tkl_dir_is_directory
#define tal_dir_is_regular      tkl_dir_is_regular

#define tal_fopen               tkl_fopen
#define tal_fclose              tkl_fclose
#define tal_fread               tkl_fread
#define tal_fwrite              tkl_fwrite
#define tal_fgets               tkl_fgets

/* tkl_fsync 的形参声明为 int32_t fd（实现内部自行减去 FILE_HANDLE_OFFSET，
 * 语义上就是 TUYA_FILE 句柄），与 TUYA_FILE(void*) 类型不兼容会触发
 * -Werror=int-conversion，这里用 inline 包装做显式转换，与 tal_fs.c 的
 * POSIX 分支（tkl_fsync(file) 直接传句柄）行为一致 */
static inline int tal_fsync(TUYA_FILE file)
{
    return tkl_fsync((int32_t)(intptr_t)file);
}

#define tal_feof                tkl_feof
#define tal_fseek               tkl_fseek
#define tal_ftell               tkl_ftell
#define tal_fgetsize            tkl_fgetsize
#define tal_faccess             tkl_faccess
