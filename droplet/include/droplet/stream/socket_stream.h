#pragma once

#include <droplet/socket/socket.h>
#include <droplet/stream/stream.h>
#include <droplet/utils/noncopyable.h>

#include <cstddef>
#include <memory>
#include <string>

namespace droplet {

/**
 * @brief 将 Socket 适配为无缓冲 Stream 接口。
 *
 * SocketStream 不解析上层协议，也不维护内部粘包缓冲区；仅负责将 Socket 的
 * 字节收发映射为 Stream::read/write（支持 ByteArray 的 iovec 零拷贝收发），
 * 并在 Socket 边界将 POSIX 错误统一转换为 std::error_code。
 */
class DROPLET_API SocketStream : public Stream, public Noncopyable {
 public:
  using ptr = std::shared_ptr<SocketStream>;

  explicit SocketStream(Socket::ptr socket, bool owner = true);
  ~SocketStream() override;

  IoResult read(void* buffer, std::size_t length) override;
  IoResult read(ByteArray::ptr buffer, std::size_t length) override;
  IoResult write(const void* buffer, std::size_t length) override;
  IoResult write(ByteArray::ptr buffer, std::size_t length) override;
  void close() override;

  [[nodiscard]] bool isConnected() const noexcept;
  [[nodiscard]] Socket::ptr getSocket() const noexcept { return socket_; }
  [[nodiscard]] Address::ptr getRemoteAddress() const;
  [[nodiscard]] Address::ptr getLocalAddress() const;
  [[nodiscard]] std::string getRemoteAddressString() const;
  [[nodiscard]] std::string getLocalAddressString() const;

 private:
  Socket::ptr socket_;
  bool owner_{true};
};

}  // namespace droplet
