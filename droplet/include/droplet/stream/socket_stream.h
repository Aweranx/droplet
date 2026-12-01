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
 * 并按 owner_ 决定析构时是否关闭底层 Socket。
 */
class DROPLET_API SocketStream : public Stream, public Noncopyable {
 public:
  using ptr = std::shared_ptr<SocketStream>;

  explicit SocketStream(Socket::ptr socket, bool owner = true);
  ~SocketStream() override;

  int read(void* buffer, std::size_t length) override;
  int read(ByteArray::ptr buffer, std::size_t length) override;
  int write(const void* buffer, std::size_t length) override;
  int write(ByteArray::ptr buffer, std::size_t length) override;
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
