#include "llm_gateway/transport/droplet_adapter.h"

namespace llm_gateway {
namespace http = droplet::http;
namespace {

class DropletUpstreamStream final : public UpstreamStream {
 public:
  explicit DropletUpstreamStream(http::HttpStreamResponse::ptr response)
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

  Result sendStream(const UpstreamRequest& upstream) override {
    const auto& request = upstream.request;
    auto wire = std::make_shared<http::HttpRequest>();
    wire->setMethod(http::StringToHttpMethod(request.method));
    wire->setPath(request.path);
    wire->setQuery(request.query);
    wire->setHeaders({request.headers.begin(), request.headers.end()});
    // Host 使用后端 authority，包含配置中显式指定的端口。
    wire->setHeader("Host", authority_);
    wire->setBody(std::string(request.body));
    wire->setClose(false);
    const auto& t = upstream.timeouts;
    auto response =
        pool_->sendStream(wire, {t.connect_ms, t.header_ms, t.body_idle_ms});
    if (!response || !response->header()) {
      const auto error = response && response->getError() == http::HttpResult::Error::TIMEOUT
                             ? std::errc::timed_out : std::errc::io_error;
      return std::unexpected(std::make_error_code(error));
    }
    return std::make_unique<DropletUpstreamStream>(std::move(response));
  }

 private:
  http::HttpConnectionPool::ptr pool_;
  std::string authority_;
};

}  // namespace

HttpRequestData fromDroplet(const http::HttpRequest& request) {
  const auto& headers = request.getHeaders();
  return {http::HttpMethodToString(request.getMethod()),
          request.getPath(),
          request.getQuery(),
          {headers.begin(), headers.end()},
          request.getBody()};
}

DropletResponseSink::~DropletResponseSink() {
  // 流未完整结束时禁止复用下游连接，避免后续响应被当作当前响应的正文。
  if (unfinished_) {
    ctx_.request()->setClose(true);
    ctx_.response()->setClose(true);
  }
}

void DropletResponseSink::sendJson(int status, std::string body) {
  ctx_.json(static_cast<http::HttpStatus>(status), std::move(body));
}

void DropletResponseSink::sendText(int status, std::string body) {
  ctx_.text(static_cast<http::HttpStatus>(status), std::move(body));
}

bool DropletResponseSink::startStream(int status, const HeaderMap& headers) {
  http::HttpMap wire(headers.begin(), headers.end());
  auto type = wire.extract("Content-Type");
  // 开始发送前就标记，连响应头发送失败也由析构路径处理连接关闭。
  unfinished_ = true;
  return ctx_.startStream(static_cast<http::HttpStatus>(status),
                          type ? type.mapped() : "application/octet-stream",
                          wire);
}

bool DropletResponseSink::writeChunk(std::string_view bytes) {
  return ctx_.writeChunk(bytes);
}

bool DropletResponseSink::finishStream() {
  unfinished_ = !ctx_.finishStream();
  return !unfinished_;
}

std::expected<UpstreamClient::ptr, std::error_code>
DropletUpstreamClientFactory::create(const std::string& origin,
                                     const UpstreamPoolConfig& config) {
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
      origin, authority, config.max_size, config.max_alive_ms,
      config.max_requests);
  if (!pool) return invalid;
  return std::make_shared<DropletUpstreamClient>(std::move(pool),
                                                 std::move(authority));
}

}  // namespace llm_gateway
