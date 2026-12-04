## Conversation ID
网关要保存一个Conversation ID->推理node的映射表，客户端断连补拉时可以再次接上node，node的SSE会保存断开连接时生成的数据。
- llama-server 的 server-stream 已经在节点本地维护了按 X-Conversation-Id 索引的 4 MiB 环形缓冲（stream_session），用来兜住断连期间持续产出的 SSE 字节。网关不需要在自身内存里为每条流做冗余缓存，只需存一条极轻量的 conv_id → node 路由元数据。
- 补拉与取消闭环对齐：客户端重连发起 GET /v1/stream?conv_id=...&from=N 或取消发起 DELETE /v1/stream?conv_id=... 时，网关凭 conv_id → node 精准转发到持有该会话缓冲的原节点；节点侧的 stream_pipe_consumer 按偏移补发断连期间攒下的数据，追平后若推理仍在继续，则无缝切回实时流式推送。
- 每次推理node发送心跳包时，将自己维护的Conversation ID也一并发来
- KvPrefixRouter要和Conversation ID协作，防止因为二者的过载策略不同导致node空跑，算力浪费

## 业务
- 登录操作，数据库配置，droplet完成数据库接口
- GatewayProxy与用户客户端的鉴权中间件


## 接口
- 上游推理node的metrics的接口
- 给用户列出所有可用模型的接口

网关根据client生成不重复的会话id，然后维护一个client到id