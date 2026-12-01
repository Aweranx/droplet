#include <droplet/hook/fd_manager.h>
#include <droplet/hook/hook.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>

#include <bit>
#include <mutex>

namespace droplet {

namespace {

// FOCUSPOINT: 直接获取原生 fcntl_f（若尚未初始化则回退 dlsym），
// 避免 FdManager::get(fd, true) 持写锁构造 FdCtx 时重入被 Hook 的 fcntl() 导致自死锁。
[[nodiscard]] fcntl_fun RawFcntl() noexcept {
  if (fcntl_f != nullptr) {
    return fcntl_f;
  }
  return std::bit_cast<fcntl_fun>(::dlsym(RTLD_NEXT, "fcntl"));
}

}  // namespace

FdCtx::FdCtx(int fd) : fd_(fd) { initialize(); }

void FdCtx::initialize() noexcept {
  struct stat status{};
  if (initialized_ || fd_ < 0 || ::fstat(fd_, &status) != 0) {
    initialized_ = false;
    return;
  }
  initialized_ = true;
  socket_ = S_ISSOCK(status.st_mode);
  if (!socket_) {
    return;
  }
  const fcntl_fun raw_fcntl = RawFcntl();
  if (raw_fcntl == nullptr) {
    initialized_ = false;
    socket_ = false;
    return;
  }
  const int flags = raw_fcntl(fd_, F_GETFL, 0);
  if (flags < 0) {
    initialized_ = false;
    socket_ = false;
    return;
  }
  const bool nonblocking = (flags & O_NONBLOCK) != 0;
  userNonBlock_.store(nonblocking, std::memory_order_relaxed);
  if (!nonblocking && raw_fcntl(fd_, F_SETFL, flags | O_NONBLOCK) != 0) {
    initialized_ = false;
    socket_ = false;
    return;
  }
  systemNonBlock_ = true;
}

void FdCtx::setTimeout(int type, u64 milliseconds) noexcept {
  if (type == SO_RCVTIMEO) {
    recvTimeout_.store(milliseconds, std::memory_order_release);
  } else if (type == SO_SNDTIMEO) {
    sendTimeout_.store(milliseconds, std::memory_order_release);
  }
}

u64 FdCtx::getTimeout(int type) const noexcept {
  if (type == SO_RCVTIMEO) {
    return recvTimeout_.load(std::memory_order_acquire);
  } else if (type == SO_SNDTIMEO) {
    return sendTimeout_.load(std::memory_order_acquire);
  }
  return INVALID64;
}

FdCtx::ptr FdManager::get(int fd, bool auto_create) {
  if (fd < 0) {
    return nullptr;
  }
  {
    std::shared_lock lock(mutex_);
    const auto it = contexts_.find(fd);
    if (it != contexts_.end()) {
      return it->second;
    }
    if (!auto_create) {
      return nullptr;
    }
  }
  std::unique_lock lock(mutex_);
  if (const auto it = contexts_.find(fd); it != contexts_.end()) {
    return it->second;
  }
  auto created = std::make_shared<FdCtx>(fd);
  contexts_.emplace(fd, created);
  return created;
}

void FdManager::del(int fd) {
  std::unique_lock lock(mutex_);
  contexts_.erase(fd);
}

void FdManager::close(int fd) {
  FdCtx::ptr context;
  {
    std::unique_lock lock(mutex_);
    const auto it = contexts_.find(fd);
    if (it == contexts_.end()) {
      return;
    }
    context = it->second;
    context->markClosed();
    contexts_.erase(it);
  }
}

std::vector<FdCtx::ptr> FdManager::getAll() const {
  std::shared_lock lock(mutex_);
  std::vector<FdCtx::ptr> result;
  result.reserve(contexts_.size());
  for (const auto& [_, context] : contexts_) {
    result.push_back(context);
  }
  return result;
}

}  // namespace droplet
