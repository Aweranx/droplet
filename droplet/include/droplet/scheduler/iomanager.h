#pragma once

#include <droplet/scheduler/scheduler.h>
#include <droplet/scheduler/timer.h>

namespace droplet {

class DROPLET_API IOManager : public Scheduler, public TimerManager {
 public:
  using ptr = std::shared_ptr<IOManager>;

  enum class Event : u32 {
    NONE = 0x0,
    READ = 0x1,
    WRITE = 0x4,
  };

  explicit IOManager(std::size_t threads = 1, bool use_caller = true,
                     const std::string& name = "");
  ~IOManager() override;

  int addEvent(int fd, Event event, std::function<void()> callback = {});
  bool delEvent(int fd, Event event);
  // cancel是取消等待事件时，把原来等待的回调或协程重新调度执行
  bool cancelEvent(int fd, Event event);
  bool cancelAll(int fd);

  static bool CancelFdAcrossManagers(int fd);
  [[nodiscard]] static bool CancelEventAcrossManagers(int fd, Event event);

  [[nodiscard]] static IOManager* GetThis() noexcept;
  // IOManager 关闭时，怎么取消没有完成的异步等待
  [[nodiscard]] u64 registerCancellationAction(std::function<void()> action);
  void unregisterCancellationAction(u64 key) noexcept;
  [[nodiscard]] bool isShuttingDown() const noexcept;

 protected:
  void tickle() override;
  [[nodiscard]] bool canStop() override;
  void idle() override;
  void onRunEnter() noexcept override;
  void onRunExit() noexcept override;
  void onTimerInsertedAtFront() override;
  [[nodiscard]] bool canStop(u64& timeout);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace droplet
