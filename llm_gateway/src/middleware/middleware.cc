#include "llm_gateway/middleware/middleware.h"

#include <utility>

namespace llm_gateway {

void MiddlewareChain::add(Middleware middleware) {
  layers_.push_back(std::move(middleware));
}

void MiddlewareChain::run(const HttpRequestData& request, ResponseSink& sink,
                          const Next& handler) const {
  // 只有当前层调用 next 才进入下一层；鉴权或限流失败可直接结束请求。
  auto invoke = [&](auto& self, std::size_t index) -> void {
    if (index == layers_.size()) handler();
    else layers_[index](request, sink, [&] { self(self, index + 1); });
  };
  invoke(invoke, 0);
}

AuthMiddleware::AuthMiddleware(std::string token)
    : credential_(token.empty() ? "" : "Bearer " + token) {}

void AuthMiddleware::operator()(const HttpRequestData& request, ResponseSink& sink,
                                const Next& next) const {
  const auto it = request.headers.find("Authorization");
  // 空 token 表示未启用鉴权。
  if (!credential_.empty() && (it == request.headers.end() || it->second != credential_)) {
    sink.sendJson(401, R"({"error":"unauthorized"})");
    return;
  }
  next();
}

RateLimitMiddleware::RateLimitMiddleware(std::size_t burst, double tokens_per_second,
                                         std::function<Clock::time_point()> now)
    : capacity_(static_cast<double>(burst)), rate_(std::max(0.0, tokens_per_second)),
      now_(std::move(now)), tokens_(capacity_), last_(now_()) {}

bool RateLimitMiddleware::consume() {
  std::lock_guard lock(mutex_);
  const auto current = now_();
  const std::chrono::duration<double> elapsed = current - last_;
  // 按经过的时间补充令牌，最多积累到突发容量；每次放行消耗一个。
  tokens_ = std::min(capacity_, tokens_ + elapsed.count() * rate_);
  last_ = current;
  if (tokens_ < 1) return false;
  --tokens_;
  return true;
}

void RateLimitMiddleware::operator()(const HttpRequestData&, ResponseSink& sink,
                                     const Next& next) {
  if (consume()) next();
  else sink.sendJson(429, R"({"error":"rate limit exceeded"})");
}

}  // namespace llm_gateway
