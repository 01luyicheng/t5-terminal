/**
 * @file gateway_client.h
 * @brief ECS 服务网关客户端：TTS / ASR(语音转写) / IME(云输入法) 纯出站客户端
 *
 * 设计口径（对齐 docs/ecs_gateway_design.md §3/§5/§7，骨架抄 llm_client.c）：
 * - 板子纯客户端出站连接 ECS，不做监听（安全底线）。凭据（token/指纹）只进
 *   tal_kv，不进日志、不进镜像 strings；界面按掩码显示。
 * - 两种链路：公网 https://IP:PORT 走 TOFU 指纹固定（哑 CA 链 + verify_cb，
 *   防 -0x7680 复发）；局域网/经 frp 走 http://IP:PORT 明文 + token。
 *   每请求带头 X-T5-Token，缺失/不符服务端一律 401。
 * - 长任务结论：同步请求-响应，不轮询、不回调（§3.1）。异步性由板内后台
 *   工作线程 + 单信号量队列承担（PING/TTS/ASR/IME 共用单队列，IME 高频短请求
 *   排队无感；三服务不做双通道，避免双 TLS 上下文，§5.1）。
 * - 结果一律经快照 API 取（互斥拷贝，同 http_dl/weather_client 惯例），事件只
 *   传 id/整型参数（防悬垂），DONE/ERROR 经 ui_notify_post 通知订阅页。
 * - 输入缓冲一律模块内拷贝：TTS 文本拷入静态 s_job_text、IME 拼音/ctx 拷入
 *   s_job_ctx、ASR WAV 拷入模块 PSRAM（调用方 post 后即可释放自己的缓冲）。
 *   契约见 docs/audit/26_gateway_contract.md。
 * - partial 为服务端 string 数组（前缀音节），本端以空格拼接成提示串。
 *
 * 线程模型：
 *   - gw_* 提交接口：任意线程可调（本批实际都从 LVGL 线程调用），内部锁内写
 *     任务入队 + 置 BUSY + post 信号量，立即返回；不阻塞、不碰 LVGL。
 *   - 后台工作线程：唯一消费者，按任务类型执行同步请求，结果落互斥快照，置
 *     DONE/ERROR 后 ui_notify_post（ui_notify_post 自身线程安全）。
 *   - gw_*_snapshot / gw_status / gw_available：LVGL 线程（或任何读侧）持锁
 *     拷贝，与工作线程互斥。
 *   - 内存：TTS PCM 走 PSRAM（≤700KB），调用方 gw_tts_pcm_take 拿到所有权后
 *     负责 tal_psram_free；ASR 文本 ≤GW_ASR_TEXT_MAX+1 字节、IME 候选
 *     ≤9×64B 均在模块内静态缓冲。
 * - 可用判定：gw_available() 以"后台自动 ping"刷新（开机/Wi-Fi 重连后立即
 *   一次，失败按 5s→15s→30s→60s 退避重试，不再依赖用户手动点"测连"）。
 */
#ifndef __GATEWAY_CLIENT_H__
#define __GATEWAY_CLIENT_H__

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---------- 容量上限（板子侧硬约束，见设计 §6；服务端上限见 gateway/README.md §7） ---------- */
#define GW_HOST_MAX     100  /* gw_host 值上限（IP:8443 / http://IP:PORT） */
#define GW_TOKEN_MAX    64   /* gw_token 值上限（32 位随机串留余量） */
/* TTS 文本上限 = 服务端 T5_GW_TTS_MAX_TEXT=200 字符。按 UTF-8 最坏 3 字节/字
 * （CJK 常用字）算 600B；调用方 UI 侧按"字数"判断会更严，这里只做硬兜底。 */
#define GW_TTS_TEXT_MAX 600
/* TTS 文本的字符数上限（服务端口径）：纯 ASCII 时 200 字符只有 200B，
 * 单靠字节上限兜不住，故另给字符数常量供 UI 侧按字截断（见 ui_memo.txt_read_head） */
