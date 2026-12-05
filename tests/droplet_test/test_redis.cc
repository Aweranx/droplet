#include <droplet/redis.h>
#include <droplet/scheduler/iomanager.h>
#include <gtest/gtest.h>

#include <atomic>
#include <cstdlib>
#include <future>
#include <string>

namespace droplet::redis {
namespace {

Options EnvOptions(std::size_t max_pool_size = 4) {
  Options opts;
  opts.max_pool_size = max_pool_size;
  if (const char* h = std::getenv("DROPLET_REDIS_HOST")) opts.host = h;
  if (const char* p = std::getenv("DROPLET_REDIS_PORT"))
    opts.port = static_cast<std::uint16_t>(std::stoi(p));
  if (const char* pw = std::getenv("DROPLET_REDIS_PASS")) opts.password = pw;
  return opts;
}

TEST(RedisTest, BasicCommandsHashAndLuaEval) {
  if (!std::getenv("DROPLET_REDIS_HOST")) GTEST_SKIP();
  Client client(EnvOptions(4));

  const std::string key = "droplet:test:basic";
  (void)client.del(key);
  ASSERT_TRUE(client.set(key, "hello-redis", 30));
  auto val = client.get(key);
  ASSERT_TRUE(val);
  ASSERT_TRUE(val->has_value());
  EXPECT_EQ(**val, "hello-redis");

  const std::string cnt_key = "droplet:test:counter";
  (void)client.del(cnt_key);
  EXPECT_EQ(client.incr(cnt_key).value(), 1);
  EXPECT_EQ(client.incrBy(cnt_key, 41).value(), 42);
  EXPECT_TRUE(client.expire(cnt_key, 30).value());
  EXPECT_TRUE(client.exists(cnt_key).value());

  // Hash operations directly via Client
  const std::string hkey = "droplet:test:hash";
  (void)client.del(hkey);
  EXPECT_EQ(client.hset(hkey, "node", "llama-0").value(), 1);
  EXPECT_EQ(client.hget(hkey, "node").value().value(), "llama-0");
  EXPECT_EQ(client.hdel(hkey, "node").value(), 1);

  // Exclusive connection lease via acquire()
  auto conn = client.acquire();
  ASSERT_TRUE(conn);
  EXPECT_TRUE((*conn)->ping().has_value());

  // Lua EVAL (rate-limit pattern)
  const std::string_view keys[] = {cnt_key};
  const std::string_view args[] = {"10"};
  auto eval_res = client.eval(
      "return tonumber(redis.call('GET', KEYS[1])) + tonumber(ARGV[1])", keys,
      args);
  ASSERT_TRUE(eval_res) << eval_res.error().message;
  EXPECT_EQ(eval_res->asInteger(), 52);

  (void)client.del(key);
  (void)client.del(cnt_key);
}

TEST(RedisTest, ConcurrentCoroutinesOverIOManager) {
  if (!std::getenv("DROPLET_REDIS_HOST")) GTEST_SKIP();
  Client client(EnvOptions(4));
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
      if (client.set(k, v, 30)) {
        if (auto r = client.get(k); r && *r && **r == v) {
          ok.fetch_add(1, std::memory_order_relaxed);
        }
        (void)client.del(k);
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
