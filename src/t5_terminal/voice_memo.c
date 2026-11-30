/**
 * @file voice_memo.c
 * @brief 语音备忘录数据层实现：录音复用 audio_app，落盘后改名时间戳，回放装
 *        载 WAV 后经 audio_app_play_extern() 复用播放链路
 *
 * 为什么没有自建播放线程/音频句柄：audio_app 的播放线程 + 音频锁 + on-demand
 * 开关链路已经处理了"与媒体页互斥、空闲关链路省 CPU"两件事，memo 复用同一
 * 状态机（AUDIO_APP_*）：录音中 audio_app_idle_close() 不会关链路（只关
 * 非录音非回放态），媒体页 timer 里那句 audio_app_idle_close() 与本模块
 * 回放共存零冲突。媒体页与备忘录页分属不同 tab，M1 注册表下不会同时活跃，
 * 且 ui_media_on_hide() 现有代码已停录音/回放，两页切换天然互斥。
 *
 * 目录上下文（wave3 增量补丁，见 wip_wave3/INTEGRATION.md §3）：全部路径
 * 拼接走运行期 s_dir（默认 VOICE_MEMO_DIR=memo/），voice_memo_dir_set() 运
 * 行期切换——留言机 family_note 借同一套录/存/放/删链路落到 family/。
 * "备忘录导入"入口 voice_memo_import_from_root 与备忘录页 ui_memo on_show
 * 各自带目录纠偏，三层防御（+family_note 入口 __ensure_dir）保证目录不串。
 */

#include "voice_memo.h"
#include "audio_app.h"
#include "sleepbox.h"
#include "fs_app.h"

#include "fs_posix_shim.h"
#include "tkl_fs.h" /* tkl_fs_mkdir_r：多级目录一次建 */

#include <stdio.h>
#include <string.h>

/* 集成说明（v0.11）：audio_app_play_extern 已在 audio_app.h 正式声明（本文件
 * 已 include），wip 阶段的本地 extern 删除，以头文件声明为唯一权威。
 *
 * wave3 增量补丁 A：目录上下文。留言机（family_note）与备忘录共用本模块
 * 录/存/放/删链路，目录运行期切换；默认 memo/，切换接口 voice_memo_dir_set()
 * 见下方实现与 voice_memo.h 声明。宏只剩这一处引用（作默认初值），路径拼接
 * 全部走 s_dir */
static char s_dir[40] = VOICE_MEMO_DIR;

/* v0.12.1（惊艳包 B，留言人标识）：文件名前缀（b_=爸爸 / m_=妈妈 / w_=我）。
 * 留言机录音前由 ui_note 设 KV 记忆的最后选择；默认空串=旧行为（备忘录/
 * 导入不带前缀）。仅 LVGL 线程设置（录音前），rec_stop_save 单线程使用 */
static char s_pfx[4] = "";

#define MEMO_WAV_HEAD_LEN     44
#define MEMO_NAME_MAX         32
#define MEMO_MS_PER_BYTE      32 /* 16000 Hz * 16bit * mono = 32 字节/毫秒 */

/* tal_fseek 的 whence：本 SDK 的 bk_vfs 走 POSIX 语义（fs_app.c 同款用法未显式
 * 用符号，这里定义具名宏避免裸数字） */
#define MEMO_SEEK_SET 0
#define MEMO_SEEK_END 2

/* 播放缓冲：按需分配（文件多大给多大，上限 10s=320KB），PSRAM。播完不立即释放，
 * 重复回放同一条免重读 TF；换文件或 deinit 时才释放（空闲 PSRAM ~5.86MB，320KB
 * 常驻可接受，生命周期自查见 SELF_REVIEW.md） */
static uint8_t *s_pcm = NULL;
static uint32_t s_pcm_cap = 0; /* s_pcm 已分配容量 */

/* 回放进度（估算）：只在 LVGL 线程读写（play_open/play_stop/UI timer 轮询都在
 * UI 线程），无跨线程访问，不需要锁 */
static volatile bool s_play_active = false;
static uint32_t s_play_total_ms = 0;
static uint32_t s_play_ms0 = 0; /* play_extern 成功那刻 */
static char s_play_name[MEMO_NAME_MAX] = {0}; /* 已装载 PCM 的文件名（免重读） */
static uint32_t s_play_loaded = 0;            /* s_pcm 里当前装载的字节数 */
static bool s_inited = false;

