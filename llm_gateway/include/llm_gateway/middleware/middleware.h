#pragma once

#include <chrono>
#include <functional>
#include <mutex>
#include <vector>

#include "llm_gateway/transport/response_sink.h"

namespace llm_gateway {

// next 只能在本次调用中同步执行，不能保存起来供异步回调使用。
using Next = std::function<void()>;
using Middleware = std::function<void(const HttpRequestData&, ResponseSink&, const Next&)>;

class MiddlewareChain {
 public:
  void add(Middleware middleware);
  void run(const HttpRequestData& request, ResponseSink& sink, const Next& handler) const;

 private:
  std::vector<Middleware> layers_;
};

class AuthMiddleware {
 public:
  explicit AuthMiddleware(std::string token);
  void operator()(const HttpRequestData&, ResponseSink&, const Next&) const;

 private:
  std::string credential_;
};

// 每个实例维护一个令牌桶，需要共同限流的路由应共享同一实例。
class RateLimitMiddleware {
 public:
  using Clock = std::chrono::steady_clock;
  RateLimitMiddleware(std::size_t burst, double tokens_per_second,
                      std::function<Clock::time_point()> now = Clock::now);
  void operator()(const HttpRequestData&, ResponseSink&, const Next&);

 private:
  bool consume();
  const double capacity_, rate_;
  std::function<Clock::time_point()> now_;
  std::mutex mutex_;
  double tokens_;
  Clock::time_point last_;
};

}  // namespace llm_gateway
