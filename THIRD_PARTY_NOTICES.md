# 第三方组件与资源声明

本项目（T5 随身终端）以 GPL-3.0-or-later 授权（见根目录 `LICENSE`）。
本项目在固件与 `gateway/` 服务端中使用或随附了下列第三方组件与资源，它们
沿用各自的许可证。本文件汇总需要保留的版权声明与许可证信息。

说明：

- 涂鸦 TuyaOpen SDK 本身不进入本仓库（见 `.gitignore` 与 `README.md`「仓库收录范围」），
  下表「本仓库路径」一列为构建时该组件所在的位置；随固件二进制分发时同样适用。
- 当前构建配置未启用/未链接的 SDK 组件（如 FlashDB、u8g2、libjpeg-turbo、
  Opus/Speex 编解码、FDK-AAC 等）不在本文件范围内。
- 未在 SDK 中发现任何 `NOTICE` 文件；各许可证要求的版权与许可声明仍须保留。

## 1. 固件（涂鸦 TuyaOpen SDK 及平台）

| 组件 | 版本 | 许可证 | 版权声明（照原文件） | 本仓库路径 |
|---|---|---|---|---|
| TuyaOpen SDK（含 T5AI / t5_os 平台） | 提交 `74a79c2` | Apache-2.0 | `Copyright (c) Tuya.inc 2019` | `src/TuyaOpen/LICENSE`、`src/TuyaOpen/platform/T5AI/LICENSE`、`src/TuyaOpen/platform/T5AI/t5_os/LICENSE` |
| LVGL | 9.1.0 | MIT | `Copyright (c) 2021 LVGL Kft` | `src/TuyaOpen/src/liblvgl/v9/lvgl/LICENCE.txt` |
| mbed TLS | 3.1.0 | Apache-2.0（平台内 `psa_mbedtls` 副本为 Apache-2.0 OR GPL-2.0-or-later） | `Copyright The Mbed TLS Contributors` | `src/TuyaOpen/src/libtls/mbedtls-3.1.0/LICENSE`、`src/TuyaOpen/platform/T5AI/t5_os/ap/components/psa_mbedtls/mbedtls/LICENSE` |
| lwIP | 2.1.2 | BSD-3-Clause | `Copyright (c) 2001, 2002 Swedish Institute of Computer Science.`（作者 Adam Dunkels） | `src/TuyaOpen/src/liblwip/lwip-2.1.2/COPYING`、`src/TuyaOpen/platform/T5AI/t5_os/ap/components/lwip_intf_v2_1/lwip-2.1.2/COPYING` |
| FreeRTOS Kernel | V10.5.1 | MIT | `Copyright (C) 2021 Amazon.com, Inc. or its affiliates.  All Rights Reserved.` | `src/TuyaOpen/platform/T5AI/t5_os/ap/components/os_source/freertos_smp_v2p0/FreeRTOS-Kernel/LICENSE.md` |
| FatFs | R0.13 | FatFs License（BSD 风格，保留版权声明） | `Copyright (C) 2017, ChaN, all right reserved.` | `src/TuyaOpen/platform/T5AI/t5_os/ap/components/fatfs/ff.c`（许可证文字在该文件头部，无单独 LICENSE 文件） |
| littlefs | 2.8（`0x00020008`） | BSD-3-Clause | `Copyright (c) 2022, The littlefs authors.` / `Copyright (c) 2017, Arm Limited. All rights reserved.` | `src/TuyaOpen/src/tal_kv/littlefs/LICENSE.md` |
| cJSON | 1.7.16 | MIT | `Copyright (c) 2009-2017 Dave Gamble and cJSON contributors` | `src/TuyaOpen/src/libcjson/cJSON/LICENSE` |
| coreHTTP | 2.0.1 | MIT | `Copyright (C) 2020 Amazon.com, Inc. or its affiliates.  All Rights Reserved.` | `src/TuyaOpen/src/libhttp/coreHTTP/LICENSE` |
| coreMQTT | 1.0.1 | MIT | `Copyright (C) 2020 Amazon.com, Inc. or its affiliates.  All Rights Reserved.` | `src/TuyaOpen/src/libmqtt/coreMQTT/LICENSE` |
| backoffAlgorithm | 1.3.0 | MIT | `Copyright (C) 2020 Amazon.com, Inc. or its affiliates.  All Rights Reserved.` | `src/TuyaOpen/src/common/backoffAlgorithm/LICENSE` |
| Apache NimBLE | 随 TuyaOpen 打包（未标版本号） | Apache-2.0 | `Licensed to the Apache Software Foundation (ASF) under one or more contributor license agreements.`（源码头；目录内无 LICENSE 文件） | `src/TuyaOpen/src/tal_bluetooth/nimble/` |
| wpa_supplicant | 2.10 | BSD-3-Clause | `Copyright (c) 2002-2022, Jouni Malinen <j@w1.fi> and contributors` | `src/TuyaOpen/platform/T5AI/t5_os/cp/components/wpa_supplicant-2.10/COPYING` |
| CMSIS | CMSIS_5 | Apache-2.0 | `Copyright (c) 2009-2018 Arm Limited.` / `Copyright (c) 2018-2020 ArmChina. All rights reserved.` | `src/TuyaOpen/platform/T5AI/t5_os/ap/components/cmsis/CMSIS_5/LICENSE.txt` |
| Unity（测试框架，随 CP 镜像链接） | 随 TuyaOpen 打包 | MIT | `Copyright (c) <year> 2007-14 Mike Karlesky, Mark VanderVoord, Greg Williams` | `src/TuyaOpen/platform/T5AI/t5_os/ap/components/unity/LICENSE.txt` |