/* ---------- 内部工具 ---------- */

/**
 * @brief 读 WAV 的 44 字节标准头并校验：只接受 audio_app_save_wav 生成的
 *        布局（"fmt "在 12、"data"在 36，16k/16bit/mono PCM）
 * @return 0 合法并给出 PCM 字节数；<0 不是本设备格式的 WAV
 *
 * data 声称长度与文件实际大小对账取小者：外部工具生成的截断文件不越界读。
 */
static int __wav_check(TUYA_FILE f, uint32_t *pcm_len)
{
    uint8_t head[MEMO_WAV_HEAD_LEN];
    uint32_t data_len = 0;
    uint32_t rate = 0;
    uint16_t ch = 0;
    uint16_t bits = 0;
    uint16_t fmt = 0;

    if (MEMO_WAV_HEAD_LEN != tal_fread(head, MEMO_WAV_HEAD_LEN, f)) {
        return -1;
    }
    if (0 != memcmp(head + 0, "RIFF", 4) || 0 != memcmp(head + 8, "WAVE", 4) ||
        0 != memcmp(head + 12, "fmt ", 4) || 0 != memcmp(head + 36, "data", 4)) {
        return -1;
    }

    fmt = (uint16_t)(head[20] | (head[21] << 8));
    ch = (uint16_t)(head[22] | (head[23] << 8));
    rate = (uint32_t)head[24] | ((uint32_t)head[25] << 8) | ((uint32_t)head[26] << 16) |
           ((uint32_t)head[27] << 24);
    bits = (uint16_t)(head[34] | (head[35] << 8));
    data_len = (uint32_t)head[40] | ((uint32_t)head[41] << 8) | ((uint32_t)head[42] << 16) |
               ((uint32_t)head[43] << 24);

    if (1 != fmt || 1 != ch || 16 != bits) { /* PCM / mono / 16bit */
        return -1;
    }
    if (AUDIO_APP_RATE != rate) {
        return -1;
    }

    {
        int64_t end = 0;

        if (tal_fseek(f, 0, MEMO_SEEK_END) < 0) {
            return -1;
        }
        end = tal_ftell(f);
        if (end < MEMO_WAV_HEAD_LEN) {
            return -1;
        }
        if (data_len > (uint32_t)(end - MEMO_WAV_HEAD_LEN)) {
            data_len = (uint32_t)(end - MEMO_WAV_HEAD_LEN);
        }
        if (tal_fseek(f, MEMO_WAV_HEAD_LEN, MEMO_SEEK_SET) < 0) {
            return -1;
        }
    }

    if (0 == data_len) {
        return -1;
    }

    *pcm_len = data_len;
    return 0;
}

/**
 * @brief 名字是否已存在（探测用 is_exist，绝不能用 delete 之类的副作用接口试）
 */
static bool __memo_name_exist(const char *name)
{
    char path[128];
    BOOL_T exist = FALSE;

    snprintf(path, sizeof(path), "%s/%s", s_dir, name);
    if (OPRT_OK == tal_fs_is_exist(path, &exist) && TRUE == exist) {
        return true;
    }
    return false;
}

/**
 * @brief 文件名是否以 .wav 结尾（手动忽略大小写，不引 strings.h）
 */
static bool __ends_with_wav(const char *name, size_t len)
{
    const char *t = name + len - 4;

    return ('.' == t[0] && ('w' == t[1] || 'W' == t[1]) &&
            ('a' == t[2] || 'A' == t[2]) && ('v' == t[3] || 'V' == t[3]));
}

/**
 * @brief base（不带扩展名）是否可作为新文件名：base.wav / base_1..9.wav 全被
 *        占用时退回 base.wav，交给调用方的 rename 失败路径兜底
 */
