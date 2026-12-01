#include <arpa/inet.h>
#include <droplet/hook/hook.h>
#include <droplet/scheduler/iomanager.h>
#include <droplet/socket/address.h>
#include <droplet/socket/socket.h>
#include <droplet/types.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <future>
#include <map>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using droplet::Address;
using droplet::IOManager;
using droplet::IPAddress;
using droplet::IPv4Address;
using droplet::IPv6Address;
using droplet::Socket;
using droplet::UnixAddress;
using droplet::UnknownAddress;

constexpr auto kWait = 2s;

TEST(AddressTest, IPv4FormattingAndNetworkOperations) {
  auto address = IPv4Address::Create("192.168.1.42", 8080);
  ASSERT_NE(address, nullptr);
  EXPECT_EQ(address->getFamily(), AF_INET);
  EXPECT_EQ(address->toString(), "192.168.1.42:8080");
  EXPECT_EQ(address->getPort(), 8080u);

  auto network = address->networkAddress(24);
  auto broadcast = address->broadcastAddress(24);
  auto mask = address->subnetMask(24);
  ASSERT_NE(network, nullptr);
  ASSERT_NE(broadcast, nullptr);
  ASSERT_NE(mask, nullptr);
  EXPECT_EQ(network->toString(), "192.168.1.0:8080");
  EXPECT_EQ(broadcast->toString(), "192.168.1.255:8080");
  EXPECT_EQ(mask->toString(), "255.255.255.0:0");

  address->setPort(1234);
  EXPECT_EQ(address->getPort(), 1234u);
  EXPECT_EQ(address->toString(), "192.168.1.42:1234");
  EXPECT_EQ(address->networkAddress(24)->toString(), "192.168.1.0:1234");
  EXPECT_EQ(IPv4Address::Create("not-an-ip"), nullptr);
  EXPECT_EQ(address->networkAddress(33), nullptr);
}

TEST(AddressTest, IPv4IntegerAndComparison) {
  IPv4Address first(INADDR_LOOPBACK, 80);
  IPv4Address same(INADDR_LOOPBACK, 80);
  IPv4Address different(INADDR_LOOPBACK, 81);

  EXPECT_EQ(first, same);
  EXPECT_NE(first, different);
  EXPECT_LT(first, different);
  EXPECT_EQ(first.toString(), "127.0.0.1:80");

  std::vector<Address::ptr> addresses;
  addresses.push_back(std::make_shared<IPv4Address>(different));
  addresses.push_back(std::make_shared<IPv4Address>(first));
  EXPECT_TRUE(addresses[0] != addresses[1]);
}

TEST(AddressTest, IPv6FormattingAndPrefixOperations) {
  auto address = IPv6Address::Create("2001:db8:1:2::42", 443);
  ASSERT_NE(address, nullptr);
  EXPECT_EQ(address->getFamily(), AF_INET6);
  EXPECT_EQ(address->toString(), "[2001:db8:1:2::42]:443");

  auto network = address->networkAddress(64);
  auto broadcast = address->broadcastAddress(64);
  auto mask = address->subnetMask(64);
  ASSERT_NE(network, nullptr);
  ASSERT_NE(broadcast, nullptr);
  ASSERT_NE(mask, nullptr);
  EXPECT_EQ(network->toString(), "[2001:db8:1:2::]:443");
  EXPECT_EQ(broadcast->toString(), "[2001:db8:1:2:ffff:ffff:ffff:ffff]:443");
  EXPECT_EQ(mask->toString(), "[ffff:ffff:ffff:ffff::]:0");
  EXPECT_EQ(address->networkAddress(129), nullptr);
  EXPECT_EQ(IPv6Address::Create("2001:::1"), nullptr);
}

TEST(AddressTest, UnixAndUnknownAddresses) {
  UnixAddress unix_address("/tmp/droplet-test.sock");
  EXPECT_EQ(unix_address.getFamily(), AF_UNIX);
  EXPECT_EQ(unix_address.getPath(), "/tmp/droplet-test.sock");
  EXPECT_EQ(unix_address.toString(), "/tmp/droplet-test.sock");
  EXPECT_EQ(unix_address.getAddrLen(),
            static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) +
                                   std::string("/tmp/droplet-test.sock").size() +
                                   1));

  std::string abstract_path(1, '\0');
  abstract_path += "droplet-test";
  UnixAddress abstract_address(abstract_path);
  EXPECT_EQ(abstract_address.toString(), "\\0droplet-test");
  EXPECT_EQ(abstract_address.getPath(), abstract_path);

  sockaddr_storage raw{};
  raw.ss_family = AF_PACKET;
  auto unknown = std::make_shared<UnknownAddress>(
      *reinterpret_cast<const sockaddr*>(&raw), sizeof(sockaddr));
  EXPECT_EQ(unknown->getFamily(), AF_PACKET);
  EXPECT_EQ(unknown->toString(), "[UnknownAddress family=17]");
  EXPECT_THROW(UnixAddress(std::string(sizeof(sockaddr_un::sun_path), 'x')),
               std::length_error);
}

