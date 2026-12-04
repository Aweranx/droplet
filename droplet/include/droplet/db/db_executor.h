#pragma once

#include <functional>
#include <future>
#include <memory>
#include <utility>

namespace droplet::db {
class DbExecutor {
 public:
  using ptr = std::shared_ptr<DbExecutor>;
  explicit DbExecutor(std::size_t threads = 4,
                      std::function<void()> on_thread_init = {},
                      std::function<void()> on_thread_exit = {});
  ~DbExecutor();
  void stop();
  template <typename Fn>
  auto submit(Fn&& fn) {
    using R = std::invoke_result_t<std::decay_t<Fn>&>;
    auto task = std::make_shared<std::packaged_task<R()>>(std::forward<Fn>(fn));
    auto result = task->get_future();
    dispatch([task] { (*task)(); });
    return result.get();
  }

 private:
  void dispatch(std::function<void()> fn);
  struct Impl;
  std::unique_ptr<Impl> impl_;
};
}  // namespace droplet::db
