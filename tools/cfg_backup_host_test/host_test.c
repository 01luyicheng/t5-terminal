/**
 * 开发机往返测试：链接设备侧同一份 cfg_backup_codec.c
 *
 * 用法：
 *   host_test encode <out.json> <pass> <created>
 *   host_test decode <in.json> <pass>       # 成功时把明文打到 stdout
 *   host_test meta   <in.json>
 */
#include "cfg_backup_codec.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void cfb_platform_random(uint8_t *buf, size_t len)
{
    FILE *f = fopen("/dev/urandom", "rb");

    if (NULL != f && fread(buf, 1, len, f) == len) {
        fclose(f);
        return;
    }
    if (NULL != f) {
        fclose(f);
    }
    for (size_t i = 0; i < len; i++) {
        buf[i] = (uint8_t)(i * 37u + 11u);
    }
}

void *cfb_platform_alloc(size_t len)
{
    return malloc(len);
}

void cfb_platform_free(void *p)
{
    free(p);
}

static char *read_all(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    long n = 0;
    char *buf = NULL;

    if (NULL == f) {
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n < 0 || n > (long)CFB_FILE_MAX) {
        fclose(f);
        return NULL;
    }
    buf = malloc((size_t)n + 1);
    if (NULL == buf) {
        fclose(f);
        return NULL;
    }
    if (fread(buf, 1, (size_t)n, f) != (size_t)n) {
        free(buf);
        fclose(f);
        return NULL;
    }
    buf[n] = '\0';
    fclose(f);
    *len = (size_t)n;
    return buf;
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: %s encode|decode|meta <file> [pass] [created]\n", argv[0]);
        return 2;
    }

    if (0 == strcmp(argv[1], "encode")) {
        const char *pass = (argc > 3) ? argv[3] : "PLACEHOLDER-DEFAULT";
        const char *created = (argc > 4) ? argv[4] : "2026-12-21T00:00:00Z";
        /* data 字段是任意二进制的 base64：包含 0x00/0xFF/中文 */
        const char *plain =
            "{\"items\":[{\"key\":\"wifi_cfg\",\"data\":\"AAECAwT/\"},"
            "{\"key\":\"ssh_key_ec\",\"data\":\"5Lit5paHAA==\"}]}";
        char *out = malloc(CFB_FILE_MAX);
        size_t out_len = 0;
        int rc = 0;

        if (NULL == out) {
            return 2;
        }
        rc = cfb_encode(plain, pass, created, out, CFB_FILE_MAX, &out_len);
        if (CFB_OK != rc) {
            printf("ERR %d\n", rc);
            free(out);
            return 0;
        }
        FILE *f = fopen(argv[2], "wb");

        if (NULL == f) {
            free(out);
            return 2;
        }
        fwrite(out, 1, out_len, f);
        fclose(f);
        printf("OK %u\n", (unsigned)out_len);
        free(out);
        return 0;
    }

    if (0 == strcmp(argv[1], "big")) {
        /* 明文 > CFB_PLAIN_MAX(32KB) 必须拒绝，防止文件越过 64KB 上限 */
        static const char head[] = "{\"items\":[{\"key\":\"x\",\"data\":\"";
        size_t hl = strlen(head);
        size_t n = CFB_PLAIN_MAX + 1024;
        char *plain = malloc(n + hl + 16);
        char *out = malloc(CFB_FILE_MAX);
        int rc = 0;

        if (NULL == plain || NULL == out) {
            return 2;
        }
        memset(plain, 'A', n);
        memcpy(plain, head, hl);
        memcpy(plain + hl + n, "\"}]}", 4);
        plain[hl + n + 4] = '\0';
        rc = cfb_encode(plain, "PLACEHOLDER-BIG", "2026-12-21T00:00:00Z", out, CFB_FILE_MAX, NULL);
        printf("ERR %d\n", rc);
        free(plain);
        free(out);
        return 0;
    }

    size_t len = 0;
    char *text = read_all(argv[2], &len);

    (void)len;
    if (NULL == text) {
        printf("ERR %d\n", CFB_ERR_PARAM);
        return 0;
    }

    if (0 == strcmp(argv[1], "decode")) {
        const char *pass = (argc > 3) ? argv[3] : "PLACEHOLDER-DEFAULT";
        char *out = malloc(CFB_PLAIN_MAX + 1);
        size_t out_len = 0;
        int rc = 0;

        if (NULL == out) {
            free(text);
            return 2;
        }
        rc = cfb_decode(text, pass, out, CFB_PLAIN_MAX + 1, &out_len);
        if (CFB_OK != rc) {
            printf("ERR %d\n", rc);
        } else {
            printf("OK %u\n%s", (unsigned)out_len, out);
        }
        free(out);
        free(text);
        return 0;
    }

    if (0 == strcmp(argv[1], "meta")) {
        cfb_meta_t meta;
        int rc = cfb_meta(text, &meta);

        if (CFB_OK != rc) {
            printf("ERR %d\n", rc);
        } else {
            printf("OK %s %d %s %d\n", meta.format, meta.version, meta.created, meta.items);
        }
        free(text);
        return 0;
    }

    free(text);
    return 2;
}
