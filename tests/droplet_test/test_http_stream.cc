#include <droplet/http/http_connection.h>
#include "http/http_parser.h"
#include <droplet/http/http_server.h>
#include <droplet/http/router.h>
#include <droplet/scheduler/iomanager.h>
#include <droplet/socket/address.h>
#include <gtest/gtest.h>

#include <chrono>
#include <future>
#include <memory>
#include <string>
#include <vector>

namespace {

using namespace std::chrono_literals;
using droplet::IOManager;
using droplet::IPv4Address;
using droplet::Socket;
using droplet::http::ChunkedDecoder;
using droplet::http::HttpConnection;
using droplet::http::HttpConnectionPool;
using droplet::http::HttpContext;
using droplet::http::HttpMethod;
using droplet::http::HttpRequest;
using droplet::http::HttpRouter;
using droplet::http::HttpServer;
using droplet::http::HttpStatus;
using droplet::http::HttpTimeouts;

TEST(HttpStreamTest, ChunkedDecoderHandlesByteByByteAndTrailers) {
  const std::string wire =
      "5;ext=1\r\nhello\r\n"
      "6\r\n world\r\n"
      "0\r\n"
      "X-Trailer: ok\r\n"
      "\r\n";

  ChunkedDecoder decoder;
  std::string pending;
  std::string decoded;
  for (char ch : wire) {
    pending.push_back(ch);
    const std::size_t consumed = decoder.decode(pending, decoded);
    if (consumed > 0) {
      pending.erase(0, consumed);
    }
    ASSERT_FALSE(decoder.hasError()) << decoder.getErrorMessage();
  }
  EXPECT_TRUE(decoder.isFinished());
  EXPECT_TRUE(pending.empty());
  EXPECT_EQ(decoded, "hello world");
  EXPECT_EQ(decoder.getTotalDecoded(), 11u);
}

TEST(HttpStreamTest, ChunkedDecoderRejectsInvalidChunkSize) {
  ChunkedDecoder decoder;
  std::string out;
  (void)decoder.decode("ZZ\r\nabc\r\n", out);
  EXPECT_TRUE(decoder.hasError());
  EXPECT_FALSE(decoder.isFinished());
}

TEST(HttpStreamTest, RouterDispatchesMethodParamsAndOnionMiddleware) {
  IOManager iom(2, false, "http-router-test");

  auto server = std::make_shared<HttpServer>(true, &iom, &iom, &iom);
  auto router = std::make_shared<HttpRouter>();

  std::vector<std::string> trace;
  router->use([&](HttpContext& ctx) {
    trace.push_back("mw1:before");
    ctx.set("req_id", std::string("req-42"));
    ctx.next();
    trace.push_back("mw1:after");
  });
  router->use([&](HttpContext& ctx) {
    trace.push_back("mw2:before");
    if (ctx.request()->getPath() == "/blocked") {
      ctx.text(HttpStatus::FORBIDDEN, "blocked");
      ctx.abort();
      return;
    }
    ctx.next();
    trace.push_back("mw2:after");
  });

  router->post("/v1/backends/:id", [&](HttpContext& ctx) {
    trace.push_back("handler");
    const auto* req_id = ctx.get<std::string>("req_id");
    ASSERT_NE(req_id, nullptr);
    ctx.json(HttpStatus::OK,
             "{\"id\":\"" + ctx.param("id") + "\",\"req\":\"" + *req_id + "\"}");
  });

  server->setRouter(router);
  ASSERT_TRUE(server->bind(IPv4Address::Create("127.0.0.1", 0)));
  const u16 port = static_cast<u16>(
      std::dynamic_pointer_cast<IPv4Address>(
          server->getSockets().front()->getLocalAddress())
          ->getPort());
  ASSERT_TRUE(server->start());

  // 1. POST /v1/backends/gpu-01
  auto res = HttpConnection::DoPost(
      "http://127.0.0.1:" + std::to_string(port) + "/v1/backends/gpu-01", 2000);
  ASSERT_NE(res, nullptr);
  ASSERT_TRUE(res->success()) << res->error;
  EXPECT_EQ(res->response->getStatus(), HttpStatus::OK);
  EXPECT_EQ(res->response->getBody(), "{\"id\":\"gpu-01\",\"req\":\"req-42\"}");
  EXPECT_EQ(trace, (std::vector<std::string>{"mw1:before", "mw2:before",
                                             "handler", "mw2:after",
                                             "mw1:after"}));

  // 2. Method mismatch -> 404
  auto wrong_method = HttpConnection::DoGet(
      "http://127.0.0.1:" + std::to_string(port) + "/v1/backends/gpu-01", 2000);
  ASSERT_NE(wrong_method, nullptr);
  ASSERT_TRUE(wrong_method->success());
  EXPECT_EQ(wrong_method->response->getStatus(), HttpStatus::NOT_FOUND);

  // 3. Middleware abort
  auto blocked = HttpConnection::DoGet(
      "http://127.0.0.1:" + std::to_string(port) + "/blocked", 2000);
  ASSERT_NE(blocked, nullptr);
  ASSERT_TRUE(blocked->success());
  EXPECT_EQ(blocked->response->getStatus(), HttpStatus::FORBIDDEN);
  EXPECT_EQ(blocked->response->getBody(), "blocked");

  server->stop();
  iom.stop();
}

TEST(HttpStreamTest, SseReverseProxyStreamsTokensAndReusesPoolConnection) {
  IOManager backend_iom(2, false, "mock-llm");
  IOManager gateway_iom(2, false, "llm-gateway");

  // 1. Mock LLM 推理后端：流式输出 4 个 SSE token 块
  auto backend = std::make_shared<HttpServer>(true, &backend_iom, &backend_iom,
                                              &backend_iom);
  auto backend_router = std::make_shared<HttpRouter>();
  backend_router->post("/v1/chat/completions", [](HttpContext& ctx) {
    ASSERT_TRUE(ctx.startStream(HttpStatus::OK));
    const std::vector<std::string> tokens = {"{\"tok\":\"hel\"}",
                                             "{\"tok\":\"lo\"}",
                                             "{\"tok\":\"!\"}", "[DONE]"};
    for (const auto& tok : tokens) {
      ASSERT_TRUE(ctx.writeSseData(tok));
      ::usleep(5'000);
    }
    ASSERT_TRUE(ctx.finishStream());
  });
  backend->setRouter(backend_router);
  ASSERT_TRUE(backend->bind(IPv4Address::Create("127.0.0.1", 0)));
  const u16 backend_port = static_cast<u16>(
      std::dynamic_pointer_cast<IPv4Address>(
          backend->getSockets().front()->getLocalAddress())
          ->getPort());
  ASSERT_TRUE(backend->start());

  // 2. Gateway：使用 HttpConnectionPool::sendStream + readChunk -> writeChunk 实时透传
  auto pool = HttpConnectionPool::Create(
      "http://127.0.0.1:" + std::to_string(backend_port),
      "127.0.0.1:" + std::to_string(backend_port), 4, 60'000, 100);
  ASSERT_NE(pool, nullptr);

  auto gateway = std::make_shared<HttpServer>(true, &gateway_iom, &gateway_iom,
                                              &gateway_iom);
  auto gateway_router = std::make_shared<HttpRouter>();
  gateway_router->post("/v1/chat/completions", [pool](HttpContext& ctx) {
    auto upstream_req = std::make_shared<HttpRequest>(0x11, false);
    upstream_req->setMethod(HttpMethod::POST);
    upstream_req->setPath("/v1/chat/completions");
    upstream_req->setHeader("Content-Type", "application/json");
    upstream_req->setBody(ctx.request()->getBody());

    HttpTimeouts timeouts{2000, 5000, 5000};
    auto upstream = pool->sendStream(upstream_req, timeouts);
    if (!upstream) {
      ctx.text(HttpStatus::BAD_GATEWAY, "upstream failed");
      return;
    }

    if (!ctx.startStream(upstream->status())) {
      upstream->close();
      return;
    }
    std::string chunk;
    while (upstream->readChunk(chunk)) {
      if (!ctx.writeChunk(chunk)) {
        upstream->close();
        return;
      }
    }
    if (!upstream->hasError()) {
      (void)ctx.finishStream();
    }
  });
  gateway->setRouter(gateway_router);
  ASSERT_TRUE(gateway->bind(IPv4Address::Create("127.0.0.1", 0)));
  const u16 gateway_port = static_cast<u16>(
      std::dynamic_pointer_cast<IPv4Address>(
          gateway->getSockets().front()->getLocalAddress())
          ->getPort());
  ASSERT_TRUE(gateway->start());

  // 3. 客户端流式消费 Gateway 的 SSE 响应
  auto client_sock = Socket::CreateTCPSocket();
  ASSERT_TRUE(client_sock->connect(
      IPv4Address::Create("127.0.0.1", gateway_port), 2000));
  auto client_conn = std::make_shared<HttpConnection>(client_sock);

  auto req = std::make_shared<HttpRequest>(0x11, false);
  req->setMethod(HttpMethod::POST);
  req->setPath("/v1/chat/completions");
  req->setHeader("Host", "127.0.0.1");
  req->setBody("{\"model\":\"qwen\",\"stream\":true}");
  const auto sent = client_conn->sendRequest(req);
  ASSERT_TRUE(sent.has_value());
  ASSERT_GT(*sent, 0u);

  auto stream = HttpConnection::RecvResponseHeader(client_conn, 5000);
  ASSERT_NE(stream, nullptr);
  EXPECT_EQ(stream->status(), HttpStatus::OK);
  EXPECT_TRUE(stream->isChunked());

  std::string full_sse;
  std::string piece;
  int chunk_reads = 0;
  while (stream->readChunk(piece)) {
    full_sse.append(piece);
    ++chunk_reads;
  }
  EXPECT_FALSE(stream->hasError()) << stream->getErrorMessage();
  EXPECT_TRUE(stream->isFinished());
  EXPECT_GE(chunk_reads, 1);
  EXPECT_EQ(full_sse,
            "data: {\"tok\":\"hel\"}\n\n"
            "data: {\"tok\":\"lo\"}\n\n"
            "data: {\"tok\":\"!\"}\n\n"
            "data: [DONE]\n\n");

  // 验证上游 Keep-Alive 连接在流式正常结束后已被归还到连接池复用
  EXPECT_EQ(pool->getIdleConnectionCount(), 1u);

  stream.reset();
  client_conn->close();
  gateway->stop();
  gateway->setRouter(nullptr);
  gateway_router.reset();
  pool.reset();
  backend->stop();
  gateway_iom.stop();
  backend_iom.stop();
}

}  // namespace
