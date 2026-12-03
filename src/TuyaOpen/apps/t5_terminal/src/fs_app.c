/**
 * @file fs_app.c
 * @brief P3 存储层实现：先挂 TF 卡，失败回落内部 LittleFS
 */

#include "fs_app.h"
#include "net_app.h"
#include "cfg_store.h" /* 阶段2-B：ext.conf 里的 VNC 口令属凭据，写入收口 */
#include "fs_posix_shim.h"
#include "tkl_fs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FS_APP_PATH_MAX     280
#define FS_APP_TF_ROOT      "/sdcard"
#define FS_APP_RETRY_MIN_MS 2000  /* 热插拔重探起始间隔 */
#define FS_APP_RETRY_MAX_MS 60000 /* 退避上限 */
#define FS_APP_CHECK_MS     30000 /* 已挂载时的巡检间隔 */
#define FS_APP_EXT_CONF     "/sdcard/t5_term/ext.conf"
#define FS_APP_EXT_DIR      "/sdcard/t5_term"
#define FS_APP_EXT_LINE_MAX 128
#define FS_APP_COPY_BUF     4096

/* 安全弹出后暂停热插拔重挂，避免刚拔卡就被巡检线程挂回去 */
static volatile bool s_ejected = false;

/* 重探线程是唯一写者，UI 线程只读，volatile 足够，不引入锁 */
static volatile FS_APP_STORAGE_E s_storage = FS_APP_STORAGE_NONE;
static uint32_t s_mount_ms = 0;
static bool s_watch_started = false;
static THREAD_HANDLE s_watch_thrd = NULL;
static bool s_ext_done = false; /* ext.conf 是否已应用（只在巡检线程读写） */

/* VNC 配置的 KV 键与格式以 ui_vnc.c 为准：vnc_host = "host:port"（端口可省略），
 * vnc_pass = 明文口令 */
#define FS_APP_VNC_KV_HOST "vnc_host"
#define FS_APP_VNC_KV_PASS "vnc_pass"

/**
 * @brief 拼接 dir/name，兼容 dir 为 "/" 的根目录
 */
static int __fs_join(char *out, size_t out_len, const char *dir, const char *name)
{
    int n = 0;

    if (NULL == out || 0 == out_len || NULL == dir || NULL == name || '\0' == dir[0]) {
        return OPRT_INVALID_PARM;
    }

    if (0 == strcmp(dir, "/")) {
        n = snprintf(out, out_len, "/%s", name);
    } else {
        n = snprintf(out, out_len, "%s/%s", dir, name);
    }

    if (n < 0 || (size_t)n >= out_len) {
        return OPRT_INVALID_PARM;
    }

    return OPRT_OK;
}

/* ---------- TF 扩展配置 ext.conf ---------- */

/**
 * @brief KV 中该键是否已有值
 */
static bool __kv_has(const char *key)
{
    uint8_t *val = NULL;
    size_t len = 0;
    bool has = false;

    if (OPRT_OK == tal_kv_get(key, &val, &len)) {
        has = (NULL != val && len > 0);
    }
    if (NULL != val) {
        tal_kv_free(val);
    }

    return has;
}

/**
 * @brief 去掉首尾空白与行尾的 \r\n
 */
static char *__trim(char *s)
{
    char *end = NULL;

    if (NULL == s) {
        return NULL;
    }

    while (' ' == *s || '\t' == *s || '\r' == *s || '\n' == *s) {
        s++;
    }
    end = s + strlen(s);
    while (end > s && (' ' == end[-1] || '\t' == end[-1] || '\r' == end[-1] || '\n' == end[-1])) {
        end--;
    }
    end[0] = '\0';

    return s;
}

/**
 * @brief 把 ext.conf 里的值写入 KV：只在 KV 尚无对应配置时生效
 */
