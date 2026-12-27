# T5 ECS 服务网关镜像（python 3.11-slim，CPU）
# TTS/ASR 后端作为可选依赖组，默认不装重型模型依赖，保持镜像小、内存可控。
FROM python:3.11-slim

# 系统依赖：ffmpeg 用于 TTS 重采样 16k mono；libsndfile 供音频处理
RUN apt-get update \
    && apt-get install -y --no-install-recommends ffmpeg curl \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /app

# 先装依赖，利用层缓存
COPY requirements.txt ./
RUN pip install --no-cache-dir -r requirements.txt

# 应用代码（模型目录通过 compose 只读挂载，不打进镜像，保持镜像小）
COPY app ./app
COPY scripts ./scripts
COPY data ./data

# 运行用户（非 root）
RUN useradd -m -u 10001 t5 \
    && mkdir -p /app/models \
    && chown -R t5:t5 /app
USER t5

ENV T5_GW_HOST=0.0.0.0 \
    T5_GW_PORT=8443 \
    T5_GW_TTS_ENGINE=piper \
    T5_GW_ASR_ENGINE=paraformer \
    T5_GW_IME_LEXICON=data/ime_lexicon.bin

EXPOSE 8443

# 容器健康检查探针（免 token）
HEALTHCHECK --interval=30s --timeout=5s --start-period=20s --retries=3 \
    CMD curl -fsS http://127.0.0.1:8443/healthz || exit 1

CMD ["uvicorn", "app.main:create_app", "--factory", "--host", "0.0.0.0", "--port", "8443"]
