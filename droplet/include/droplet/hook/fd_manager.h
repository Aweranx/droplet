#pragma once

#include <droplet/export.h>
#include <droplet/types.h>
#include <droplet/utils/singleton.h>

#include <atomic>
#include <memory>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

namespace droplet {

class DROPLET_API FdCtx final {
 public:
  using ptr = std::shared_ptr<FdCtx>;
  explicit FdCtx(int fd);
  FdCtx(const FdCtx&) = delete;
  FdCtx& operator=(const FdCtx&) = delete;

  [[nodiscard]] bool isInit() const noexcept { return initialized_; }

  [[nodiscard]] bool isSocket() const noexcept { return socket_; }

  [[nodiscard]] bool isClose() const noexcept {
    return closed_.load(std::memory_order_acquire);
  }

  void setUserNonBlock(bool value) noexcept {
    userNonBlock_.store(value, std::memory_order_release);
  }

  [[nodiscard]] bool getUserNonBlock() const noexcept {
    return userNonBlock_.load(std::memory_order_acquire);
  }

  [[nodiscard]] bool getSysNonBlock() const noexcept {
    return systemNonBlock_;
  }

  void setTimeout(int type, u64 milliseconds) noexcept;

  [[nodiscard]] u64 getTimeout(int type) const noexcept;

  void cancelWait(bool reading) noexcept {
    (reading ? readCancelEpoch_ : writeCancelEpoch_)
        .fetch_add(1, std::memory_order_acq_rel);
  }

  [[nodiscard]] u64 getCancelEpoch(bool reading) const noexcept {
    return (reading ? readCancelEpoch_ : writeCancelEpoch_)
        .load(std::memory_order_acquire);
  }

  [[nodiscard]] int getFd() const noexcept { return fd_; }

  void markClosed() noexcept {
    closed_.store(true, std::memory_order_release);
  }

 private:
  void initialize() noexcept;

 private:
  std::atomic<u64> recvTimeout_{INVALID64};
  std::atomic<u64> sendTimeout_{INVALID64};
  // 取消版本号，防止读到过期事件
  std::atomic<u64> readCancelEpoch_{0};
  std::atomic<u64> writeCancelEpoch_{0};
  int fd_{-1};
  bool initialized_{false};
  bool socket_{false};
  bool systemNonBlock_{false};
  std::atomic<bool> userNonBlock_{false};
  std::atomic<bool> closed_{false};
};

class DROPLET_API FdManager final : public Singleton<FdManager> {
  friend class Singleton<FdManager>;

 public:
  [[nodiscard]] FdCtx::ptr get(int fd, bool auto_create = false);

  void del(int fd);
  void close(int fd);

  [[nodiscard]] std::vector<FdCtx::ptr> getAll() const;

 private:
  FdManager() = default;
  ~FdManager() = default;

 private:
  mutable std::shared_mutex mutex_;
  std::unordered_map<int, FdCtx::ptr> contexts_;
};

}  // namespace droplet