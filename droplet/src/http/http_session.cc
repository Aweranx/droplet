#include "http/http_session.h"

#include <droplet/logger/log.h>

#include <array>
#include <charconv>
#include <utility>

namespace droplet::http {
namespace {

LoggerPtr HttpSessionLogger() {
  static auto logger = GetLogger("system");
  return logger;
}

} // namespace

HttpSession::HttpSession(Socket::ptr socket, bool owner)
    : SocketStream(std::move(socket), owner) {
  input_buffer_.reserve(HttpRequestParser::GetHttpRequestBufferSize());
}

HttpRequest::ptr HttpSession::recvRequest() {
  last_error_.clear();
  last_parse_error_ = HttpParseError::NONE;
  last_parse_error_message_.clear();
  HttpRequestParser parser;
  std::array<char, HttpRequestParser::kDefaultBufferSize> read_buffer{};

  while (true) {
    if (!input_buffer_.empty()) {
      const std::size_t buffered = input_buffer_.size();
      const std::size_t consumed =
          parser.execute(input_buffer_.data(), buffered);
      if (parser.hasError()) {
        last_error_ = std::make_error_code(std::errc::protocol_error);
        last_parse_error_ = parser.getError();
        last_parse_error_message_ = parser.getErrorMessage();
        DROPLET_LOG_DEBUG(HttpSessionLogger())
            << "HttpSession parse request failed: "
            << last_parse_error_message_;
        close();
        return nullptr;
      }
      if (parser.isFinished()) {
        input_buffer_.resize(buffered - consumed);
        return parser.getData();
      }
    }

    const IoResult count = read(read_buffer.data(), read_buffer.size());
    if (!count) {
      last_error_ = count.error();
      close();
      return nullptr;
    }
    if (*count == 0) {
      close();
      return nullptr;
    }
    input_buffer_.append(read_buffer.data(), *count);
  }
}

IoResult HttpSession::sendResponse(const HttpResponse::ptr &response) {
  if (!response) {
    return std::unexpected(std::make_error_code(std::errc::invalid_argument));
  }
  return sendResponse(*response);
}

IoResult HttpSession::sendResponse(const HttpResponse &response) {
  const std::string data = response.toString();
  return writeFixSize(data.data(), data.size());
}

bool HttpSession::sendResponseHeader(const HttpResponse::ptr &response) {
  return response && sendResponseHeader(*response);
}

bool HttpSession::sendResponseHeader(const HttpResponse &response) {
  const std::string header = response.toHeaderString(false);
  const IoResult res = writeFixSize(header.data(), header.size());
  return res && *res == header.size();
}

bool HttpSession::writeChunk(std::string_view data) {
  if (data.empty()) {
    return true;
  }
  std::array<char, 24> size_buf{};
  const auto [ptr, ec] =
      std::to_chars(size_buf.data(), size_buf.data() + size_buf.size(),
                    data.size(), 16);
  if (ec != std::errc{}) {
    return false;
  }
  std::string frame;
  frame.reserve(static_cast<std::size_t>(ptr - size_buf.data()) + data.size() +
                4);
  frame.append(size_buf.data(), static_cast<std::size_t>(ptr - size_buf.data()));
  frame.append("\r\n");
  frame.append(data);
  frame.append("\r\n");
  const IoResult res = writeFixSize(frame.data(), frame.size());
  return res && *res == frame.size();
}

bool HttpSession::finishChunked() {
  constexpr std::string_view kEnd = "0\r\n\r\n";
  const IoResult res = writeFixSize(kEnd.data(), kEnd.size());
  return res && *res == kEnd.size();
}

} // namespace droplet::http
