/**
 * @file tf_check.c
 * @brief P7 TF 卡体检 / 格式化 / 端到端自测
 *
 * 体检（tf_check_run，只读）：列 /sdcard 根目录条目、对子目录递归统计文件数与
 *   总字节（一层子目录各附前 5 个文件名）、汇总容量，前缀 "TF CHECK"，
 *   用于判断这张 32G 卡是不是监控录像卡（/record + .mp4/.dav 大文件特征）。
 * 端到端（tf_e2e_run，写卡）：mkdir -> 写文件读回校验 -> rename/delete ->
 *   录音 2 s 存 WAV 读回校验头，步骤失败打 "TF E2E FAIL <步骤>"。
 * 格式化（仅 T5_TF_FORMAT_ENABLE=1 的测试镜像）：体检完警告 10 s -> 借安全弹出
 *   暂停巡检 -> unmount -> bk_vfs_mkfs -> 重挂载 -> 打新容量 -> 全量端到端自测。
 *   =0 的交付镜像不编译进任何格式化代码，也不会做 1 MB 写测。
 */

#include "tf_check.h"
#include "fs_app.h"
#include "audio_app.h"
#include "fs_posix_shim.h"
#include "tkl_fs.h"

#include <stdio.h>
#include <string.h>

#ifndef T5_TF_FORMAT_ENABLE
#define T5_TF_FORMAT_ENABLE 0
#endif

/* bk_vfs 的 mkfs 入口与 fatfs 分区描述。沿用 fs_app.c 的做法：不 include
 * bk_posix.h（它把 open/stat/mount 重定义成宏，会污染本文件），bk_vfs 组件头
 * 也不在应用的 include 路径里，故按 ABI 声明（布局与 bk_partition.h 一致）：
 * struct bk_fatfs_partition { int part_type; const char *mount_path;
 *   union { struct { const char *device_name; } part_dev; ... } };
 * FATFS_DEVICE=0、FATFS_DEV_SDCARD="sdcard" 取自 bk_partition.h 的枚举/宏 */
extern int bk_vfs_mkfs(const char *partition_name, const char *fs_type, const void *data);

#define TF_PART_TYPE_DEVICE   0        /* FATFS_DEVICE */
#define TF_PART_DEV_SDCARD    "sdcard" /* FATFS_DEV_SDCARD */

typedef struct {
    int part_type;
    const char *mount_path;
    union {
        struct {
            const char *device_name;
        } part_dev;
        struct {
            const char *file_path;
        } part_file;
        struct {
            uint32_t start_addr;
            uint32_t size;
        } part_ram;
    };
} __tf_fatfs_part_t;

#define TF_CHECK_ROOT     "/sdcard"
#define TF_CHECK_DIR      "/sdcard/t5_term"
#define TF_PATH_MAX       280
#define TF_LIST_MAX       60  /* 根目录条目最多列多少条，超出只统计不打印 */
#define TF_DIR_ROW_MAX    40  /* 一层子目录汇总行上限，防极端目录数淹没日志 */
#define TF_NAME_MAX       40  /* 单个文件名打印截断长度 */
#define TF_TOP5           5
#define TF_WALK_DEPTH_MAX 4   /* 递归统计深度上限，防目录环与过深树 */
#define TF_BIG_BYTES      (1024u * 1024u) /* 1 MB 写测 */
#define TF_SMALL_BYTES    (4u * 1024u)    /* 交付形态用 4 KB 小文件验证 rename/delete */
#define TF_CHUNK          8192u /* 写测块大小，PSRAM 失败降级见 __tf_write_test */

/* ---------- 体检 ---------- */

/* 每层目录的"直属文件前 5 名"，一层子目录的汇总行要用 */
typedef struct {
    char name[TF_TOP5][TF_NAME_MAX];
    uint32_t n;
} TF_TOP;

/* 递归统计累积状态 */
typedef struct {
    uint32_t files;    /* 总文件数（含各层） */
    uint64_t bytes;    /* 总字节数 */
    uint32_t dirs;     /* 子目录总数 */
    uint32_t dir_rows; /* 已打的一层子目录汇总行数（软上限 TF_DIR_ROW_MAX） */
    uint32_t unlisted; /* 根目录超出 TF_LIST_MAX 没列的条目数 */
    bool root_fail;    /* 根目录打不开 = 体检失败 */
} TF_WALK;

