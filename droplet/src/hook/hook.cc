#include <droplet/config/config.h>
#include <droplet/fiber/fiber.h>
#include <droplet/hook/fd_manager.h>
#include <droplet/hook/hook.h>
#include <droplet/logger/log.h>
#include <droplet/macros.h>
#include <droplet/scheduler/iomanager.h>
#include <droplet/types.h>

#include <dlfcn.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cerrno>
#include <chrono>
#include <cstdarg>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <utility>

namespace droplet {

namespace {

const LoggerPtr g_logger = DROPLET_LOG_NAME("system");

// 每个线程独立控制是否启用 Hook，避免干扰非协程调度线程的原生阻塞调用
thread_local bool t_hookEnable = false;

std::once_flag g_hookInitOnce;

// 默认 TCP connect 超时时间（毫秒），可通过配置项 tcp.connect.timeout 热更新
std::atomic<u64> g_connectTimeout{5000};

// 统一维护全部需要 dlsym(RTLD_NEXT) 解析的系统调用列表，与 hook.h 严格一致
#define DROPLET_HOOK_FUN(XX) \
  XX(sleep)                  \
  XX(usleep)                 \
  XX(nanosleep)              \
  XX(socket)                 \
  XX(socketpair)             \
  XX(connect)                \
  XX(accept)                 \
  XX(read)                   \
  XX(readv)                  \
  XX(recv)                   \
  XX(recvfrom)               \
  XX(recvmsg)                \
  XX(recvmmsg)               \
  XX(write)                  \
  XX(writev)                 \
  XX(send)                   \
  XX(sendto)                 \
  XX(sendmsg)                \
  XX(close)                  \
  XX(fcntl)                  \
  XX(ioctl)                  \
  XX(getsockopt)             \
  XX(setsockopt)

template <typename Function>
[[nodiscard]] Function ResolveSymbol(const char* name) noexcept {
  // RTLD_NEXT表示当前ELF模块的下一个ELF模块，也就是libc.so
  void* const symbol = ::dlsym(RTLD_NEXT, name);
  return std::bit_cast<Function>(symbol);
}

// FOCUSPOINT: 使用 __attribute__((constructor(101))) 以最高用户优先级在全局构造前解析原始符号，
// 同时内部配合 std::call_once 保证即便更早被调用也不会重复解析或空指针解引用。
__attribute__((constructor(101))) void hook_init() noexcept {
  std::call_once(g_hookInitOnce, []() noexcept {
#define XX(name) name##_f = ResolveSymbol<name##_fun>(#name);
    DROPLET_HOOK_FUN(XX)
#undef XX
  });
}

void EnsureHookInitialized() noexcept { hook_init(); }

struct HookIniter final {
  HookIniter() {
    EnsureHookInitialized();
    auto connect_timeout = Config::Lookup<u64>(
        "tcp.connect.timeout", 5000, "default tcp connect timeout in ms");
    if (connect_timeout) {
      g_connectTimeout.store(connect_timeout->getValue(),
                             std::memory_order_release);
      connect_timeout->addListener([](const u64&, const u64& new_value) {
        g_connectTimeout.store(new_value, std::memory_order_release);
      });
    }
  }
};

// 程序启动时提前解析原系统调用并订阅超时配置
const HookIniter g_hookIniter;

[[nodiscard]] FdCtx::ptr GetOrCreateFdCtx(int fd) {
  return FdManager::GetInstance().get(fd, true);
}

// FOCUSPOINT: 统一协调“epoll 就绪 / 超时定时器 / IOManager 关闭 / 外部取消”多源竞争唤醒：
// - outcome：PENDING(0) / READY(1) / 负 errno，通过 claim() CAS 选出唯一胜出结果；
// - armed + scheduled：通过 seq_cst 序与 exchange(true) 保证不丢唤醒且严格只投递 fiber 一次。
struct WaitState {
  static constexpr int PENDING = 0;
  static constexpr int READY = 1;

  IOManager* iom{nullptr};
  Fiber::ptr fiber;
  std::atomic<int> outcome{PENDING};
  std::atomic<bool> armed{false};
  std::atomic<bool> scheduled{false};

  bool claim(int value) noexcept {
    int expected = PENDING;
    return outcome.compare_exchange_strong(expected, value,
                                           std::memory_order_seq_cst,
                                           std::memory_order_acquire);
  }

