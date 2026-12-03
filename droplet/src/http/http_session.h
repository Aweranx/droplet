#pragma once

#include <droplet/export.h>
#include "http/http_parser.h"
#include <droplet/http/http_request.h>
#include <droplet/http/http_response.h>
#include <droplet/stream/socket_stream.h>

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>

namespace droplet::http {

/**
 * @brief 服务端视角的一条 HTTP 连接。
 *
 * HttpSession 把 SocketStream 中的字节解析成 HttpRequest，并保留一次读取中
 * 属于后续流水线请求的数据；每个 Session 应只由一个执行流调用。
 */
class DROPLET_API HttpSession : public SocketStream {
public:
  using ptr = std::shared_ptr<HttpSession>;

  explicit HttpSession(Socket::ptr socket, bool owner = true);

  /** @return 成功时返回请求；对端关闭、读取失败或协议错误时返回 nullptr。 */
  [[nodiscard]] HttpRequest::ptr recvRequest();

  /** @return 成功时返回发送字节数；失败时返回 unexpected(std::error_code)。 */
  IoResult sendResponse(const HttpResponse::ptr &response);
  IoResult sendResponse(const HttpResponse &response);

  /** @brief 流式发送 HTTP 响应头（不自动追加 Content-Length）。 */
  bool sendResponseHeader(const HttpResponse &response);
  bool sendResponseHeader(const HttpResponse::ptr &response);
  /** @brief 按 HTTP/1.1 chunked 格式发送一个数据块；空数据直接返回 true。 */
  bool writeChunk(std::string_view data);
  /** @brief 发送 chunked 结束标记 0\r\n\r\n。 */
  bool finishChunked();

  [[nodiscard]] std::error_code getLastError() const noexcept {
    return last_error_;
  }
  [[nodiscard]] HttpParseError getLastParseError() const noexcept {
    return last_parse_error_;
  }
  [[nodiscard]] const std::string &getLastParseErrorMessage() const noexcept {
    return last_parse_error_message_;
  }
  [[nodiscard]] std::size_t getPendingInputSize() const noexcept {
    return input_buffer_.size();
  }

private:
  std::string input_buffer_;
  std::error_code last_error_{};
  HttpParseError last_parse_error_{HttpParseError::NONE};
  std::string last_parse_error_message_;
};

} // namespace droplet::http