/**
 * @brief 递归遍历统计。out 非 NULL 时带回本层直属文件的前 5 个名字
 *
 * 只读操作不持 lv_vendor_disp_lock（体检线程不碰 UI）。FATFS 已开重入
 * （FF_FS_REENTRANT=1），与巡检线程/UI 并发访问安全。
 */
static void __tf_walk(const char *dir, int depth, TF_WALK *st, TF_TOP *out)
{
    TUYA_DIR dh = NULL;
    char path[TF_PATH_MAX];
    char fname[TF_NAME_MAX];
    int listed = 0;

    memset(fname, 0, sizeof(fname));
    if (NULL != out) {
        memset(out, 0, sizeof(*out));
    }

    if (OPRT_OK != tal_dir_open(dir, &dh) || NULL == dh) {
        if (1 == depth) {
            st->root_fail = true;
            PR_ERR("TF CHECK open %s FAIL", dir);
        } else {
            /* 单个子目录打不开不影响整体体检，照常统计其余部分 */
            PR_WARN("TF CHECK open %s FAIL (skip)", dir);
        }
        return;
    }

    while (1) {
        TUYA_FILEINFO info = NULL;
        const char *name = NULL;
        BOOL_T is_dir = FALSE;
        int n = 0;

        if (OPRT_OK != tal_dir_read(dh, &info) || NULL == info) {
            break;
        }
        if (OPRT_OK != tal_dir_name(info, &name) || NULL == name || '\0' == name[0]) {
            continue;
        }
        if (0 == strcmp(name, ".") || 0 == strcmp(name, "..")) {
            continue;
        }
        if (OPRT_OK != tal_dir_is_directory(info, &is_dir)) {
            is_dir = FALSE;
        }

        n = snprintf(path, sizeof(path), (0 == strcmp(dir, "/")) ? "/%s" : "%s/%s", dir, name);
        if (n < 0 || (size_t)n >= sizeof(path)) {
            continue;
        }

        if (is_dir) {
            st->dirs++;
            if (1 == depth && listed < TF_LIST_MAX) {
                PR_NOTICE("TF CHECK [D] %s", name);
            }
            if (depth < TF_WALK_DEPTH_MAX) {
                uint32_t f0 = st->files;
                uint64_t b0 = st->bytes;
                TF_TOP sub;

                __tf_walk(path, depth + 1, st, &sub);

                /* 一层子目录给汇总行：文件数/总字节（含更深层的递归值）+ 直属前 5 文件名 */
                if (1 == depth && st->dir_rows < TF_DIR_ROW_MAX) {
                    char tops[TF_TOP5 * 16 + 8];
                    size_t tn = 0;

                    st->dir_rows++;
                    tops[0] = '\0';
                    for (uint32_t i = 0; i < sub.n && i < TF_TOP5; i++) {
                        tn += (size_t)snprintf(tops + tn, sizeof(tops) - tn, "%s%s",
                                               (0 == i) ? "" : "|", sub.name[i]);
                        if (tn >= sizeof(tops) - 2) {
                            break;
                        }
                    }
                    PR_NOTICE("TF CHECK DIR %s files=%u bytes=%uKB top=[%s]", path,
                              (unsigned)(st->files - f0), (unsigned)((st->bytes - b0) >> 10),
                              (sub.n > 0) ? tops : "-");
                }
            }
        } else {
            int fsz = tal_fgetsize(path);
            uint32_t size = (fsz > 0) ? (uint32_t)fsz : 0;

            st->files++;
            st->bytes += size;

            if (NULL != out && out->n < TF_TOP5) {
                snprintf(out->name[out->n], TF_NAME_MAX, "%s", name);
                out->n++;
            }

            if (1 == depth) {
                if (listed < TF_LIST_MAX) {
                    PR_NOTICE("TF CHECK [F] %s %u B", name, (unsigned)size);
                } else {
                    st->unlisted++;
                }
            }
        }
        listed++;
    }

    tal_dir_close(dh);
}

/**
 * @brief 等待 TF 真正可访问
 *
 * 巡检线程的 3 次确认会让存储状态在"探测偶发失败 -> 重挂载"期间短暂为 NONE
 * （重挂载的 sdio init 在这张卡上偶发要 20 s+），storage 状态不代表卡的物理
 * 可用性，所以这里直接试打开根目录，不依赖巡检线程的判断。
 * 每轮启动后卡有约 5~7 s 可用期，重挂载后有 1~2 s 可用期，撞上哪个就用哪个。
 * @return 0 根目录可打开；-1 超时仍不可用
 */
