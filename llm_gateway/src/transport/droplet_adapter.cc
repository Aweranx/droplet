#include "llm_gateway/transport/droplet_adapter.h"

#include <droplet/logger/log.h>

#include <chrono>
#include <exception>

namespace llm_gateway {
namespace http = droplet::http;
namespace {

class DropletUpstreamResponse final : public UpstreamResponse {
 public:
  explicit DropletUpstreamResponse(http::HttpStreamResponse::ptr response)
      : response_(std::move(response)) {}
  int status() const override { return static_cast<int>(response_->status()); }
  HeaderMap headers() const override {
    const auto& headers = response_->header()->getHeaders();
    return {headers.begin(), headers.end()};
  }
  std::expected<bool, std::error_code> readChunk(std::string& chunk) override {
    if (response_->readChunk(chunk)) return true;
    // 正常 EOF 与读取失败分开返回，代理据此决定是否发送流结束标记。
    if (!response_->hasError()) return false;
    auto error = response_->getError() == http::HttpResult::Error::TIMEOUT
                     ? std::errc::timed_out
                     : std::errc::io_error;
    return std::unexpected(std::make_error_code(error));
  }
  void close() noexcept override { response_->close(); }

 private:
  http::HttpStreamResponse::ptr response_;
};

class DropletUpstreamClient final : public UpstreamClient {
 public:
  DropletUpstreamClient(http::HttpConnectionPool::ptr pool,
                        std::string authority)
      : pool_(std::move(pool)), authority_(std::move(authority)) {}

  Result send(const Request& request, const TimeoutOptions& timeouts) override {
    auto wire = std::make_shared<http::HttpRequest>();
    wire->setMethod(http::StringToHttpMethod(request.method));
    wire->setPath(request.path);
    wire->setQuery(request.query);
    wire->setHeaders({request.headers.begin(), request.headers.end()});
    // Host 使用后端 authority，包含配置中显式指定的端口。
    wire->setHeader("Host", authority_);
    wire->setBody(std::string(request.body));
    wire->setClose(false);
    auto response = pool_->sendStream(
        wire, {timeouts.connect_ms, timeouts.header_ms, timeouts.body_idle_ms});
    if (!response || !response->header()) {
      const auto error =
          response && response->getError() == http::HttpResult::Error::TIMEOUT
              ? std::errc::timed_out
              : std::errc::io_error;
      return std::unexpected(std::make_error_code(error));
    }
    return std::make_unique<DropletUpstreamResponse>(std::move(response));
  }

