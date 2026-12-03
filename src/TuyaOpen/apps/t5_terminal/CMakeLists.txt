##
# @file CMakeLists.txt
# @brief t5_terminal - 随身终端 P2 UI
#/

# APP_PATH
set(APP_PATH ${CMAKE_CURRENT_LIST_DIR})

# APP_NAME
get_filename_component(APP_NAME ${APP_PATH} NAME)

# APP_SRCS
aux_source_directory(${APP_PATH}/src APP_SRCS)

########################################
# Target Configure
########################################
add_library(${EXAMPLE_LIB})

target_sources(${EXAMPLE_LIB}
    PRIVATE
        ${APP_SRCS}
    )

target_include_directories(${EXAMPLE_LIB}
    PRIVATE
        ${APP_PATH}/src
    )

# 开机自测总开关：交付固件 0（关闭），本地调试改成 1 可恢复 SELFTEST 日志与 MEM 打点
# 浸泡测试开关：0=交付固件（soak_app 为空实现，不含测试凭据）；1=浸泡固件
# 无卡自检开关：1=soak 线程开机先五 tab 巡检并打 NOCARD 日志（需同时 T5_SOAK_ENABLE=1）
# TF 格式化开关：0=交付固件（体检照做，不格式化、不做 1MB 写测）；
#               1=测试固件（开机 15s 体检后警告 10s，自动格式化 TF 卡并跑全量端到端自测）
# 可用环境变量覆盖：T5_SOAK_ENABLE=1 T5_NOCARD_TEST=1 T5_TF_FORMAT_ENABLE=1 ../../.venv/bin/python ../../tos.py build
set(T5_SOAK_ENABLE 0)
if(DEFINED ENV{T5_SOAK_ENABLE})
    set(T5_SOAK_ENABLE $ENV{T5_SOAK_ENABLE})
endif()

set(T5_NOCARD_TEST 0)
if(DEFINED ENV{T5_NOCARD_TEST})
    set(T5_NOCARD_TEST $ENV{T5_NOCARD_TEST})
endif()

set(T5_TF_FORMAT_ENABLE 0)
if(DEFINED ENV{T5_TF_FORMAT_ENABLE})
    set(T5_TF_FORMAT_ENABLE $ENV{T5_TF_FORMAT_ENABLE})
endif()

target_compile_definitions(${EXAMPLE_LIB}
    PRIVATE
        T5_BOOT_SELFTEST_ENABLE=0
        T5_SOAK_ENABLE=${T5_SOAK_ENABLE}
        T5_NOCARD_TEST=${T5_NOCARD_TEST}
        T5_TF_FORMAT_ENABLE=${T5_TF_FORMAT_ENABLE}
    )
