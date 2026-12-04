#include <arpa/inet.h>
#include <droplet/redis.h>
#include <droplet/scheduler/iomanager.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cstring>
#include <future>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "redis/resp_codec.h"

namespace droplet::redis::detail {
namespace {

TEST(RespCodecTest, EncodesCommands) {
  const std::vector<std::string_view> args{"SET", "k", "hello\r\nworld"};
  EXPECT_EQ(EncodeCommand(args),
            "*3\r\n$3\r\nSET\r\n$1\r\nk\r\n$12\r\nhello\r\nworld\r\n");
}

TEST(RespCodecTest, DecodesAllTypesAndBinaryPayloads) {
  auto s = DecodeValue("+OK\r\n");
  ASSERT_EQ(s.status, DecodeStatus::COMPLETE);
  EXPECT_EQ(s.consumed, 5u);
  EXPECT_EQ(s.value.asString(), "OK");

  auto e = DecodeValue("-ERR wrongpass\r\n");
  ASSERT_EQ(e.status, DecodeStatus::COMPLETE);
  EXPECT_TRUE(e.value.isError());
  EXPECT_EQ(e.value.asString(), "ERR wrongpass");

  auto n = DecodeValue(":-42\r\n");
  ASSERT_EQ(n.status, DecodeStatus::COMPLETE);
  EXPECT_EQ(n.value.asInteger(), -42);

  auto nil = DecodeValue("$-1\r\n");
  ASSERT_EQ(nil.status, DecodeStatus::COMPLETE);
  EXPECT_TRUE(nil.value.isNil());

  std::string bin_wire("$7\r\nab\0\r\ncd\r\n", 14);
  auto b = DecodeValue(bin_wire);
  ASSERT_EQ(b.status, DecodeStatus::COMPLETE);
  EXPECT_EQ(b.value.asString(), std::string("ab\0\r\ncd", 7));
}

TEST(RespCodecTest, HandlesFragmentedNestedArrays) {
  const std::string wire = "*2\r\n:7\r\n*2\r\n$3\r\nfoo\r\n$-1\r\n";
  for (std::size_t cut = 0; cut < wire.size(); ++cut) {
    auto r = DecodeValue(std::string_view(wire.data(), cut));
    EXPECT_EQ(r.status, DecodeStatus::INCOMPLETE);
  }
  auto full = DecodeValue(wire);
  ASSERT_EQ(full.status, DecodeStatus::COMPLETE);
  EXPECT_EQ(full.consumed, wire.size());
  ASSERT_TRUE(full.value.isArray());
  ASSERT_EQ(full.value.asArray().size(), 2u);
  EXPECT_EQ(full.value.asArray()[0].asInteger(), 7);
  ASSERT_TRUE(full.value.asArray()[1].isArray());
  EXPECT_EQ(full.value.asArray()[1].asArray()[0].asString(), "foo");
  EXPECT_TRUE(full.value.asArray()[1].asArray()[1].isNil());
}

TEST(RespCodecTest, RejectsMalformedFrames) {
  EXPECT_EQ(DecodeValue("!bad\r\n").status, DecodeStatus::ERROR);
  EXPECT_EQ(DecodeValue(":not_a_num\r\n").status, DecodeStatus::ERROR);
  EXPECT_EQ(DecodeValue("$3\r\nabcXX").status, DecodeStatus::ERROR);
}

// 轻量回环 Mock RESP2 服务端，用于离线验证 RedisClient/RedisPool + IOManager 16 协程并发借还
TEST(RespCodecTest, LoopbackPoolAndConcurrentFibers) {
  const int lfd = ::socket(AF_INET, SOCK_STREAM, 0);
  ASSERT_GE(lfd, 0);
  int opt = 1;
  ::setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  ASSERT_EQ(::bind(lfd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
  socklen_t len = sizeof(addr);
  ASSERT_EQ(::getsockname(lfd, reinterpret_cast<sockaddr*>(&addr), &len), 0);
  const std::uint16_t port = ::ntohs(addr.sin_port);
  ASSERT_EQ(::listen(lfd, 32), 0);

  std::atomic<bool> stop{false};
  std::mutex kv_mu;
  std::unordered_map<std::string, std::string> kv;
  std::vector<std::thread> workers;

  std::thread accept_thread([&] {
    while (!stop.load(std::memory_order_acquire)) {
      const int cfd = ::accept(lfd, nullptr, nullptr);
      if (cfd < 0) break;
      workers.emplace_back([&, cfd] {
        std::string buf;
        char tmp[1024];
        for (;;) {
          const ssize_t n = ::recv(cfd, tmp, sizeof(tmp), 0);
          if (n <= 0) break;
          buf.append(tmp, static_cast<std::size_t>(n));
          for (;;) {
            auto dec = DecodeValue(buf);
            if (dec.status != DecodeStatus::COMPLETE) break;
            buf.erase(0, dec.consumed);
            std::string reply = "+OK\r\n";
            if (dec.value.isArray() && !dec.value.asArray().empty()) {
              const auto& arr = dec.value.asArray();
              const std::string& cmd = arr[0].asString();
              if (cmd == "PING") {
                reply = "+PONG\r\n";
              } else if (cmd == "AUTH") {
                reply = (arr.size() >= 2 && arr[1].asString() == "secret")
                            ? "+OK\r\n"
                            : "-WRONGPASS invalid\r\n";
              } else if (cmd == "SET" && arr.size() >= 3) {
                std::lock_guard lk(kv_mu);
                kv[arr[1].asString()] = arr[2].asString();
                reply = "+OK\r\n";
              } else if (cmd == "GET" && arr.size() >= 2) {
                std::lock_guard lk(kv_mu);
                auto it = kv.find(arr[1].asString());
                if (it == kv.end()) {
                  reply = "$-1\r\n";
                } else {
                  reply = "$" + std::to_string(it->second.size()) + "\r\n" +
                          it->second + "\r\n";
                }
              } else if (cmd == "DEL" && arr.size() >= 2) {
                std::lock_guard lk(kv_mu);
                const auto erased = kv.erase(arr[1].asString());
                reply = ":" + std::to_string(erased) + "\r\n";
              }
            }
            if (::send(cfd, reply.data(), reply.size(), MSG_NOSIGNAL) <= 0) {
              ::close(cfd);
              return;
            }
          }
        }
        ::close(cfd);
      });
    }
  });

  RedisConfig cfg;
  cfg.host = "127.0.0.1";
  cfg.port = port;
  cfg.password = "secret";
  cfg.db = 1;

  RedisPool pool(cfg, {.max_size = 4, .acquire_timeout_ms = 3000});
  IOManager iom(2, false, "redis-mock-io");

  constexpr int kFibers = 16;
  std::promise<void> done;
  auto fut = done.get_future();
  std::atomic<int> remaining{kFibers};
  std::atomic<int> ok{0};

  for (int i = 0; i < kFibers; ++i) {
    iom.addTask([&, i] {
      const std::string k = "k:" + std::to_string(i);
      const std::string v = "v-" + std::to_string(i);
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
  EXPECT_LE(pool.stats().total, 4u);

  pool.close();
  iom.stop();

  stop.store(true, std::memory_order_release);
  ::shutdown(lfd, SHUT_RDWR);
  ::close(lfd);
  accept_thread.join();
  for (auto& t : workers) t.join();
}

}  // namespace
}  // namespace droplet::redis::detail