static void __memo_unique_name(const char *base, char *out, size_t n)
{
    char probe[32];

    snprintf(probe, sizeof(probe), "%s.wav", base);
    if (!__memo_name_exist(probe)) {
        snprintf(out, n, "%s", probe);
        return;
    }

    /* 重名场景：同秒录两条（10s 上限下录满自动停后立即再录）、重启后 boot 名
     * 撞旧文件。追加序号 _1.._9 */
    for (uint32_t k = 1; k < 10; k++) {
        snprintf(probe, sizeof(probe), "%s_%u.wav", base, (unsigned)k);
        if (!__memo_name_exist(probe)) {
            snprintf(out, n, "%s", probe);
            return;
        }
    }
    snprintf(out, n, "%s.wav", base);
}

/* voice_memo_next_name 的前向声明（实现在对外段；__memo_new_name 已并入，
 * 录音落盘与媒体页导入共用同一套命名规则） */
void voice_memo_next_name(char *out, size_t n);

/* ---------- 对外 ---------- */

int voice_memo_init(void)
{
    if (s_inited) {
        return OPRT_OK;
    }

    if (FS_APP_STORAGE_TF == fs_app_storage()) {
        BOOL_T exist = FALSE;

        if (OPRT_OK == tal_fs_is_exist(s_dir, &exist) && TRUE == exist) {
            s_inited = true;
            return OPRT_OK;
        }

        /* 二级目录：父级先建（fs_app_mkdir 幂等），再 mkdir_r 本级。
         * 目录名取当前上下文 s_dir：dir_set 切到 family/ 后经本函数补建 */
        (void)fs_app_mkdir(fs_app_root(), "t5_term");
        if (0 != tkl_fs_mkdir_r(s_dir)) {
            PR_ERR("memo mkdir %s failed", s_dir);
            return OPRT_COM_ERROR;
        }
        PR_NOTICE("memo dir ready: %s", s_dir);
    }

    s_inited = true;
    return OPRT_OK;
}

int voice_memo_refresh(VOICE_MEMO_ITEM_T *out, int max, int *out_count, uint32_t *out_bytes)
{
    TUYA_DIR dir = NULL;
    int rt = 0;
    int n = 0;
    uint32_t bytes = 0;

    if (NULL == out || max <= 0) {
        return OPRT_INVALID_PARM;
    }

    rt = tal_dir_open(s_dir, &dir);
    if (OPRT_OK != rt || NULL == dir) {
        return -1; /* 无卡/目录未建：UI 显示空态 */
    }

    while (1) {
        TUYA_FILEINFO info = NULL;
        const char *name = NULL;
        BOOL_T is_dir = FALSE;
        size_t len = 0;
        int fsize = 0;
        char path[128];

        if (OPRT_OK != tal_dir_read(dir, &info) || NULL == info) {
            break;
        }
        if (OPRT_OK != tal_dir_name(info, &name) || NULL == name) {
            continue;
        }
        if (OPRT_OK != tal_dir_is_directory(info, &is_dir)) {
            is_dir = FALSE;
        }

        len = strlen(name);
        if (TRUE == is_dir || len < 5 || len >= MEMO_NAME_MAX ||
            !__ends_with_wav(name, len)) {
            continue; /* 只收 .wav（保存链路落盘的都是小写扩展名，这里兼容大小写） */
        }

        snprintf(path, sizeof(path), "%s/%s", s_dir, name);
        fsize = tal_fgetsize(path);
        if (fsize < 0) {
            fsize = 0;
        }
        bytes += (uint32_t)fsize; /* 总占用含超出 UI 截断的条目：容量语义=目录实际占用 */

        if (n < max) {
            snprintf(out[n].name, MEMO_NAME_MAX, "%s", name);
            out[n].size = (uint32_t)fsize;
            /* 时长按 size-44 估算，刷新时不读 WAV 头：几十个零散小读会拖慢列表，
             * 精确校验延迟到播放加载时做 */
            out[n].dur_ms = ((uint32_t)fsize > MEMO_WAV_HEAD_LEN)
                                ? ((uint32_t)fsize - MEMO_WAV_HEAD_LEN) / MEMO_MS_PER_BYTE
                                : 0;
            n++;
        }
    }

    tal_dir_close(dir);

    /* 名字倒序：时间戳名与递增 boot 名都满足"字符串大 = 更新"，新的排前 */
    for (int i = 0; i < n - 1; i++) {
        for (int j = 0; j < n - 1 - i; j++) {
            if (0 < strcmp(out[j].name, out[j + 1].name)) {
                VOICE_MEMO_ITEM_T tmp = out[j];

                out[j] = out[j + 1];
                out[j + 1] = tmp;
            }
        }
    }

    if (NULL != out_count) {
        *out_count = n;
    }
    if (NULL != out_bytes) {
        *out_bytes = bytes;
    }

    return OPRT_OK;
}

