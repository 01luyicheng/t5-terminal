/**
 * @file cfg_backup.c
 * @brief 配置备份设备侧实现：白名单收集 + TF 卡读写 + 调用纯算法 codec
 *
 * 键名分类（显式白名单，不整库导出；tal_kv 无列举接口，只能这样收口）：
 *   备份——wifi_cfg / ssh_cfg / ssh_key_ec / llm_key,host,model / gw_host,token / ime_cn /
 *          vnc_host,pass,proto / sess_list（会话表，含各会话口令）/
 *          weather_lat,lon / idle_min / pwr_exempt / bell_vol /
 *          slp_alarm_en,h,m / slp_tz / slp_vol / slp_noise / note_who /
 *          hostkey_*（SSH 主机密钥指纹，见下）
 *   不备份——weather_pin / llm_pin / gw_pin（HTTPS TOFU 指纹，属可重建的信任
 *          缓存，恢复旧指纹反而会在服务端换证时误报）、dl_hist（下载历史）、
 *          ebook_pos_*（阅读断点）、ktc_h0..2（厨房计时常用时长）、
 *          family_heard_last（已听标记）、slp_sess_start（睡前会话起点留痕）。
 *
 * hostkey_* 的难点：键名是 hostkey_<主机>[_<类型>]，tal_kv 不能列举。这里从
 * 两处"已知主机"反推：全局 ssh_cfg 的第一行主机，以及 sess_list 里 SSH 会话
 * 的主机（v2 文本格式，字段 0=协议、3=主机）。已经从会话表删掉、且不是当前
 * 全局主机的旧指纹不会被备份——这是"不整库导出"约束下的取舍，已在 README
 * 与验收清单里写明。sess_list 与 ssh_cfg 都按原始 KV 值解析，不经 cfg_store，
 * 避免依赖 LVGL 线程里的 session_store 单例。
 */

#include "cfg_backup.h"
#include "cfg_backup_codec.h"

#include "cfg_store.h" /* 仅用于确认 KV 已初始化（幂等） */
#include "fs_app.h"
#include "fs_posix_shim.h"
#include "tal_api.h"
#include "tal_kv.h"
#include "tal_time_service.h"

#include "cJSON.h"
#include "mbedtls/base64.h"

#include <stdio.h>
#include <string.h>

#define BK_FILE_NAME   "t5-config-backup.json"
#define BK_TMP_NAME    ".t5-config-backup.json.tmp"
#define BK_ROOT_DIR    "/sdcard"
#define BK_SUB_DIR     "t5"
#define BK_HOST_MAX    8
#define BK_HOST_LEN    72
#define BK_SESS_BUF    3072 /* sess_list 整串上限（session_store.h 的 BUF_LEN 同量级） */
#define BK_SSHCFG_BUF  288  /* ssh_cfg 整串上限（ui_term 用 257，留余量） */
#define BK_MAX_ITEMS   96
#define BK_KEY_LEN     96

/* 用户配置键：顺序即备份文件里的顺序（便于人工排查，不影响恢复） */
static const char *const s_cfg_keys[] = {
    "wifi_cfg",    /* SSID/口令 */
    "ssh_cfg",     /* SSH 主机/端口/用户/口令/认证方式 */
    "ssh_key_ec",  /* 设备 SSH 私钥 DER（用户身份，丢了服务器要重新授权） */
    "llm_key",     /* AI API 密钥 */
    "llm_host",
    "llm_model",
    "gw_host",     /* ECS 服务网关 */
    "gw_token",
    "ime_cn",      /* 中文输入（云输入法）开关 */
    "vnc_host",    /* VNC 默认主机/口令/协议 */
    "vnc_pass",
    "vnc_proto",
    "sess_list",   /* 多会话表（含每条会话口令） */
    "weather_lat", /* 天气坐标（用户城市） */
    "weather_lon",
    "idle_min",    /* 息屏时间 */
    "pwr_exempt",  /* 录音/VNC 免息屏 */
    "bell_vol",    /* 铃声音量档 */
    "slp_alarm_en",/* 睡眠盒闹钟 */
    "slp_alarm_h",
    "slp_alarm_m",
    "slp_tz",      /* 睡眠盒时区 */
    "slp_vol",     /* 白噪音音量 */
    "slp_noise",   /* 白噪音类型 */
    "note_who",    /* 留言人记忆 */
};