### 平台预编译库（无对应源码）

以下 Beken T5AI 平台二进制库随固件链接，由 `platform/T5AI/LICENSE`（Apache-2.0）
覆盖，但 SDK 内未提供其源码或单独的许可证/版权声明：

- `platform/T5AI/t5_os/cp/components/bk_libs/bk7258/libs/`：`libwifi.a`、`libbluetooth_controller_controller_only_ble.a`、`libbk_phy.a`、`libbk_phy_info.a`、`libuid.a`
- `platform/T5AI/t5_os/ap/components/bk_libs/bk7258_ap/libs/`：`libbluetooth_host_ble_ap.a`、`libaec_v3.a`、`libaudio_osi.a`、`libvideo_osi.a`、`libtjpg_sram.a`、`libscale_sram.a`、`libg711.a`

这些预编译库的作者与上游来源未在 SDK 中说明。本仓库只分发源码，不分发固件
二进制；如果你编译并分发包含它们的固件，需要自行确认能否满足其许可条款
（以 GPL 分发时还涉及提供对应源码的要求）。

### 字体与图标资源

| 资源 | 许可证 | 版权声明（照原文件） | 位置 |
|---|---|---|---|
| Noto Sans SC / Noto Sans CJK SC（生成的点阵子集） | SIL OFL 1.1 | `Copyright 2014-2021 Adobe (http://www.adobe.com/), with Reserved Font Name 'Source'` | 生成结果：`src/TuyaOpen/apps/t5_terminal/src/lv_font_cjk_16.c`、`lv_font_cjk_24.c`；许可文件：`src/TuyaOpen/src/liblvgl/v9/lvgl/tests/src/test_files/fonts/noto/OFL.txt` |
| Montserrat（LVGL 内置字体 `lv_font_montserrat_{14,16,24,48}`） | SIL OFL 1.1 | SDK 内未随附其版权声明与 OFL 文本；上游当前版权行为 `Copyright 2024 The Montserrat.Git Project Authors (https://github.com/JulietaUla/Montserrat.git)` | 生成结果：`src/TuyaOpen/src/liblvgl/v9/lvgl/src/font/lv_font_montserrat_*.c`；字体头注释标明源为 `Montserrat-Medium.ttf` |
| Font Awesome Free（LVGL 符号字形，随上述字体编入） | 图标 CC BY 4.0、字体 SIL OFL 1.1 | 原文：`Font Awesome Free 5.9.0 by @fontawesome - https://fontawesome.com` / `License - https://fontawesome.com/license/free (Icons: CC BY 4.0, Fonts: SIL OFL 1.1, Code: MIT License)` | `src/TuyaOpen/src/liblvgl/v9/lvgl/docs/_static/css/fontawesome.min.css`；字形编入 `lv_font_montserrat_*.c` |
| DejaVu Sans Mono（生成的 8x16 ASCII 点阵） | Bitstream Vera License（DejaVu 改动为公有领域） | `Copyright (c) 2003 by Bitstream, Inc. All Rights Reserved. Bitstream Vera is a trademark of Bitstream, Inc. DejaVu changes are in public domain.` | 生成结果：`src/TuyaOpen/apps/t5_terminal/src/font8x16.c`（`tools/gen_font8x16.py` 生成）；本机许可参考 `/usr/share/doc/fonts-dejavu-core/copyright` |

