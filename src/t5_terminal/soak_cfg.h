/**
 * @file soak_cfg.h
 * @brief 浸泡测试本机凭据（仅测试镜像使用，不归档、测后删除）
 *
 * 删除后必须用 strings 复查以下 4 个串在交付镜像中出现 0 次。
 */
#ifndef __SOAK_CFG_H__
#define __SOAK_CFG_H__

#define SOAK_WIFI_SSID "***REMOVED-WIFI-SSID***"
#define SOAK_WIFI_PASS "***REMOVED-WIFI-PASSWORD***"
#define SOAK_VNC_TARGET "***REMOVED-HOST***:13491"
#define SOAK_VNC_PASS  "***REMOVED-VNC-PASSWORD***"

#endif /* __SOAK_CFG_H__ */