/* 恢复时允许写回的键：白名单 + hostkey_*（防恶意文件往未知内部键注入） */
static bool __key_allowed(const char *key)
{
    if (NULL == key || '\0' == key[0] || strlen(key) >= BK_KEY_LEN) {
        return false;
    }
    for (size_t i = 0; i < sizeof(s_cfg_keys) / sizeof(s_cfg_keys[0]); i++) {
        if (0 == strcmp(key, s_cfg_keys[i])) {
            return true;
        }
    }
    if (0 == strncmp(key, "hostkey_", 8)) {
        for (const char *p = key; '\0' != *p; p++) {
            char c = *p;

            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || '_' == c || '-' == c || '.' == c)) {
                return false; /* 主机名/IPv4 的合法字符集，排除路径/控制符 */
            }
        }
        return true;
    }
    return false;
}

/* ---------- 平台钩子（cfg_backup_codec.h） ---------- */

void cfb_platform_random(uint8_t *buf, size_t len)
{
    size_t i = 0;

    if (NULL == buf) {
        return;
    }
    while (i < len) {
        uint32_t r = (uint32_t)tal_system_get_random(0xFFFFFFFFu);

        for (int b = 0; b < 4 && i < len; b++, i++) {
            buf[i] = (uint8_t)(r >> (b * 8));
        }
    }
}

/* 分配器标记：tal_psram_free 与 tal_free 不能混用，头部记一下来源 */
#define BK_ALLOC_PSRAM 0x50535241u /* "PSRA" */
#define BK_ALLOC_HDR   16          /* 保持 16 字节对齐 */

void *cfb_platform_alloc(size_t len)
{
    uint8_t *p = (uint8_t *)tal_psram_malloc(len + BK_ALLOC_HDR);

    if (NULL != p) {
        *(uint32_t *)p = BK_ALLOC_PSRAM;
        return p + BK_ALLOC_HDR;
    }
    p = (uint8_t *)tal_malloc(len + BK_ALLOC_HDR);
    if (NULL != p) {
        *(uint32_t *)p = 0;
        return p + BK_ALLOC_HDR;
    }
    return NULL;
}

void cfb_platform_free(void *ptr)
{
    uint8_t *p = NULL;

    if (NULL == ptr) {
        return;
    }
    p = (uint8_t *)ptr - BK_ALLOC_HDR;
    if (BK_ALLOC_PSRAM == *(uint32_t *)p) {
        tal_psram_free(p);
    } else {
        tal_free(p);
    }
}

/* ---------- 小工具 ---------- */

static char *__b64_alloc(const uint8_t *in, size_t len)
{
    size_t olen = 0;
    char *s = NULL;

    if (MBEDTLS_ERR_BASE64_BUFFER_TOO_SMALL !=
        mbedtls_base64_encode(NULL, 0, &olen, in, len)) {
        return NULL;
    }
    s = (char *)cfb_platform_alloc(olen);
    if (NULL == s) {
        return NULL;
    }
    if (0 != mbedtls_base64_encode((unsigned char *)s, olen, &olen, in, len)) {
        cfb_platform_free(s);
        return NULL;
    }
    return s;
}