  void schedule() noexcept {
    if (!armed.load(std::memory_order_seq_cst) ||
        scheduled.exchange(true, std::memory_order_acq_rel)) {
      return;
    }
    try {
      if (fiber->getState() == Fiber::State::WAITING) {
        (void)fiber->wake();
      }
      iom->addTask(fiber);
    } catch (const std::exception& e) {
      LOG_ERROR << "WaitState::schedule failed: " << e.what();
    } catch (...) {
      LOG_ERROR << "WaitState::schedule failed: unknown error";
    }
  }

  // 完成武装后判断是否需要挂起；若回调已提前完成且尚未投递则直接跳过挂起。
  void armAndYield(Fiber::WaitReason reason) {
    armed.store(true, std::memory_order_seq_cst);
    if (outcome.load(std::memory_order_seq_cst) == PENDING ||
        scheduled.exchange(true, std::memory_order_acq_rel)) {
      Fiber::YieldToHold(reason);
    }
  }
};

// RAII 管理 IOManager::registerCancellationAction，确保正常返回或异常展开都能注销。
class WaitRegistration final {
 public:
  WaitRegistration(IOManager* iom, std::function<void()> action) : iom_(iom) {
    if (iom_ != nullptr && action) {
      key_ = iom_->registerCancellationAction(std::move(action));
    }
  }

  ~WaitRegistration() noexcept { reset(); }

  WaitRegistration(const WaitRegistration&) = delete;
  WaitRegistration& operator=(const WaitRegistration&) = delete;

  [[nodiscard]] bool valid() const noexcept {
    return key_ != 0 && key_ != INVALID64;
  }

  void reset() noexcept {
    if (iom_ != nullptr && valid()) {
      iom_->unregisterCancellationAction(key_);
      key_ = 0;
    }
  }