int voice_memo_rec_start(void)
{
    if (!s_inited) {
        /* 开机后插卡的场景：首次点录音时补建目录 */
        (void)voice_memo_init();
    }
    if (s_play_active) {
        voice_memo_play_stop(); /* 录音会覆盖播放缓冲，先停回放 */
    }
    return audio_app_start_rec();
}

int voice_memo_rec_stop_save(char *out_name, size_t out_len)
{
    char tmp_path[128] = {0};
    char new_name[MEMO_NAME_MAX];
    const char *tmp_base = NULL;
    uint32_t size = 0;
    int rt = 0;

    /* 录满 10s 自动停时 audio_app 的 mic 回调已把状态置 READY，但 PCM 全在
     * 缓冲里（s_rec_bytes 未清，start_rec 才清零）——只认 RECORDING 会让
     * "录满自动保存"必失败。RECORDING 或 READY 且有数据都允许落盘；真正
     * 无数据（READY 且 0 字节）才拒绝 */
    {
        AUDIO_APP_STATE_E st = audio_app_state();

        if (AUDIO_APP_RECORDING != st &&
            !(AUDIO_APP_READY == st && audio_app_bytes() > 0)) {
            return OPRT_COM_ERROR;
        }
    }

    rt = audio_app_stop_rec();
    if (OPRT_OK != rt) {
        return rt;
    }

    if (FS_APP_STORAGE_TF != fs_app_storage()) {
        return OPRT_COM_ERROR; /* audio_app_save_wav 也会拒绝，这里先给出明确失败 */
    }

    /* audio_app_save_wav 内部用 fs_app_new_path 生成 rec_NNN.wav（非时间戳名），
     * 先落盘拿到数据再改名：自写一套保存逻辑需要访问 audio_app 私有 PCM 缓冲，
     * 不可行，改名是唯一不碰内部实现的办法 */
    rt = audio_app_save_wav(s_dir, tmp_path, sizeof(tmp_path), &size);
    if (OPRT_OK != rt) {
        PR_ERR("memo save wav failed: %d", rt);
        return rt;
    }

    voice_memo_next_name(new_name, sizeof(new_name));
    tmp_base = strrchr(tmp_path, '/');
    tmp_base = (NULL != tmp_base) ? tmp_base + 1 : tmp_path;

    rt = fs_app_rename(s_dir, tmp_base, new_name);
    if (OPRT_OK != rt) {
        /* 改名失败（多半是卡异常）：保留 rec_NNN.wav，列表仍可见这条录音 */
        PR_WARN("memo rename %s -> %s failed: %d, keep as %s", tmp_base, new_name, rt, tmp_base);
        snprintf(new_name, sizeof(new_name), "%s", tmp_base);
    }

    PR_NOTICE("memo saved: %s (%u bytes)", new_name, (unsigned)size);

    if (NULL != out_name && out_len > 0) {
        snprintf(out_name, out_len, "%s", new_name);
    }

    return OPRT_OK;
}

bool voice_memo_recording(void)
{
    return (AUDIO_APP_RECORDING == audio_app_state());
}

uint32_t voice_memo_rec_ms(void)
{
    return audio_app_ms();
}

