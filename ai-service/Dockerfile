# ai-service 镜像（仅供 `docker compose --profile ai` 使用；本地开发不跑容器）
#
# 为什么固定 3.12-slim 而不是 slim-latest：ASR 依赖对 CPython 小版本敏感，
# 3.13/3.14 上 wheel 覆盖率还不齐。钉一个能跑的版本比"跟最新"重要。
FROM python:3.12-slim

ENV PYTHONDONTWRITEBYTECODE=1 \
    PYTHONUNBUFFERED=1 \
    PIP_NO_CACHE_DIR=1

WORKDIR /srv

# 先拷依赖清单单独装，让改代码不触发重装依赖（层缓存）
COPY requirements.txt ./
RUN pip install --no-cache-dir -r requirements.txt

COPY app ./app

# 默认 mock：容器起来就能被后端调通；真供应商走 compose 环境变量覆盖
ENV ASR_PROVIDER=mock
EXPOSE 8100

# 单 worker：熔断与计量是进程内状态，多 worker 会让"5 次失败熔断"变成
# "每 worker 各 5 次"，且计量额度被放大 N 倍。要横向扩展时先把这两者挪到 Redis。
CMD ["uvicorn", "app.main:app", "--host", "0.0.0.0", "--port", "8100", "--workers", "1"]