static void __ext_conf_apply(const char *ssid, const char *pass, const char *host, const char *port,
                             const char *vnc_pass)
{
    char target[80];
    char old_ssid[64] = "";
    char old_pass[80] = "";
    long p = 0;

    /* Wi-Fi：KV 已有凭据就不覆盖 */
    if ('\0' != ssid[0] && net_app_load_cfg(old_ssid, sizeof(old_ssid), old_pass, sizeof(old_pass)) <= 0) {
        if (OPRT_OK == net_app_save_cfg(ssid, pass)) {
            PR_NOTICE("fs_app ext.conf wifi saved ssid=%s pass_len=%u", ssid, (unsigned)strlen(pass));
        } else {
            PR_WARN("fs_app ext.conf wifi save failed");
        }
    }

    /* VNC host：按 ui_vnc.c 的 "host:port" 格式写，已有就不覆盖 */
    if ('\0' != host[0] && !__kv_has(FS_APP_VNC_KV_HOST)) {
        snprintf(target, sizeof(target), "%s", host);
        if ('\0' != port[0]) {
            p = atol(port);
            if (p >= 1 && p <= 65535) {
                snprintf(target, sizeof(target), "%s:%ld", host, p);
            } else {
                PR_WARN("fs_app ext.conf vnc_port invalid, ignore port");
            }
        }
        if (OPRT_OK == tal_kv_set(FS_APP_VNC_KV_HOST, (const uint8_t *)target, strlen(target))) {
            PR_NOTICE("fs_app ext.conf vnc host saved %s", target);
        } else {
            PR_WARN("fs_app ext.conf vnc host save failed");
        }
    }

    /* VNC 口令：日志只打长度，不打印明文；属凭据，读写经 cfg_store */
    if ('\0' != vnc_pass[0]) {
        size_t probe = 0;

        if (CFG_STORE_OK != cfg_store_get_cred(FS_APP_VNC_KV_PASS, NULL, 0, &probe)) {
            if (CFG_STORE_OK == cfg_store_set_cred(FS_APP_VNC_KV_PASS, vnc_pass,
                                                   strlen(vnc_pass))) {
                PR_NOTICE("fs_app ext.conf vnc pass saved len=%u", (unsigned)strlen(vnc_pass));
            } else {
                PR_WARN("fs_app ext.conf vnc pass save failed");
            }
        }
    }
}

/**
 * @brief 读 /sdcard/t5_term/ext.conf（纯文本 key=value），仅在挂载成功后调用
 */
static void __load_ext_conf(void)
{
    TUYA_FILE file = NULL;
    char line[FS_APP_EXT_LINE_MAX];
    char ssid[64] = "";
    char pass[80] = "";
    char host[64] = "";
    char port[8] = "";
    char vnc_pass[32] = "";
    int line_no = 0;

    file = tal_fopen(FS_APP_EXT_CONF, "r");
    if (NULL == file) {
        PR_NOTICE("fs_app ext.conf absent (ok)");
        return;
    }

    while (NULL != tal_fgets(line, sizeof(line), file)) {
        char *key = NULL;
        char *val = NULL;
        char *eq = NULL;

        line_no++;
        key = __trim(line);
        if ('\0' == key[0] || '#' == key[0]) {
            continue;
        }

        eq = strchr(key, '=');
        if (NULL == eq) {
            /* 不打印整行，避免口令明文进日志 */
            PR_WARN("fs_app ext.conf line %d bad, skip", line_no);
            continue;
        }
        *eq = '\0';
        key = __trim(key);
        val = __trim(eq + 1);

        if (0 == strcmp(key, "wifi_ssid")) {
            snprintf(ssid, sizeof(ssid), "%s", val);
        } else if (0 == strcmp(key, "wifi_pass")) {
            snprintf(pass, sizeof(pass), "%s", val);
        } else if (0 == strcmp(key, "vnc_host")) {
            snprintf(host, sizeof(host), "%s", val);
        } else if (0 == strcmp(key, "vnc_port")) {
            snprintf(port, sizeof(port), "%s", val);
        } else if (0 == strcmp(key, "vnc_pass")) {
            snprintf(vnc_pass, sizeof(vnc_pass), "%s", val);
        } else {
            PR_WARN("fs_app ext.conf line %d unknown key %s, skip", line_no, key);
        }
    }

    tal_fclose(file);

    __ext_conf_apply(ssid, pass, host, port, vnc_pass);
}

/* ---------- TF 热插拔巡检 ---------- */

/**
 * @brief 常驻巡检线程：未挂载时退避重探，已挂载时 30 s 查一次根目录
 *
 * 注意：线程函数永不 return。本 SDK 的 tal_thread 在线程函数返回后需要外部
 * tal_thread_delete 才会回收，返回会留下僵尸任务，故用 while (1) 常驻。
 */
