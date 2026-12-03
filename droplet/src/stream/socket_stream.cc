#include <droplet/stream/socket_stream.h>

#include <cerrno>
#include <limits>
#include <vector>

namespace droplet {

namespace {

// FOCUSPOINT: 仅在 POSIX Socket 边界捕获一次 errno 并转为 std::error_code，
// 上层 Stream / HTTP 模块全程使用值返回错误，彻底摆脱全局 errno 污染风险。
[[nodiscard]] std::error_code CaptureSocketError() noexcept {
  const int err = errno;
  return err != 0 ? std::error_code(err, std::system_category())
                  : std::make_error_code(std::errc::io_error);
}

}  // namespace

SocketStream::SocketStream(Socket::ptr socket, bool owner)
    : socket_(std::move(socket)), owner_(owner) {}

SocketStream::~SocketStream() {
  if (owner_) {
    close();
  }
}

bool SocketStream::isConnected() const noexcept {
  return socket_ && socket_->isConnected();
}

IoResult SocketStream::read(void* buffer, std::size_t length) {
  if (!isConnected()) {
    return std::unexpected(std::make_error_code(std::errc::not_connected));
  }
  if (buffer == nullptr && length != 0) {
    return std::unexpected(std::make_error_code(std::errc::invalid_argument));
  }
  if (length == 0) {
    return std::size_t{0};
  }
  if (length > static_cast<std::size_t>(std::numeric_limits<ssize_t>::max())) {
    return std::unexpected(std::make_error_code(std::errc::message_size));
  }
  const ssize_t result = socket_->recv(buffer, length);
  if (result < 0) {
    return std::unexpected(CaptureSocketError());
  }
  return static_cast<std::size_t>(result);
}

// FOCUSPOINT: 通过 ByteArray::getWriteBuffers 导出链式内存块的 iovec 数组，
// 直接由 recvmsg 零拷贝写入各分段节点，成功后再统一推进 ByteArray 游标。
IoResult SocketStream::read(ByteArray::ptr buffer, std::size_t length) {
  if (!isConnected()) {
    return std::unexpected(std::make_error_code(std::errc::not_connected));
  }
  if (!buffer && length != 0) {
    return std::unexpected(std::make_error_code(std::errc::invalid_argument));
  }
  if (length == 0) {
    return std::size_t{0};
  }
  std::vector<iovec> buffers;
  const u64 available = buffer->getWriteBuffers(buffers, length);
  if (available == 0 || buffers.empty()) {
    return std::size_t{0};
  }
  const ssize_t result = socket_->recv(buffers.data(), buffers.size());
  if (result < 0) {
    return std::unexpected(CaptureSocketError());
  }
  if (result > 0) {
    buffer->setPosition(buffer->getPosition() +
                        static_cast<std::size_t>(result));
  }
  return static_cast<std::size_t>(result);
}

IoResult SocketStream::write(const void* buffer, std::size_t length) {
  if (!isConnected()) {
    return std::unexpected(std::make_error_code(std::errc::not_connected));
  }
  if (buffer == nullptr && length != 0) {
    return std::unexpected(std::make_error_code(std::errc::invalid_argument));
  }
  if (length == 0) {
    return std::size_t{0};
  }
  if (length > static_cast<std::size_t>(std::numeric_limits<ssize_t>::max())) {
    return std::unexpected(std::make_error_code(std::errc::message_size));
  }
  const ssize_t result = socket_->send(buffer, length);
  if (result < 0) {
    return std::unexpected(CaptureSocketError());
  }
  return static_cast<std::size_t>(result);
}

// FOCUSPOINT: 通过 ByteArray::getReadBuffers 导出可读区间的 iovec 数组，
// 直接由 sendmsg 零拷贝发出，成功后再统一推进 ByteArray 游标。
IoResult SocketStream::write(ByteArray::ptr buffer, std::size_t length) {
  if (!isConnected()) {
    return std::unexpected(std::make_error_code(std::errc::not_connected));
  }
  if (!buffer && length != 0) {
    return std::unexpected(std::make_error_code(std::errc::invalid_argument));
  }
  if (length == 0) {
    return std::size_t{0};
  }
  std::vector<iovec> buffers;
  const u64 available = buffer->getReadBuffers(buffers, length);
  if (available == 0 || buffers.empty()) {
    return std::size_t{0};
  }
  const ssize_t result = socket_->send(buffers.data(), buffers.size());
  if (result < 0) {
    return std::unexpected(CaptureSocketError());
  }
  if (result > 0) {
    buffer->setPosition(buffer->getPosition() +
                        static_cast<std::size_t>(result));
  }
  return static_cast<std::size_t>(result);
}

void SocketStream::close() {
  if (socket_) {
    (void)socket_->close();
  }
}

Address::ptr SocketStream::getRemoteAddress() const {
  return socket_ ? socket_->getRemoteAddress() : nullptr;
}

Address::ptr SocketStream::getLocalAddress() const {
  return socket_ ? socket_->getLocalAddress() : nullptr;
}

std::string SocketStream::getRemoteAddressString() const {
  const auto address = getRemoteAddress();
  return address ? address->toString() : std::string{};
}

std::string SocketStream::getLocalAddressString() const {
  const auto address = getLocalAddress();
  return address ? address->toString() : std::string{};
}

}  // namespace droplet
