/**
 * @file tuya_main.c
 * @brief t5_terminal P3：LVGL 主界面 + 软键盘 + 录音/相机/文件管理
 *
 * 板型：TUYA_T5AI_BOARD（3.5" 320x480 RGB565 + GT1151 触摸 + GC2145 相机）
 */

#include "tal_api.h"
#include "tkl_output.h"

#include "lvgl.h"
#include "lv_vendor.h"
#include "board_com_api.h"

#include "ui_app.h"
#include "soak_app.h"
#include "fs_app.h"
#include "tf_check.h"
#include "audio_app.h"
#include "cfg_store.h"
#include "net_app.h"
#include "key_app.h"
#include "ssh_client.h"
#include "bt_app.h"
#include "tls_lock.h"
#include "gateway_client.h"
#include "t5_remote.h"

/* 开机自测开关：交付固件默认关闭（CMakeLists.txt 里 T5_BOOT_SELFTEST_ENABLE=0）。
 * 关闭后开机不再有 SELFTEST 日志、不再自动切页，也不再有 30 秒一次的 MEM 打点。
 * 本地调试时把 CMakeLists.txt 里的 0 改成 1 即可恢复。 */
#ifndef T5_BOOT_SELFTEST_ENABLE
#define T5_BOOT_SELFTEST_ENABLE 0
#endif

#if T5_BOOT_SELFTEST_ENABLE
/* 自测线程：等 UI 稳定 5 秒后执行一次，结果打到 ttyACM1 日志 */
static THREAD_HANDLE s_selftest_thread = NULL;

static void selftest_thread(void *arg)
{
    (void)arg;

    tal_system_sleep(5000);

    PR_NOTICE("========== P2/P3/P4 SELFTEST BEGIN ==========");
    ui_selftest();
    PR_NOTICE("========== P2/P3/P4 SELFTEST END ==========");

    /* 周期性内存打点，便于观察运行态占用 */
    while (1) {
        tal_system_sleep(30000);
        PR_DEBUG("P3 MEM sram_free=%d psram_free=%d",
                 tal_system_get_free_heap_size(), tal_psram_get_free_heap_size());
    }
}
#endif

void user_main(void)
{
    tal_log_init(TAL_LOG_LEVEL_DEBUG, 4096, (TAL_LOG_OUTPUT_CB)tkl_log_output);

    PR_NOTICE("Application information:");
    PR_NOTICE("Project name:        %s", PROJECT_NAME);
    PR_NOTICE("App version:         %s", PROJECT_VERSION);
    PR_NOTICE("Compile time:        %s", __DATE__);
    PR_NOTICE("TuyaOpen version:    %s", OPEN_VERSION);
    PR_NOTICE("Platform chip:       %s", PLATFORM_CHIP);
    PR_NOTICE("Platform board:      %s", PLATFORM_BOARD);

    /* 板级外设：音频/按键/LED + LCD(ILI9488) + 触摸(GT1151) + 相机(GC2145) */
    board_register_hardware();

    /* 配置存储：tal_kv_init 全仓唯一入口（幂等）。必须早于任何可能读凭据的
     * 线程（gw_client_init 的后台线程、net_app、key_app）。重复调用是安全的，
     * 但 SDK 的 tal_kv_init 本身不幂等——所以只允许经 cfg_store_init 调。 */
    (void)cfg_store_init();

    /* 跨模块 TLS 握手串行化锁：weather/llm 两条 TLS 握手段共用，必须在任何
     * 网络线程拉起前（单线程启动阶段）建好，避免懒初始化竞态。gateway_client
     * 也共用此锁（与 llm/weather 同一把），故紧随其后拉起网关后台线程。 */
    tls_handshake_lock_init();
    gw_client_init();

    /* P3：先挂存储（TF 优先，内部 LittleFS 兜底），再打开音频链路 */
    fs_app_init();
    if (audio_app_init() != 0) {
        PR_ERR("audio init failed, MEDIA page will show 'not ready'");
    }

    /* P4：KV + Wi-Fi + 设备密钥 + SSH 客户端（KV 必须先于 key_app 初始化） */
    if (net_app_init() != 0) {
        PR_ERR("net init failed, TERM page will show 'wifi not ready'");
    }
    if (key_app_init() != 0) {
        PR_ERR("ssh key init failed, publickey auth unavailable");
    }
    ssh_client_init();

    /* 蓝牙：只建锁与状态，协议栈在用户点"开启蓝牙"时才初始化，省 RAM 与功耗 */
    if (bt_app_init() != 0) {
        PR_ERR("bt init failed, setting page will show 'bt not ready'");
    }

    lv_vendor_init(DISPLAY_NAME);

    lv_vendor_disp_lock();
    ui_app_create();
    lv_vendor_disp_unlock();

    lv_vendor_start(5, 8 * 1024);

    /* 开发机遥控真机通路：UART0 CLI + 截图/触摸注入/延迟测量（仅此一行接线） */
    t5_remote_init();

    PR_NOTICE("P3 UI start ok, display=%s, storage=%s", DISPLAY_NAME, fs_app_tag());

    /* 有 KV 凭据就自动联网（异步，不阻塞 UI） */
    net_app_connect_saved();

    /* 浸泡测试（仅 T5_SOAK_ENABLE=1 的测试镜像有实体；交付镜像为空函数） */
    soak_app_start();

    /* P7 TF 体检线程：开机 ~15 s 体检一次（只读，所有镜像都跑）；
     * 仅 T5_TF_FORMAT_ENABLE=1 的测试镜像会在体检后自动格式化 TF 卡并跑端到端自测 */
    tf_check_start();

#if T5_BOOT_SELFTEST_ENABLE
    /* 栈深必须 >= 16 KB：ui_selftest 的调用链峰值远超 4 KB——
     * P2 段 lv_refr_now 的 LVGL 同步渲染链、P6 段 weather TLS 探针的
     * mbedtls 握手链（app 侧帧 ~2 KB + mbedtls 内部 ~3 KB）都压在本线程。
     * 历史 bug：4 KB 时栈被压穿，psp 越出 PSRAM 栈块，任意异常入栈失败
     * （CFSR=BFSR.STKERR=0x100000）→ UsageFault "Fault on thread p3_selftest"，
     * 崩溃点随版本在 P2/P4/P6 段间漂移。psram_mode=1 且 PSRAM 富余（~6 MB），
     * 取 16 KB 留足余量 */
    THREAD_CFG_T thrd_cfg = {
        .stackDepth = 1024 * 16,
        .priority   = THREAD_PRIO_2,
        .thrdname   = "p3_selftest",
        .psram_mode = 1,
    };
    tal_thread_create_and_start(&s_selftest_thread, NULL, NULL, selftest_thread, NULL, &thrd_cfg);
#endif
}

#if OPERATING_SYSTEM == SYSTEM_LINUX
void main(int argc, char *argv[])
{
    user_main();
    while (1) {
        tal_system_sleep(500);
    }
}
#else

static THREAD_HANDLE ty_app_thread = NULL;

static void tuya_app_thread(void *arg)
{
    (void)arg;
    user_main();
    tal_thread_delete(ty_app_thread);
    ty_app_thread = NULL;
}

void tuya_app_main(void)
{
    THREAD_CFG_T thrd_param;

    memset(&thrd_param, 0, sizeof(THREAD_CFG_T));
    thrd_param.stackDepth = 1024 * 4;
    thrd_param.priority   = THREAD_PRIO_1;
    thrd_param.thrdname   = "tuya_app_main";

    tal_thread_create_and_start(&ty_app_thread, NULL, NULL, tuya_app_thread, NULL, &thrd_param);
}
#endif