static void __iso8601_now(char *buf, size_t cap)
{
    TIME_T now = tal_time_get_posix();
    POSIX_TM_S tm;

    if (0 == now || NULL == tal_time_gmtime_r(&now, &tm)) {
        /* 没对时也照写：日期显示 1970 说明时钟未同步，不影响加解密 */
        snprintf(buf, cap, "1970-01-01T00:00:00Z");
        return;
    }
    snprintf(buf, cap, "%04d-%02d-%02dT%02d:%02d:%02dZ", tm.tm_year + 1900, tm.tm_mon + 1,
             tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
}

static int __map_codec_rc(int rc)
{
    switch (rc) {
    case CFB_OK:
        return CFG_BACKUP_OK;
    case CFB_ERR_VERSION:
        return CFG_BACKUP_ERR_VERSION;
    case CFB_ERR_AUTH:
        return CFG_BACKUP_ERR_AUTH;
    case CFB_ERR_BAD_FORMAT:
        return CFG_BACKUP_ERR_BAD_FORMAT;
    case CFB_ERR_NOSPACE:
        return CFG_BACKUP_ERR_NOSPACE;
    case CFB_ERR_CRYPTO:
        return CFG_BACKUP_ERR_CRYPTO;
    default:
        return CFG_BACKUP_ERR_PARAM;
    }
}

/* 读整份备份文件到堆（NUL 结尾）。文件不存在返回 NO_FILE。 */
static int __read_file(char **out, size_t *out_len)
{
    TUYA_FILE f = NULL;
    BOOL_T exist = FALSE;
    char *buf = NULL;
    int size = 0;
    int n = 0;

    *out = NULL;
    *out_len = 0;
    if (OPRT_OK != tal_fs_is_exist(CFG_BACKUP_FILE, &exist)) {
        return CFG_BACKUP_ERR_IO;
    }
    if (TRUE != exist) {
        return CFG_BACKUP_ERR_NO_FILE;
    }
    size = tal_fgetsize(CFG_BACKUP_FILE);
    if (size <= 0) {
        return CFG_BACKUP_ERR_IO;
    }
    if ((size_t)size > CFB_FILE_MAX) {
        return CFG_BACKUP_ERR_NOSPACE;
    }
    buf = (char *)cfb_platform_alloc((size_t)size + 1);
    if (NULL == buf) {
        return CFG_BACKUP_ERR_NOSPACE;
    }
    f = tal_fopen(CFG_BACKUP_FILE, "r");
    if (NULL == f) {
        cfb_platform_free(buf);
        return (FS_APP_STORAGE_TF == fs_app_storage()) ? CFG_BACKUP_ERR_IO
                                                       : CFG_BACKUP_ERR_NO_CARD;
    }
    n = tal_fread(buf, size, f);
    tal_fclose(f);
    if (n != size) {
        cfb_platform_free(buf);
        return CFG_BACKUP_ERR_IO;
    }
    buf[size] = '\0';
    *out = buf;
    *out_len = (size_t)size;
    return CFG_BACKUP_OK;
}

/* 建 /sdcard/t5/config（已存在则跳过） */
static int __ensure_dir(void)
{
    BOOL_T exist = FALSE;

    if (FS_APP_STORAGE_TF != fs_app_storage()) {
        return CFG_BACKUP_ERR_NO_CARD;
    }
    if (OPRT_OK != tal_fs_is_exist(CFG_BACKUP_DIR, &exist)) {
        return CFG_BACKUP_ERR_IO;
    }
    if (TRUE == exist) {
        return CFG_BACKUP_OK;
    }
    if (0 != fs_app_mkdir(BK_ROOT_DIR, BK_SUB_DIR)) {
        return CFG_BACKUP_ERR_IO;
    }
    if (OPRT_OK != tal_fs_is_exist("/sdcard/t5", &exist) || TRUE != exist) {
        return CFG_BACKUP_ERR_IO;
    }
    if (0 != fs_app_mkdir("/sdcard/t5", "config")) {
        return CFG_BACKUP_ERR_IO;
    }
    if (OPRT_OK != tal_fs_is_exist(CFG_BACKUP_DIR, &exist) || TRUE != exist) {
        return CFG_BACKUP_ERR_IO;
    }
    return CFG_BACKUP_OK;
}

/* 先写临时文件再改名：中途拔卡最多留下 .tmp，不会毁掉上一份好备份 */
static int __write_file(const char *text)
{
    TUYA_FILE f = NULL;
    BOOL_T exist = FALSE;
    size_t len = strlen(text);
    int n = 0;
    int rt = 0;

    rt = __ensure_dir();
    if (CFG_BACKUP_OK != rt) {
        return rt;
    }
    f = tal_fopen(CFG_BACKUP_DIR "/" BK_TMP_NAME, "w");
    if (NULL == f) {
        return (FS_APP_STORAGE_TF == fs_app_storage()) ? CFG_BACKUP_ERR_IO
                                                       : CFG_BACKUP_ERR_NO_CARD;
    }
    /* tkl_fwrite 的形参没有 const（SDK 历史签名），这里只读不改，显式转掉 */
    n = tal_fwrite((void *)text, (int)len, f);
    if ((int)len != n) {
        tal_fclose(f);
        (void)fs_app_delete(CFG_BACKUP_DIR, BK_TMP_NAME);
        return CFG_BACKUP_ERR_IO;
    }
    (void)tal_fsync(f);
    tal_fclose(f);

    /* FATFS 的 rename 不覆盖同名目标：先删旧文件再改名（窗口极短，且旧文件
     * 只有在上一份备份存在时才会被删） */
    if (OPRT_OK == tal_fs_is_exist(CFG_BACKUP_FILE, &exist) && TRUE == exist) {
        if (0 != fs_app_delete(CFG_BACKUP_DIR, BK_FILE_NAME)) {
            (void)fs_app_delete(CFG_BACKUP_DIR, BK_TMP_NAME);
            return CFG_BACKUP_ERR_IO;
        }
    }
    if (0 != fs_app_rename(CFG_BACKUP_DIR, BK_TMP_NAME, BK_FILE_NAME)) {
        (void)fs_app_delete(CFG_BACKUP_DIR, BK_TMP_NAME);
        return CFG_BACKUP_ERR_IO;
    }
    return CFG_BACKUP_OK;
}

/* ---------- 白名单收集 ---------- */

/* 把一条 KV 追加进 items 数组；无值跳过（返回 0），成功返回 1，内存/编码错返回 -1 */
static int __add_kv_item(cJSON *arr, const char *key, int *n)
{
    uint8_t *val = NULL;
    size_t len = 0;
    char *b64 = NULL;
    cJSON *it = NULL;

    if (OPRT_OK != tal_kv_get(key, &val, &len) || NULL == val || 0 == len) {
        if (NULL != val) {
            tal_kv_free(val);
        }
        return 0;
    }
    b64 = __b64_alloc(val, len);
    tal_kv_free(val);
    if (NULL == b64) {
        return -1;
    }
    it = cJSON_CreateObject();
    if (NULL == it) {
        cfb_platform_free(b64);
        return -1;
    }
    cJSON_AddStringToObject(it, "key", key);
    cJSON_AddStringToObject(it, "data", b64);
    cfb_platform_free(b64);
    if (!cJSON_AddItemToArray(arr, it)) {
        cJSON_Delete(it);
        return -1;
    }
    (*n)++;
    return 1;
}

/* hostkey_<host>[_<type>]，与 ssh_client.c 的 __ssh_hostkey_kv_key 同口径 */
static void __hostkey_name(char *buf, size_t cap, const char *host, const char *type)
{
    size_t pos = 0;

    snprintf(buf, cap, "hostkey_");
    pos = strlen(buf);
    for (size_t i = 0; host[i] && pos + 1 < cap; i++) {
        buf[pos++] = (':' == host[i]) ? '_' : host[i];
    }
    if (NULL != type && '\0' != type[0] && pos + 1 < cap) {
        buf[pos++] = '_';
        for (size_t i = 0; type[i] && pos + 1 < cap; i++) {
            buf[pos++] = type[i];
        }
    }
    buf[pos] = '\0';
}

static void __host_add(char hosts[][BK_HOST_LEN], int *n, const char *host)
{
    if (NULL == host || '\0' == host[0] || *n >= BK_HOST_MAX) {
        return;
    }
    for (int i = 0; i < *n; i++) {
        if (0 == strcmp(hosts[i], host)) {
            return;
        }
    }
    snprintf(hosts[*n], BK_HOST_LEN, "%s", host);
    (*n)++;
}

/* 从最原始 KV 值里捞主机：ssh_cfg 首行 + sess_list 的 SSH 记录（proto=0 字段 3） */
static int __collect_hosts(char hosts[][BK_HOST_LEN])
{
    uint8_t *val = NULL;
    size_t len = 0;
    int n = 0;

    /* ssh_cfg："host\nport\nuser\npass\nuse_key" */
    if (OPRT_OK == tal_kv_get("ssh_cfg", &val, &len) && NULL != val && len > 0) {
        char buf[BK_SSHCFG_BUF];

        len = (len < sizeof(buf) - 1) ? len : sizeof(buf) - 1;
        memcpy(buf, val, len);
        buf[len] = '\0';
        char *nl = strchr(buf, '\n');

        if (NULL != nl) {
            *nl = '\0';
        }
        __host_add(hosts, &n, buf);
    }
    if (NULL != val) {
        tal_kv_free(val);
        val = NULL;
    }

    /* sess_list：v2\n<proto>|<port>|<name>|<host>|<user>|<pass>\n... */
    if (OPRT_OK == tal_kv_get("sess_list", &val, &len) && NULL != val && len > 0) {
        char buf[BK_SESS_BUF];
        char *line = NULL;
        char *save = NULL;

        len = (len < sizeof(buf) - 1) ? len : sizeof(buf) - 1;
        memcpy(buf, val, len);
        buf[len] = '\0';
        line = strchr(buf, '\n'); /* 跳过头行 v2 */
        if (NULL != line) {
            line++;
        }
        while (NULL != line && '\0' != *line && n < BK_HOST_MAX) {
            char *fields[4] = {0};
            int nf = 0;
            char *p = line;

            save = strchr(line, '\n');
            if (NULL != save) {
                *save = '\0';
            }
            /* 只取前 4 个字段（proto/port/name/host），口令字段不需要 */
            while (nf < 4 && NULL != p) {
                char *bar = strchr(p, '|');

                fields[nf++] = p;
                if (NULL == bar) {
                    break;
                }
                *bar = '\0';
                p = bar + 1;
            }
            if (nf >= 4 && 0 == strcmp(fields[0], "0")) { /* 0 = SESSION_PROTO_SSH */
                __host_add(hosts, &n, fields[3]);
            }
            line = (NULL != save) ? save + 1 : NULL;
        }
    }
    if (NULL != val) {
        tal_kv_free(val);
    }
    return n;
}

/* 组装明文 {"items":[...]}；*json 用 cJSON_free 释放 */
static int __build_plain_json(char **json, int *items)
{
    cJSON *root = NULL;
    cJSON *arr = NULL;
    char hosts[BK_HOST_MAX][BK_HOST_LEN];
    char key[BK_KEY_LEN];
    int n = 0;
    int hn = 0;
    int rt = CFG_BACKUP_OK;

    *json = NULL;
    *items = 0;
    arr = cJSON_CreateArray();
    root = cJSON_CreateObject();
    if (NULL == arr || NULL == root) {
        cJSON_Delete(arr);
        cJSON_Delete(root);
        return CFG_BACKUP_ERR_NOSPACE;
    }

    for (size_t i = 0; i < sizeof(s_cfg_keys) / sizeof(s_cfg_keys[0]); i++) {
        int r = __add_kv_item(arr, s_cfg_keys[i], &n);

        if (r < 0) {
            rt = CFG_BACKUP_ERR_NOSPACE;
            goto __out;
        }
        if (n >= BK_MAX_ITEMS) {
            break;
        }
    }

    /* hostkey_*：候选主机去重后，按"旧版（不区类型）+ 两种类型"各试一次；
     * 不存在的键 __add_kv_item 自然跳过 */
    hn = __collect_hosts(hosts);
    for (int i = 0; i < hn && n < BK_MAX_ITEMS; i++) {
        static const char *const types[] = {"ecdsa-sha2-nistp256", "ssh-rsa"};
        char fixed[BK_HOST_LEN];
        size_t k = 0;

        /* 带端口的主机两种写法都试：ssh_client 存键时把 ':' 换成 '_' */
        snprintf(fixed, sizeof(fixed), "%s", hosts[i]);
        for (char *p = fixed; '\0' != *p; p++) {
            if (':' == *p) {
                *p = '_';
            }
        }
        const char *variants[2] = {hosts[i], fixed};

        for (k = 0; k < 2 && n < BK_MAX_ITEMS; k++) {
            if (1 == k && 0 == strcmp(variants[0], variants[1])) {
                continue; /* 没有端口：两种写法相同 */
            }
            __hostkey_name(key, sizeof(key), variants[k], NULL);
            (void)__add_kv_item(arr, key, &n);
            for (size_t t = 0; t < sizeof(types) / sizeof(types[0]) && n < BK_MAX_ITEMS; t++) {
                __hostkey_name(key, sizeof(key), variants[k], types[t]);
                (void)__add_kv_item(arr, key, &n);
            }
        }
    }

    if (0 == n) {
        rt = CFG_BACKUP_ERR_EMPTY;
        goto __out;
    }
    cJSON_AddItemToObject(root, "items", arr);
    arr = NULL; /* 所有权交给 root */
    *json = cJSON_PrintUnformatted(root);
    if (NULL == *json) {
        rt = CFG_BACKUP_ERR_NOSPACE;
        goto __out;
    }
    *items = n;
    rt = CFG_BACKUP_OK;

__out:
    cJSON_Delete(arr);
    cJSON_Delete(root);
    return rt;
}

/* ---------- 对外接口 ---------- */

int cfg_backup_query(cfg_backup_meta_t *out)
{
    char *text = NULL;
    size_t len = 0;
    int rt = 0;

    if (NULL == out) {
        return CFG_BACKUP_ERR_PARAM;
    }
    memset(out, 0, sizeof(*out));
    out->items = -1;
    out->card_ready = (FS_APP_STORAGE_TF == fs_app_storage());
    if (!out->card_ready) {
        return CFG_BACKUP_OK;
    }

    rt = __read_file(&text, &len);
    if (CFG_BACKUP_ERR_NO_FILE == rt) {
        out->has_file = false;
        return CFG_BACKUP_OK;
    }
    if (CFG_BACKUP_OK != rt) {
        out->has_file = true; /* 文件在但读不了：界面提示"无法读取" */
        return rt;
    }
    out->has_file = true;

    cfb_meta_t meta;
    rt = __map_codec_rc(cfb_meta(text, &meta));
    if (CFG_BACKUP_OK == rt) {
        out->meta_ok = true;
        out->items = meta.items;
        snprintf(out->created, sizeof(out->created), "%s", meta.created);
    }
    cfb_platform_free(text);
    return rt;
}

int cfg_backup_create(const char *pass, cfg_backup_result_t *out)
{
    char *plain = NULL;
    char *file = NULL;
    char created[32];
    int items = 0;
    int rt = 0;

    if (NULL != out) {
        out->items = 0;
        out->changed = 0;
    }
    if (NULL == pass || strlen(pass) < CFG_BACKUP_PASS_MIN) {
        return CFG_BACKUP_ERR_PARAM;
    }
    if (FS_APP_STORAGE_TF != fs_app_storage()) {
        return CFG_BACKUP_ERR_NO_CARD;
    }
    (void)cfg_store_init(); /* 幂等；确保 KV 可用 */

    rt = __build_plain_json(&plain, &items);
    if (CFG_BACKUP_OK != rt) {
        return rt;
    }

    file = (char *)cfb_platform_alloc(CFB_FILE_MAX);
    if (NULL == file) {
        cJSON_free(plain);
        return CFG_BACKUP_ERR_NOSPACE;
    }
    __iso8601_now(created, sizeof(created));
    rt = __map_codec_rc(cfb_encode(plain, pass, created, file, CFB_FILE_MAX, NULL));
    cJSON_free(plain);
    if (CFG_BACKUP_OK != rt) {
        cfb_platform_free(file);
        return rt;
    }

    rt = __write_file(file);
    cfb_platform_free(file);
    if (CFG_BACKUP_OK != rt) {
        return rt;
    }
    if (NULL != out) {
        out->items = items;
    }
    PR_NOTICE("cfg backup: %d item(s) written to %s", items, CFG_BACKUP_FILE);
    return CFG_BACKUP_OK;
}

int cfg_backup_restore(const char *pass, cfg_backup_result_t *out)
{
    char *file = NULL;
    char *plain = NULL;
    size_t flen = 0;
    size_t plen = 0;
    cJSON *root = NULL;
    cJSON *items = NULL;
    int valid = 0;
    int changed = 0;
    int rt = 0;

    if (NULL != out) {
        out->items = 0;
        out->changed = 0;
    }
    if (NULL == pass || strlen(pass) < CFG_BACKUP_PASS_MIN) {
        return CFG_BACKUP_ERR_PARAM;
    }
    if (FS_APP_STORAGE_TF != fs_app_storage()) {
        return CFG_BACKUP_ERR_NO_CARD;
    }
    (void)cfg_store_init();

    rt = __read_file(&file, &flen);
    if (CFG_BACKUP_OK != rt) {
        return rt;
    }
    plain = (char *)cfb_platform_alloc(CFB_PLAIN_MAX + 1);
    if (NULL == plain) {
        cfb_platform_free(file);
        return CFG_BACKUP_ERR_NOSPACE;
    }
    rt = __map_codec_rc(cfb_decode(file, pass, plain, CFB_PLAIN_MAX + 1, &plen));
    cfb_platform_free(file);
    if (CFG_BACKUP_OK != rt) {
        cfb_platform_free(plain);
        return rt;
    }

    root = cJSON_Parse(plain);
    cfb_platform_free(plain);
    if (NULL == root) {
        return CFG_BACKUP_ERR_BAD_FORMAT;
    }
    items = cJSON_GetObjectItemCaseSensitive(root, "items");
    if (!cJSON_IsArray(items)) {
        cJSON_Delete(root);
        return CFG_BACKUP_ERR_BAD_FORMAT;
    }

    int count = cJSON_GetArraySize(items);

    for (int i = 0; i < count; i++) {
        const cJSON *it = cJSON_GetArrayItem(items, i);
        const char *key = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(it, "key"));
        const char *data = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(it, "data"));
        uint8_t *raw = NULL;
        size_t olen = 0;

        if (NULL == key || NULL == data || !__key_allowed(key)) {
            PR_WARN("cfg restore: skip unknown/invalid key at #%d", i);
            continue;
        }
        if (MBEDTLS_ERR_BASE64_BUFFER_TOO_SMALL !=
            mbedtls_base64_decode(NULL, 0, &olen, (const unsigned char *)data, strlen(data))) {
            continue;
        }
        if (0 == olen || olen > CFB_PLAIN_MAX) {
            continue;
        }
        raw = (uint8_t *)cfb_platform_alloc(olen);
        if (NULL == raw) {
            rt = CFG_BACKUP_ERR_NOSPACE;
            break;
        }
        if (0 != mbedtls_base64_decode(raw, olen, &olen, (const unsigned char *)data,
                                        strlen(data))) {
            cfb_platform_free(raw);
            continue;
        }
        valid++;

        /* 值相同不写：与 cfg_store_set_cred_if_changed 同口径，省 flash 磨损 */
        {
            uint8_t *old = NULL;
            size_t old_len = 0;
            bool same = false;

            if (OPRT_OK == tal_kv_get(key, &old, &old_len) && NULL != old) {
                same = (old_len == olen) && (0 == memcmp(old, raw, olen));
                tal_kv_free(old);
            }
            if (same) {
                cfb_platform_free(raw);
                continue;
            }
        }
        if (OPRT_OK != tal_kv_set(key, raw, olen)) {
            PR_ERR("cfg restore: write %s failed", key);
            cfb_platform_free(raw);
            rt = CFG_BACKUP_ERR_IO;
            break;
        }
        cfb_platform_free(raw);
        changed++;
    }
    cJSON_Delete(root);

    if (NULL != out) {
        out->items = valid;
        out->changed = changed;
    }
    if (CFG_BACKUP_OK != rt) {
        PR_ERR("cfg restore: stopped at %d valid / %d changed", valid, changed);
        return rt;
    }
    PR_NOTICE("cfg restore: %d item(s), %d changed", valid, changed);
    return CFG_BACKUP_OK;
}
