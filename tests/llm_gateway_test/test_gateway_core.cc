#include <gtest/gtest.h>
#include "llm_gateway/auth/auth_service.h"

#include "llm_gateway/proxy/control_plane.h"
#include "llm_gateway/proxy/gateway_proxy.h"
#include "llm_gateway/router/kv_prefix_router.h"

namespace llm_gateway {
namespace {
using namespace std::chrono_literals;

struct MockResponseSink final : ResponseSink {
  int status{};
  HeaderMap headers;
  std::string body;
  std::vector<std::string> chunks;
  bool accept_headers{true}, accept_chunk{true}, finished{false};

  void sendJson(int code, std::string data) override {
    status = code;
    body = std::move(data);
  }
  void sendText(int code, std::string data) override { sendJson(code, std::move(data)); }
  bool startStream(int code, const HeaderMap& fields) override {
    status = code;
    headers = fields;
    return accept_headers;
  }
  bool writeChunk(std::string_view bytes) override {
    chunks.emplace_back(bytes);
    return accept_chunk;
  }
  bool finishStream() override {
    finished = true;
    return true;
  }
};

struct StreamState {
  int status{200};
  std::vector<std::string> chunks{"data: one\n\n", "data: [DONE]\n\n"};
  std::size_t reads{};
  bool closed{}, fail_at_eof{};
  std::function<void()> before_read;
};

class MockStream final : public UpstreamStream {
 public:
  explicit MockStream(StreamState& state) : state_(state) {}
  int status() const override { return state_.status; }
  HeaderMap headers() const override {
    return {{"Content-Type", "text/event-stream"}, {"Transfer-Encoding", "chunked"},
            {"Connection", "x-internal"}, {"X-Internal", "private"}};
  }
  std::expected<bool, std::error_code> readChunk(std::string& chunk) override {
    if (state_.before_read) state_.before_read();
    const auto index = state_.reads++;
    if (index < state_.chunks.size()) {
      chunk = state_.chunks[index];
      return true;
    }
    if (state_.fail_at_eof) return std::unexpected(std::make_error_code(std::errc::io_error));
    return false;
  }
  void close() noexcept override { state_.closed = true; }

