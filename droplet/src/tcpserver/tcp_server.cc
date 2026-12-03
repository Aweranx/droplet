#include <droplet/config/config.h>
#include <droplet/logger/log.h>
#include <droplet/tcpserver/tcp_server.h>
#include <droplet/types.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <iterator>
#include <limits>
#include <sstream>
#include <utility>

namespace droplet {

namespace {

const LoggerPtr g_logger = DROPLET_LOG_NAME("system");

[[nodiscard]] std::error_code CaptureSocketError() noexcept {
  const int err = errno;
  return err != 0 ? std::error_code(err, std::system_category())
                  : std::make_error_code(std::errc::io_error);
}

ConfigVar<u64>::ptr TcpServerRecvTimeout() {
  static auto timeout = Config::Lookup<u64>(
      "tcp_server.read_timeout", TcpServer::kDefaultRecvTimeoutMs,
      "TCP server client receive timeout in milliseconds");
  return timeout;
}

}  // namespace

TcpServer::TcpServer(IOManager* worker, IOManager* io_worker,
                     IOManager* accept_worker)
    : worker_(worker), io_worker_(io_worker), accept_worker_(accept_worker) {
  if (const auto timeout = TcpServerRecvTimeout()) {
    recv_timeout_ms_.store(timeout->getValue(), std::memory_order_release);
  }
}

TcpServer::~TcpServer() {
  std::vector<Socket::ptr> listeners;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    listeners.swap(listeners_);
  }
  stopped_.store(true, std::memory_order_release);
  closeListeners(std::move(listeners));
}

TcpServer::Result TcpServer::bind(const Address::ptr& address) {
  std::vector<Address::ptr> addresses{address};
  std::vector<Address::ptr> failures;
  return bind(addresses, failures);
}

// FOCUSPOINT: 多地址绑定采用全有或全无（all-or-nothing）语义：
// 只要有任一地址 bind/listen 失败，立即回滚关闭本次已创建的全部监听 socket，
// 并以 std::error_code 返回首个/末个失败原因，不再写入全局 errno。
TcpServer::Result TcpServer::bind(const std::vector<Address::ptr>& addresses,
                                  std::vector<Address::ptr>& failures) {
  failures.clear();
  if (addresses.empty()) {
    return std::unexpected(std::make_error_code(std::errc::invalid_argument));
  }
  if (!isStop()) {
    return std::unexpected(
        std::make_error_code(std::errc::device_or_resource_busy));
  }

  std::vector<Socket::ptr> listeners;
  listeners.reserve(addresses.size());
  std::error_code last_error;

  for (const auto& address : addresses) {
    if (!address) {
      last_error = std::make_error_code(std::errc::invalid_argument);
      failures.push_back(address);
      continue;
    }

    auto sock = Socket::CreateTCP(address);
    if (!sock || !sock->bind(address) || !sock->listen()) {
      last_error = CaptureSocketError();
      LOG_ERROR << "TcpServer bind/listen failed: addr=" << *address
                << " error=" << last_error.value() << " ("
                << last_error.message() << ")";
      failures.push_back(address);
      if (sock) {
        (void)sock->close();
      }
      continue;
    }
    listeners.push_back(std::move(sock));
  }

  if (!failures.empty()) {
    closeListeners(std::move(listeners));
    return std::unexpected(
        last_error ? last_error : std::make_error_code(std::errc::io_error));
  }

  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!stopped_.load(std::memory_order_acquire)) {
      closeListeners(std::move(listeners));
      return std::unexpected(
          std::make_error_code(std::errc::device_or_resource_busy));
    }
    listeners_.insert(listeners_.end(),
                      std::make_move_iterator(listeners.begin()),
                      std::make_move_iterator(listeners.end()));
  }
  return {};
}