 private:
  IOManager* iom_{nullptr};
  u64 key_{0};
};

// 在 IOManager 协程中将阻塞睡眠转换为定时器 + 协程挂起。
// 返回 0 表示睡满，返回 -1 表示因 IOManager 关闭被提前取消（errno = EINTR），
// 返回 1 表示当前不在 IOManager 协程中，调用方需回退到原生系统调用。
int FiberSleepMs(u64 milliseconds, u64* remaining_ms = nullptr) {
  if (milliseconds == 0) {
    return 0;
  }
  IOManager* const iom = IOManager::GetThis();
  Fiber::ptr current = Fiber::GetThis();
  if (iom == nullptr || !current ||
      current->getState() != Fiber::State::EXEC) {
    return 1;
  }

  auto state = std::make_shared<WaitState>();
  state->iom = iom;
  state->fiber = std::move(current);
  const auto deadline =
      Timer::Clock::now() + std::chrono::milliseconds(milliseconds);
  std::weak_ptr<WaitState> weak_state = state;

  // FOCUSPOINT: 注册关闭取消钩子；若 IOManager 正在析构，直接抢占 -EINTR 并唤醒协程，
  // 避免析构排空被长睡眠协程卡住。
  WaitRegistration registration(iom, [weak_state]() {
    if (auto s = weak_state.lock()) {
      if (s->claim(-EINTR)) {
        s->schedule();
      }
    }
  });

  if (!registration.valid()) {
    if (remaining_ms != nullptr) {
      *remaining_ms = milliseconds;
    }
    errno = EINTR;
    return -1;
  }

  Timer::ptr timer = iom->addConditionTimer(
      milliseconds,
      [weak_state]() {
        if (auto s = weak_state.lock()) {
          if (s->claim(WaitState::READY)) {
            s->schedule();
          }
        }
      },
      std::weak_ptr<void>(state));

  if (!timer) {
    registration.reset();
    return 1;
  }

  state->armAndYield(Fiber::WaitReason::Timer);
  registration.reset();
  (void)timer->cancel();

  const int outcome = state->outcome.load(std::memory_order_acquire);
  if (outcome != WaitState::READY) {
    if (remaining_ms != nullptr) {
      const auto now = Timer::Clock::now();
      *remaining_ms =
          now < deadline
              ? static_cast<u64>(
                    std::chrono::ceil<std::chrono::milliseconds>(deadline - now)
                        .count())
              : 0;
    }
    errno = outcome < 0 ? -outcome : EINTR;
    return -1;
  }
  return 0;
}

// FOCUSPOINT: 将“注册 epoll 事件 + 可选超时定时器 + IOManager 关闭钩子 + 协程挂起 + 唤醒校验”
// 抽离为独立的 WaitForEvent，供 DoIo 与 connect_with_timeout 共同复用。
// 返回 0 表示 fd 事件正常就绪；返回 -1 并设置 errno（ENOTSUP / ETIMEDOUT / ECANCELED / EBADF 等）。
int WaitForEvent(int fd, IOManager::Event event, u64 timeout_ms,
                 const FdCtx::ptr& ctx = {}, u64 epoch = 0,
                 const std::atomic<bool>* stop_flag = nullptr) noexcept {
  try {
    IOManager* const iom = IOManager::GetThis();
    Fiber::ptr fiber = Fiber::GetThis();
    if (iom == nullptr || !fiber || fiber->getState() != Fiber::State::EXEC) {
      errno = ENOTSUP;
      return -1;
    }

    if (stop_flag != nullptr && stop_flag->load(std::memory_order_acquire)) {
      errno = ECANCELED;
      return -1;
    }

    const bool is_read = (event == IOManager::Event::READ);
    auto state = std::make_shared<WaitState>();
    state->iom = iom;
    state->fiber = std::move(fiber);
    std::weak_ptr<WaitState> weak_state = state;
    Timer::ptr timer;

    // 注册关闭取消动作：IOManager 析构时抢占 -ECANCELED 并唤醒等待协程
    WaitRegistration registration(
        iom, [weak_state, ctx, fd, event, is_read, iom]() {
          if (auto s = weak_state.lock()) {
            if (s->claim(-ECANCELED)) {
              if (ctx) {
                ctx->cancelWait(is_read);
              }
              (void)iom->delEvent(fd, event);
              s->schedule();
            }
          }
        });

    if (!registration.valid()) {
      errno = ECANCELED;
      return -1;
    }

    // 配置了超时时间时挂载条件定时器，到期后抢占 -ETIMEDOUT 并移除 epoll 监听
    if (timeout_ms != INVALID64) {
      timer = iom->addConditionTimer(
          timeout_ms,
          [weak_state, ctx, fd, event, is_read, iom]() {
            if (auto s = weak_state.lock()) {
              if (s->claim(-ETIMEDOUT)) {
                if (ctx) {
                  ctx->cancelWait(is_read);
                }
                (void)iom->delEvent(fd, event);
                s->schedule();
              }
            }
          },
          std::weak_ptr<void>(state));
    }

    // 使用回调模式注册 epoll 事件，与定时器、关闭钩子统一通过 WaitState 竞争结果
    const int rt = iom->addEvent(fd, event, [weak_state]() {
      if (auto s = weak_state.lock()) {
        if (s->claim(WaitState::READY)) {
          s->schedule();
        }
      }
    });
    if (rt != 0) {
      const int saved_errno = errno;
      LOG_ERROR << "WaitForEvent addEvent(" << fd << ", "
                << static_cast<u32>(event) << ") failed, rt=" << rt;
      if (timer) {
        (void)timer->cancel();
      }
      registration.reset();
      errno = saved_errno != 0 ? saved_errno : EIO;
      return -1;
    }

    state->armAndYield(Fiber::WaitReason::IO);

    if (timer) {
      (void)timer->cancel();
    }
    registration.reset();

    // FOCUSPOINT: 唤醒后按优先级区分“超时/关闭结果 -> 外部停止 -> fd 已关闭 -> 外部取消 -> 正常就绪”
    const int outcome = state->outcome.load(std::memory_order_acquire);
    if (outcome != WaitState::READY) {
      errno = outcome < 0 ? -outcome : ECANCELED;
      return -1;
    }
    if (stop_flag != nullptr && stop_flag->load(std::memory_order_acquire)) {
      errno = ECANCELED;
      return -1;
    }
    if (ctx) {
      if (ctx->isClose()) {
        errno = EBADF;
        return -1;
      }
      if (ctx->getCancelEpoch(is_read) != epoch) {
        errno = ECANCELED;
        return -1;
      }
    }
    return 0;
  } catch (const std::exception& e) {
    LOG_ERROR << "WaitForEvent(" << fd << ") failed: " << e.what();
    errno = EIO;
    return -1;
  } catch (...) {
    LOG_ERROR << "WaitForEvent(" << fd << ") failed: unknown exception";
    errno = EIO;
    return -1;
  }
}

// FOCUSPOINT: 核心 I/O Hook 模板——“同步代码写法，异步协程调度”。
// 1. 先直接尝试非阻塞系统调用；立即成功或返回非 EAGAIN 错误则直接返回。
// 2. 遇到 EAGAIN 时交由 WaitForEvent 挂起到 IOManager，就绪后再循环重试系统调用。
template <typename OriginFunction, typename... Args>
ssize_t DoIo(int fd, OriginFunction fun, const char* /*hook_fun_name*/,
             IOManager::Event event, int timeout_so, Args&&... args) {
  EnsureHookInitialized();
  if (fun == nullptr) {
    errno = ENOSYS;
    return -1;
  }
  if (!t_hookEnable) {
    return fun(fd, std::forward<Args>(args)...);
  }

  // socket 可能在开启 hook 之前就已创建，首次 I/O 时懒创建 FdCtx 并设为非阻塞
  FdCtx::ptr ctx = GetOrCreateFdCtx(fd);
  if (!ctx) {
    return fun(fd, std::forward<Args>(args)...);
  }
  if (ctx->isClose()) {
    errno = EBADF;
    return -1;
  }
  // 非 socket 或用户显式设置了 O_NONBLOCK，尊重用户意愿直接透传
  if (!ctx->isSocket() || ctx->getUserNonBlock()) {
    return fun(fd, std::forward<Args>(args)...);
  }

  const bool is_read = (event == IOManager::Event::READ);
  const u64 timeout_ms = ctx->getTimeout(timeout_so);

  while (true) {
    if (ctx->isClose()) {
      errno = EBADF;
      return -1;
    }

    ssize_t n = fun(fd, std::forward<Args>(args)...);
    while (n == -1 && errno == EINTR) {
      n = fun(fd, std::forward<Args>(args)...);
    }

    // 读写成功，或遇到真实错误（非 EAGAIN/EWOULDBLOCK），直接返回
    if (n != -1 || (errno != EAGAIN && errno != EWOULDBLOCK)) {
      return n;
    }

    const u64 start_epoch = ctx->getCancelEpoch(is_read);
    if (WaitForEvent(fd, event, timeout_ms, ctx, start_epoch) != 0) {
      // 不在 IOManager 协程中无法挂起时，恢复原始 EAGAIN 语义返回
      if (errno == ENOTSUP) {
        errno = EAGAIN;
      }
      return -1;
    }
  }
}

}  // namespace

bool IsHookEnable() noexcept { return t_hookEnable; }

void SetHookEnable(bool enabled) noexcept { t_hookEnable = enabled; }

}  // namespace droplet

