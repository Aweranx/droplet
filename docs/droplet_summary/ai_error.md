## HttpRequestData 与 HttpRequest 生命周期敏感性

- **现象**：AI 实现传输适配层 `fromDroplet(const HttpRequest&)` 时，出于“DTO 保守安全”习惯将 `HttpRequestData::body` 定义为 `std::string`，导致每次推理请求在 `fromDroplet()` 拷贝一次完整 body，转发上游 `wire->setBody()` 又拷贝一次（长上下文 prompt 场景下开销明显）。
- **原因与修正**：在同步/协程模型下，底层 `HttpRequest` 的生命周期严格覆盖整个 `handle()` 过程，且网关全程只读 `body`（仅修改 `headers`）。将 `HttpRequestData::body` 改为 `std::string_view` 即可消除适配层的多余深拷贝；若未来接入异步回调式底座，由适配层通过 `shared_ptr` 保活原始请求对象即可。
- **审查要点**：AI 在设计跨层 DTO 时倾向于一律按值持有 `std::string` 来回避生命周期分析，对高频大字段（如请求体/模型输入）需人工审视生命周期并收紧为只读视图（`std::string_view` / `std::span`）。