TcpServer::Result TcpServer::start() {
  if (worker_ == nullptr || io_worker_ == nullptr ||
      accept_worker_ == nullptr) {
    return std::unexpected(std::make_error_code(std::errc::invalid_argument));
  }

  auto self = weak_from_this().lock();
  if (!self) {
    return std::unexpected(std::make_error_code(std::errc::invalid_argument));
  }

  std::vector<Socket::ptr> listeners;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!stopped_.load(std::memory_order_acquire)) {
      return {};
    }
    if (listeners_.empty()) {
      return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    }
    stopped_.store(false, std::memory_order_release);
    listeners = listeners_;
  }

  // FOCUSPOINT: 为每个监听 socket 在 accept_worker_ 上投递独立 accept 协程，
  // 通过持有 self 保证 server 存活至所有 accept 循环退出。
  for (const auto& listener : listeners) {
    accept_worker_->addTask([self, listener] { self->startAccept(listener); });
  }
  return {};
}

// FOCUSPOINT: stop() 置位停止标志并取出所有监听 socket，主动 cancelAccept + close，
// 利用跨管理器取消机制立即唤醒阻塞在 accept() 上的协程，无需等待超时。
void TcpServer::stop() {
  stopped_.store(true, std::memory_order_release);

  std::vector<Socket::ptr> listeners;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    listeners.swap(listeners_);
  }
  if (listeners.empty()) {
    return;
  }
  closeListeners(std::move(listeners));
}

std::string TcpServer::getName() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return name_;
}

void TcpServer::setName(std::string name) {
  std::lock_guard<std::mutex> lock(mutex_);
  name_ = std::move(name);
}

std::string TcpServer::getType() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return type_;
}

void TcpServer::setType(std::string type) {
  std::lock_guard<std::mutex> lock(mutex_);
  type_ = std::move(type);
}

std::vector<Socket::ptr> TcpServer::getSockets() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return listeners_;
}

std::string TcpServer::toString(const std::string& prefix) const {
  std::vector<Socket::ptr> listeners;
  std::string name;
  std::string type;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    listeners = listeners_;
    name = name_;
    type = type_;
  }

  std::ostringstream output;
  output << prefix << "[type=" << type << " name=" << name
         << " worker=" << (worker_ != nullptr ? worker_->getName() : "")
         << " io_worker="
         << (io_worker_ != nullptr ? io_worker_->getName() : "")
         << " accept_worker="
         << (accept_worker_ != nullptr ? accept_worker_->getName() : "")
         << " recv_timeout=" << getRecvTimeout() << " stopped=" << isStop()
         << ']';
  const std::string child_prefix = prefix + "  ";
  for (const auto& listener : listeners) {
    output << '\n' << child_prefix;
    if (listener) {
      output << *listener;
    } else {
      output << "<null socket>";
    }
  }
  return output.str();
}

void TcpServer::handleClient(Socket::ptr client) {
  if (client) {
    LOG_INFO << "TcpServer handleClient: " << *client;
  }
}

void TcpServer::startAccept(Socket::ptr listener) {
  while (!isStop() && listener && listener->isValid()) {
    Socket::ptr client = listener->accept();
    if (client) {
      const u64 timeout = getRecvTimeout();
      const i64 socket_timeout =
          timeout == INVALID64
              ? -1
              : static_cast<i64>(std::min<u64>(
                    timeout,
                    static_cast<u64>(std::numeric_limits<i64>::max())));
      client->setRecvTimeout(socket_timeout);

      // FOCUSPOINT: 将新连接投递给 io_worker_ 处理，accept_worker_ 立即继续接收下一连接
      auto self = shared_from_this();
      io_worker_->addTask([self, client = std::move(client)]() mutable {
        self->handleClient(std::move(client));
      });
      continue;
    }

    const std::error_code ec = CaptureSocketError();
    if (isStop() || ec == std::errc::bad_file_descriptor ||
        ec == std::errc::invalid_argument ||
        ec == std::errc::operation_canceled) {
      break;
    }
    LOG_ERROR << "TcpServer accept failed: fd=" << listener->getSocket()
              << " error=" << ec.value() << " (" << ec.message() << ")";

    // 遇 EMFILE 等持续错误时短暂协程休眠退避，避免 CPU 100% 忙循环
    (void)::usleep(10 * 1000);
  }
}

void TcpServer::closeListeners(std::vector<Socket::ptr> listeners) {
  for (auto& listener : listeners) {
    if (!listener) {
      continue;
    }
    (void)listener->cancelAccept();
    (void)listener->close();
  }
}

}  // namespace droplet