 private:
  http::HttpConnectionPool::ptr pool_;
  std::string authority_;
};

}  // namespace

Request AdaptRequest(const http::HttpRequest& request) {
  const auto& headers = request.getHeaders();
  return {http::HttpMethodToString(request.getMethod()),
          request.getPath(),
          request.getQuery(),
          {headers.begin(), headers.end()},
          request.getBody()};
}

DropletResponseWriter::~DropletResponseWriter() {
  // 流未完整结束时禁止复用下游连接，避免后续响应被当作当前响应的正文。
  if (unfinished_) {
    ctx_.request()->setClose(true);
    ctx_.response()->setClose(true);
  }
}

void DropletResponseWriter::sendJson(int status, std::string body) {
  ctx_.json(static_cast<http::HttpStatus>(status), std::move(body));
}

void DropletResponseWriter::sendText(int status, std::string body) {
  ctx_.text(static_cast<http::HttpStatus>(status), std::move(body));
}

bool DropletResponseWriter::startStream(int status, const HeaderMap& headers) {
  http::HttpMap wire(headers.begin(), headers.end());
  auto type = wire.extract("Content-Type");
  // 开始发送前就标记，连响应头发送失败也由析构路径处理连接关闭。
  unfinished_ = true;
  return ctx_.startStream(static_cast<http::HttpStatus>(status),
                          type ? type.mapped() : "application/octet-stream",
                          wire);
}

bool DropletResponseWriter::writeChunk(std::string_view bytes) {
  return ctx_.writeChunk(bytes);
}

bool DropletResponseWriter::finishStream() {
  unfinished_ = !ctx_.finishStream();
  return !unfinished_;
}

std::expected<UpstreamClient::ptr, std::error_code>
DropletUpstreamFactory::create(const std::string& origin,
                               const PoolOptions& options) {
  const auto invalid =
      std::unexpected(std::make_error_code(std::errc::invalid_argument));
  // 后端只接受 HTTP origin，不接受用户信息、查询串或业务路径。
  if (!origin.starts_with("http://") ||
      origin.find_first_of("?#@") != origin.npos ||
      std::ranges::any_of(origin,
                          [](unsigned char c) { return c <= 32 || c == 127; }))
    return invalid;
  auto authority = origin.substr(7);
  if (authority.ends_with('/')) authority.pop_back();
  // 只允许空路径或单个尾斜杠，URI 解析与主机校验交给连接池。
  if (authority.empty() || authority.find('/') != authority.npos)
    return invalid;
  // 连接池允许端口 0，网关仍拒绝它；IPv6 的方括号内冒号不是端口分隔符。
  const auto colon = authority.rfind(':');
  const auto bracket = authority.rfind(']');
  if (colon != authority.npos &&
      (bracket == authority.npos || colon > bracket)) {
    const auto port = std::string_view(authority).substr(colon + 1);
    if (!port.empty() && port.find_first_not_of('0') == port.npos)
      return invalid;
  }
  auto pool = http::HttpConnectionPool::Create(
      origin, authority, options.max_size, options.max_alive_ms,
      options.max_requests);
  if (!pool) return invalid;
  return std::make_shared<DropletUpstreamClient>(std::move(pool),
                                                 std::move(authority));
}

namespace {
droplet::LoggerPtr GatewayAccessLogger() {
  static auto logger = droplet::GetLogger("llm_gateway");
  return logger;
}
}  // namespace

http::HttpRouter::Middleware MakeRecoveryMiddleware() {
  return [](http::HttpContext& ctx) {
    try {
      ctx.next();
    } catch (const std::exception& e) {
      DROPLET_LOG_ERROR(GatewayAccessLogger())
          << "unhandled exception on "
          << http::HttpMethodToString(ctx.request()->getMethod()) << " "
          << ctx.request()->getPath() << ": " << e.what();
      if (!ctx.isStreamStarted()) {
        ctx.json(http::HttpStatus::INTERNAL_SERVER_ERROR,
                 R"({"error":"internal server error"})");
      } else {
        ctx.request()->setClose(true);
        ctx.response()->setClose(true);
      }
    } catch (...) {
      DROPLET_LOG_ERROR(GatewayAccessLogger())
          << "unknown exception on "
          << http::HttpMethodToString(ctx.request()->getMethod()) << " "
          << ctx.request()->getPath();
      if (!ctx.isStreamStarted()) {
        ctx.json(http::HttpStatus::INTERNAL_SERVER_ERROR,
                 R"({"error":"internal server error"})");
      } else {
        ctx.request()->setClose(true);
        ctx.response()->setClose(true);
      }
    }
  };
}

http::HttpRouter::Middleware MakeAccessLogMiddleware() {
  return [](http::HttpContext& ctx) {
    const auto start = std::chrono::steady_clock::now();
    ctx.next();
    const auto cost_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start)
            .count();
    DROPLET_LOG_INFO(GatewayAccessLogger())
        << "access method="
        << http::HttpMethodToString(ctx.request()->getMethod())
        << " path=" << ctx.request()->getPath()
        << " status=" << static_cast<int>(ctx.response()->getStatus())
        << " stream=" << (ctx.isStreamStarted() ? "true" : "false")
        << " cost_ms=" << cost_ms;
  };
}

}  // namespace llm_gateway
