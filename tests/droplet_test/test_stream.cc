#include <droplet/scheduler/iomanager.h>
#include <droplet/socket/address.h>
#include <droplet/socket/socket.h>
#include <droplet/stream/socket_stream.h>
#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <future>
#include <memory>
#include <string>

namespace {

using namespace std::chrono_literals;
using droplet::ByteArray;
using droplet::IOManager;
using droplet::IPv4Address;
using droplet::Socket;
using droplet::SocketStream;

struct ConnectedSockets {
  Socket::ptr listener;
  Socket::ptr client;
  Socket::ptr server;
};

ConnectedSockets MakeConnectedSockets() {
  ConnectedSockets result;
  result.listener = Socket::CreateTCPSocket();
  if (!result.listener) {
    return result;
  }

  auto address = IPv4Address::Create("127.0.0.1", 0);
  if (!address || !result.listener->bind(address) ||
      !result.listener->listen()) {
    return result;
  }

  result.client = Socket::CreateTCPSocket();
  if (!result.client ||
      !result.client->connect(result.listener->getLocalAddress())) {
    return result;
  }
  result.server = result.listener->accept();
  return result;
}

TEST(SocketStreamTest, RawBufferRoundTripAndAddresses) {
  auto sockets = MakeConnectedSockets();
  ASSERT_NE(sockets.listener, nullptr);
  ASSERT_NE(sockets.client, nullptr);
  ASSERT_NE(sockets.server, nullptr);

  SocketStream client_stream(sockets.client);
  SocketStream server_stream(sockets.server);
  ASSERT_TRUE(client_stream.isConnected());
  ASSERT_TRUE(server_stream.isConnected());
  EXPECT_FALSE(client_stream.getRemoteAddressString().empty());
  EXPECT_FALSE(server_stream.getLocalAddressString().empty());

  const std::string message = "socket stream raw message";
  ASSERT_EQ(client_stream.writeFixSize(message.data(), message.size()),
            static_cast<int>(message.size()));

  std::string received(message.size(), '\0');
  ASSERT_EQ(server_stream.readFixSize(received.data(), received.size()),
            static_cast<int>(message.size()));
  EXPECT_EQ(received, message);
}

TEST(SocketStreamTest, ByteArrayUsesScatterGatherBuffers) {
  auto sockets = MakeConnectedSockets();
  ASSERT_NE(sockets.listener, nullptr);
  ASSERT_NE(sockets.client, nullptr);
  ASSERT_NE(sockets.server, nullptr);

  SocketStream client_stream(sockets.client);
  SocketStream server_stream(sockets.server);

  auto outgoing = std::make_shared<ByteArray>(3);
  const std::string message = "a payload that crosses several byte array nodes";
  outgoing->writeStringWithoutLength(message);
  outgoing->setPosition(0);
  ASSERT_EQ(client_stream.writeFixSize(outgoing, message.size()),
            static_cast<int>(message.size()));
  EXPECT_EQ(outgoing->getReadSize(), 0u);

  auto incoming = std::make_shared<ByteArray>(2);
  ASSERT_EQ(server_stream.readFixSize(incoming, message.size()),
            static_cast<int>(message.size()));
  EXPECT_EQ(incoming->getPosition(), message.size());
  incoming->setPosition(0);
  EXPECT_EQ(incoming->toString(), message);
}

TEST(SocketStreamTest, NonOwnerDoesNotCloseSocketOnDestruction) {
  auto sockets = MakeConnectedSockets();
  ASSERT_NE(sockets.listener, nullptr);
  ASSERT_NE(sockets.client, nullptr);
  ASSERT_NE(sockets.server, nullptr);

  {
    SocketStream stream(sockets.client, false);
    ASSERT_TRUE(stream.isConnected());
  }
  EXPECT_TRUE(sockets.client->isValid());
  EXPECT_TRUE(sockets.client->isConnected());
}

TEST(StreamTest, FixedSizeReadAndWriteRejectNullByteArray) {
  auto sockets = MakeConnectedSockets();
  ASSERT_NE(sockets.listener, nullptr);
  ASSERT_NE(sockets.client, nullptr);
  ASSERT_NE(sockets.server, nullptr);

  SocketStream stream(sockets.client);
  EXPECT_EQ(stream.readFixSize(ByteArray::ptr{}, 1), -1);
  EXPECT_EQ(stream.writeFixSize(ByteArray::ptr{}, 1), -1);
}

TEST(SocketStreamTest, RpcBinaryFrameRoundTripOverIOManager) {
  IOManager iom(2, false, "stream-rpc");
  std::promise<u16> port_promise;
  auto port_future = port_promise.get_future();
  std::promise<std::string> server_payload;
  auto server_future = server_payload.get_future();

  iom.addTask([&] {
    auto listener = Socket::CreateTCPSocket();
    auto addr = IPv4Address::Create("127.0.0.1", 0);
    ASSERT_TRUE(listener->bind(addr));
    ASSERT_TRUE(listener->listen());
    auto local =
        std::dynamic_pointer_cast<IPv4Address>(listener->getLocalAddress());
    ASSERT_NE(local, nullptr);
    port_promise.set_value(static_cast<u16>(local->getPort()));

    auto peer = listener->accept();
    ASSERT_NE(peer, nullptr);
    SocketStream stream(peer);

    // 模拟 RPC 协议帧：[4 字节大端 body 长度][Varint request_id + String payload]
    auto header = std::make_shared<ByteArray>(4);
    ASSERT_EQ(stream.readFixSize(header, 4), 4);
    header->setPosition(0);
    const u32 body_len = header->readFuint32();

    auto body = std::make_shared<ByteArray>(8);
    ASSERT_EQ(stream.readFixSize(body, body_len), static_cast<int>(body_len));
    body->setPosition(0);
    const u64 req_id = body->readUint64();
    const std::string method = body->readStringVint();
    server_payload.set_value(std::to_string(req_id) + ":" + method);
  });

  ASSERT_EQ(port_future.wait_for(2s), std::future_status::ready);
  const u16 port = port_future.get();

  iom.addTask([port] {
    auto client = Socket::CreateTCPSocket();
    ASSERT_TRUE(client->connect(IPv4Address::Create("127.0.0.1", port), 1000));
    SocketStream stream(client);

    auto body = std::make_shared<ByteArray>(8);
    body->writeUint64(1024);
    body->writeStringVint("kv.lookup");

    auto frame = std::make_shared<ByteArray>(8);
    frame->writeFuint32(static_cast<u32>(body->getSize()));
    body->setPosition(0);
    frame->writeStringWithoutLength(body->toString());
    frame->setPosition(0);
    ASSERT_EQ(stream.writeFixSize(frame, frame->getSize()),
              static_cast<int>(frame->getSize()));
  });

  ASSERT_EQ(server_future.wait_for(2s), std::future_status::ready);
  EXPECT_EQ(server_future.get(), "1024:kv.lookup");
  iom.stop();
}

}  // namespace