static int __tf_wait_ready(void)
{
    TUYA_DIR dh = NULL;

    for (int i = 0; i < 45; i++) {
        dh = NULL;
        if (OPRT_OK == tal_dir_open(TF_CHECK_ROOT, &dh) && NULL != dh) {
            tal_dir_close(dh);
            return 0;
        }
        tal_system_sleep(1000);
    }
    return -1;
}

static int __tf_check_do(void)
{
    TF_WALK st;
    uint64_t total = 0;
    uint64_t freeb = 0;
    uint32_t t0 = (uint32_t)tal_system_get_millisecond();

    memset(&st, 0, sizeof(st));

    if (0 != __tf_wait_ready()) {
        PR_ERR("TF CHECK FAIL: root not accessible in 45s (storage=%s)", fs_app_tag());
        return -1;
    }

    PR_NOTICE("TF CHECK begin root=%s", TF_CHECK_ROOT);
    __tf_walk(TF_CHECK_ROOT, 1, &st, NULL);

    /* 这张卡会在访问中途掉线（几秒可用期后 SD 无响应），walk 中途 read 失败
     * 与"目录读完"无法区分，所以 walk 后再探一次根目录：活着才打汇总 */
    {
        TUYA_DIR dh = NULL;
        bool alive = (OPRT_OK == tal_dir_open(TF_CHECK_ROOT, &dh) && NULL != dh);

        if (alive) {
            tal_dir_close(dh);
        } else {
            PR_WARN("TF CHECK ABORT mid-walk: card stopped responding, stats partial");
            return -1;
        }
    }

    if (st.root_fail) {
        PR_ERR("TF CHECK FAIL: root not readable");
        return -1;
    }
    if (st.unlisted > 0) {
        PR_NOTICE("TF CHECK ... (%u more entries not listed)", (unsigned)st.unlisted);
    }

    /* 容量走 fs_app 已有的 statfs 封装 */
    if (0 != fs_app_space(&total, &freeb)) {
        PR_WARN("TF CHECK capacity query failed");
    }

    PR_NOTICE("TF CHECK SUMMARY files=%u dirs=%u data=%uKB total=%uKB free=%uKB cost=%ums",
              (unsigned)st.files, (unsigned)st.dirs, (unsigned)(st.bytes >> 10),
              (unsigned)(total >> 10), (unsigned)(freeb >> 10),
              (unsigned)((uint32_t)tal_system_get_millisecond() - t0));
    PR_NOTICE("TF CHECK PASS");

    return 0;
}

static volatile bool s_check_busy = false; /* 同一时刻只允许一份体检（ui_selftest 与后台线程复用） */
static volatile int s_check_last = -1;     /* -1 未跑过；0=PASS；1=FAIL */

int tf_check_run(void)
{
    int rt;

    if (s_check_busy) {
        /* 已有体检在跑（如 ui_selftest 先到了）：不重复全量列卡，直接给已有结论 */
        PR_WARN("TF CHECK skip: another check is running");
        return s_check_last;
    }
    s_check_busy = true;
    rt = __tf_check_do();
    s_check_last = (0 == rt) ? 0 : 1;
    s_check_busy = false;

    return rt;
}

/* ---------- 端到端自测 ---------- */

/* 确定性数据 pattern：位置相关，读回逐字节重算比对即可发现漏写/错位 */
static uint8_t __tf_pattern(uint32_t pos)
{
    return (uint8_t)((pos * 131u) ^ 0xA5u);
}

static int __tf_fail(const char *step, int rc)
{
    PR_ERR("TF E2E FAIL %s rc=%d", step, rc);

    return -1;
}

/**
 * @brief 写 payload 字节到 path，读回逐字节校验，打写入/读取速度
 */
