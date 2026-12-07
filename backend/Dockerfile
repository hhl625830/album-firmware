# backend/Dockerfile — 后端镜像（云服务器 / NAS 通用，x86_64 与 arm64 均可）
#
# 构建上下文必须是**仓库根**，因为运行时要带 infra/migrations（schema 唯一真相）：
#   docker build -f backend/Dockerfile -t album-backend .
#   或在 infra/compose 下：docker compose -f docker-compose.nas.yml build
#
# 为什么不用 `npm run build` 之后再拷 dist 进镜像：
#   多阶段构建保证「镜像里的 dist 一定是这份源码编出来的」，
#   否则很容易出现「改了代码、忘了 build、镜像还是旧的」——这个项目已经踩过一次
#   （后端接口 404，进程跑的还是旧代码）。

FROM node:22-bookworm-slim AS build
WORKDIR /app/backend

# 国内构建（NAS 上直接 build）时传 --build-arg NPM_REGISTRY=https://registry.npmmirror.com，
# 否则装依赖会卡在 registry.npmjs.org 上，看起来像「Docker 假死」
ARG NPM_REGISTRY=https://registry.npmjs.org

# 先只拷依赖清单：源码改动不会让这一层缓存失效
COPY backend/package.json backend/package-lock.json ./
RUN npm ci --no-audit --no-fund --registry=$NPM_REGISTRY

COPY backend/tsconfig.json ./
COPY backend/src ./src
# 构建需要 typescript（devDependency），所以 prune 必须在 build 之后
RUN npm run build && npm prune --omit=dev --no-audit --no-fund --registry=$NPM_REGISTRY


FROM node:22-bookworm-slim AS runtime

ENV NODE_ENV=production \
    TZ=Asia/Shanghai \
    PORT=8000

WORKDIR /app/backend

COPY --from=build /app/backend/node_modules ./node_modules
COPY --from=build /app/backend/dist ./dist
COPY backend/package.json ./

# 迁移目录：db.ts 默认按「dist/common 往上三级」找仓库根的 infra/migrations，
# 容器里层级对不上，所以显式给 MIGRATIONS_DIR。main.ts 在 listen 之前跑迁移，
# 表不齐就不会对外服务。
COPY infra/migrations /app/infra/migrations
ENV MIGRATIONS_DIR=/app/infra/migrations

# 本地对象存储的落盘目录。bind mount 到 NAS 卷上时，宿主机目录需对容器用户可写
# （家用 NAS 单租户场景下由 compose 里的 user 决定，见 docker-compose.nas.yml 注释）
RUN mkdir -p /app/backend/var/objects

EXPOSE 8000

# 存活探针打 /healthz：它会真的 SELECT now()，能区分「进程活着」和「连不上库」
HEALTHCHECK --interval=15s --timeout=4s --start-period=30s --retries=4 \
  CMD node -e "fetch('http://127.0.0.1:'+(process.env.PORT||8000)+'/healthz').then(r=>process.exit(r.ok?0:1)).catch(()=>process.exit(1))"

CMD ["node", "dist/main.js"]