static void __fs_watch_thread(void *arg)
{
    uint32_t backoff_ms = FS_APP_RETRY_MIN_MS;
    uint32_t wait_ms = 0;
    TUYA_DIR dir = NULL;

    (void)arg;

    /* 开机先等 5 s：fs_app_init() 早于 net_app_init()/key_app_init()，
     * 此时 KV 尚未初始化，ext.conf 写不进去；推迟到 KV 就绪后再应用 */
    tal_system_sleep(5000);

    while (1) {
        /* 用户点了安全弹出：不自动挂载，等 fs_app_remount() 取消 */
        if (s_ejected) {
            tal_system_sleep(2000);
            continue;
        }

        if (FS_APP_STORAGE_TF == s_storage) {
            /* ext.conf 只在首次看到已挂载时应用一次 */
            if (!s_ext_done) {
                __load_ext_conf();
                s_ext_done = true;
            }

            /* 探测失败不能立刻卸载：实测 tal_dir_open 会偶发失败（FF_FS_REENTRANT=1 下
             * 仍偶发，见 logs/tf_probe_225226.log 每 32 s 一次 removed->mount ok 循环），
             * 误卸载会打断正在写的文件。真拔卡时驱动持续报错，故连续 3 次（间隔 1 s）
             * 失败才判定拔卡；拔卡检测最多多花约 2 s，可接受 */
            {
                int fail_cnt = 0;
                bool removed = true;

                while (fail_cnt < 3) {
                    dir = NULL;
                    if (OPRT_OK == tal_dir_open(FS_APP_TF_ROOT, &dir) && NULL != dir) {
                        tal_dir_close(dir);
                        removed = false;
                        break;
                    }
                    fail_cnt++;
                    if (fail_cnt < 3) {
                        tal_system_sleep(1000);
                    }
                }

                if (removed) {
                    (void)tkl_fs_unmount(FS_APP_TF_ROOT);
                    s_storage = FS_APP_STORAGE_NONE;
                    backoff_ms = FS_APP_RETRY_MIN_MS;
                    wait_ms = 0;
                    PR_WARN("fs_app TF removed after %d probe fails, wait hotplug", fail_cnt);
                }
            }
            tal_system_sleep(FS_APP_CHECK_MS);
            continue;
        }

        /* 未挂载：2/4/8/16/32/60 s 退避重探，封顶 60 s */
        wait_ms += backoff_ms;
        tal_system_sleep(backoff_ms);

        if (0 == tkl_fs_mount(FS_APP_TF_ROOT, DEV_SDCARD)) {
            s_storage = FS_APP_STORAGE_TF;
            PR_NOTICE("fs_app hotplug mount ok after=%ums", (unsigned)wait_ms);
            backoff_ms = FS_APP_RETRY_MIN_MS;
            wait_ms = 0;
            /* 运行中插卡：KV 早已就绪，挂载当次就应用 ext.conf */
            __load_ext_conf();
            s_ext_done = true;
            continue;
        }

        PR_DEBUG("fs_app remount failed, next in %ums", (unsigned)backoff_ms);
        if (backoff_ms < FS_APP_RETRY_MAX_MS) {
            backoff_ms <<= 1;
            if (backoff_ms > FS_APP_RETRY_MAX_MS) {
                backoff_ms = FS_APP_RETRY_MAX_MS;
            }
        }
    }
}

void fs_app_start_watch(void)
{
    THREAD_CFG_T cfg;
    int rt = OPRT_OK;

    if (s_watch_started) {
        return;
    }
    s_watch_started = true;

    memset(&cfg, 0, sizeof(cfg));
    cfg.stackDepth = 4096; /* 2KB→4KB：日志有 fs_watch 栈 overflow 风险；本线程
                              * 已 psram_mode=1 跑在 PSRAM 栈上，翻倍不挤内部 SRAM */
    cfg.priority = THREAD_PRIO_3;
    cfg.thrdname = "fs_tf_retry";
    cfg.psram_mode = 1;

    rt = tal_thread_create_and_start(&s_watch_thrd, NULL, NULL, __fs_watch_thread, NULL, &cfg);
    if (OPRT_OK != rt) {
        s_watch_started = false;
        PR_ERR("fs_app watch thread create failed: %d", rt);
        return;
    }

    PR_NOTICE("fs_app watcher started");
}