#define GW_TTS_CHAR_MAX 200
/* ASR 转写结果上限 = 服务端 500 字符。中文 UTF-8 每字 3B，最坏 1500B + NUL。 */
#define GW_ASR_TEXT_MAX 1500
/* ASR 上传 WAV 上限 = 服务端 T5_GW_ASR_MAX_BYTES=700KB（20s×16k×16bit×1ch
 * =640KB PCM + 44B 头，留 60KB 余量给头/补齐）。 */
#define GW_ASR_WAV_MAX  (700 * 1024)
#define GW_IME_PY_MAX   40   /* IME 拼音串上限（只含 a-z） */
#define GW_IME_CTX_MAX  8    /* IME ctx 联想词项数上限 */
#define GW_IME_CAND_MAX 9    /* IME 候选数上限（服务端约束） */
#define GW_IME_WORD_MAX 64   /* IME 单词节上限（20 汉字 + JSON/NUL 余量；服务端 MAX_CAND_BYTES=60） */

/* 任务类型（与状态机正交：一次任务 = 一种类型） */
typedef enum {
    GW_TASK_NONE = 0,
    GW_TASK_PING,  /* 探测能力 + 刷新可用缓存 */
    GW_TASK_TTS,   /* 文本转语音，产出 PSRAM PCM */
    GW_TASK_ASR,   /* WAV 上传转写，产出文本 */
    GW_TASK_IME,   /* 拼音转候选，产出 cands + partial */
} gw_task_type_t;

/* 任务状态机：IDLE→BUSY→DONE/ERROR（与 gw_task_type_t 正交，状态与类型分存） */
typedef enum {
    GW_IDLE = 0,
    GW_BUSY,
    GW_DONE,
    GW_ERROR,
} gw_state_t;

/* 任务结果码：DONE 时区分服务种类（ERROR 时区分人话错误，见 gw_err_text） */
typedef enum {
    GW_RES_NONE = 0,
    GW_RES_PING,
    GW_RES_TTS,
    GW_RES_ASR,
    GW_RES_IME,
} gw_result_t;

/* gw_status() 快照：状态/类型/结果/耗时/人话错误（互斥拷贝，见 .c 实现） */
typedef struct {
    gw_state_t   state;       /* 当前状态机 */
    gw_task_type_t type;      /* 当前/最近任务类型 */
    gw_result_t  result;      /* 最近一次结果种类 */
    int          err_code;    /* 错误码：HTTP 状态 / 本地负错误码；0=无错 */
    uint32_t     elapsed_ms;  /* 最近一次任务耗时（ms） */
    char         err_text[64]; /* 人话错误文案（UTF-8，UI 直显） */
} gw_status_t;

/* ---------- 配置（KV 键 gw_host / gw_token / gw_pin / ime_cn） ---------- */

/**
 * @brief 读取配置到界面缓冲（用于配置页回显）
 * @return 0 至少读到 host；<0 参数错
 */
int gw_cfg_load(char *host, size_t host_len, char *token, size_t token_len);

/**
 * @brief 保存配置：空字段表示保留原值（避免界面留空清掉凭据）
 * @note 立即生效（下次请求即用新值），无需重启。
 */
int gw_cfg_save(const char *host, const char *token);

/* 是否配置了 token（凭据就绪） */
bool gw_has_token(void);

/* 已固定的证书指纹短文本（无则返回 ""；配置页展示用） */
const char *gw_pin_text(void);

/* 清除证书指纹（服务端换证书/IP 后在配置页调用，下次连接重新 TOFU 记录） */
void gw_forget_pin(void);

/* ---------- 任务提交（后台线程执行，立即返回） ---------- */

/**
 * @brief 发起 ping 探测（刷新能力位 + 可用缓存）
 * @return 0 已受理；-1 忙；-2 未配置 host
 */
int gw_ping(void);

/**
 * @brief 发起 TTS：text 长度 > GW_TTS_TEXT_MAX 直接拒绝返回 -1（本批不做分段）
 * @param[out] gen 非 NULL 时回填本次任务代数（UI 据此过滤上一轮残留 PCM）
 * @return 0 已受理；-1 忙/文本过长/未配置；-2 未配置 host
 */
int gw_tts(const char *text, uint32_t *gen);

