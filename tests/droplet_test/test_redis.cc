#include <droplet/redis.h>
#include <droplet/scheduler/iomanager.h>
#include <gtest/gtest.h>

#include <atomic>
#include <cstdlib>
#include <future>
#include <string>

namespace droplet::redis {
namespace {

RedisConfig EnvConfig() {
  RedisConfig cfg;
  if (const char* h = std::getenv("DROPLET_REDIS_HOST")) cfg.host = h;
  if (const char* p = std::getenv("DROPLET_REDIS_PORT"))
    cfg.port = static_cast<std::uint16_t>(std::stoi(p));
  if (const char* pw = std::getenv("DROPLET_REDIS_PASS")) cfg.password = pw;
  return cfg;
}

TEST(RedisTest, BasicCommandsHashAndLuaEval) {
  if (!std::getenv("DROPLET_REDIS_HOST")) GTEST_SKIP();
  RedisPool pool(EnvConfig(), {.max_size = 4});

  const std::string key = "droplet:test:basic";
  (void)pool.del(key);
  ASSERT_TRUE(pool.set(key, "hello-redis", 30));
  auto val = pool.get(key);
  ASSERT_TRUE(val);
  ASSERT_TRUE(val->has_value());
  EXPECT_EQ(**val, "hello-redis");

  const std::string cnt_key = "droplet:test:counter";
  (void)pool.del(cnt_key);
  EXPECT_EQ(pool.incr(cnt_key).value(), 1);
  EXPECT_EQ(pool.incrBy(cnt_key, 41).value(), 42);
  EXPECT_TRUE(pool.expire(cnt_key, 30).value());
  EXPECT_TRUE(pool.exists(cnt_key).value());

  // Hash operations via acquired connection
  auto conn = pool.acquire();
  ASSERT_TRUE(conn);
  const std::string hkey = "droplet:test:hash";
  (void)(*conn)->del(hkey);
  EXPECT_EQ((*conn)->hset(hkey, "node", "llama-0").value(), 1);
  EXPECT_EQ((*conn)->hget(hkey, "node").value().value(), "llama-0");
  EXPECT_EQ((*conn)->hdel(hkey, "node").value(), 1);

  // Lua EVAL (rate-limit pattern)
  const std::string_view keys[] = {cnt_key};
  const std::string_view args[] = {"10"};
  auto eval_res = pool.eval(
      "return tonumber(redis.call('GET', KEYS[1])) + tonumber(ARGV[1])", keys,
      args);
  ASSERT_TRUE(eval_res) << eval_res.error().message;
  EXPECT_EQ(eval_res->asInteger(), 52);

  (void)pool.del(key);
  (void)pool.del(cnt_key);
}

TEST(RedisTest, ConcurrentCoroutinesOverIOManager) {
  if (!std::getenv("DROPLET_REDIS_HOST")) GTEST_SKIP();
  RedisPool pool(EnvConfig(), {.max_size = 4});
  IOManager iom(2, false, "redis-test-io");

  constexpr int kFibers = 16;
  std::promise<void> done;
  auto fut = done.get_future();
  std::atomic<int> remaining{kFibers};
  std::atomic<int> ok{0};

  for (int i = 0; i < kFibers; ++i) {
    iom.addTask([&, i] {
      const std::string k = "droplet:test:fiber:" + std::to_string(i);
      const std::string v = "val-" + std::to_string(i);
      if (pool.set(k, v, 30)) {
        if (auto r = pool.get(k); r && *r && **r == v) {
          ok.fetch_add(1, std::memory_order_relaxed);
        }
        (void)pool.del(k);
      }
      if (remaining.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        done.set_value();
      }
    });
  }

  ASSERT_EQ(fut.wait_for(std::chrono::seconds(5)), std::future_status::ready);
  EXPECT_EQ(ok.load(), kFibers);
  iom.stop();
}

}  // namespace
}  // namespace droplet::redis