int fs_app_init(void)
{
    uint32_t start = 0;

    if (FS_APP_STORAGE_NONE != s_storage) {
        return OPRT_OK;
    }

    start = (uint32_t)tal_system_get_millisecond();

    /* 只挂 TF。内部 LittleFS 在本 SDK 上不可用：usr_config 只有 2 个 4K block，
     * 无论挂 "/" 还是 "/data"，实测都会在 vPortFree 断言重启（见 logs/p3_boot_v0.1.0_assert.log）。 */
    if (0 == tkl_fs_mount(FS_APP_TF_ROOT, DEV_SDCARD)) {
        s_storage = FS_APP_STORAGE_TF;
    } else {
        s_storage = FS_APP_STORAGE_NONE;
    }

    s_mount_ms = (uint32_t)tal_system_get_millisecond() - start;

    PR_NOTICE("fs_app mount %s, cost %u ms", fs_app_tag(), (unsigned)s_mount_ms);

    /* 无论成功与否都启动巡检：有卡时负责拔卡检测，无卡时负责热插拔重探。
     * ext.conf 不在 init 里读——init 早于 net_app_init()，KV 未就绪，交给巡检线程 */
    fs_app_start_watch();

    return (FS_APP_STORAGE_NONE == s_storage) ? OPRT_COM_ERROR : OPRT_OK;
}

FS_APP_STORAGE_E fs_app_storage(void)
{
    return s_storage;
}

const char *fs_app_tag(void)
{
    switch (s_storage) {
    case FS_APP_STORAGE_TF:
        return "TF";
    case FS_APP_STORAGE_INTERNAL:
        return "INT";
    default:
        return "NONE";
    }
}

const char *fs_app_root(void)
{
    switch (s_storage) {
    case FS_APP_STORAGE_TF:
        return "/sdcard";
    case FS_APP_STORAGE_INTERNAL:
        return "/data";
    default:
        return NULL;
    }
}

uint32_t fs_app_mount_ms(void)
{
    return s_mount_ms;
}

bool fs_app_writable(void)
{
    return (FS_APP_STORAGE_NONE != s_storage);
}

int fs_app_list(const char *dir, FS_APP_LIST_CB cb, void *arg)
{
    TUYA_DIR dir_hdl = NULL;
    char path[FS_APP_PATH_MAX];
    int rt = OPRT_OK;

    if (NULL == dir || NULL == cb) {
        return OPRT_INVALID_PARM;
    }

    rt = tal_dir_open(dir, &dir_hdl);
    if (OPRT_OK != rt || NULL == dir_hdl) {
        return (OPRT_OK != rt) ? rt : OPRT_COM_ERROR;
    }

    while (1) {
        TUYA_FILEINFO info = NULL;
        const char *name = NULL;
        BOOL_T is_dir = FALSE;
        uint32_t size = 0;

        rt = tal_dir_read(dir_hdl, &info);
        if (OPRT_OK != rt || NULL == info) {
            break;
        }

        if (OPRT_OK != tal_dir_name(info, &name) || NULL == name) {
            continue;
        }

        if (0 == strcmp(name, ".") || 0 == strcmp(name, "..")) {
            continue;
        }

        if (OPRT_OK != tal_dir_is_directory(info, &is_dir)) {
            is_dir = FALSE;
        }

        if (!is_dir && OPRT_OK == __fs_join(path, sizeof(path), dir, name)) {
            int file_size = tal_fgetsize(path);
            if (file_size > 0) {
                size = (uint32_t)file_size;
            }
        }

        if (cb(name, is_dir, size, arg) != 0) {
            break;
        }
    }

    tal_dir_close(dir_hdl);

    return OPRT_OK;
}

int fs_app_mkdir(const char *dir, const char *name)
{
    char path[FS_APP_PATH_MAX];
    BOOL_T is_exist = FALSE;

    if (OPRT_OK != __fs_join(path, sizeof(path), dir, name)) {
        return OPRT_INVALID_PARM;
    }

    if (OPRT_OK == tal_fs_is_exist(path, &is_exist) && TRUE == is_exist) {
        return OPRT_OK;
    }

    return tal_fs_mkdir(path);
}

int fs_app_rename(const char *dir, const char *old_name, const char *new_name)
{
    char old_path[FS_APP_PATH_MAX];
    char new_path[FS_APP_PATH_MAX];

    if (OPRT_OK != __fs_join(old_path, sizeof(old_path), dir, old_name)) {
        return OPRT_INVALID_PARM;
    }
    if (OPRT_OK != __fs_join(new_path, sizeof(new_path), dir, new_name)) {
        return OPRT_INVALID_PARM;
    }

    return tal_fs_rename(old_path, new_path);
}

