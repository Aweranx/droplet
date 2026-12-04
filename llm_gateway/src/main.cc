#include <pthread.h>
#include "llm_gateway/auth/auth_service.h"
#include "llm_gateway/auth/mysql_user_store.h"

#include <csignal>
#include <iostream>

#include "llm_gateway/proxy/control_plane.h"
#include "llm_gateway/proxy/gateway_proxy.h"
#include "llm_gateway/router/kv_prefix_router.h"
#include "llm_gateway/transport/droplet_adapter.h"


int main(int argc, char** argv) {
  namespace gw = llm_gateway;
  namespace http = droplet::http;
  if (argc > 2) {
    std::cerr << "usage: llm_gateway [config.yml]\n";
    return 1;
  }
  const auto path = argc == 2 ? argv[1] : "etc/llm_gateway.yml";
  auto cfg = gw::LoadGatewayConfig(path);
  if (!cfg) {
    std::cerr << path << ": " << cfg.error().message() << '\n';
    return 1;
  }

  // 创建 worker 前屏蔽退出信号，让线程继承掩码，由主线程统一 sigwait 收尾。
  sigset_t signals;
  sigemptyset(&signals);
  sigaddset(&signals, SIGINT);
  sigaddset(&signals, SIGTERM);
  if (pthread_sigmask(SIG_BLOCK, &signals, nullptr) != 0 ||
      std::signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
    std::cerr << "failed to configure process signals\n";
    return 1;
  }

  auto addr = droplet::IPAddress::Create(cfg->host.c_str(), cfg->port);
  if (!addr) {
    std::cerr << "invalid listen address: " << cfg->host << '\n';
    return 1;
  }

  // 先构造业务依赖，再创建调度器，确保调度线程退出后依赖对象才析构。
  std::unique_ptr<gw::UserStore> users;
#ifdef DROPLET_WITH_MYSQL
  if (cfg->database.enabled) {
    users = std::make_unique<gw::MysqlUserStore>(cfg->database);
    if (auto schema = users->ensureSchema(); !schema) {
      std::cerr << "gateway_users: " << schema.error().message() << '\n';
      return 1;
    }
  }
#endif
  std::optional<gw::ClientAuthMiddleware> client_auth;
  std::optional<gw::AuthService> auth;
  if (cfg->auth.enabled) {
    if (!users) users = std::make_unique<gw::MemoryUserStore>();
    auth.emplace(*users, cfg->auth.token_salt);
    client_auth.emplace(*users);
  }

  gw::DropletUpstreamClientFactory factory;
  gw::BackendRegistry registry(factory, cfg->upstream_pool,
                               cfg->registry.heartbeat_ttl);
  gw::KvPrefixRouter strategy;
  gw::GatewayProxy proxy(registry, strategy, cfg->timeouts);
  gw::ControlPlane control(registry, strategy, *cfg);

  // accept 线程负责接入，连接读写与业务处理共用 io 调度器。
  droplet::IOManager io(cfg->workers.io_threads, false, "gw_io");
  droplet::IOManager accept(cfg->workers.accept_threads, false, "gw_accept");
  auto server =
      std::make_shared<http::HttpServer>(cfg->keep_alive, &io, &io, &accept);
  server->setName(cfg->name);
  auto routes = server->getRouter();
  // 在路由入口适配 droplet 的请求和响应，核心业务只依赖网关传输接口。
  auto inference = [&](http::HttpContext& ctx) {
    gw::DropletResponseSink sink(ctx);
    auto request = gw::fromDroplet(*ctx.request());
    if (client_auth) {
      auto client = client_auth->authenticate(request);
      if (!client) {
        sink.sendJson(client.error(),
                      client.error() == 500
                          ? R"({"error":"user store unavailable"})"
                          : R"({"error":"unauthorized"})");
        return;
      }
      request.client_id = std::move(*client);
      request.headers.erase("Authorization");
    }
    proxy.handle(std::move(request), sink);
  };
  auto management = [&](http::HttpContext& ctx) {
    gw::DropletResponseSink sink(ctx);
    control.handle(gw::fromDroplet(*ctx.request()), sink);
  };
  routes->post("/v1/completions", inference);
  routes->post("/v1/chat/completions", inference);
  routes->get("/v1/models", inference);
  routes->get("/v1/stream", inference);
  routes->del("/v1/stream", inference);
  if (auth) {
    auto credentials = [&](http::HttpContext& ctx) {
      gw::DropletResponseSink sink(ctx);
      auth->handle(gw::fromDroplet(*ctx.request()), sink);
    };
    routes->post("/v1/auth/register", credentials);
    routes->post("/v1/auth/login", credentials);
  }
  const auto& prefix = cfg->registry.api_prefix;
  routes->get("/healthz", management);
  routes->get("/internal/metrics", management);
  routes->get(prefix + "/:id/metrics", management);
  routes->get(prefix, management);
  routes->post(prefix + "/register", management);
  routes->post(prefix + "/:id/heartbeat", management);
  routes->post(prefix + "/:id/evict", management);
  routes->del(prefix + "/:id", management);

  auto started = server->bind(addr).and_then([&] { return server->start(); });
  if (!started) {
    std::cerr << addr->toString() << ": " << started.error().message() << '\n';
    return 1;
  }
  // 定期剔除心跳过期节点，同时清理其前缀亲和记录。
  auto timer = io.addTimer(
      cfg->registry.evict_interval,
      [&] {
        for (const auto& node : registry.evictExpired())
          strategy.onBackendRemoved(node);
      },
      true);
  std::cout << "llm_gateway listening on " << addr->toString() << '\n';
  int received{};
  const auto error = sigwait(&signals, &received);
  // 先取消周期任务并停止服务接入，再等待调度器排空，避免周期定时器阻止退出。
  timer->cancel();
  server->stop();
  accept.stop();
  io.stop();
  if (error != 0)
    std::cerr << std::error_code(error, std::generic_category()).message()
              << '\n';
  return error == 0 ? 0 : 1;
}