TEST(AddressTest, CreateAndLookupHostAddresses) {
  sockaddr_in raw{};
  raw.sin_family = AF_INET;
  raw.sin_port = htons(8080);
  ASSERT_EQ(::inet_pton(AF_INET, "127.0.0.1", &raw.sin_addr), 1);
  auto created = Address::Create(reinterpret_cast<sockaddr*>(&raw),
                                 sizeof(raw));
  ASSERT_NE(created, nullptr);
  EXPECT_EQ(created->toString(), "127.0.0.1:8080");
  EXPECT_NE(std::dynamic_pointer_cast<IPv4Address>(created), nullptr);

  std::vector<Address::ptr> results;
  ASSERT_TRUE(Address::Lookup(results, "127.0.0.1:8080", AF_INET, SOCK_STREAM,
                              IPPROTO_TCP));
  ASSERT_FALSE(results.empty());
  auto looked_up = std::dynamic_pointer_cast<IPv4Address>(results.front());
  ASSERT_NE(looked_up, nullptr);
  EXPECT_EQ(looked_up->getPort(), 8080u);

  auto any = Address::LookupAny("127.0.0.1:9090");
  ASSERT_NE(any, nullptr);
  EXPECT_EQ(any->toString(), "127.0.0.1:9090");
  auto any_ip = Address::LookupAnyIPAddress("127.0.0.1:9090");
  ASSERT_NE(any_ip, nullptr);
  EXPECT_EQ(any_ip->getPort(), 9090u);
  EXPECT_FALSE(Address::Lookup(results, "this-host-does-not-exist.invalid"));
}

TEST(AddressTest, InterfaceAddressesExposePrefixLength) {
  std::multimap<std::string, std::pair<Address::ptr, u32>> all;
  ASSERT_TRUE(Address::GetInterfaceAddresses(all, AF_INET));
  if (all.empty()) {
    GTEST_SKIP() << "the test environment has no IPv4 interface";
  }
  for (const auto& [name, value] : all) {
    const auto& [address, prefix] = value;
    ASSERT_NE(address, nullptr);
    EXPECT_EQ(address->getFamily(), AF_INET);
    EXPECT_LE(prefix, 32u);
    EXPECT_FALSE(name.empty());
  }

  std::vector<std::pair<Address::ptr, u32>> loopback;
  if (Address::GetInterfaceAddresses(loopback, "lo", AF_INET)) {
    ASSERT_FALSE(loopback.empty());
    EXPECT_EQ(loopback.front().first->toString(), "127.0.0.1:0");
    EXPECT_EQ(loopback.front().second, 8u);
  }
}

TEST(TestSocket, TcpSocketRoundTripThroughIOManager) {
  IOManager iom(2, false, "socket-tcp");

  std::promise<u16> port_promise;
  auto port_future = port_promise.get_future();
  std::promise<bool> server_done;
  auto server_future = server_done.get_future();

  iom.addTask([&] {
    bool ok = false;
    bool published = false;
    auto server = Socket::CreateTCPSocket();
    auto bind_address = std::make_shared<IPv4Address>(INADDR_LOOPBACK, 0);
    if (server && server->bind(bind_address) && server->listen()) {
      auto local =
          std::dynamic_pointer_cast<IPv4Address>(server->getLocalAddress());
      if (local) {
        port_promise.set_value(static_cast<u16>(local->getPort()));
        published = true;
        auto client = server->accept();
        if (client) {
          char request[4]{};
          const ssize_t received = client->recv(request, sizeof(request));
          if (received == 4 && std::string(request, 4) == "ping") {
            ok = client->send("pong", 4) == 4;
          }
        }
      }
    }
    if (!published) {
      port_promise.set_value(0);
    }
    server_done.set_value(ok);
  });

  ASSERT_EQ(port_future.wait_for(kWait), std::future_status::ready);
  const u16 port = port_future.get();
  ASSERT_NE(port, 0);

  auto client = Socket::CreateTCPSocket();
  auto destination = std::make_shared<IPv4Address>(INADDR_LOOPBACK, port);
  ASSERT_TRUE(client->connect(destination, 1000));
  ASSERT_TRUE(client->isConnected());
  ASSERT_EQ(client->send("ping", 4), 4);
  char response[4]{};
  ASSERT_EQ(client->recv(response, sizeof(response)), 4);
  EXPECT_EQ(std::string(response, 4), "pong");

  ASSERT_EQ(server_future.wait_for(kWait), std::future_status::ready);
  EXPECT_TRUE(server_future.get());
  EXPECT_TRUE(client->close());
  iom.stop();
}