static int __tf_write_test(const char *path, uint32_t payload)
{
    uint8_t *buf = NULL;
    uint8_t sbuf[512]; /* PSRAM 与内部堆都拿不到时的最后降级，写入慢但功能不缺席 */
    TUYA_FILE f = NULL;
    uint32_t chunk = TF_CHUNK;
    uint32_t t0 = 0;
    uint32_t wms = 0;
    uint32_t rms = 0;

    buf = (uint8_t *)tal_psram_malloc(chunk);
    if (NULL == buf) {
        /* PSRAM 分配失败降级内部堆 */
        buf = (uint8_t *)tal_malloc(chunk);
    }
    if (NULL == buf) {
        PR_WARN("TF E2E heap alloc %u failed, fallback to %uB stack buffer (slow)", (unsigned)chunk,
                (unsigned)sizeof(sbuf));
        buf = sbuf;
        chunk = sizeof(sbuf);
    }

    t0 = (uint32_t)tal_system_get_millisecond();
    f = tal_fopen(path, "w");
    if (NULL == f) {
        if (buf != sbuf) {
            tal_free(buf);
        }
        return __tf_fail("write open", 0);
    }
    for (uint32_t pos = 0; pos < payload;) {
        uint32_t n = (payload - pos < chunk) ? (payload - pos) : chunk;

        for (uint32_t j = 0; j < n; j++) {
            buf[j] = __tf_pattern(pos + j);
        }
        if ((int)n != tal_fwrite(buf, (int)n, f)) {
            tal_fclose(f);
            if (buf != sbuf) {
                tal_free(buf);
            }
            return __tf_fail("write", (int)pos);
        }
        pos += n;
    }
    (void)tal_fsync(f);
    tal_fclose(f);
    wms = (uint32_t)tal_system_get_millisecond() - t0;
    if (0 == wms) {
        wms = 1;
    }

    t0 = (uint32_t)tal_system_get_millisecond();
    f = tal_fopen(path, "r");
    if (NULL == f) {
        if (buf != sbuf) {
            tal_free(buf);
        }
        return __tf_fail("verify open", 0);
    }
    for (uint32_t pos = 0; pos < payload;) {
        uint32_t n = (payload - pos < chunk) ? (payload - pos) : chunk;

        if ((int)n != tal_fread(buf, (int)n, f)) {
            tal_fclose(f);
            if (buf != sbuf) {
                tal_free(buf);
            }
            return __tf_fail("verify read", (int)pos);
        }
        for (uint32_t j = 0; j < n; j++) {
            if (buf[j] != __tf_pattern(pos + j)) {
                tal_fclose(f);
                if (buf != sbuf) {
                    tal_free(buf);
                }
                return __tf_fail("verify data", (int)(pos + j));
            }
        }
        pos += n;
    }
    tal_fclose(f);
    rms = (uint32_t)tal_system_get_millisecond() - t0;
    if (0 == rms) {
        rms = 1;
    }

    if (buf != sbuf) {
        tal_free(buf);
    }

    /* KB/s = B/s / 1024；中间值乘 1000 会超 32 位，走 64 位 */
    PR_NOTICE("TF E2E write %uKB in %ums (%uKB/s), read verify ok in %ums (%uKB/s)",
              (unsigned)(payload / 1024), (unsigned)wms,
              (unsigned)((uint64_t)payload * 1000u / wms / 1024u), (unsigned)rms,
              (unsigned)((uint64_t)payload * 1000u / rms / 1024u));

    return 0;
}

/**
 * @brief 录音 2 s -> audio_app_save_wav 存卡 -> 读回校验 WAV 头与数据长度
 *
 * 文件 IO 全在录音 stop 之后做，不进录音回调。
 */
static int __tf_wav_test(void)
{
    char wpath[128];
    uint8_t h[44];
    uint32_t wsize = 0;
    uint32_t dlen = 0;
    int fsz = 0;
    TUYA_FILE f = NULL;

    if (!audio_app_ready()) {
        return __tf_fail("rec", -1);
    }

    audio_app_start_rec();
    tal_system_sleep(2000);
    audio_app_stop_rec();

    if (audio_app_bytes() < (uint32_t)(AUDIO_APP_RATE * 2 - 2000)) {
        return __tf_fail("rec", (int)audio_app_bytes());
    }

    memset(wpath, 0, sizeof(wpath));
    if (0 != audio_app_save_wav(TF_CHECK_DIR, wpath, sizeof(wpath), &wsize)) {
        return __tf_fail("wav save", 0);
    }

    f = tal_fopen(wpath, "r");
    if (NULL == f) {
        return __tf_fail("wav open", 0);
    }
    if (44 != tal_fread(h, 44, f)) {
        tal_fclose(f);
        return __tf_fail("wav head", 0);
    }
    tal_fclose(f);

    /* RIFF + 44 字节标准头：RIFF/WAVE/fmt /data 四个 tag 与 data 块长度都要对上 */
    if (memcmp(h, "RIFF", 4) != 0 || memcmp(h + 8, "WAVE", 4) != 0 ||
        memcmp(h + 12, "fmt ", 4) != 0 || memcmp(h + 36, "data", 4) != 0) {
        return __tf_fail("wav head magic", 0);
    }
    dlen = (uint32_t)h[40] | ((uint32_t)h[41] << 8) | ((uint32_t)h[42] << 16) |
           ((uint32_t)h[43] << 24);
    fsz = tal_fgetsize(wpath);
    if (fsz < 44 || (uint32_t)fsz != dlen + 44 || wsize != (uint32_t)fsz) {
        return __tf_fail("wav length", (int)dlen);
    }

    PR_NOTICE("TF E2E wav ok head=44 data=%u size=%u path=%s", (unsigned)dlen, (unsigned)fsz,
              wpath);

    return 0;
}

