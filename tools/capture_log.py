#!/usr/bin/env python3
"""串口日志采集：断线/重枚举自动重连，持续写文件（用于 T5 板上板验证）

注意：不要设置 DTR/RTS。ACM1 的 DTR 与复位脚共用，拉低会按住芯片不复位启动。
"""
import sys
import time

import serial

port = sys.argv[1]
baud = int(sys.argv[2])
out = sys.argv[3]

while True:
    try:
        ser = serial.Serial(port, baud, timeout=0.5)
        with open(out, "ab") as f:
            while True:
                data = ser.read(4096)
                if data:
                    f.write(data)
                    f.flush()
    except Exception:  # 端口被烧录工具占用或重枚举
        time.sleep(0.8)
