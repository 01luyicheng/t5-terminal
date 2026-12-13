# patches/ — TuyaOpen SDK 本地安全补丁

本目录存放对本工程 `src/TuyaOpen/` 的**必须**改动。SDK 是独立 git 仓库
（`src/TuyaOpen/platform/T5AI/t5_os`），根仓库的 `.gitignore` 忽略了 `platform/*`，
所以这些改动不能靠根仓库跟踪，只能靠这里的 patch 复现。

## 0001-t5-sdk-password-mask.patch

屏蔽 SDK 在串口打印 Wi-Fi 明文口令：

- `t5_os/cp/components/bk_wifi/src/wifi_v2.c`：两条 `WIFI_LOGV` 的 `password=%s` → `password=****`
- `t5_os/cp/components/controller_if/cif_cntrl.c`：`cif_sta_app_init` 的 `key:%s`、
  `cif_handle_bk_cmd_connect_req` 的 `password= %s` → 掩码

## 升级 TuyaOpen 之后必须做的事

```bash
cd src/TuyaOpen/platform/T5AI/t5_os
git apply ../../../../../patches/0001-t5-sdk-password-mask.patch
```

**不打这个 patch，固件会重新把用户 Wi-Fi 口令明文打印到串口。**
打完重新构建，并复查（必须为 0）：

```bash
strings -a firmware/<新镜像>.bin | grep -c -F "password= %s"
```

## 0002-t5-sdk-lv-port-disp-get-cur-fb.patch

为"开发机遥控真机"截图通路新增只读取帧接口：

- `src/liblvgl/v9/port/lv_port_disp.c`：文件末尾新增
  `lv_port_disp_get_cur_fb(lv_display_t *)`，返回全帧缓冲池中"正在扫描输出"
  的那一帧（须在 `lv_vendor_disp_lock()` 内调用并拷出后再解锁；partial-flush
  构建下 `node->disp_fb` 为 NULL，返回 NULL）。

之所以必须留在 SDK：`LV_DISP_NODE_T` 是 port 层私有类型
（`lv_port_disp_internal.h:66`），app 侧（`t5_remote.c`）无法自行解引用
display 节点拿到 `disp_fb`，也不宜把内部结构体暴露到公共头。

## 升级 TuyaOpen 之后必须做的事

```bash
cd src/TuyaOpen
git apply ../../patches/0002-t5-sdk-lv-port-disp-get-cur-fb.patch
```

**不打这个 patch，`t5_remote.c` 编译期链接会因
`lv_port_disp_get_cur_fb` 未定义而失败，遥控截图功能不可用**
（触摸注入与延迟测量不受影响）。