int fs_app_delete(const char *dir, const char *name)
{
    char path[FS_APP_PATH_MAX];

    if (OPRT_OK != __fs_join(path, sizeof(path), dir, name)) {
        return OPRT_INVALID_PARM;
    }

    return tal_fs_remove(path);
}

int fs_app_new_path(const char *dir, const char *prefix, const char *ext, char *out, size_t out_len)
{
    uint32_t index = 0;
    char base[FS_APP_PATH_MAX];

    if (NULL == dir || NULL == prefix || NULL == out || 0 == out_len) {
        return OPRT_INVALID_PARM;
    }

    /* 根目录 "/" 不能拼成 "//name"，统一成 "/" 前缀 */
    if (0 == strcmp(dir, "/")) {
        snprintf(base, sizeof(base), "/");
    } else {
        snprintf(base, sizeof(base), "%s/", dir);
    }

    for (index = 1; index <= 9999; index++) {
        int n = 0;

        if (NULL == ext) {
            n = snprintf(out, out_len, "%s%s_%03u", base, prefix, (unsigned)index);
        } else {
            n = snprintf(out, out_len, "%s%s_%03u.%s", base, prefix, (unsigned)index, ext);
        }

        if (n < 0 || (size_t)n >= out_len) {
            return OPRT_INVALID_PARM;
        }

        /* 查询失败时也认为该名字可用，交给后续 fopen 报错 */
        {
            BOOL_T is_exist = FALSE;

            if (OPRT_OK != tal_fs_is_exist(out, &is_exist) || FALSE == is_exist) {
                return OPRT_OK;
            }
        }
    }

    return OPRT_COM_ERROR;
}

/* ---------- 容量 / 复制 / 弹出 / 扩展清单 ---------- */

/* bk_vfs 的 struct statfs 是 4 个 unsigned long，这里按 ABI 声明，避免跨模块头依赖 */
typedef struct {
    unsigned long f_bsize;
    unsigned long f_blocks;
    unsigned long f_bfree;
    unsigned long f_bavail;
} __fs_statfs_t;

extern int bk_vfs_statfs(const char *path, __fs_statfs_t *buf);

int fs_app_space(uint64_t *total_bytes, uint64_t *free_bytes)
{
    __fs_statfs_t st;

    if (NULL == total_bytes || NULL == free_bytes) {
        return OPRT_INVALID_PARM;
    }
    *total_bytes = 0;
    *free_bytes = 0;

    if (FS_APP_STORAGE_TF != s_storage) {
        return -1;
    }

    memset(&st, 0, sizeof(st));
    if (0 != bk_vfs_statfs(FS_APP_TF_ROOT, &st) || 0 == st.f_bsize) {
        return -1;
    }

    *total_bytes = (uint64_t)st.f_blocks * (uint64_t)st.f_bsize;
    *free_bytes = (uint64_t)st.f_bfree * (uint64_t)st.f_bsize;

    return 0;
}

/**
 * @brief 目标文件名：同目录复制插入 _copy；跨目录（导出）保留原名，重名才加序号
 */
static void __copy_name(const char *name, int seq, bool same_dir, char *out, size_t out_len)
{
    const char *dot = strrchr(name, '.');
    size_t stem = (NULL != dot && dot != name) ? (size_t)(dot - name) : strlen(name);
    const char *ext = (NULL != dot && dot != name) ? dot : "";

    if (same_dir) {
        if (0 == seq) {
            snprintf(out, out_len, "%.*s_copy%s", (int)stem, name, ext);
        } else {
            snprintf(out, out_len, "%.*s_copy%d%s", (int)stem, name, seq, ext);
        }
    } else if (0 == seq) {
        snprintf(out, out_len, "%s", name);
    } else {
        snprintf(out, out_len, "%.*s_%d%s", (int)stem, name, seq, ext);
    }
}