 private:
  StreamState& state_;
};

struct MockUpstreamClient final : UpstreamClient {
  StreamState stream;
  std::error_code error;
  HttpRequestData received;
  StreamTimeouts timeouts;
  Result sendStream(const UpstreamRequest& request) override {
    received = request.request;
    timeouts = request.timeouts;
    if (error) return std::unexpected(error);
    return std::make_unique<MockStream>(stream);
  }
};

struct MockFactory final : UpstreamClientFactory {
  std::shared_ptr<MockUpstreamClient> client = std::make_shared<MockUpstreamClient>();
  int calls{};
  std::expected<UpstreamClient::ptr, std::error_code> create(
      const std::string&, const UpstreamPoolConfig&) override {
    ++calls;
    return client;
  }
};

TEST(GatewayConfigTest, LoadsShippedConfiguration) {
  auto config = LoadGatewayConfig(LLM_GATEWAY_SAMPLE_CONFIG);
  ASSERT_TRUE(config);
  EXPECT_FALSE(config->auth.enabled);
  EXPECT_FALSE(config->database.enabled);
  EXPECT_EQ(config->database.port, 3306u);
  EXPECT_EQ(config->host, "0.0.0.0");
  EXPECT_EQ(config->name, "droplet-llm-gateway");
  EXPECT_GT(config->port, 0);
  EXPECT_TRUE(config->keep_alive);
  EXPECT_EQ(config->workers.io_threads, 4u);
  EXPECT_EQ(config->workers.accept_threads, 1u);
  EXPECT_EQ(config->registry.api_prefix, "/internal/backends");
  EXPECT_EQ(config->registry.heartbeat_ttl, 15s);
  EXPECT_EQ(config->registry.evict_interval, 5s);
  EXPECT_TRUE(config->registry.auth_token.empty());
  EXPECT_EQ(config->timeouts.connect_ms, 3000u);
  EXPECT_EQ(config->timeouts.header_ms, 30000u);
  EXPECT_EQ(config->timeouts.body_idle_ms, 30000u);
  EXPECT_EQ(config->upstream_pool.max_size, 32u);
  EXPECT_EQ(config->upstream_pool.max_alive_ms, 60000u);
  EXPECT_EQ(config->upstream_pool.max_requests, 1000u);
  EXPECT_FALSE(LoadGatewayConfig(std::string(LLM_GATEWAY_SAMPLE_CONFIG) + ".missing"));
}

TEST(BackendRegistryTest, LeaseRenewalFilteringAndRetirement) {
  MockFactory factory;
  BackendRegistry registry(factory, {}, 10ms);
  BackendRegistry::Clock::time_point start{};
  NodeRegistration info{"a", "http://a", {"model"}};
  auto node = registry.registerNode(info, start);
  ASSERT_TRUE(node);
  EXPECT_EQ(registry.registerNode(info, start + 2ms).value(), *node);
  EXPECT_EQ(factory.calls, 1);
  auto conflict = registry.registerNode({"a", "http://other", {"model"}}, start + 2ms);
  ASSERT_FALSE(conflict);
  EXPECT_EQ(conflict.error(), std::errc::file_exists);
  EXPECT_TRUE(registry.heartbeat("a", start + 10ms));
  EXPECT_EQ(registry.getHealthyNodes("model", start + 19ms).size(), 1u);
  EXPECT_TRUE(registry.getHealthyNodes("other", start + 19ms).empty());
  EXPECT_TRUE(registry.getHealthyNodes("model", start + 20ms).empty());
  EXPECT_FALSE(registry.heartbeat("a", start + 20ms));
  EXPECT_TRUE(registry.evictExpired(start + 19ms).empty());
  EXPECT_EQ(registry.evictExpired(start + 20ms), BackendRegistry::Nodes{*node});
  EXPECT_FALSE((*node)->active());
  auto replacement = registry.registerNode(info, start + 21ms);
  ASSERT_TRUE(replacement);
  EXPECT_NE(*replacement, *node);
  EXPECT_EQ(registry.deregisterNode("a"), *replacement);
  EXPECT_FALSE(registry.deregisterNode("a"));
  EXPECT_TRUE(registry.listNodes().empty());
}

TEST(PrefixExtractorTest, CanonicalAndBoundedForBothEndpoints) {
  auto chat = PrefixExtractor::extract("/v1/chat/completions",
      R"({"model":"m","messages":[{"role":"user","content":"hi"}],"stream":true})");
  ASSERT_TRUE(chat);
  EXPECT_EQ(chat->model, "m");
  EXPECT_TRUE(chat->is_stream);
  auto spaced = PrefixExtractor::extract("/v1/chat/completions",
      R"({"messages": [ { "role": "user", "content": "hi" } ], "model": "m"})");
  ASSERT_TRUE(spaced);
  EXPECT_EQ(chat->prefix_key, spaced->prefix_key);
  std::string body = R"({"model":"m","prompt":")" + std::string(1000, 'x') + R"("})";
  auto completion = PrefixExtractor::extract("/v1/completions", body);
  ASSERT_TRUE(completion);
  EXPECT_FALSE(completion->is_stream);
  EXPECT_EQ(completion->prefix_key.size(), PrefixExtractor::max_prefix_bytes);
  for (auto invalid : {"[]", "{", "{}", R"({"model":"m","prompt":false})",
                       R"({"model":"m","prompt":"x","stream":1})"})
    EXPECT_FALSE(PrefixExtractor::extract("/v1/completions", invalid));
}

TEST(KvPrefixRouterTest, LongestSharedChunkLoadFallbackAndRemoval) {
  MockFactory factory;
  BackendRegistry registry(factory, {}, 1min);
  auto a = registry.registerNode({"a", "http://a", {"m"}}).value();
  auto b = registry.registerNode({"b", "http://b", {"m"}}).value();
  BackendRegistry::Nodes nodes{a, b};
  KvPrefixRouter router;
  RouteKey key{"m", std::string(80, 'x'), true};
  {
    ScopedInflight busy(*a);
    EXPECT_EQ(router.selectBackend(key, nodes), b);
  }
  router.onRouteCompleted(key, b, true);
  key.prefix_key.back() = 'y';
  EXPECT_EQ(router.selectBackend(key, nodes), b);
  EXPECT_EQ(router.selectBackend({"other", key.prefix_key, false}, nodes), a);
  EXPECT_EQ(router.selectBackend(key, {a}), a);
  {
    ScopedInflight first(*b);
    EXPECT_EQ(router.selectBackend(key, nodes), b);
    ScopedInflight second(*b);
    EXPECT_EQ(router.selectBackend(key, nodes), a);
  }
  router.onBackendRemoved(b);
  EXPECT_EQ(router.selectBackend(key, nodes), a);
  registry.deregisterNode("b");
  router.onRouteCompleted(key, b, true);
  auto replacement = registry.registerNode({"b", "http://new", {"m"}}).value();
  EXPECT_EQ(router.selectBackend(key, {a, replacement}), a);
}

TEST(KvPrefixRouterTest, CapacityEvictsLeastRecentlyUsedChunk) {
  MockFactory factory;
  BackendRegistry registry(factory, {}, 1min);
  auto a = registry.registerNode({"a", "http://a", {"m"}}).value();
  auto b = registry.registerNode({"b", "http://b", {"m"}}).value();
  KvPrefixRouter router(1);
  RouteKey first{"m", "first", false}, second{"m", "second", false};
  router.onRouteCompleted(first, b, true);
  router.onRouteCompleted(second, b, false);
  EXPECT_EQ(router.selectBackend(first, {a, b}), b);
  router.onRouteCompleted(second, b, true);
  EXPECT_EQ(router.selectBackend(first, {a, b}), a);
  EXPECT_EQ(router.selectBackend(second, {a, b}), b);
}

TEST(MiddlewareTest, AuthShortCircuitsAndBucketRefills) {
  MiddlewareChain chain;
  RateLimitMiddleware::Clock::time_point now{};
  RateLimitMiddleware bucket(1, 2.0, [&] { return now; });
  chain.add(AuthMiddleware("secret"));
  chain.add(std::ref(bucket));
  std::string order;
  chain.add([&](const HttpRequestData&, ResponseSink&, const Next& next) {
    order += "before ";
    next();
    order += " after";
  });
  HttpRequestData request;
  MockResponseSink sink;
  auto run = [&] { chain.run(request, sink, [&] { order += "handler"; }); };
  run();
  EXPECT_EQ(sink.status, 401);
  request.headers["authorization"] = "Bearer secret";
  run();
  EXPECT_EQ(order, "before handler after");
  order.clear();
  now += 499ms;
  run();
  EXPECT_EQ(sink.status, 429);
  EXPECT_TRUE(order.empty());
  now += 1ms;
  run();
  EXPECT_EQ(order, "before handler after");
}

class ProxyTest : public ::testing::Test {
 protected:
  MockFactory factory;
  BackendRegistry registry{factory, {}, 1min};
  KvPrefixRouter router;
  GatewayProxy proxy{registry, router, {11, 22, 33}};
  HttpRequestData request{"POST", "/v1/completions", "trace=yes",
      {{"Host", "gateway"}, {"Connection", "x-hide, keep-alive"}, {"X-Hide", "secret"},
       {"Content-Type", "application/json"}}, R"({"model":"m","prompt":"hi","stream":true})"};
  BackendNode::ptr node = registry.registerNode({"a", "http://a", {"m"}}).value();
  MockResponseSink sink;
};

TEST_F(ProxyTest, ForwardsEachChunkBeforeReadingAnother) {
  auto& stream = factory.client->stream;
  stream.before_read = [&] {
    EXPECT_EQ(node->inflight(), 1u);
    EXPECT_EQ(sink.chunks.size(), stream.reads);
  };
  proxy.handle(request, sink);
  EXPECT_EQ(node->inflight(), 0u);
  EXPECT_EQ(sink.status, 200);
  EXPECT_EQ(sink.headers.at("content-type"), "text/event-stream");
  EXPECT_FALSE(sink.headers.contains("transfer-encoding"));
  EXPECT_FALSE(sink.headers.contains("x-internal"));
  EXPECT_EQ(sink.chunks, stream.chunks);
  EXPECT_TRUE(sink.finished);
  EXPECT_FALSE(stream.closed);
  EXPECT_EQ(factory.client->received.body, request.body);
  EXPECT_EQ(factory.client->received.query, request.query);
  EXPECT_EQ(factory.client->received.headers.size(), 2u);
  EXPECT_TRUE(factory.client->received.headers.contains("X-Conversation-Id"));
  EXPECT_EQ(factory.client->timeouts.header_ms, 22u);
}

TEST_F(ProxyTest, DownstreamDisconnectClosesUpstreamImmediately) {
  sink.accept_chunk = false;
  proxy.handle(request, sink);
  EXPECT_EQ(factory.client->stream.reads, 1u);
  EXPECT_TRUE(factory.client->stream.closed);
  EXPECT_FALSE(sink.finished);
  EXPECT_EQ(node->inflight(), 0u);
}

TEST_F(ProxyTest, LearnsAffinityOnlyAfterSuccessfulResponse) {
  auto other = registry.registerNode({"b", "http://b", {"m"}}).value();
  auto key = PrefixExtractor::extract(request.path, request.body).value();
  BackendRegistry::Nodes candidates{node, other};
  {
    ScopedInflight busy(*node);
    factory.client->stream.status = 429;
    proxy.handle(request, sink);
  }
  EXPECT_EQ(sink.status, 429);
  EXPECT_TRUE(sink.finished);
  EXPECT_EQ(router.selectBackend(key, candidates), node);
  {
    ScopedInflight busy(*node);
    factory.client->stream.status = 200;
    factory.client->stream.reads = 0;
    proxy.handle(request, sink);
  }
  EXPECT_EQ(router.selectBackend(key, candidates), other);
}

TEST_F(ProxyTest, HeaderWriteFailureCancelsBeforeReading) {
  sink.accept_headers = false;
  proxy.handle(request, sink);
  EXPECT_TRUE(factory.client->stream.closed);
  EXPECT_EQ(factory.client->stream.reads, 0u);
}

TEST_F(ProxyTest, MidstreamReadFailureLeavesResponseIncomplete) {
  factory.client->stream.fail_at_eof = true;
  proxy.handle(request, sink);
  EXPECT_EQ(sink.chunks, factory.client->stream.chunks);
  EXPECT_TRUE(factory.client->stream.closed);
  EXPECT_FALSE(sink.finished);
}

TEST_F(ProxyTest, RejectsMalformedUnavailableAndTimedOutRequests) {
  factory.client->error = std::make_error_code(std::errc::timed_out);
  proxy.handle(request, sink);
  EXPECT_EQ(sink.status, 504);
  EXPECT_EQ(node->inflight(), 0u);
  registry.deregisterNode("a");
  proxy.handle(request, sink);
  EXPECT_EQ(sink.status, 503);
  request.body = "{";
  proxy.handle(request, sink);
  EXPECT_EQ(sink.status, 400);
}

TEST(ControlPlaneTest, AuthenticatedRegistrationLifecycleAndPublicHealth) {
  GatewayConfig config;
  config.registry.api_prefix = "/fleet";
  config.registry.auth_token = "token";
  MockFactory factory;
  BackendRegistry registry(factory, {}, 1min);
  KvPrefixRouter router;
  ControlPlane control(registry, router, config);
  MockResponseSink sink;
  HttpRequestData request{"GET", "/healthz", {}, {}, {}};
  control.handle(request, sink);
  EXPECT_EQ(sink.status, 200);
  request = {"POST", "/fleet/register", {}, {},
             R"({"id":"alpha","origin":"http://alpha:8080","models":["m"]})"};
  control.handle(request, sink);
  EXPECT_EQ(sink.status, 401);
  EXPECT_TRUE(registry.listNodes().empty());
  request.headers.emplace("Authorization", "Bearer token");
  control.handle(request, sink);
  EXPECT_EQ(sink.status, 200);
  EXPECT_EQ(registry.getHealthyNodes("m").size(), 1u);
  request.body = "{}";
  control.handle(request, sink);
  EXPECT_EQ(sink.status, 400);
  request.path = "/fleet/alpha/heartbeat";
  control.handle(request, sink);
  EXPECT_EQ(sink.status, 200);
  request.method = "GET";
  request.path = "/fleet";
  control.handle(request, sink);
  EXPECT_EQ(sink.status, 200);
  EXPECT_TRUE(sink.body.contains(R"("id":"alpha")"));
  request.method = "DELETE";
  request.path += "/alpha";
  control.handle(request, sink);
  EXPECT_EQ(sink.status, 200);
  EXPECT_TRUE(registry.listNodes().empty());
  control.handle(request, sink);
  EXPECT_EQ(sink.status, 404);
}

TEST_F(ProxyTest, ConversationSurvivesDisconnectAndOverridesLoadSlack) {
  auto owner_client = factory.client;
  factory.client = std::make_shared<MockUpstreamClient>();
  request.headers["x-conversation-id"] = "team a/1";
  sink.accept_chunk = false;
  proxy.handle(request, sink);
  ASSERT_EQ(registry.conversations().resolve("team a/1"), node);
  ASSERT_TRUE(registry.registerNode({"b", "http://b", {"m", "z"}}));
  ScopedInflight first(*node), second(*node);
  owner_client->received = {};
  sink.accept_chunk = true;
  proxy.handle(request, sink);
  EXPECT_EQ(owner_client->received.headers.at("X-Conversation-Id"), "team a/1");
  EXPECT_TRUE(factory.client->received.method.empty());

  HttpRequestData replay{"GET", "/v1/stream", "from=3&conv_id=team+a%2F1", {}, {}};
  owner_client->stream.reads = 0;
  sink.chunks.clear();
  proxy.handle(replay, sink);
  EXPECT_EQ(owner_client->received.query, replay.query);
  EXPECT_EQ(sink.chunks, owner_client->stream.chunks);
  replay.method = "DELETE";
  proxy.handleStream(replay, sink);
  EXPECT_EQ(owner_client->received.method, "DELETE");
  proxy.handleStream(replay, sink);
  EXPECT_EQ(sink.status, 404);

  proxy.handle({"GET", "/v1/models", {}, {}, {}}, sink);
  EXPECT_EQ(sink.body, R"({"object":"list","data":[{"id":"m","object":"model","owned_by":"llm_gateway"},{"id":"z","object":"model","owned_by":"llm_gateway"}]})");
}

TEST_F(ProxyTest, ConversationMovesWhenTheOwnerCannotServeTheModel) {
  auto& owners = registry.conversations();
  owners.bind("id", node);
  factory.client = std::make_shared<MockUpstreamClient>();
  auto other = registry.registerNode({"b", "http://b", {"different"}}).value();
  request.headers["X-Conversation-Id"] = "id";
  request.body = R"({"model":"different","prompt":"hi"})";
  proxy.handle(request, sink);
  ASSERT_EQ(sink.status, 200);
  EXPECT_EQ(owners.resolve("id"), other);
  EXPECT_EQ(factory.client->received.headers.at("X-Conversation-Id"), "id");

  HttpRequestData replay{"DELETE", "/v1/stream", "conv_id=id%Q0", {}, {}};
  proxy.handle(replay, sink);
  EXPECT_EQ(sink.status, 400);
  EXPECT_EQ(owners.resolve("id"), other);
  replay.query = "conv_id=id";
  factory.client->error = std::make_error_code(std::errc::timed_out);
  proxy.handle(replay, sink);
  EXPECT_EQ(sink.status, 504);
  EXPECT_EQ(owners.resolve("id"), other);
  factory.client->error.clear();
  sink.accept_headers = false;
  proxy.handle(replay, sink);
  EXPECT_FALSE(owners.resolve("id"));
}

TEST_F(ProxyTest, HeartbeatReconcilesOwnershipAndMetricsRequireControlToken) {
  GatewayConfig config;
  config.registry.auth_token = "admin";
  ControlPlane control(registry, router, config);
  HttpRequestData heartbeat{"POST", "/internal/backends/a/heartbeat", {},
                            {{"Authorization", "Bearer admin"}}, R"({"active_conv_ids":["new"]})"};
  auto& owners = registry.conversations();
  owners.bind("stale", node);
  auto other = registry.registerNode({"b", "http://b", {"m"}}).value();
  owners.bind("keep", other);
  control.handle(heartbeat, sink);
  EXPECT_FALSE(owners.resolve("stale"));
  EXPECT_EQ(owners.resolve("new"), node);
  EXPECT_EQ(owners.resolve("keep"), other);
  heartbeat.body = {};
  control.handle(heartbeat, sink);
  EXPECT_EQ(owners.size(), 2u);
  heartbeat.body = R"({"active_conv_ids":[1]})";
  control.handle(heartbeat, sink);
  EXPECT_EQ(sink.status, 400);
  EXPECT_EQ(owners.size(), 2u);

  HttpRequestData metrics{"GET", "/internal/metrics", {}, {}, {}};
  control.handle(metrics, sink);
  EXPECT_EQ(sink.status, 401);
  metrics.headers = heartbeat.headers;
  control.handle(metrics, sink);
  ASSERT_EQ(sink.chunks.size(), 1u);
  EXPECT_TRUE(sink.chunks[0].contains("llm_gateway_active_conversations 2\n"));
  EXPECT_TRUE(sink.chunks[0].contains("llm_gateway_backend_inflight{id=\"a\"} 0\n"));
  EXPECT_TRUE(sink.chunks[0].contains("llm_gateway_backends_total 2\n"));
  EXPECT_EQ(sink.headers.at("content-type"), "text/plain; version=0.0.4; charset=utf-8");

  metrics.path = "/internal/backends/a/metrics";
  sink.chunks.clear();
  control.handle(metrics, sink);
  EXPECT_EQ(factory.client->received.path, "/metrics");
  EXPECT_TRUE(factory.client->received.headers.empty());
  EXPECT_EQ(sink.chunks, factory.client->stream.chunks);
  factory.client->error = std::make_error_code(std::errc::timed_out);
  control.handle(metrics, sink);
  EXPECT_EQ(sink.status, 504);
  factory.client->error = std::make_error_code(std::errc::io_error);
  control.handle(metrics, sink);
  EXPECT_EQ(sink.status, 502);
  registry.deregisterNode("a");
  EXPECT_FALSE(owners.resolve("new"));
  control.handle(metrics, sink);
  EXPECT_EQ(sink.status, 404);
  registry.evictExpired(BackendRegistry::Clock::now() + 2min);
  EXPECT_EQ(owners.size(), 0u);
}

TEST(AuthServiceTest, RegistersAuthenticatesAndRotatesBearerToken) {
  MemoryUserStore store;
  AuthService auth(store, "");
  HttpRequestData request{"POST", "/v1/auth/register", {}, {}, R"({"username":"alice","password":"abc"})"};
  MockResponseSink sink;
  auth.handle(request, sink);
  ASSERT_EQ(sink.status, 201);
  auto user = store.findByUsername("alice").value().value();
  EXPECT_EQ(user.password_hash, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  EXPECT_TRUE(sink.body.contains(user.api_token));
  auth.handle(request, sink);
  EXPECT_EQ(sink.status, 409);
  MiddlewareChain chain;
  chain.add(ClientAuthMiddleware(store));
  int calls = 0;
  auto check = [&] { chain.run(request, sink, [&] { ++calls; }); };
  check();
  EXPECT_EQ(sink.status, 401);
  request.headers["authorization"] = "Bearer " + user.api_token;
  check();
  EXPECT_EQ(calls, 1);
  request.path = "/v1/auth/login";
  auth.handle(request, sink);
  EXPECT_EQ(sink.status, 200);
  auto rotated = store.findByUsername("alice").value().value().api_token;
  EXPECT_NE(rotated, user.api_token);
  EXPECT_TRUE(sink.body.contains(rotated));
  check();
  EXPECT_EQ(sink.status, 401);
  request.headers["authorization"] = "Bearer " + rotated;
  check();
  EXPECT_EQ(calls, 2);
  request.body = R"({"username":"alice","password":"wrong"})";
  auth.handle(request, sink);
  EXPECT_EQ(sink.status, 401);
  request.body = "{}";
  auth.handle(request, sink);
  EXPECT_EQ(sink.status, 400);
}

}  // namespace

TEST(AuthServiceTest, AuthenticatesSkApiKeyViaUserStore) {
  MemoryUserStore store;
  auto user = store.createUser("alice", HashPassword("salt", "pw"), "session-tok");
  ASSERT_TRUE(user);

  const std::string raw_key = GenerateApiKey();
  ASSERT_TRUE(raw_key.starts_with("sk-"));
  auto key = store.createApiKey(user->id, HashApiKey(raw_key),
                                FormatKeyPrefix(raw_key), "cli");
  ASSERT_TRUE(key);
  EXPECT_FALSE(key->rpm_limit.has_value());

  ClientAuthMiddleware auth(store);
  bool passed = false;
  HttpRequestData req{"GET", "/v1/models", "", {{"Authorization", "Bearer " + raw_key}}, ""};
  MockResponseSink sink;
  auth(req, sink, [&] { passed = true; });
  EXPECT_TRUE(passed);

  bool rejected = true;
  HttpRequestData bad{"GET", "/v1/models", "", {{"Authorization", "Bearer sk-invalid"}}, ""};
  MockResponseSink bad_sink;
  auth(bad, bad_sink, [&] { rejected = false; });
  EXPECT_TRUE(rejected);
  EXPECT_EQ(bad_sink.status, 401);
}

TEST_F(ProxyTest, AutoGeneratesUniqueConversationIdEnforcesClientIsolationAndSupportsEvict) {
  request.client_id = "user-1";
  proxy.handle(request, sink);
  EXPECT_EQ(sink.status, 200);
  ASSERT_TRUE(sink.headers.contains("X-Conversation-Id"));
  const std::string conv_id = sink.headers.at("X-Conversation-Id");
  ASSERT_TRUE(conv_id.starts_with("conv-user-1-"));
  EXPECT_EQ(registry.conversations().resolve(conv_id, "user-1"), node);

  // Another client cannot replay or cancel user-1's conversation
  HttpRequestData replay_other{"GET", "/v1/stream", "conv_id=" + conv_id + "&from=0", {}, {}, "user-2"};
  MockResponseSink sink_other;
  proxy.handle(replay_other, sink_other);
  EXPECT_EQ(sink_other.status, 403);

  // Node actively pushes eviction via POST /internal/backends/a/evict
  GatewayConfig cfg;
  ControlPlane control(registry, router, cfg);
  MockResponseSink evict_sink;
  const std::string evict_body =
      std::string(R"({"conv_ids":[")") + conv_id + R"("]})";
  control.handle({"POST", "/internal/backends/a/evict", "", {}, evict_body, {}},
                 evict_sink);
  EXPECT_EQ(evict_sink.status, 200);
  EXPECT_EQ(registry.conversations().resolve(conv_id, "user-1"), nullptr);
}
}  // namespace llm_gateway
