/**
 * @file weather_client.h
 * @brief 天气时钟数据客户端：SNTP 对时 + Open-Meteo HTTPS 拉取（TOFU 指纹固定）
 *
 * 设计口径：
 * - 数据源 Open-Meteo 免费接口（无 key、无账号），一次响应 JSON 小于 2 KB。
 * - HTTPS 复用 llm_client.c 的自建骨架：tal_net socket + 树内 mbedtls + TOFU
 *   SHA-256 指纹固定（KV "weather_pin"，首次信任，之后指纹变化直接拒绝），
 *   不做 CA 链校验，安全模型与 SSH known_hosts 一致。
 * - 时间：自写 SNTP 客户端（ntp.aliyun.com，UDP 123，约 60 行），成功后
 *   tal_time_set_posix 写系统时间；每 6 小时重对一次。显示用时区取 Open-Meteo
 *   响应里的 utc_offset_seconds（默认北京东八区 28800s），不依赖系统时区配置。
 * - 线程模型：单个常驻工作线程 while(1) 永不 return（僵尸线程教训，见
 *   fs_app.c __fs_watch_thread 注释）；结果写进内部数据并递增代数号，
 *   LVGL 线程用 lv_timer 调 weather_client_snapshot() 拉取，网络线程绝不碰 LVGL。
 * - 经纬度从 tal_kv 读 weather_lat / weather_lon（浮点文本），无 KV 时默认北京。
 */
#ifndef __WEATHER_CLIENT_H__
#define __WEATHER_CLIENT_H__

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#include "tuya_cloud_types.h" /* TIME_T */
#include "tal_time_service.h" /* POSIX_TM_S（weather_client_localtime） */

#ifdef __cplusplus
extern "C" {
#endif

#define WEATHER_DAILY_MAX 3  /* 预报天数（API 参数 forecast_days=3） */
#define WEATHER_DESC_MAX  24 /* 天气中文描述上限（字节，UTF-8） */

#define WEATHER_KV_LAT "weather_lat"
#define WEATHER_KV_LON "weather_lon"
#define WEATHER_KV_PIN "weather_pin"

/* 默认北京；KV 里存的是浮点文本（如 "39.9042"），读不到就用这里 */
#define WEATHER_DEFAULT_LAT 39.9042
#define WEATHER_DEFAULT_LON 116.4074

typedef struct {
    bool valid;       /* 是否拿到过一次成功数据（失败时 UI 显示旧数据） */
    int cur_temp;     /* 当前温度 ℃（四舍五入取整） */
    int cur_hum;      /* 相对湿度 % */
    int cur_wind;     /* 风速 km/h（四舍五入取整） */
    int cur_code;     /* WMO 天气代码（0 晴 / 3 阴 / 61 雨 / 71 雪 / 95 雷 …） */
    char cur_desc[WEATHER_DESC_MAX + 1]; /* 中文描述，如 "小雨" */
    int daily_max[WEATHER_DAILY_MAX];    /* 3 天最高温 */
    int daily_min[WEATHER_DAILY_MAX];    /* 3 天最低温 */
    int daily_code[WEATHER_DAILY_MAX];   /* 3 天天气代码 */
    int daily_n;      /* 实际解析到的天数 0..3 */
    int utc_off_sec;  /* 目的地时区偏移（秒），来自响应 utc_offset_seconds */
    TIME_T last_ok;   /* 上次成功时刻（UTC epoch，0=从未成功） */
    TIME_T last_fail; /* 最近一次失败时刻（UTC epoch，0=无） */
    char fail_note[32]; /* 最近失败原因短语（人话，给状态行用） */
} WEATHER_DATA_T;

/**
 * @brief 启动常驻工作线程（幂等；线程里自己等 Wi-Fi，不阻塞调用者）
 *
 * 建议在 ui_weather_create() 里调用（LVGL 线程内，但本函数只创建线程与锁）。
 */
void weather_client_init(void);

/**
 * @brief 置退出标志：线程回到空转（不 delete，避免僵尸线程；集成期无需调用）
 */
void weather_client_stop(void);

/**
 * @brief 数据快照：加锁拷贝一份给 UI
 * @return true 拷贝成功（out->valid 才有可显示数据）；false 参数错误
 */
bool weather_client_snapshot(WEATHER_DATA_T *out);

/**
 * @brief WMO 天气代码 -> 简短中文描述（波 2b：3 天简报现象文字用；
 * 文案取自内部映射表，字表已核对，未知代码返回"未知"）
 */
const char *weather_code_desc(int code);

/**
 * @brief 天气代码 + 当前温度 -> 一句人话建议（床头闭环：时钟页建议行直显）
 *
 * 优先级：雨雪（出门动作明确）> 温度分档；温和天气返回空串（UI 隐藏该行）。
 * 返回完整短句（如"今天有雨，记得带伞"），只读静态串，无需释放；
 * 字表与 weather_code_desc 同源核对（GB2312 一级常用字 + 全角逗号）。
 */
const char *weather_daily_advice(int code, int temp);

/**
 * @brief 数据代数号：每次成功刷新 +1；UI 对比发现变化才重绘
 */
uint32_t weather_client_seq(void);

/**
 * @brief SNTP 是否对过时（没对过时 UI 时间显示 --:--）
 */
bool weather_time_synced(void);

/**
 * @brief 当前 UTC epoch（对过时才有效）；没同步过返回 0
 */
TIME_T weather_time_posix(void);

/**
 * @brief 把 UTC epoch 换算成本地时间（UTC + 天气响应里的时区偏移；快照未到时
 *        按默认东八区）。设备系统时区是 UTC，凡是给人看的时间（时钟、日期、
 *        "今日"统计）都必须经过这里换算，不要直接对 tal_time_get_posix() 取
 *        gmtime。成功返回 true。
 */
bool weather_client_localtime(TIME_T utc, POSIX_TM_S *tm);

/**
 * @brief 请求尽快刷新一次（由线程在下一个 500ms 分片里受理）
 *
 * 页面 on_show 时数据超龄可调用；线程平时每 30 分钟自己刷。
 */
void weather_client_force_refresh(void);

/**
 * @brief 自测探针：同步拉一次天气并返回结果（只给自测线程用）
 * @return 0 成功；<0 失败（note 带人话原因）
 * @note 与工作线程用同一把工作锁互斥，谁先拿到谁执行，不会并发请求。
 * @note 最坏阻塞 ~45-50s：SNTP 发送+接收各 5s + 连接/握手 12s（头部读取共用
 *       该截止点）+ body 总超时 20s + DNS 等开销。调用方（自测段）不要放在
 *       持锁区内——探针内部自己拿工作锁，外层再持锁可能长阻塞甚至死锁；
 *       也不要在 LVGL 线程调用。
 */
int weather_selftest_probe(char *note, int note_len);

/* 已固定的证书指纹（短格式，无则返回空串）；语义同 llm_pin_text() */
const char *weather_pin_text(void);

/* 清除证书指纹（换网络出口导致指纹变化时使用） */
void weather_forget_pin(void);

#ifdef __cplusplus
}
#endif

#endif /* __WEATHER_CLIENT_H__ */