int voice_memo_dir_set(const char *dir)
{
    if (NULL == dir || '\0' == dir[0] || strlen(dir) >= sizeof(s_dir)) {
        return OPRT_INVALID_PARM;
    }
    if (voice_memo_recording()) {
        /* wave3 审查修复（公开 API 防御）：录音中切目录会让本条录音在
         * rec_stop_save 里落到新目录（save_wav/rename 全走 s_dir），调用方
         * 几乎不会是有意为之；拒绝比"录音记到 A、存进 B"的静默串目录安全 */
        PR_WARN("memo dir_set %s rejected: recording", dir);
        return OPRT_COM_ERROR;
    }
    if (0 == strcmp(dir, s_dir)) {
        return OPRT_OK; /* 快路径：family_note 各入口纠偏重复调用零成本 */
    }

    /* 换目录三件事：停回放 + 装载缓存失效（防"family/ 的 boot001"命中
     * "memo/ 的 boot001"旧 PCM）+ s_inited 复位（下一次 voice_memo_init
     * 为新目录重建）+ 留言人前缀复位（防留言机设的 b_/m_/w_ 残留到备忘录
     * 录音；ui_memo on_show 的 dir_set(memo/) 切换即达此处）。s_pcm 缓冲不
     * 释放：换目录复用同一块装载内存 */
    voice_memo_play_stop();
    s_play_name[0] = '\0';
    s_play_loaded = 0;
    s_pfx[0] = '\0';
    snprintf(s_dir, sizeof(s_dir), "%s", dir);
    s_inited = false;
    PR_NOTICE("memo dir switched: %s", s_dir);
    return OPRT_OK;
}

int voice_memo_play_open(const char *name)
{
    char path[128];
    TUYA_FILE f = NULL;
    uint32_t pcm_len = 0;
    uint32_t n = 0;
    int rt = 0;

    if (NULL == name || '\0' == name[0]) {
        return OPRT_INVALID_PARM;
    }
    if (!audio_app_ready()) {
        return OPRT_COM_ERROR;
    }
    if (voice_memo_recording()) {
        return OPRT_COM_ERROR; /* 麦克风在用：不抢占（UI 侧先停录音再播） */
    }

    /* 先停旧回放（只认自己的 s_play_active，wave3b 真机修复 §5）：旧判定
     * "|| AUDIO_APP_PLAYING == state" 会把背景白噪音也当旧回放停掉，播完
     * 后 sleepbox 又续上——"掐断又续上"的根源。PLAYING 是别人的播放时
     * 不抢：噪音走下面 __PLAY 前的让路分支，其余 play_extern 自然被拒 */
    if (s_play_active) {
        voice_memo_play_stop();
    }

    /* 同文件免重读：重复点同一条直接用已装载 PCM（s_play_name 匹配且
     * 音频设备空闲）。注意 play_extern 是同步 memcpy，返回后 s_pcm 可安全
     * 复用/释放，与播放线程无共享 */
    if (0 == strcmp(name, s_play_name) && s_play_loaded > 0) {
        pcm_len = s_play_loaded;
        n = s_play_loaded;
        goto __PLAY; /* 装载跳过：缓冲里就是这条录音 */
    }

    snprintf(path, sizeof(path), "%s/%s", s_dir, name);

    f = tal_fopen(path, "r");
    if (NULL == f) {
        return OPRT_FILE_OPEN_FAILED;
    }

    if (OPRT_OK != __wav_check(f, &pcm_len)) {
        tal_fclose(f);
        return OPRT_NOT_SUPPORTED; /* 非本设备格式 / 半截文件 */
    }
    if (pcm_len > AUDIO_APP_MAX_BYTES) {
        /* 只可能是外部导入的超长 WAV（本模块保存的 ≤10s）：按 10s 截断播放 */
        pcm_len = AUDIO_APP_MAX_BYTES;
    }

    /* 播放缓冲按需分配：与 play_extern 的 memcpy 目标（audio_app 的 10s 缓冲）
     * 是两份独立内存；复用已分配块避免反复 malloc/free 碎片化 */
    if (NULL == s_pcm || s_pcm_cap < pcm_len) {
        void *nb = tal_psram_malloc(pcm_len);

        if (NULL == nb) {
            tal_fclose(f);
            PR_ERR("memo play psram malloc %u failed", (unsigned)pcm_len);
            return OPRT_MALLOC_FAILED;
        }
        if (NULL != s_pcm) {
            tal_psram_free(s_pcm);
        }
        s_pcm = (uint8_t *)nb;
        s_pcm_cap = pcm_len;
    }

    n = 0;
    while (n < pcm_len) {
        int got = tal_fread(s_pcm + n, (int)(pcm_len - n), f);

        if (got <= 0) {
            break; /* 读中断（拔卡等）：以已读部分播，总长按 n 计 */
        }
        n += (uint32_t)got;
    }
    tal_fclose(f);

    if (0 == n) {
        return OPRT_COM_ERROR;
    }

__PLAY:
    snprintf(s_play_name, sizeof(s_play_name), "%s", name);
    s_play_loaded = n;

    /* 背景白噪音让路（wave3b 真机修复 §5，kitchen/pomo 铃 §1 同策略）：
     * 占通道的是 sleepbox 噪音 4s 块时，yield 断续播 + 同步停音，回放播完
     * 后噪音不自动恢复（简单一致）；放在提交前最后一步，文件打开失败等
     * 早退路径不会白停噪音。别人的播放不抢——play_extern 被拒即报错 */
    if (AUDIO_APP_PLAYING == audio_app_state() && sleepbox_noise_playing()) {
        sleepbox_noise_yield();
        (void)audio_app_stop_play();
    }

    /* audio_app 既有竞态（详见 INTEGRATION.md §2）：stop_play 置 abort 后，
     * 播放线程要等当前帧发完才回 READY，紧跟着的 play_extern 可能撞上
     * PLAYING 态被拒。"停止后立即点播/换一条"是常规操作，这里对
     * OPRT_COM_ERROR（=仍在 PLAYING 的拒绝码）做 2 次短退避重试；
     * 参数类错误不重试 */
    for (int tries = 0; tries < 3; tries++) {
        rt = audio_app_play_extern(s_pcm, n);
        if (OPRT_COM_ERROR != rt) {
            break;
        }
        tal_system_sleep(20 * (tries + 1)); /* 20/40ms：等播放线程退出当前帧 */
    }
    if (OPRT_OK != rt) {
        PR_ERR("memo play_extern failed: %d", rt);
        return rt;
    }

    s_play_active = true;
    s_play_total_ms = n / MEMO_MS_PER_BYTE;
    s_play_ms0 = (uint32_t)tal_system_get_millisecond();

    PR_NOTICE("memo play %s: %u bytes (%u ms)", name, (unsigned)n, (unsigned)s_play_total_ms);

    return OPRT_OK;
}

