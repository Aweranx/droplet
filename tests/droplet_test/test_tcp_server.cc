#include <droplet/scheduler/iomanager.h>
#include <droplet/socket/address.h>
#include <droplet/stream/socket_stream.h>
#include <droplet/tcpserver/tcp_server.h>
#include <droplet/types.h>
#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;
using droplet::Address;
using droplet::IOManager;
using droplet::IPv4Address;
using droplet::Socket;
using droplet::SocketStream;
using droplet::TcpServer;

constexpr auto kWait = 2s;

class EchoTcpServer final : public TcpServer {
 public:
  explicit EchoTcpServer(int expected_clients, IOManager* worker,
                         IOManager* io_worker, IOManager* accept_worker)
      : TcpServer(worker, io_worker, accept_worker),
        expected_clients_(expected_clients) {}

  std::future<bool> getHandledFuture() { return all_handled_.get_future(); }

 protected:
  void handleClient(Socket::ptr client) override {
    bool ok =
        IOManager::GetThis() == getIoWorker() && client &&
        client->getRecvTimeout() == static_cast<i64>(getRecvTimeout());
    SocketStream stream(std::move(client));
    std::array<char, 256> buffer{};
    while (true) {
      const auto count = stream.read(buffer.data(), buffer.size());
      if (count && *count == 0) {
        break;
      }
      if (!count) {
        ok = false;
        break;
      }
      const auto written = stream.writeFixSize(buffer.data(), *count);
      if (!written || *written != *count) {
        ok = false;
        break;
      }
    }
    if (!ok) {
      all_ok_.store(false, std::memory_order_release);
    }
    if (handled_count_.fetch_add(1, std::memory_order_acq_rel) + 1 ==
        expected_clients_) {
      all_handled_.set_value(all_ok_.load(std::memory_order_acquire));
    }
  }

 private:
  int expected_clients_{1};
  std::atomic<int> handled_count_{0};
  std::atomic<bool> all_ok_{true};
  std::promise<bool> all_handled_;
};

TEST(TcpServerTest, EchoesDataAndStopsAcceptLoop) {
  IOManager io_worker(2, false, "tcp-test-io");
  IOManager accept_worker(1, false, "tcp-test-accept");

  auto server =
      std::make_shared<EchoTcpServer>(1, &io_worker, &io_worker, &accept_worker);
  auto handled = server->getHandledFuture();
  server->setName("echo-test");
  server->setRecvTimeout(1000);

  auto bind_address = IPv4Address::Create("127.0.0.1", 0);
  ASSERT_NE(bind_address, nullptr);
  ASSERT_TRUE(server->bind(bind_address));
  ASSERT_EQ(server->getSockets().size(), 1u);
  auto server_address = server->getSockets().front()->getLocalAddress();
  ASSERT_NE(server_address, nullptr);

  ASSERT_TRUE(server->start());
  EXPECT_TRUE(server->start());
  EXPECT_FALSE(server->isStop());

  auto client = Socket::CreateTCP(server_address);
  ASSERT_NE(client, nullptr);
  ASSERT_TRUE(client->connect(server_address, 1000));
  client->setRecvTimeout(1000);

  SocketStream stream(client);
  const std::string message = "hello from TcpServer test";
  ASSERT_EQ(stream.writeFixSize(message.data(), message.size()),
            message.size());
  std::string response(message.size(), '\0');
  ASSERT_EQ(stream.readFixSize(response.data(), response.size()),
            response.size());
  EXPECT_EQ(response, message);
  stream.close();

  ASSERT_EQ(handled.wait_for(kWait), std::future_status::ready);
  EXPECT_TRUE(handled.get());

  server->stop();
  server->stop();
  accept_worker.stop();
  io_worker.stop();
  EXPECT_TRUE(server->isStop());
  EXPECT_TRUE(server->getSockets().empty());
}

