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

  gw::DropletUpstreamFactory factory;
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
  // 1. 全局 HTTP 接入层洋葱中间件（外层异常兜底，内层访问日志与完整耗时统计）
  routes->use(gw::MakeRecoveryMiddleware());
  routes->use(gw::MakeAccessLogMiddleware());

  // 2. 在路由入口适配 droplet 的请求和响应，核心业务只依赖网关传输接口。
  auto adapt = [](auto&& handler) {
    return [fn = std::forward<decltype(handler)>(handler)](
               http::HttpContext& ctx) {
      gw::DropletResponseWriter writer(ctx);
      fn(gw::AdaptRequest(*ctx.request()), writer);
    };
  };

  auto inference = adapt([&](gw::Request request, gw::ResponseWriter& writer) {
    if (client_auth) {
      auto client = client_auth->authenticate(request);
      if (!client) {
        writer.sendJson(client.error(),
                        client.error() == 500
                            ? R"({"error":"user store unavailable"})"
                            : R"({"error":"unauthorized"})");
        return;
      }
      request.client_id = std::move(*client);
      request.headers.erase("Authorization");
    }
    proxy.handle(std::move(request), writer);
  });
  auto management = adapt([&](gw::Request request, gw::ResponseWriter& writer) {
    control.handle(std::move(request), writer);
  });

  // 推理与流式数据面路由分组
  auto v1 = routes->group("/v1");
  v1.post("/completions", inference);
  v1.post("/chat/completions", inference);
  v1.get("/models", inference);
  v1.get("/stream", inference);
  v1.del("/stream", inference);

  // 账号注册与登录路由分组
  if (auth) {
    auto credentials =
        adapt([&](gw::Request request, gw::ResponseWriter& writer) {
          auth->handle(std::move(request), writer);
        });
    auto auth_group = v1.group("/auth");
    auth_group.post("/register", credentials);
    auth_group.post("/login", credentials);
  }

  // 健康检查与后端管控面路由分组
  routes->get("/healthz", management);
  routes->get("/internal/metrics", management);
  auto backends = routes->group(cfg->registry.api_prefix);
  backends.get("", management);
  backends.get("/:id/metrics", management);
  backends.post("/register", management);
  backends.post("/:id/heartbeat", management);
  backends.post("/:id/evict", management);
  backends.del("/:id", management);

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