## 2. 服务端（`gateway/`）

`gateway/` 的 Python 依赖在构建时通过 `pip` 安装（见 `gateway/requirements.txt`、
`gateway/pyproject.toml`），本仓库不随附其源码。主要组件：

| 组件 | 版本 | 许可证 |
|---|---|---|
| FastAPI | 0.115.6 | MIT |
| Uvicorn | 0.34.0 | BSD-3-Clause |
| httpx（AI 转发客户端/测试） | 0.28.1 | BSD-3-Clause |
| Starlette | 0.41.3 | BSD-3-Clause |
| Pydantic | 2.x | MIT |
| piper-tts（含内置 espeak-ng 数据与桥接库） | 1.3.0 | GPL-3.0-or-later |
| onnxruntime | 1.x | MIT |
| NumPy | 2.x | BSD-3-Clause（及 0BSD/MIT/Zlib/CC0-1.0 组合） |
| edge-tts（可选，默认未启用） | 6.1.14 | GPL-3.0 |
| funasr（可选） | 1.1.13 | MIT（PyPI 元数据同时标注 Apache 分类器，上游仓库为 MIT） |
| modelscope（可选） | 1.18.0 | Apache-2.0 |
| PyTorch / torchaudio（可选） | 2.1.2 | BSD-3 / BSD-2 |
| 测试依赖：pytest | 8.3.4 | MIT |
| 输入法词频数据：rime-essay（essay.txt，经 OpenCC t2s 转换） | Debian `rime-essay` 0.0~git20260105 | LGPL-3.0（上游 rime/rime-essay） |
| 输入法词表数据：jieba dict.txt | 0.x（fxsjy/jieba） | MIT |
| 输入法注音工具：pypinyin（仅构建词典时使用，运行时不随附） | 0.55 | MIT |
| 繁简转换工具：OpenCC（仅构建词典时使用） | 系统包 | Apache-2.0 |

输入法词典 `gateway/data/ime_lexicon.bin` 随仓库分发，是由上述 LGPL-3.0 / MIT 词表
与词频生成的衍生数据；发布时需保留 `gateway/README.md` §10.2 与本文件的许可证说明。
运行时不需要 pypinyin/OpenCC/原始语料文件。

系统依赖：目标机需要 `ffmpeg`（Debian 打包，GPL-2.0-or-later，作为独立进程调用）、
`openssl`（生成部署用自签证书与随机 token）与 `python3-venv`；不使用 docker。
`gateway/Dockerfile` 为可选本地开发路径，通过 `apt` 安装 `ffmpeg` 与 `curl`。

模型文件（`gateway/models/*.onnx`、`gateway/models/funasr/`）被 `.gitignore` 排除，
不随仓库分发；使用前需自行下载并核对其各自的许可条款。