void voice_memo_play_stop(void)
{
    /* 只停自己的回放（wave3b 真机修复 §5）：旧判定 "|| PLAYING == state"
     * 在本模块没在播时会误杀音频通道上的其他声音（背景白噪音首当其冲）。
     * 所有调用方（UI 停止键/页面销毁/dir_set/rec_start/save）语义都是
     * "停备忘录回放"，s_play_active 已覆盖；备忘录没在播时本函数只清标志 */
    if (s_play_active) {
        audio_app_stop_play();
    }
    s_play_active = false;
}

bool voice_memo_play_active(void)
{
    /* 播放线程结束后 state 回 READY，本函数被 UI 轮询时顺手收尾标志 */
    if (s_play_active && AUDIO_APP_PLAYING != audio_app_state()) {
        s_play_active = false;
    }
    return s_play_active;
}

bool voice_memo_play_progress(uint32_t *elapsed_ms, uint32_t *total_ms)
{
    if (!s_play_active) {
        return false;
    }

    {
        uint32_t el = (uint32_t)tal_system_get_millisecond() - s_play_ms0;

        if (el > s_play_total_ms) {
            el = s_play_total_ms;
        }
        if (NULL != elapsed_ms) {
            *elapsed_ms = el;
        }
        if (NULL != total_ms) {
            *total_ms = s_play_total_ms;
        }
    }

    return true;
}