extern "C" {

#define XX(name) name##_fun name##_f = nullptr;
DROPLET_HOOK_FUN(XX)
#undef XX

unsigned int sleep(unsigned int seconds) {
  droplet::EnsureHookInitialized();
  if (!droplet::IsHookEnable()) {
    return sleep_f(seconds);
  }
  const u64 ms = static_cast<u64>(seconds) * 1000ULL;
  u64 remaining_ms = 0;
  const int rt = droplet::FiberSleepMs(ms, &remaining_ms);
  if (rt == 1) {
    return sleep_f(seconds);
  }
  if (rt < 0) {
    return static_cast<unsigned int>((remaining_ms + 999ULL) / 1000ULL);
  }
  return 0;
}

int usleep(useconds_t usec) {
  droplet::EnsureHookInitialized();
  if (!droplet::IsHookEnable()) {
    return usleep_f(usec);
  }
  // 亚毫秒正值向上取整为 1ms，避免过早返回
  const u64 ms = usec == 0 ? 0ULL : (static_cast<u64>(usec) + 999ULL) / 1000ULL;
  const int rt = droplet::FiberSleepMs(ms);
  if (rt == 1) {
    return usleep_f(usec);
  }
  return rt;
}

int nanosleep(const struct timespec* req, struct timespec* rem) {
  droplet::EnsureHookInitialized();
  if (!droplet::IsHookEnable()) {
    return nanosleep_f(req, rem);
  }
  if (req == nullptr || req->tv_sec < 0 || req->tv_nsec < 0 ||
      req->tv_nsec >= 1'000'000'000L) {
    errno = EINVAL;
    return -1;
  }

  const u64 ms = static_cast<u64>(req->tv_sec) * 1000ULL +
                 (static_cast<u64>(req->tv_nsec) + 999'999ULL) / 1'000'000ULL;
  u64 remaining_ms = 0;
  const int rt = droplet::FiberSleepMs(ms, &remaining_ms);
  if (rt == 1) {
    return nanosleep_f(req, rem);
  }
  if (rt < 0 && rem != nullptr) {
    rem->tv_sec = static_cast<time_t>(remaining_ms / 1000ULL);
    rem->tv_nsec = static_cast<long>((remaining_ms % 1000ULL) * 1'000'000ULL);
  }
  return rt;
}

int socket(int domain, int type, int protocol) {
  droplet::EnsureHookInitialized();
  const int fd = socket_f(domain, type, protocol);
  if (!droplet::IsHookEnable() || fd < 0) {
    return fd;
  }
  (void)droplet::GetOrCreateFdCtx(fd);
  return fd;
}

int socketpair(int domain, int type, int protocol, int sv[2]) {
  droplet::EnsureHookInitialized();
  const int rt = socketpair_f(domain, type, protocol, sv);
  if (!droplet::IsHookEnable() || rt != 0 || sv == nullptr) {
    return rt;
  }
  (void)droplet::GetOrCreateFdCtx(sv[0]);
  (void)droplet::GetOrCreateFdCtx(sv[1]);
  return rt;
}

// FOCUSPOINT: 非阻塞 connect 标准三步法：
// 1. 直接调 connect_f，若立即返回 0 或非 EINPROGRESS 错误则直接返回；
// 2. 遇到 EINPROGRESS 时挂 WRITE 事件 + 超时定时器 + YieldToHold(IO)；
// 3. 唤醒后必须通过 getsockopt(SO_ERROR) 读取真正的建连结果。
int connect_with_timeout(int fd, const struct sockaddr* address,
                         socklen_t address_length, u64 timeout_ms) {
  droplet::EnsureHookInitialized();
  if (!droplet::IsHookEnable()) {
    return connect_f(fd, address, address_length);
  }

  droplet::FdCtx::ptr ctx = droplet::GetOrCreateFdCtx(fd);
  if (!ctx) {
    return connect_f(fd, address, address_length);
  }
  if (ctx->isClose()) {
    errno = EBADF;
    return -1;
  }
  if (!ctx->isSocket() || ctx->getUserNonBlock()) {
    return connect_f(fd, address, address_length);
  }

  int n = connect_f(fd, address, address_length);
  if (n == 0) {
    return 0;
  }
  if (n != -1 || errno != EINPROGRESS) {
    return n;
  }

  const u64 start_epoch = ctx->getCancelEpoch(false);
  if (droplet::WaitForEvent(fd, droplet::IOManager::Event::WRITE, timeout_ms,
                            ctx, start_epoch) != 0) {
    // 不在 IOManager 协程中无法挂起时，恢复原始 EINPROGRESS 语义返回
    if (errno == ENOTSUP) {
      errno = EINPROGRESS;
    }
    return -1;
  }

  int error = 0;
  socklen_t len = sizeof(error);
  if (getsockopt_f(fd, SOL_SOCKET, SO_ERROR, &error, &len) == -1) {
    return -1;
  }
  if (error == 0) {
    return 0;
  }
  errno = error;
  return -1;
}

int connect(int sockfd, const struct sockaddr* addr, socklen_t addrlen) {
  return connect_with_timeout(
      sockfd, addr, addrlen,
      droplet::g_connectTimeout.load(std::memory_order_acquire));
}

int accept(int sockfd, struct sockaddr* addr, socklen_t* addrlen) {
  const int fd = static_cast<int>(droplet::DoIo(
      sockfd, accept_f, "accept", droplet::IOManager::Event::READ, SO_RCVTIMEO,
      addr, addrlen));
  if (fd >= 0 && droplet::IsHookEnable()) {
    (void)droplet::GetOrCreateFdCtx(fd);
  }
  return fd;
}

ssize_t read(int fd, void* buf, size_t count) {
  return droplet::DoIo(fd, read_f, "read", droplet::IOManager::Event::READ,
                       SO_RCVTIMEO, buf, count);
}

ssize_t readv(int fd, const struct iovec* iov, int iovcnt) {
  return droplet::DoIo(fd, readv_f, "readv", droplet::IOManager::Event::READ,
                       SO_RCVTIMEO, iov, iovcnt);
}

ssize_t recv(int sockfd, void* buf, size_t len, int flags) {
  return droplet::DoIo(sockfd, recv_f, "recv", droplet::IOManager::Event::READ,
                       SO_RCVTIMEO, buf, len, flags);
}

ssize_t recvfrom(int sockfd, void* buf, size_t len, int flags,
                 struct sockaddr* src_addr, socklen_t* addrlen) {
  return droplet::DoIo(sockfd, recvfrom_f, "recvfrom",
                       droplet::IOManager::Event::READ, SO_RCVTIMEO, buf, len,
                       flags, src_addr, addrlen);
}

ssize_t recvmsg(int sockfd, struct msghdr* msg, int flags) {
  return droplet::DoIo(sockfd, recvmsg_f, "recvmsg",
                       droplet::IOManager::Event::READ, SO_RCVTIMEO, msg,
                       flags);
}

int recvmmsg(int sockfd, struct mmsghdr* msgvec, unsigned int vlen, int flags,
             struct timespec* timeout) {
  return static_cast<int>(droplet::DoIo(
      sockfd, recvmmsg_f, "recvmmsg", droplet::IOManager::Event::READ,
      SO_RCVTIMEO, msgvec, vlen, flags, timeout));
}

ssize_t write(int fd, const void* buf, size_t count) {
  return droplet::DoIo(fd, write_f, "write", droplet::IOManager::Event::WRITE,
                       SO_SNDTIMEO, buf, count);
}

ssize_t writev(int fd, const struct iovec* iov, int iovcnt) {
  return droplet::DoIo(fd, writev_f, "writev", droplet::IOManager::Event::WRITE,
                       SO_SNDTIMEO, iov, iovcnt);
}

ssize_t send(int sockfd, const void* buf, size_t len, int flags) {
  return droplet::DoIo(sockfd, send_f, "send", droplet::IOManager::Event::WRITE,
                       SO_SNDTIMEO, buf, len, flags);
}

ssize_t sendto(int sockfd, const void* buf, size_t len, int flags,
               const struct sockaddr* dest_addr, socklen_t addrlen) {
  return droplet::DoIo(sockfd, sendto_f, "sendto",
                       droplet::IOManager::Event::WRITE, SO_SNDTIMEO, buf, len,
                       flags, dest_addr, addrlen);
}

ssize_t sendmsg(int sockfd, const struct msghdr* msg, int flags) {
  return droplet::DoIo(sockfd, sendmsg_f, "sendmsg",
                       droplet::IOManager::Event::WRITE, SO_SNDTIMEO, msg,
                       flags);
}

// FOCUSPOINT: close() 必须先标记关闭并跨全部 IOManager 取消事件，最后再调用 close_f(fd)。
// 否则内核可能立刻将同一 fd 号复用于新连接，导致后续取消误伤新连接。
int close(int fd) {
  droplet::EnsureHookInitialized();
  if (auto ctx = droplet::FdManager::GetInstance().get(fd)) {
    ctx->markClosed();
    ctx->cancelWait(true);
    ctx->cancelWait(false);
    (void)droplet::IOManager::CancelFdAcrossManagers(fd);
    droplet::FdManager::GetInstance().close(fd);
  }
  return close_f(fd);
}

// FOCUSPOINT: fcntl 对用户透明隐藏内核态 O_NONBLOCK：
// - F_SETFL 记录用户期望的 O_NONBLOCK，但对纳管 socket 传给内核时强制保持 O_NONBLOCK；
// - F_GETFL 按用户期望还原 O_NONBLOCK 标志位。
int fcntl(int fd, int cmd, ...) {
  droplet::EnsureHookInitialized();
  va_list va;
  va_start(va, cmd);

  switch (cmd) {
    case F_SETFL: {
      int arg = va_arg(va, int);
      va_end(va);
      if (auto ctx = droplet::FdManager::GetInstance().get(fd)) {
        if (!ctx->isClose() && ctx->isSocket()) {
          ctx->setUserNonBlock((arg & O_NONBLOCK) != 0);
          if (ctx->getSysNonBlock()) {
            arg |= O_NONBLOCK;
          } else {
            arg &= ~O_NONBLOCK;
          }
        }
      }
      return fcntl_f(fd, cmd, arg);
    }
    case F_GETFL: {
      va_end(va);
      const int arg = fcntl_f(fd, cmd);
      if (arg < 0) {
        return arg;
      }
      auto ctx = droplet::FdManager::GetInstance().get(fd);
      if (!ctx || ctx->isClose() || !ctx->isSocket()) {
        return arg;
      }
      return ctx->getUserNonBlock() ? (arg | O_NONBLOCK) : (arg & ~O_NONBLOCK);
    }
    case F_DUPFD:
    case F_DUPFD_CLOEXEC:
    case F_SETFD:
    case F_SETOWN:
    case F_SETSIG:
    case F_SETLEASE:
    case F_NOTIFY:
#ifdef F_SETPIPE_SZ
    case F_SETPIPE_SZ:
#endif
    {
      const int arg = va_arg(va, int);
      va_end(va);
      return fcntl_f(fd, cmd, arg);
    }
    case F_GETFD:
    case F_GETOWN:
    case F_GETSIG:
    case F_GETLEASE:
#ifdef F_GETPIPE_SZ
    case F_GETPIPE_SZ:
#endif
    {
      va_end(va);
      return fcntl_f(fd, cmd);
    }
    case F_SETLK:
    case F_SETLKW:
    case F_GETLK:
#ifdef F_OFD_SETLK
    case F_OFD_SETLK:
    case F_OFD_SETLKW:
    case F_OFD_GETLK:
#endif
    {
      auto* arg = va_arg(va, struct flock*);
      va_end(va);
      return fcntl_f(fd, cmd, arg);
    }
    case F_GETOWN_EX:
    case F_SETOWN_EX: {
      auto* arg = va_arg(va, struct f_owner_ex*);
      va_end(va);
      return fcntl_f(fd, cmd, arg);
    }
    default: {
      va_end(va);
      return fcntl_f(fd, cmd);
    }
  }
}

int ioctl(int fd, unsigned long request, ...) {
  droplet::EnsureHookInitialized();
  va_list va;
  va_start(va, request);
  void* arg = va_arg(va, void*);
  va_end(va);

  const int rt = ioctl_f(fd, request, arg);
  if (request == FIONBIO && arg != nullptr) {
    if (auto ctx = droplet::FdManager::GetInstance().get(fd)) {
      const bool user_nonblock = (*static_cast<int*>(arg) != 0);
      ctx->setUserNonBlock(user_nonblock);
      // 即使用户通过 FIONBIO 设为阻塞，对已纳管 socket 仍需保持内核非阻塞
      if (rt == 0 && ctx->isSocket() && ctx->getSysNonBlock() &&
          !user_nonblock) {
        const int flags = fcntl_f(fd, F_GETFL);
        if (flags >= 0) {
          (void)fcntl_f(fd, F_SETFL, flags | O_NONBLOCK);
        }
      }
    }
  }
  return rt;
}

int getsockopt(int sockfd, int level, int optname, void* optval,
               socklen_t* optlen) {
  droplet::EnsureHookInitialized();
  return getsockopt_f(sockfd, level, optname, optval, optlen);
}

int setsockopt(int sockfd, int level, int optname, const void* optval,
               socklen_t optlen) {
  droplet::EnsureHookInitialized();
  const int rt = setsockopt_f(sockfd, level, optname, optval, optlen);
  if (rt == 0 && level == SOL_SOCKET && optval != nullptr &&
      (optname == SO_RCVTIMEO || optname == SO_SNDTIMEO) &&
      optlen >= sizeof(timeval)) {
    if (auto ctx = droplet::FdManager::GetInstance().get(sockfd)) {
      const auto* tv = static_cast<const timeval*>(optval);
      const bool no_timeout = (tv->tv_sec == 0 && tv->tv_usec == 0);
      // 亚毫秒正值向上取整为 1ms，避免 0ms 立即超时
      const u64 ms = static_cast<u64>(tv->tv_sec) * 1000ULL +
                     (static_cast<u64>(tv->tv_usec) + 999ULL) / 1000ULL;
      ctx->setTimeout(optname, no_timeout ? INVALID64 : ms);
    }
  }
  return rt;
}

}  // extern "C"