int fs_app_copy_to(const char *src_dir, const char *name, const char *dst_dir, char *out_name,
                   size_t out_len)
{
    char src[FS_APP_PATH_MAX];
    char dst[FS_APP_PATH_MAX];
    char cand[128];
    uint8_t *buf = NULL;
    TUYA_FILE in = NULL;
    TUYA_FILE out = NULL;
    bool same_dir = false;
    int rt = OPRT_COM_ERROR;
    int seq = 0;

    if (NULL == src_dir || NULL == name || NULL == dst_dir || NULL == out_name || 0 == out_len) {
        return OPRT_INVALID_PARM;
    }
    if (FS_APP_STORAGE_TF != s_storage) {
        return OPRT_COM_ERROR;
    }
    if (OPRT_OK != __fs_join(src, sizeof(src), src_dir, name)) {
        return OPRT_INVALID_PARM;
    }

    same_dir = (0 == strcmp(src_dir, dst_dir));

    /* 导出目录可能还不存在 */
    if (!same_dir) {
        BOOL_T exist = FALSE;

        if (OPRT_OK != tal_fs_is_exist(dst_dir, &exist) || FALSE == exist) {
            if (0 != tkl_fs_mkdir_r(dst_dir)) {
                PR_ERR("fs_app mkdir %s failed", dst_dir);
                return OPRT_COM_ERROR;
            }
        }
    }

    /* 找一个不重名的目标：a_copy.ext / a_copy2.ext（导出则原名 / a_1.ext） */
    for (seq = 0; seq <= 99; seq++) {
        BOOL_T exist = FALSE;

        __copy_name(name, seq, same_dir, cand, sizeof(cand));
        if (OPRT_OK != __fs_join(dst, sizeof(dst), dst_dir, cand)) {
            return OPRT_INVALID_PARM;
        }
        if (OPRT_OK != tal_fs_is_exist(dst, &exist) || FALSE == exist) {
            break;
        }
    }
    if (seq > 99) {
        return OPRT_COM_ERROR;
    }

    in = tal_fopen(src, "r");
    if (NULL == in) {
        return OPRT_COM_ERROR;
    }
    out = tal_fopen(dst, "w");
    if (NULL == out) {
        tal_fclose(in);
        return OPRT_COM_ERROR;
    }

    /* 4 KB 走 PSRAM：不占内部堆，且只在复制期间存在 */
    buf = (uint8_t *)tal_psram_malloc(FS_APP_COPY_BUF);
    if (NULL == buf) {
        rt = OPRT_COM_ERROR;
        goto __copy_done;
    }

    while (1) {
        int n = tal_fread(buf, FS_APP_COPY_BUF, in);

        if (n <= 0) {
            rt = OPRT_OK;
            break;
        }
        if (tal_fwrite(buf, n, out) != n) {
            rt = OPRT_COM_ERROR;
            break;
        }
    }

__copy_done:
    if (NULL != buf) {
        tal_psram_free(buf);
    }
    if (OPRT_OK != rt) {
        (void)tal_fclose(out);
        out = NULL;
        (void)tal_fs_remove(dst); /* 半截文件不留 */
    }
    if (NULL != out) {
        (void)tal_fsync(out);
        tal_fclose(out);
    }
    tal_fclose(in);

    if (OPRT_OK == rt) {
        snprintf(out_name, out_len, "%s", cand);
        PR_NOTICE("fs_app copy %s -> %s/%s ok", name, dst_dir, cand);
    } else {
        PR_ERR("fs_app copy %s failed: %d", name, rt);
    }

    return rt;
}

int fs_app_copy(const char *dir, const char *name, char *out_name, size_t out_len)
{
    return fs_app_copy_to(dir, name, dir, out_name, out_len);
}

int fs_app_eject(void)
{
    if (FS_APP_STORAGE_TF != s_storage) {
        /* 未挂载（含 removed 状态）也接受：eject 的本质是"暂停巡检"，
         * mkfs 在设备层操作不依赖 mount 状态——坏卡的挂载窗口只有 2s，
         * 格式化救卡流程不能等挂载窗口（tf_check 格式化路径依赖此语义） */
        s_ejected = true;
        PR_WARN("fs_app eject: not mounted, pause watch only");
        return 0;
    }

    /* 先置标志，避免巡检线程在卸载后立刻又挂回去 */
    s_ejected = true;
    if (0 != tkl_fs_unmount(FS_APP_TF_ROOT)) {
        PR_ERR("fs_app eject: unmount failed");
        s_ejected = false;
        return -1;
    }

    s_storage = FS_APP_STORAGE_NONE;
    s_ext_done = false;
    PR_NOTICE("fs_app ejected, safe to remove TF card");

    return 0;
}

void fs_app_remount(void)
{
    s_ejected = false;
    PR_NOTICE("fs_app remount requested");
}

bool fs_app_ejected(void)
{
    return s_ejected;
}

int fs_app_ext_list(FS_APP_LIST_CB cb, void *arg)
{
    if (NULL == cb || FS_APP_STORAGE_TF != s_storage) {
        return OPRT_COM_ERROR;
    }

    return fs_app_list(FS_APP_EXT_DIR, cb, arg);
}