void voice_memo_next_name(char *out, size_t n)
{
    POSIX_TM_S tm;
    TIME_T posix = tal_time_get_posix();
    char base[32];

    memset(&tm, 0, sizeof(tm));
    if (NULL != tal_time_gmtime_r(&posix, &tm) && tm.tm_year + 1900 >= 2024) {
        snprintf(base, sizeof(base), "%s%04d%02d%02d_%02d%02d%02d", s_pfx, tm.tm_year + 1900,
                 tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
    } else {
        /* 设备无 RTC 电池且未联网对时：系统时间不可信（见 FINAL_FORM.md §7.1）。
         * 用开机内递增序号 + 存在性探测，重启后也不会覆盖旧文件。
         * 前缀同样生效（b_boot001.wav） */
        uint32_t seq = 1;
        char probe[32];

        while (seq < 1000) {
            snprintf(probe, sizeof(probe), "%sboot%03u.wav", s_pfx, (unsigned)seq);
            if (!__memo_name_exist(probe)) {
                break;
            }
            seq++;
        }
        snprintf(base, sizeof(base), "%sboot%03u", s_pfx, (unsigned)seq);
    }

    __memo_unique_name(base, out, n);
}

int voice_memo_pfx_set(const char *pfx)
{
    if (NULL == pfx || '\0' == pfx[0]) {
        s_pfx[0] = '\0'; /* 清空（备忘录/导入路径） */
        return OPRT_OK;
    }
    if (pfx[0] != 'b' && pfx[0] != 'm' && pfx[0] != 'w') {
        return OPRT_INVALID_PARM; /* 只接受三种留言人前缀 */
    }
    if (pfx[1] != '_' || pfx[2] != '\0') {
        return OPRT_INVALID_PARM;
    }
    snprintf(s_pfx, sizeof(s_pfx), "%s", pfx);
    return OPRT_OK;
}

const char *voice_memo_pfx(void)
{
    return s_pfx;
}

int voice_memo_import_from_root(const char *root_name)
{
    char copy_name[64] = {0};
    char new_name[MEMO_NAME_MAX];
    int rt = 0;

    if (NULL == root_name || '\0' == root_name[0] || FS_APP_STORAGE_TF != fs_app_storage()) {
        return OPRT_INVALID_PARM;
    }

    /* 目录纠偏（wave3 审查修复）：本函数语义就是"备忘录导入"，落点必须是
     * memo/，不能受调用方当时的目录上下文影响——媒体页保存回调若在留言机
     * 用过之后（s_dir 已被切到 family/）触发，漏纠偏会把工作备忘写进
     * family/（与 ui_memo on_show 纠偏同源的问题，这里自带防御不依赖
     * 调用方）。dir_set 对相同目录是 strcmp 快路径 no-op；随后 init 补建
     * 目录（s_inited 被复位 / memo/ 尚不存在时），失败不中断——copy_to
     * 仍会给出明确错误 */
    (void)voice_memo_dir_set(VOICE_MEMO_DIR_MEMO);
    (void)voice_memo_init();

    /* 媒体页"保存"落在根目录的 rec_NNN.wav 同步复制进 memo/：走现成的
     * fs_app_copy_to（4KB PSRAM 块拷贝，半截文件自动清理） */
    rt = fs_app_copy_to(fs_app_root(), root_name, s_dir, copy_name, sizeof(copy_name));
    if (OPRT_OK != rt) {
        return rt;
    }

    voice_memo_next_name(new_name, sizeof(new_name));
    rt = fs_app_rename(s_dir, copy_name, new_name);
    if (OPRT_OK != rt) {
        PR_WARN("memo import rename %s -> %s failed: %d, keep as %s", copy_name, new_name, rt,
                copy_name);
        snprintf(new_name, sizeof(new_name), "%s", copy_name);
    }

    PR_NOTICE("memo imported from root: %s", new_name);
    return OPRT_OK;
}

int voice_memo_delete(const char *name)
{
    int rt = 0;

    if (NULL == name || '\0' == name[0]) {
        return OPRT_INVALID_PARM;
    }

    rt = fs_app_delete(s_dir, name);

    /* 装载缓存失效：防「删 boot001 后重录生成同名 boot001」命中旧 PCM */
    if (OPRT_OK == rt && 0 == strcmp(name, s_play_name)) {
        s_play_name[0] = '\0';
        s_play_loaded = 0;
    }

    return rt;
}

void voice_memo_deinit(void)
{
    voice_memo_play_stop();
    if (NULL != s_pcm) {
        tal_psram_free(s_pcm);
        s_pcm = NULL;
    }
    s_pcm_cap = 0;
    s_play_active = false;
    s_play_name[0] = '\0';
    s_play_loaded = 0;
}

bool voice_memo_power_busy(void)
{
    if (voice_memo_recording()) {
        return true;
    }
    if (s_play_active && AUDIO_APP_PLAYING == audio_app_state()) {
        return true;
    }
    return false;
}
