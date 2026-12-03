#pragma once

#include <droplet/export.h>
#include <droplet/scheduler/iomanager.h>
#include <droplet/socket/address.h>
#include <droplet/socket/socket.h>
#include <droplet/types.h>
#include <droplet/utils/noncopyable.h>

#include <atomic>
#include <cstdint>
#include <expected>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <vector>

namespace droplet {

/**
 * @brief 基于 Socket 和 IOManager 的通用 TCP 服务器基类。
 *
 * accept_worker 负责监听与 accept 新连接，io_worker 负责执行 handleClient，
 * worker 预留给派生服务器调度独立业务。三个 IOManager 均由调用方管理生命周期，
 * 必须比 TcpServer 上的全部在途任务存活更久。
 */
class DROPLET_API TcpServer : public std::enable_shared_from_this<TcpServer>,
                              public Noncopyable {
 public:
  using ptr = std::shared_ptr<TcpServer>;
  using Result = std::expected<void, std::error_code>;

  static constexpr u64 kDefaultRecvTimeoutMs = 120'000;

  explicit TcpServer(IOManager* worker = IOManager::GetThis(),
                     IOManager* io_worker = IOManager::GetThis(),
                     IOManager* accept_worker = IOManager::GetThis());
  virtual ~TcpServer();

  /** @brief 绑定并监听单个地址；失败时通过 std::error_code 返回原因。 */
  virtual Result bind(const Address::ptr& address);

  /**
   * @brief 以全有或全无（all-or-nothing）方式绑定并监听多个地址。
   * @param[in] addresses 待监听地址列表。
   * @param[out] failures 绑定或监听失败的地址列表。
   */
  virtual Result bind(const std::vector<Address::ptr>& addresses,
                      std::vector<Address::ptr>& failures);

  /** @brief 为每个监听 socket 启动 accept 协程；重复调用幂等。 */
  virtual Result start();

  /**
   * @brief 停止接收新连接并关闭所有监听 socket；重复调用幂等。
   *
   * 已分发至 handleClient 的存量连接由派生类决定生命周期。
   */
  virtual void stop();

  [[nodiscard]] u64 getRecvTimeout() const noexcept {
    return recv_timeout_ms_.load(std::memory_order_acquire);
  }
  void setRecvTimeout(u64 milliseconds) noexcept {
    recv_timeout_ms_.store(milliseconds, std::memory_order_release);
  }

  [[nodiscard]] std::string getName() const;
  virtual void setName(std::string name);
  [[nodiscard]] std::string getType() const;

  [[nodiscard]] bool isStop() const noexcept {
    return stopped_.load(std::memory_order_acquire);
  }
  [[nodiscard]] bool isStopped() const noexcept { return isStop(); }

  [[nodiscard]] std::vector<Socket::ptr> getSockets() const;
  [[nodiscard]] std::vector<Socket::ptr> getSocks() const {
    return getSockets();
  }
  [[nodiscard]] virtual std::string toString(
      const std::string& prefix = "") const;

 protected:
  /** @brief 处理已建立的客户端连接，派生类在此实现应用层协议（如 HTTP）。 */
  virtual void handleClient(Socket::ptr client);

  /** @brief 在 accept_worker 中循环 accept 指定监听 socket 的连接。 */
  virtual void startAccept(Socket::ptr listener);

  /** @brief 供派生服务器设置服务类型标识（如 "http"）。 */
  void setType(std::string type);

  [[nodiscard]] IOManager* getWorker() const noexcept { return worker_; }
  [[nodiscard]] IOManager* getIoWorker() const noexcept { return io_worker_; }
  [[nodiscard]] IOManager* getAcceptWorker() const noexcept {
    return accept_worker_;
  }

 private:
  void closeListeners(std::vector<Socket::ptr> listeners);

 private:
  IOManager* worker_;
  IOManager* io_worker_;
  IOManager* accept_worker_;

  mutable std::mutex mutex_;
  std::vector<Socket::ptr> listeners_;
  std::string name_{"droplet/0.1.0"};
  std::string type_{"tcp"};
  std::atomic<u64> recv_timeout_ms_{kDefaultRecvTimeoutMs};
  std::atomic<bool> stopped_{true};
};

}  // namespace droplet
