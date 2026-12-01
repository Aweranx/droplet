#pragma once

#include <droplet/types.h>

#include <droplet/export.h>
#include <droplet/http/http.h>
#include <droplet/http/http_request.h>
#include <droplet/http/http_parser.h>
#include <droplet/http/http_response.h>
#include <droplet/stream/socket_stream.h>
#include <droplet/http/uri.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

namespace droplet::http {

/** @brief 一次 HTTP 客户端操作的结果。 */
struct DROPLET_API HttpResult {
  using Ptr = std::shared_ptr<HttpResult>;
  using ptr = Ptr;

  enum class Error : int {
    OK = 0,
    INVALID_URL,
    INVALID_HOST,
    CONNECT_FAIL,
    SEND_CLOSE_BY_PEER,
    SEND_SOCKET_ERROR,
    TIMEOUT,
    CREATE_SOCKET_ERROR,
    POOL_GET_CONNECTION,
    POOL_INVALID_CONNECTION,
    UNSUPPORTED_SCHEME,
    RECEIVE_CLOSE_BY_PEER,
    RECEIVE_SOCKET_ERROR,
    PARSE_ERROR,
  };

  HttpResult(Error code, HttpResponse::Ptr response, std::string error);

  [[nodiscard]] bool success() const noexcept {
    return result == static_cast<int>(Error::OK);
  }
  [[nodiscard]] std::string toString() const;

  // 保持与 Sylar 客户端接口一致，result 使用可直接输出的整数错误码。
  int result{};
  HttpResponse::Ptr response;
  std::string error;
};

/** @brief 面向流式代理的分级超时配置（毫秒）。 */
struct DROPLET_API HttpTimeouts {
  u64 connect_ms{3000};
  u64 header_ms{30000};     // 首包/TTFT 超时
  u64 body_idle_ms{30000};  // 流式 chunk 间空闲超时
};

class HttpConnection;
class HttpConnectionPool;

/**
 * @brief 两段式流式 HTTP 响应句柄（专供 SSE / Chunked 反向代理使用）。
 *
 * 持有独占的 HttpConnection::ptr 租约：
 * - 正常读完响应体且服务端允许 Keep-Alive 时，析构自动归还连接池；
 * - 中途调用 close() 或未读完即析构，立刻关闭上游连接取消推理，绝不归还脏连接。
 */
class DROPLET_API HttpStreamResponse final {
public:
  using Ptr = std::shared_ptr<HttpStreamResponse>;
  using ptr = Ptr;

  HttpStreamResponse(std::shared_ptr<HttpConnection> connection,
                     HttpResponse::ptr header, bool chunked,
                     bool has_content_length, u64 content_length,
                     bool close_delimited, bool no_body, u64 body_idle_ms);
  ~HttpStreamResponse();

  HttpStreamResponse(const HttpStreamResponse &) = delete;
  HttpStreamResponse &operator=(const HttpStreamResponse &) = delete;

  [[nodiscard]] const HttpResponse::ptr &header() const noexcept {
    return header_;
  }
  [[nodiscard]] HttpStatus status() const noexcept {
    return header_ ? header_->getStatus() : HttpStatus::INTERNAL_SERVER_ERROR;
  }
  [[nodiscard]] bool isChunked() const noexcept { return chunked_; }
  [[nodiscard]] bool isFinished() const noexcept { return finished_; }
  [[nodiscard]] bool hasError() const noexcept {
    return error_ != HttpResult::Error::OK;
  }
  [[nodiscard]] HttpResult::Error getError() const noexcept { return error_; }
  [[nodiscard]] const std::string &getErrorMessage() const noexcept {
    return error_message_;
  }

  /**
   * @brief 读取下一段解码后的响应体数据（chunked 逐块解码，定长/关闭定界按分片读出）。
   * @return true 表示 out 含有新数据；false 表示已正常读到 EOF 或发生错误。
   */
  [[nodiscard]] bool readChunk(std::string &out);

  /** @brief 主动关闭上游连接（下游客户端断开时调用，立即取消上游推理）。 */
  void close() noexcept;

private:
  void markFinishedCleanly() noexcept;
  void fail(HttpResult::Error err, std::string msg) noexcept;

  std::shared_ptr<HttpConnection> connection_;
  HttpResponse::ptr header_;
  ChunkedDecoder decoder_;
  u64 remaining_length_{0};
  u64 body_idle_ms_{30000};
  bool chunked_{false};
  bool has_content_length_{false};
  bool close_delimited_{false};
  bool finished_{false};
  HttpResult::Error error_{HttpResult::Error::OK};
  std::string error_message_;
};


/** @brief 客户端视角的一条 HTTP/1.x 连接。 */
class DROPLET_API HttpConnection : public SocketStream {
  friend class HttpConnectionPool;
  friend class HttpStreamResponse;

public:
  using Ptr = std::shared_ptr<HttpConnection>;
  using ptr = Ptr;