int tf_e2e_run(bool big_write)
{
    BOOL_T exist = FALSE;
    uint32_t payload = big_write ? TF_BIG_BYTES : TF_SMALL_BYTES;
    char path[TF_PATH_MAX];
    char rpath[TF_PATH_MAX];
    int rt;

    /* 同体检：storage 状态可能是巡检空档的假 NONE，直接试根目录，等卡真可用再写 */
    if (0 != __tf_wait_ready()) {
        return __tf_fail("mount", -1);
    }

    PR_NOTICE("TF E2E begin big_write=%d", (int)big_write);

    /* a. mkdir /sdcard/t5_term，已存在则容忍（fs_app_mkdir 幂等） */
    if (0 != fs_app_mkdir("/sdcard", "t5_term")) {
        return __tf_fail("mkdir", 0);
    }
    if (OPRT_OK != tal_fs_is_exist(TF_CHECK_DIR, &exist) || FALSE == exist) {
        return __tf_fail("mkdir", -2);
    }
    PR_NOTICE("TF E2E mkdir %s ok", TF_CHECK_DIR);

    /* b. 写测：1 MB（格式化镜像）或 4 KB（交付形态，只验证链路不做大写测） */
    snprintf(path, sizeof(path), TF_CHECK_DIR "/e2e_%skb.bin", big_write ? "1m" : "4k");
    rt = __tf_write_test(path, payload);
    if (0 != rt) {
        return rt;
    }

    /* c. rename + delete 校验 */
    snprintf(rpath, sizeof(rpath), TF_CHECK_DIR "/e2e_%skb_r.bin", big_write ? "1m" : "4k");
    if (0 != fs_app_rename(TF_CHECK_DIR, strrchr(path, '/') + 1, strrchr(rpath, '/') + 1)) {
        return __tf_fail("rename", 0);
    }
    if (OPRT_OK != tal_fs_is_exist(rpath, &exist) || FALSE == exist) {
        return __tf_fail("rename", -2);
    }
    if (0 != fs_app_delete(TF_CHECK_DIR, strrchr(rpath, '/') + 1)) {
        return __tf_fail("delete", 0);
    }
    if (OPRT_OK == tal_fs_is_exist(rpath, &exist) && TRUE == exist) {
        return __tf_fail("delete", -2);
    }
    PR_NOTICE("TF E2E rename+delete ok");

    /* d. 录音存 WAV 读回校验 */
    rt = __tf_wav_test();
    if (0 != rt) {
        return rt;
    }

    /* e. 汇总 */
    PR_NOTICE("TF E2E PASS");

    return 0;
}

/* ---------- 后台线程 ---------- */

static THREAD_HANDLE s_thrd = NULL;
static volatile bool s_started = false;

#if T5_TF_FORMAT_ENABLE
/**
 * @brief 格式化 + 全量端到端自测（仅 T5_TF_FORMAT_ENABLE=1 的测试镜像）
 */
