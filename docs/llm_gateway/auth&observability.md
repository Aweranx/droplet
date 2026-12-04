# 认证登录、MySQL 存储与可观测性接口

本文说明 `llm_gateway` 的用户登录与客户端鉴权体系（基于 `droplet/db`）、可用模型聚合接口，以及网关与上游节点指标暴露。

---

## 1. 用户存储抽象与 MySQL 8.4 持久化（`auth/`）

为保持核心可测试性与存储可替换性，认证层抽象出 `UserStore` 接口（`include/llm_gateway/auth/user_store.h`）：

```cpp
struct UserRecord {
  std::int64_t id{};
  std::string username;
  std::string password_hash;
  std::string api_token;
  bool active{true};
};
```

提供两种实现：
- **`MemoryUserStore`**（`src/auth/user_store.cc`）：线程安全内存实现，供单元测试与未开启数据库时的本地开发使用。
- **`MysqlUserStore`**（`include/llm_gateway/auth/mysql_user_store.h`、`src/auth/mysql_user_store.cc`，受 `DROPLET_WITH_MYSQL` 保护）：
  - 基于 `droplet::db::ConnectionPool` + `DbExecutor`（协程非阻塞卸载）与变参 `?` 预处理绑定防 SQL 注入；
  - 启动时调用 `ensureSchema()` 自动建立两张表：
    - `gateway_users`（`id`、`username` UNIQUE、`password_hash`、`api_token` UNIQUE、`active`、`created_at`）；
    - `gateway_api_keys`（`id`、`user_id` 外键级联删除、`key_hash` SHA-256 UNIQUE、`key_prefix`、`name`、预留可空控制字段 `rpm_limit` / `tpm_limit` / `allowed_models`、`active`、`created_at`）。

---

## 2. 注册、登录、API Key 签发与客户端鉴权中间件（`AuthService` + `ClientAuthMiddleware`）

- **口令与令牌**：内置零外部依赖的 SHA-256（结合配置项 `gateway.auth.token_salt` 加盐哈希）与 `std::random_device` 随机 256-bit hex 生成器；API Key 统一以 `sk-` 前缀签发，数据库只存 SHA-256 `key_hash` 与展示前缀 `key_prefix`。
- **登录接口**（`auth/auth_service.h/cc`）：
  - `POST /v1/auth/register`：`{"username","password"}` → 写入用户并返回 `201 {"username","token"}`（重名返回 `409`）。
  - `POST /v1/auth/login`：`{"username","password"}` → 校验口令哈希、轮换并持久化新 Token，返回 `200 {"username","token"}`（口令错误返回 `401`）。
- **API Key 签发工具（`examples/llm_gateway/gateway_keygen.cc`）**：
  ```bash
  ./bin/examples/gateway_keygen etc/llm_gateway.yml alice cli-key --create-user pass1234
  ./bin/examples/gateway_auth_client http://127.0.0.1:8943 --api-key sk-...
  ```
- **客户端鉴权中间件（`ClientAuthMiddleware`）**：
  - 当 `etc/llm_gateway.yml` 中 `gateway.auth.enabled: true` 时生效，统一挂载在 `/v1/chat/completions`、`/v1/completions`、`/v1/stream`、`/v1/models` 数据面入口；
  - 从 `Authorization: Bearer <secret>` 提取凭证并**双模式兼容**：
    - 以 `sk-` 开头：计算 `HashApiKey(secret)` 并通过 `UserStore::findUserByApiKeyHash()` 关联查询 `gateway_api_keys JOIN gateway_users`（要求 Key 与用户均 `active == 1`）；
    - 其他令牌：走 `UserStore::findByToken()` 校验登录会话 Token；
    - 校验失败统一短路返回 `401 {"error":"unauthorized"}`。

---

## 3. 对外模型列表与上下游 Metrics 接口

| 方法 | 路径 | 鉴权 | 说明 |
| :--- | :--- | :--- | :--- |
| `GET` | `/v1/models` | 客户端 Bearer Token（开启 `auth.enabled` 时） | 聚合 `BackendRegistry::getHealthyNodes()` 中所有健康节点的 `models`，去重排序后返回标准 OpenAI 列表 `{"object":"list","data":[{"id":"...","object":"model","owned_by":"llm_gateway"}]}` |
| `GET` | `/internal/metrics` | 控制面 `registry.auth_token` | 以 Prometheus Exposition 格式（`text/plain; version=0.0.4`）导出网关指标：`llm_gateway_backends_total`、`llm_gateway_backend_inflight{id="..."}`、`llm_gateway_active_conversations` |
| `GET` | `/internal/backends/:id/metrics` | 控制面 `registry.auth_token` | 按 `:id` 定位活跃推理节点，透传该节点原生的 `GET /metrics`（如 `llamacpp:prompt_tokens_total`、`llamacpp:prompt_tokens_cached_total`、`llamacpp:predicted_tokens_seconds` 等） |

---

## 4. 配置示例（`etc/llm_gateway.yml`）

```yaml
gateway:
  auth:
    enabled: true
    token_salt: "droplet-gw"
  database:
    enabled: true
    host: "127.0.0.1"
    port: 3306
    user: "droplet"
    password: "ranx"
    database: "droplet"
    pool_max_size: 8
    executor_threads: 4
```

- 当 `auth.enabled: false` 时，数据面 `/v1/*` 免鉴权直通（兼容本地快速调试）；
- 当 `auth.enabled: true` 且 `database.enabled: true` 时，自动通过 `MysqlUserStore` 持久化到 Docker MySQL 8.4；若 `database.enabled: false`，则自动回退 `MemoryUserStore`。