  static HttpResult::Ptr DoGet(const std::string &url, u64 timeout_ms,
                               const HttpMap &headers = {},
                               const std::string &body = {});
  static HttpResult::Ptr DoGet(const Uri::Ptr &uri, u64 timeout_ms,
                               const HttpMap &headers = {},
                               const std::string &body = {});
  static HttpResult::Ptr DoPost(const std::string &url, u64 timeout_ms,
                                const HttpMap &headers = {},
                                const std::string &body = {});
  static HttpResult::Ptr DoPost(const Uri::Ptr &uri, u64 timeout_ms,
                                const HttpMap &headers = {},
                                const std::string &body = {});
  static HttpResult::Ptr DoRequest(HttpMethod method, const std::string &url,
                                   u64 timeout_ms, const HttpMap &headers = {},
                                   const std::string &body = {});
  static HttpResult::Ptr DoRequest(HttpMethod method, const Uri::Ptr &uri,
                                   u64 timeout_ms, const HttpMap &headers = {},
                                   const std::string &body = {});
  static HttpResult::Ptr DoRequest(const HttpRequest::Ptr &request,
                                   const Uri::Ptr &uri, u64 timeout_ms);

  explicit HttpConnection(Socket::ptr socket, bool owner = true);

  [[nodiscard]] HttpResponse::Ptr recvResponse();
  /** @brief 仅读取响应头并返回流式响应句柄（不等 Body）。 */
  [[nodiscard]] static HttpStreamResponse::ptr RecvResponseHeader(
      const HttpConnection::ptr &connection, u64 body_idle_ms = 30000);
  int sendRequest(const HttpRequest::Ptr &request);

  [[nodiscard]] HttpResult::Error getLastError() const noexcept {
    return last_error_;
  }
  [[nodiscard]] const std::string &getLastErrorMessage() const noexcept {
    return last_error_message_;
  }
  [[nodiscard]] u64 getRequestCount() const noexcept { return request_count_; }

private:
  void setLastError(HttpResult::Error error, std::string message);

  u64 created_at_ms_{};
  u64 request_count_{};
  HttpMethod pending_method_{HttpMethod::GET};
  bool reusable_{true};
  std::string input_buffer_;
  HttpResult::Error last_error_{HttpResult::Error::OK};
  std::string last_error_message_;
};

/** @brief 按 HTTP origin 复用持久连接的线程安全连接池。 */
class DROPLET_API HttpConnectionPool
    : public std::enable_shared_from_this<HttpConnectionPool> {
public:
  using Ptr = std::shared_ptr<HttpConnectionPool>;
  using ptr = Ptr;

  static Ptr Create(const std::string &origin, std::string vhost, u32 max_size,
                    u64 max_alive_time_ms, u32 max_requests);

  ~HttpConnectionPool();

  HttpConnectionPool(const HttpConnectionPool &) = delete;
  HttpConnectionPool &operator=(const HttpConnectionPool &) = delete;

  /** @brief 获取一个独占连接租约；容量已满或连接失败时返回 nullptr。 */
  [[nodiscard]] HttpConnection::Ptr getConnection(u64 timeout_ms = UINT64_MAX);

  HttpResult::Ptr doGet(std::string_view target, u64 timeout_ms,
                        const HttpMap &headers = {},
                        const std::string &body = {});
  HttpResult::Ptr doGet(const Uri::Ptr &uri, u64 timeout_ms,
                        const HttpMap &headers = {},
                        const std::string &body = {});
  HttpResult::Ptr doPost(std::string_view target, u64 timeout_ms,
                         const HttpMap &headers = {},
                         const std::string &body = {});
  HttpResult::Ptr doPost(const Uri::Ptr &uri, u64 timeout_ms,
                         const HttpMap &headers = {},
                         const std::string &body = {});
  HttpResult::Ptr doRequest(HttpMethod method, std::string_view target,
                            u64 timeout_ms, const HttpMap &headers = {},
                            const std::string &body = {});
  HttpResult::Ptr doRequest(HttpMethod method, const Uri::Ptr &uri,
                            u64 timeout_ms, const HttpMap &headers = {},
                            const std::string &body = {});
  HttpResult::Ptr doRequest(const HttpRequest::Ptr &request, u64 timeout_ms);
  /** @brief 发送请求并立即返回流式响应句柄（支持分级超时与 SSE 透传）。 */
  [[nodiscard]] HttpStreamResponse::ptr sendStream(
      const HttpRequest::ptr &request,
      const HttpTimeouts &timeouts = {});

  [[nodiscard]] const std::string &getHost() const noexcept { return host_; }
  [[nodiscard]] u16 getPort() const noexcept { return port_; }
  [[nodiscard]] u32 getMaxSize() const noexcept { return max_size_; }
  [[nodiscard]] std::size_t getIdleConnectionCount() const;
  [[nodiscard]] u32 getTotalConnectionCount() const noexcept {
    return total_.load(std::memory_order_acquire);
  }

private:
  HttpConnectionPool(std::string host, std::string vhost, u16 port,
                     bool is_https, u32 max_size, u64 max_alive_time_ms,
                     u32 max_requests);

  void releaseConnection(HttpConnection *connection) noexcept;
  [[nodiscard]] bool isExpired(const HttpConnection &connection,
                               u64 now_ms) const noexcept;

  std::string host_;
  std::string vhost_;
  u16 port_{};
  bool is_https_{};
  u32 max_size_{};
  u64 max_alive_time_ms_{};
  u32 max_requests_{};

  mutable std::mutex mutex_;
  std::deque<HttpConnection *> idle_connections_;
  std::atomic<u32> total_{0};
};

} // namespace droplet::http