/**
 * @brief 发起 ASR：wav 为完整 WAV 头 + PCM 的原始字节，len 上限 GW_ASR_WAV_MAX；
 *        提交时本端把 WAV 拷入模块 PSRAM，调用方 post 后即可释放 wav。
 * @param[out] gen 非 NULL 时回填本次任务代数（同 gw_tts，供快照过滤）
 * @return 0 已受理；-1 忙/参数错/未配置；-2 未配置 host
 */
int gw_asr(const uint8_t *wav, size_t len, uint32_t *gen);

/**
 * @brief 发起 IME：py 为拼音串（≤GW_IME_PY_MAX，只含 a-z），page 从 0 起翻页
 * @param[out] gen 非 NULL 时回填本次任务代数（UI 据此过滤上一轮残留候选）
 * @return 0 已受理；-1 忙/参数错/未配置；-2 未配置 host
 */
int gw_ime_page(const char *py, const char *const *ctx, int ctx_n, int page, uint32_t *gen);

/** 兼容旧调用：第 0 页（等价 gw_ime_page(py, ctx, ctx_n, 0, NULL)） */
int gw_ime(const char *py, const char *const *ctx, int ctx_n);

/** 读取“中文输入”开关（KV ime_cn，默认关；首次读取后缓存） */
bool gw_ime_enabled(void);

/**
 * @brief 保存“中文输入”开关（KV ime_cn "0"/"1"）
 * @return OPRT_OK 成功；其他 KV 写失败
 */
int gw_ime_set_enabled(bool on);

/* UI 收尾：DONE/ERROR → IDLE（消费事件后调用，与 llm_ack 同惯例） */
void gw_ack(void);

/* ---------- 快照 API（互斥拷贝；防悬垂） ---------- */

/* 拿 TTS PCM 所有权：buf 指向 PSRAM 缓冲（已剥 WAV 44B 头，纯 16k/16bit/mono
 * PCM），len 为字节数。调用方播完后负责 tal_psram_free(buf)。buf/len 非 NULL
 * 时回填上一轮结果并置空（防重复消费）。无新结果返回 false（gen 过滤：仅当
 * gen 与提交时一致才返回）。UI 侧可直接交 audio_app_play_extern。 */
bool gw_tts_pcm_take(uint8_t **buf, size_t *len, uint32_t gen);

/* 拷贝 ASR 转写文本到 out（≤cap）；无新结果返回 false */
bool gw_asr_text(char *out, size_t cap, uint32_t gen);

/* 拷贝 IME 候选到二维数组（每项 ≤GW_IME_WORD_MAX，共 max 项）；partial 为剩余
 * 拼音提示串（服务端 partial 数组以空格拼接）；more 回填是否还有下一页。
 * 无新结果返回 false */
bool gw_ime_cands(char out[][GW_IME_WORD_MAX], int max, char *partial, size_t pcap,
                  bool *more, uint32_t gen);

/* 拷贝完整状态快照（state/type/result/err_code/elapsed_ms/err_text） */
void gw_status(gw_status_t *out);

/* ---------- 降级判定 ---------- */

/* 网关可用：上次 ping 成功且距上次成功 ≤10min 缓存（§5.1），UI 据此灰置按钮。
 * ping 由本模块后台自动发（开机/Wi-Fi 重连后 + 失败退避重试），用户无需手点 */
bool gw_available(void);

/* ---------- 自动 ping 排程 ---------- */

/**
 * @brief 通知"网络就绪/已重连"：立即排程一次自动 ping 并复位退避
 * @note 开机初始化后调一次；Wi-Fi 重连后由本模块后台线程自行发现（它每次
 *       醒来都会看 net_app_state()），所以调用方不调也不会漏。地址/令牌为
 *       空时不会 ping（未配置）。任意线程可调
 */
void gw_auto_ping_kick(void);

/* 是否已配置（host 与 token 都有值）——未配置时所有自动 ping 直接跳过 */
bool gw_configured(void);

/* 开机启动后台工作线程（幂等；在 user_main 单线程阶段调用） */
void gw_client_init(void);

/* 停止后台工作线程（退出标志，线程常驻空转，与 weather_client 同惯例） */
void gw_client_stop(void);

#ifdef __cplusplus
}
#endif

#endif /* __GATEWAY_CLIENT_H__ */
