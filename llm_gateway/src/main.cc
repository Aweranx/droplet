#include <pthread.h>

#include <csignal>
#include <iostream>

#include "llm_gateway/proxy/control_plane.h"
#include "llm_gateway/proxy/gateway_proxy.h"
#include "llm_gateway/router/kv_prefix_router.h"
#include "llm_gateway/transport/droplet_adapter.h"

/*
 * Usage：以下命令均在仓库根目录执行，使用默认配置（控制面 auth_token 为空）。
 *
 * 1. 构建并启动网关（终端 A）：
 *    cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
 *    cmake --build build --target llm_gateway --parallel 8
 *    ./bin/llm_gateway/llm_gateway etc/llm_gateway.yml
 *
 * 2. 启动模拟推理 node（终端 B，无需下载模型，仅依赖 Python 3 标准库）：
 *    python3 examples/llm_gateway_mock_node.py --port 18081
 *
 * 3. 注册节点并持续发心跳（终端 C）：
     curl -sS http://127.0.0.1:8080/healthz
     curl -sS http://127.0.0.1:8080/internal/backends/register \
       -H 'Content-Type: application/json' \
       -d '{"id":"mock-1","origin":"http://127.0.0.1:18081","models":["mock-model"]}'
     while sleep 5; do
       curl -sS -X POST http://127.0.0.1:8080/internal/backends/mock-1/heartbeat
     done
 *    默认租约为 15 秒，测试期间保留此循环；过期后需要重新注册。
 *
 * 4. 测试接口（终端 D）：
     curl -sS http://127.0.0.1:8080/internal/backends
    curl -sS http://127.0.0.1:8080/v1/completions \
       -H 'Content-Type: application/json' \
     -d '{"model":"mock-model","prompt":"你好","stream":false}'
     curl -N -sS http://127.0.0.1:8080/v1/chat/completions \
       -H 'Content-Type: application/json' \
      -d '{"model":"mock-model","messages":[{"role":"user","content":"你好"}],"stream":true}'
 *    普通请求返回完整 JSON；流式请求每约 300ms 输出一段 data，最后为 [DONE]。
 *    curl 的 -N 禁止输出缓冲，便于观察分片到达。
 *
 * 5. 注销节点：先在终端 C 按 Ctrl+C 停止心跳，然后执行：
 *    curl -sS -X DELETE http://127.0.0.1:8080/internal/backends/mock-1
 *    再请求 mock-model 应返回 503；退出网关和模拟节点分别按 Ctrl+C。
 *
 * 若配置了 registry.auth_token，管理接口的 curl 需添加
 * -H 'Authorization: Bearer <token>'；/healthz 不需要鉴权。
 * 模拟节点只验证转发链路，不进行真实推理，也不模拟 KV Cache。
 */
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
    proxy.handle(gw::fromDroplet(*ctx.request()), sink);
  };
  auto management = [&](http::HttpContext& ctx) {
    gw::DropletResponseSink sink(ctx);
    control.handle(gw::fromDroplet(*ctx.request()), sink);
  };
  routes->post("/v1/completions", inference);
  routes->post("/v1/chat/completions", inference);
  const auto& prefix = cfg->registry.api_prefix;
  routes->get("/healthz", management);
  routes->get(prefix, management);
  routes->post(prefix + "/register", management);
  routes->post(prefix + "/:id/heartbeat", management);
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