TEST(TestSocket, UdpSendToAndReceiveFrom) {
  auto receiver = Socket::CreateUDPSocket();
  auto sender = Socket::CreateUDPSocket();
  ASSERT_NE(receiver, nullptr);
  ASSERT_NE(sender, nullptr);
  EXPECT_EQ(sender->getRecvTimeout(), -1);
  sender->setRecvTimeout(20);
  EXPECT_EQ(sender->getRecvTimeout(), 20);

  auto receiver_bind = std::make_shared<IPv4Address>(INADDR_LOOPBACK, 0);
  ASSERT_TRUE(receiver->bind(receiver_bind));
  auto receiver_address =
      std::dynamic_pointer_cast<IPv4Address>(receiver->getLocalAddress());
  ASSERT_NE(receiver_address, nullptr);
  ASSERT_NE(receiver_address->getPort(), 0u);

  constexpr char message[] = "datagram";
  ASSERT_EQ(sender->sendTo(message, sizeof(message) - 1, receiver_address),
            static_cast<ssize_t>(sizeof(message) - 1));

  auto from = std::make_shared<IPv4Address>();
  char received[sizeof(message)]{};
  ASSERT_EQ(receiver->recvFrom(received, sizeof(received) - 1, from),
            static_cast<ssize_t>(sizeof(message) - 1));
  EXPECT_EQ(std::string(received, sizeof(message) - 1), message);
  EXPECT_EQ(from->getFamily(), AF_INET);
}

TEST(TestSocket, ConnectUsesFiberHookOnSingleWorker) {
  IOManager iom(1, false, "socket-connect");

  std::promise<u16> port_promise;
  auto port_future = port_promise.get_future();
  std::promise<bool> server_promise;
  auto server_future = server_promise.get_future();
  std::promise<bool> client_promise;
  auto client_future = client_promise.get_future();

  iom.addTask([&] {
    bool ok = false;
    auto server = Socket::CreateTCPSocket();
    auto bind_address = std::make_shared<IPv4Address>(INADDR_LOOPBACK, 0);
    if (server && server->bind(bind_address) && server->listen()) {
      auto local =
          std::dynamic_pointer_cast<IPv4Address>(server->getLocalAddress());
      if (local) {
        port_promise.set_value(static_cast<u16>(local->getPort()));
        auto client = server->accept();
        if (client) {
          char value[2]{};
          ok = client->recv(value, sizeof(value)) == 2 &&
               std::string(value, 2) == "ok";
        }
      }
    }
    server_promise.set_value(ok);
  });

  ASSERT_EQ(port_future.wait_for(kWait), std::future_status::ready);
  const u16 port = port_future.get();
  ASSERT_NE(port, 0);

  iom.addTask([&, port] {
    auto client = Socket::CreateTCPSocket();
    auto destination = std::make_shared<IPv4Address>(INADDR_LOOPBACK, port);
    bool ok = client && client->connect(destination, 1000) &&
              client->send("ok", 2) == 2;
    client_promise.set_value(ok);
  });

  ASSERT_EQ(client_future.wait_for(kWait), std::future_status::ready);
  ASSERT_EQ(server_future.wait_for(kWait), std::future_status::ready);
  EXPECT_TRUE(client_future.get());
  EXPECT_TRUE(server_future.get());
  iom.stop();
}

TEST(TestSocket, CancelReadWakesBlockedFiberFromExternalThread) {
  IOManager iom(2, false, "socket-cancel");

  std::promise<u16> port_promise;
  auto port_future = port_promise.get_future();
  std::promise<Socket::ptr> accepted_promise;
  auto accepted_future = accepted_promise.get_future();
  std::promise<std::pair<ssize_t, int>> recv_promise;
  auto recv_future = recv_promise.get_future();

  iom.addTask([&] {
    auto server = Socket::CreateTCPSocket();
    auto bind_address = std::make_shared<IPv4Address>(INADDR_LOOPBACK, 0);
    ASSERT_TRUE(server->bind(bind_address));
    ASSERT_TRUE(server->listen());
    auto local =
        std::dynamic_pointer_cast<IPv4Address>(server->getLocalAddress());
    ASSERT_NE(local, nullptr);
    port_promise.set_value(static_cast<u16>(local->getPort()));

    auto peer = server->accept();
    ASSERT_NE(peer, nullptr);
    accepted_promise.set_value(peer);

    char buf[16]{};
    const ssize_t n = peer->recv(buf, sizeof(buf));
    recv_promise.set_value({n, errno});
  });

  ASSERT_EQ(port_future.wait_for(kWait), std::future_status::ready);
  auto client = Socket::CreateTCPSocket();
  ASSERT_TRUE(
      client->connect(std::make_shared<IPv4Address>(INADDR_LOOPBACK,
                                                    port_future.get()),
                      1000));

  ASSERT_EQ(accepted_future.wait_for(kWait), std::future_status::ready);
  auto peer = accepted_future.get();
  std::this_thread::sleep_for(20ms);
  EXPECT_TRUE(peer->cancelRead());

  ASSERT_EQ(recv_future.wait_for(kWait), std::future_status::ready);
  const auto [n, err] = recv_future.get();
  EXPECT_EQ(n, -1);
  EXPECT_EQ(err, ECANCELED);
  iom.stop();
}

}  // namespace
