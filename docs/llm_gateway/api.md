# LLM Gateway 对外 API

## 用户客户端

| 方法 | 路径 | 简介 |
| --- | --- | --- |
| POST | `/v1/chat/completions` | 提交对话消息，按模型选择推理节点并转发响应，支持流式输出。 |
| POST | `/v1/completions` | 提交文本提示词，按模型选择推理节点并转发补全结果，支持流式输出。 |
| GET | `/healthz` | 检查网关能否正常响应，不检查推理节点是否可用，也不用于节点续租。 |

## 推理服务器

| 方法 | 路径 | 简介 |
| --- | --- | --- |
| POST | `/internal/backends/register` | 注册节点 ID、地址和支持的模型；有效租约内相同信息重复注册只续租。 |
| POST | `/internal/backends/:id/heartbeat` | 更新指定节点的心跳租约；节点已过期或不存在时需要重新注册。 |
| DELETE | `/internal/backends/:id` | 注销节点并清理其路由记录，不主动中断进行中的请求。 |
| GET | `/internal/backends` | 查询已登记节点的地址、模型和在途请求数，可能包含尚未清理的过期节点。 |

`:id` 为节点 ID。管理接口前缀可通过 `gateway.registry.api_prefix` 修改；配置 `gateway.registry.auth_token` 后，上述管理接口需要 Bearer Token 鉴权。
