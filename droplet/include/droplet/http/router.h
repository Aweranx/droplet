#pragma once

#include <droplet/export.h>
#include <droplet/http/http.h>
#include <droplet/http/http_request.h>
#include <droplet/http/http_response.h>
#include <droplet/types.h>

#include <any>
#include <cstddef>
#include <functional>
#include <memory>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace droplet::http {

class HttpRouter;
class HttpSession;
class HttpSession;

/**
 * @brief 现代协程 HTTP 请求上下文（兼具 Gin Context 与 Go ResponseWriter 职责）。
 *
 * - 支持整包快捷响应（json / text / status）；
 * - 支持流式 SSE / Chunked 响应（startStream -> writeChunk / writeSseData -> finishStream）；
 * - 支持洋葱模型中间件（next / abort）与请求级键值透传（set / get）。
 */
class DROPLET_API HttpContext final {
 public:
  using Handler = std::function<void(HttpContext&)>;

  HttpContext(HttpRequest::ptr request, HttpResponse::ptr response,
              std::shared_ptr<HttpSession> session);

  [[nodiscard]] const HttpRequest::ptr& request() const noexcept {
    return request_;
  }
  [[nodiscard]] const HttpResponse::ptr& response() const noexcept {
    return response_;
  }
  [[nodiscard]] const std::shared_ptr<HttpSession>& session() const noexcept {
    return session_;
  }

  // 路径参数（如 /admin/backends/:id）
  [[nodiscard]] std::string param(std::string_view key,
                                  std::string default_value = {}) const;

  // 请求级上下文键值（供中间件传递 trace_id、model、路由节点等）
  void set(std::string key, std::any value);
  template <typename T>
  [[nodiscard]] const T* get(std::string_view key) const noexcept {
    const auto it = values_.find(std::string(key));
    if (it == values_.end()) {
      return nullptr;
    }
    return std::any_cast<T>(&it->second);
  }

  // 整包响应快捷方法
  void status(HttpStatus code) noexcept;
  void text(HttpStatus code, std::string body);
  void json(HttpStatus code, std::string body);

  // FOCUSPOINT: 流式 SSE / Chunked 响应接口：
  // startStream 立即发出 HTTP 响应头（Transfer-Encoding: chunked），后续通过
  // writeChunk / writeSseData 实时推送给下游；完成后调用 finishStream 发送 0\r\n\r\n。
  [[nodiscard]] bool startStream(
      HttpStatus code = HttpStatus::OK,
      std::string_view content_type = "text/event-stream; charset=utf-8",
      const HttpMap& extra_headers = {});
  [[nodiscard]] bool writeChunk(std::string_view data);
  [[nodiscard]] bool writeSseData(std::string_view payload);
  [[nodiscard]] bool finishStream();

  [[nodiscard]] bool isResponseWritten() const noexcept {
    return response_written_;
  }
  [[nodiscard]] bool isStreamStarted() const noexcept {
    return stream_started_;
  }
  [[nodiscard]] bool isStreamFinished() const noexcept {
    return stream_finished_;
  }

  // 洋葱模型中间件推进与中止
  void next();
  void abort() noexcept { aborted_ = true; }
  [[nodiscard]] bool isAborted() const noexcept { return aborted_; }

 private:
  friend class HttpRouter;

  void setParams(std::unordered_map<std::string, std::string> params) noexcept {
    params_ = std::move(params);
  }
  void setChain(std::vector<Handler> chain) noexcept {
    chain_ = std::move(chain);
    chain_index_ = 0;
  }

 private:
  HttpRequest::ptr request_;
  HttpResponse::ptr response_;
  std::shared_ptr<HttpSession> session_;
  std::unordered_map<std::string, std::string> params_;
  std::unordered_map<std::string, std::any> values_;
  std::vector<Handler> chain_;
  std::size_t chain_index_{0};
  bool aborted_{false};
  bool response_written_{false};
  bool stream_started_{false};
  bool stream_finished_{false};
};

/**
 * @brief 支持 HTTP Method、路径参数(:param)、前缀通配符(*)与洋葱中间件的路由器。
 */
class HttpRouter;

/**
 * @brief 路由分组：为同一前缀下的路由叠加专属中间件（支持嵌套分组，加法组合）。
 */
class DROPLET_API RouteGroup final {
 public:
  using Handler = HttpContext::Handler;
  using Middleware = HttpContext::Handler;

  RouteGroup& use(Middleware middleware);
  [[nodiscard]] RouteGroup group(std::string sub_prefix) const;

  void handle(HttpMethod method, std::string pattern, Handler handler) const;
  void any(std::string pattern, Handler handler) const;
  void get(std::string pattern, Handler handler) const;
  void post(std::string pattern, Handler handler) const;
  void put(std::string pattern, Handler handler) const;
  void del(std::string pattern, Handler handler) const;

 private:
  friend class HttpRouter;
  RouteGroup(HttpRouter& router, std::string prefix,
             std::vector<Middleware> middlewares = {});

  static std::string JoinPath(std::string_view prefix,
                              std::string_view pattern);

  HttpRouter& router_;
  std::string prefix_;
  std::vector<Middleware> middlewares_;
};

class DROPLET_API HttpRouter final {
 public:
  using ptr = std::shared_ptr<HttpRouter>;
  using Handler = HttpContext::Handler;
  using Middleware = HttpContext::Handler;

  HttpRouter() = default;

  void use(Middleware middleware);
  [[nodiscard]] RouteGroup group(std::string prefix);

  void handle(HttpMethod method, std::string pattern, Handler handler);
  void any(std::string pattern, Handler handler);
  void get(std::string pattern, Handler handler);
  void post(std::string pattern, Handler handler);
  void put(std::string pattern, Handler handler);
  void del(std::string pattern, Handler handler);

  void setNotFoundHandler(Handler handler);

  [[nodiscard]] bool hasRoutes() const;

  /** @brief 执行全局中间件链、命中路由的分组中间件链与处理器（未命中则执行 404 处理器）。 */
  void dispatch(HttpContext& ctx) const;

 private:
  friend class RouteGroup;

  struct Route {
    HttpMethod method{HttpMethod::INVALID_METHOD};  // INVALID_METHOD 表示匹配任意 Method
    std::string pattern;
    std::vector<std::string> segments;
    bool has_wildcard{false};
    std::vector<Middleware> middlewares;
    Handler handler;
  };

  void addRoute(HttpMethod method, std::string pattern, Handler handler,
                std::vector<Middleware> route_middlewares);

  static std::vector<std::string> SplitPath(std::string_view path);
  static bool MatchRoute(const Route& route,
                         const std::vector<std::string>& path_segments,
                         std::unordered_map<std::string, std::string>& params);

 private:
  mutable std::shared_mutex mutex_;
  std::vector<Middleware> middlewares_;
  std::vector<Route> routes_;
  Handler not_found_handler_;
};

}  // namespace droplet::http