TEST(TcpServerTest, HandlesConcurrentClientsAndGracefulStop) {
  IOManager io_worker(2, false, "tcp-concurrent-io");
  IOManager accept_worker(1, false, "tcp-concurrent-accept");

  constexpr int kClients = 8;
  auto server = std::make_shared<EchoTcpServer>(kClients, &io_worker,
                                                &io_worker, &accept_worker);
  auto handled = server->getHandledFuture();
  server->setRecvTimeout(1000);

  ASSERT_TRUE(server->bind(IPv4Address::Create("127.0.0.1", 0)));
  auto server_address = server->getSockets().front()->getLocalAddress();
  ASSERT_TRUE(server->start());

  std::vector<std::thread> clients;
  clients.reserve(kClients);
  std::atomic<int> client_ok{0};
  for (int i = 0; i < kClients; ++i) {
    clients.emplace_back([&, i] {
      auto sock = Socket::CreateTCP(server_address);
      if (!sock || !sock->connect(server_address, 1000)) {
        return;
      }
      sock->setRecvTimeout(1000);
      SocketStream stream(sock);
      const std::string payload = "client-" + std::to_string(i);
      const auto written = stream.writeFixSize(payload.data(), payload.size());
      if (!written || *written != payload.size()) {
        return;
      }
      std::string reply(payload.size(), '\0');
      const auto read_res = stream.readFixSize(reply.data(), reply.size());
      if (read_res && *read_res == reply.size() && reply == payload) {
        client_ok.fetch_add(1, std::memory_order_relaxed);
      }
    });
  }

  for (auto& t : clients) {
    t.join();
  }
  EXPECT_EQ(client_ok.load(), kClients);
  ASSERT_EQ(handled.wait_for(kWait), std::future_status::ready);
  EXPECT_TRUE(handled.get());

  server->stop();
  accept_worker.stop();
  io_worker.stop();
}

TEST(TcpServerTest, ReportsInvalidBindAndRequiresAListener) {
  IOManager iom(1, false, "tcp-test-invalid");
  auto server = std::make_shared<TcpServer>(&iom, &iom, &iom);

  std::vector<Address::ptr> addresses{nullptr};
  std::vector<Address::ptr> failures;
  const auto bind_res = server->bind(addresses, failures);
  ASSERT_FALSE(bind_res.has_value());
  EXPECT_EQ(bind_res.error(), std::errc::invalid_argument);
  ASSERT_EQ(failures.size(), 1u);
  EXPECT_EQ(failures.front(), nullptr);

  const auto start_res = server->start();
  ASSERT_FALSE(start_res.has_value());
  EXPECT_EQ(start_res.error(), std::errc::invalid_argument);
}

TEST(TcpServerTest, StopBeforeStartClosesBoundListeners) {
  IOManager iom(1, false, "tcp-test-stop-before-start");
  auto server = std::make_shared<TcpServer>(&iom, &iom, &iom);
  server->setName("metadata-test");
  server->setRecvTimeout(3210);

  auto address = IPv4Address::Create("127.0.0.1", 0);
  ASSERT_NE(address, nullptr);
  ASSERT_TRUE(server->bind(address));
  auto listener = server->getSockets().front();
  ASSERT_TRUE(listener->isValid());

  const std::string description = server->toString();
  EXPECT_NE(description.find("name=metadata-test"), std::string::npos);
  EXPECT_NE(description.find("recv_timeout=3210"), std::string::npos);

  server->stop();
  EXPECT_TRUE(server->isStop());
  EXPECT_TRUE(server->getSockets().empty());
  EXPECT_FALSE(listener->isValid());
}

TEST(TcpServerTest, MultiBindIsAllOrNothing) {
  IOManager iom(1, false, "tcp-test-multi-bind");

  auto occupied = Socket::CreateTCPSocket();
  auto occupied_address = IPv4Address::Create("127.0.0.1", 0);
  ASSERT_NE(occupied, nullptr);
  ASSERT_NE(occupied_address, nullptr);
  ASSERT_TRUE(occupied->bind(occupied_address));
  ASSERT_TRUE(occupied->listen());
  occupied_address =
      std::dynamic_pointer_cast<IPv4Address>(occupied->getLocalAddress());
  ASSERT_NE(occupied_address, nullptr);

  auto server = std::make_shared<TcpServer>(&iom, &iom, &iom);
  auto available_address = IPv4Address::Create("127.0.0.1", 0);
  std::vector<Address::ptr> addresses{available_address, occupied_address};
  std::vector<Address::ptr> failures;
  EXPECT_FALSE(server->bind(addresses, failures));
  ASSERT_EQ(failures.size(), 1u);
  EXPECT_EQ(failures.front(), occupied_address);
  EXPECT_TRUE(server->getSockets().empty());
}

}  // namespace