static void __tf_format_and_test(void)
{
    __tf_fatfs_part_t part;
    uint64_t total = 0;
    uint64_t freeb = 0;
    uint32_t t0 = 0;
    int rt = 0;

    if (FS_APP_STORAGE_TF != fs_app_storage()) {
        /* 坏卡的挂载窗口只有 ~2s（挂上→目录访问失败→removed→32s 后又挂上），
         * 等特定时间点撞窗口不现实。mkfs 在设备层操作、不依赖 mount 状态，
         * 所以无论当前是否挂载都继续走 eject（暂停巡检）+ mkfs，
         * 成败以 mkfs 自身的 rc 为准（救卡尝试，审查后增补） */
        PR_WARN("TF FORMAT: card not mounted (storage=%d), mkfs on raw device",
                (int)fs_app_storage());
    }

    PR_WARN("TF FORMAT WILL START IN 10s");
    tal_system_sleep(10000);

    /* 借安全弹出的暂停机制：巡检线程在 ejected 期间完全不碰卡。
     * 不这样做的话巡检会在 unmount 后把旧卡抢挂回来，与 mkfs 竞态写坏 FAT */
    if (0 != fs_app_eject()) {
        PR_ERR("TF FORMAT FAIL: eject/unmount failed");
        return;
    }

    t0 = (uint32_t)tal_system_get_millisecond();
    memset(&part, 0, sizeof(part));
    part.part_type = TF_PART_TYPE_DEVICE;
    part.mount_path = TF_CHECK_ROOT;
    part.part_dev.device_name = TF_PART_DEV_SDCARD;
    /* partition_name 在 fatfs 适配层被忽略，实际由 data 里的 device_name 绑定 sdcard；
     * f_mkfs(FM_ANY, au=64K)：32G 卡自动选 FAT32（ff.c 超 FAT16 簇数会切 FAT32） */
    rt = bk_vfs_mkfs("PART_NONE", "fatfs", &part);
    PR_NOTICE("TF FORMAT mkfs rc=%d cost=%ums", rt,
              (unsigned)((uint32_t)tal_system_get_millisecond() - t0));
    if (0 != rt) {
        PR_ERR("TF FORMAT FAIL: mkfs rc=%d", rt);
        fs_app_remount(); /* 解除暂停，让巡检线程恢复探测 */
        return;
    }

    /* 挂回去；巡检线程解除暂停后 2 s 内再 mount 一次会命中 VFS_REPEAT_MOUNT（返回 0） */
    if (0 != tkl_fs_mount(TF_CHECK_ROOT, DEV_SDCARD)) {
        PR_ERR("TF FORMAT FAIL: remount failed");
        fs_app_remount();
        return;
    }
    fs_app_remount();

    /* 等巡检线程把存储状态认领回 TF（fs_app_space 依赖该状态），最多 6 s */
    for (int i = 0; i < 12 && FS_APP_STORAGE_TF != fs_app_storage(); i++) {
        tal_system_sleep(500);
    }
    if (0 == fs_app_space(&total, &freeb)) {
        PR_NOTICE("TF FORMAT done, new capacity total=%uKB free=%uKB", (unsigned)(total >> 10),
                  (unsigned)(freeb >> 10));
    } else {
        PR_WARN("TF FORMAT done, capacity query failed");
    }

    PR_NOTICE("TF E2E full test after format:");
    (void)tf_e2e_run(true);
}
#endif

static void __tf_check_thread(void *arg)
{
    (void)arg;

    /* UI 稳定后再体检；15 s 也让巡检线程把卡挂稳、ext.conf 应用完 */
    tal_system_sleep(15000);

    /* T5_BOOT_SELFTEST_ENABLE=1 时 ui_selftest 的 TF CHECK 段可能正在体检
     * （它 5 s 就开始跑，比本线程先到）。等它完成并引用结论，避免日志里
     * 全量重复两遍同样的列表 */
    while (s_check_busy) {
        tal_system_sleep(500);
    }
    if (s_check_last >= 0) {
        PR_NOTICE("TF CHECK already done (result=%s), skip repeat",
                  (0 == s_check_last) ? "PASS" : "FAIL");
    } else {
        (void)tf_check_run();
    }

#if T5_TF_FORMAT_ENABLE
    __tf_format_and_test();
#endif

    /* 线程函数严禁 return（会留僵尸线程），常驻休眠 */
    while (1) {
        tal_system_sleep(60000);
    }
}

void tf_check_start(void)
{
    THREAD_CFG_T cfg;

    if (s_started) {
        return;
    }
    s_started = true;

    memset(&cfg, 0, sizeof(cfg));
    /* 递归遍历 + E2E 写测都在本线程：每层 walk 约 0.5 KB 局部，8 KB 够用 */
    cfg.stackDepth = 8192;
    cfg.priority = THREAD_PRIO_3;
    cfg.thrdname = "tf_check";
    cfg.psram_mode = 1;

    if (OPRT_OK != tal_thread_create_and_start(&s_thrd, NULL, NULL, __tf_check_thread, NULL, &cfg)) {
        s_started = false;
        PR_ERR("tf_check thread create failed");
        return;
    }

    PR_NOTICE("tf_check started");
}
