#include <chrono>
#include <csignal>
#include <cstdint>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include <unistd.h>

#include <droplet/http.h>
#include "droplet/logger/log.h"

namespace {

using droplet::Address;
using droplet::IOManager;
using droplet::IPAddress;
using droplet::http::HttpContext;
using droplet::http::HttpMethod;
using droplet::http::HttpServer;
using droplet::http::HttpStatus;

auto g_logger = DROPLET_LOG_ROOT();

void RegisterRoutes(const HttpServer::ptr& server) {
  auto router = server->getRouter();

  // FOCUSPOINT: 洋葱模型中间件——在 ctx.next() 前后分别记录请求耗时与响应状态。
  router->use([](HttpContext& ctx) {
    const auto start = std::chrono::steady_clock::now();
    ctx.next();
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start)
            .count();

    DROPLET_LOG_INFO(g_logger)
        << droplet::http::HttpMethodToString(ctx.request()->getMethod()) << ' '
        << ctx.request()->getPath() << " -> "
        << static_cast<int>(ctx.response()->getStatus()) << " (" << elapsed_ms
        << " ms" << (ctx.isStreamStarted() ? ", stream" : "") << ')';
  });

  // 首页：列出可用端点
  router->get("/", [](HttpContext& ctx) {
    ctx.text(HttpStatus::OK,
             "droplet HTTP/1.1 streaming server\n"
             "Endpoints:\n"
             "  GET  /hello?name=droplet\n"
             "  GET  /users/:id\n"
             "  POST /echo\n"
             "  GET  /stream\n"
             "  POST /v1/chat/completions\n");
  });

  // 普通文本响应 + Query 参数
  router->get("/hello", [](HttpContext& ctx) {
    const std::string name = ctx.request()->getParam("name", "world");
    ctx.text(HttpStatus::OK, "hello, " + name + "\n");
  });

  // 路径参数 + JSON 响应
  router->get("/users/:id", [](HttpContext& ctx) {
    const std::string id = ctx.param("id", "unknown");
    ctx.json(HttpStatus::OK,
             "{\"id\":\"" + id + "\",\"service\":\"droplet\"}\n");
  });

  // 回显请求体
  router->post("/echo", [](HttpContext& ctx) {
    ctx.text(HttpStatus::OK, ctx.request()->getBody());
  });

  // FOCUSPOINT: 流式 SSE 响应（模拟 LLM Token 逐帧推送）。
  // ::usleep 会被 hook 接管为协程定时挂起，不会阻塞 IOManager 工作线程。
  auto sse_handler = [](HttpContext& ctx) {
    if (!ctx.startStream(HttpStatus::OK, "text/event-stream; charset=utf-8")) {
      return;
    }

    const std::vector<std::string> tokens = {
        "Hello", " from", " droplet", " C++23", " streaming", " HTTP!"};
    for (std::size_t i = 0; i < tokens.size(); ++i) {
      const std::string chunk =
          "{\"index\":" + std::to_string(i) +
          ",\"delta\":{\"content\":\"" + tokens[i] + "\"}}";
      if (!ctx.writeSseData(chunk)) {
        // 下游已断开，立即停止生成。
        return;
      }
      ::usleep(120 * 1000);
    }

    if (ctx.writeSseData("[DONE]")) {
      (void)ctx.finishStream();
    }
  };

  router->get("/stream", sse_handler);
  router->post("/v1/chat/completions", sse_handler);
}

}  // namespace

// Usage:
//   ./bin/examples/http_server [host] [port]
// Example:
//   ./bin/examples/http_server 127.0.0.1 8080
//   curl http://127.0.0.1:8080/hello?name=droplet
//   curl -N http://127.0.0.1:8080/stream
int main(int argc, char** argv) {
  std::string host = "127.0.0.1";
  std::uint16_t port = 8080;

  if (argc >= 2) {
    host = argv[1];
  }
  if (argc >= 3) {
    try {
      const int parsed = std::stoi(argv[2]);
      if (parsed <= 0 || parsed > 65535) {
        std::cerr << "invalid port: " << argv[2] << '\n';
        return 1;
      }
      port = static_cast<std::uint16_t>(parsed);
    } catch (const std::exception&) {
      std::cerr << "invalid port: " << argv[2] << '\n';
      return 1;
    }
  }

  // 在启动调度线程前屏蔽 SIGINT / SIGTERM / SIGPIPE，由主线程 sigwait 统一优雅退出。
  sigset_t wait_set;
  sigemptyset(&wait_set);
  sigaddset(&wait_set, SIGINT);
  sigaddset(&wait_set, SIGTERM);
  sigaddset(&wait_set, SIGPIPE);
  if (pthread_sigmask(SIG_BLOCK, &wait_set, nullptr) != 0) {
    std::cerr << "pthread_sigmask failed\n";
    return 1;
  }

  Address::ptr addr = IPAddress::Create(host.c_str(), port);
  if (!addr) {
    std::cerr << "failed to create address for " << host << ':' << port << '\n';
    return 1;
  }

  // IOManager 构造时自动启动工作线程并开启 hook，无需手动调用 start()。
  IOManager io_worker(2, false, "http_io");
  IOManager accept_worker(1, false, "http_accept");

  auto server = std::make_shared<HttpServer>(true, &io_worker, &io_worker,
                                             &accept_worker);
  server->setName("droplet-http-example");
  RegisterRoutes(server);

  if (!server->bind(addr)) {
    std::cerr << "failed to bind " << addr->toString() << '\n';
    return 1;
  }

  if (!server->start()) {
    std::cerr << "failed to start HttpServer\n";
    return 1;
  }

  std::cout << "HttpServer listening on http://" << addr->toString() << '\n'
            << "Try:\n"
            << "  curl http://" << addr->toString() << "/hello?name=droplet\n"
            << "  curl http://" << addr->toString() << "/users/42\n"
            << "  curl -X POST http://" << addr->toString()
            << "/echo -d 'hello'\n"
            << "  curl -N http://" << addr->toString() << "/stream\n"
            << "Press Ctrl+C to stop.\n";

  int sig = 0;
  while (sigwait(&wait_set, &sig) == 0) {
    if (sig == SIGINT || sig == SIGTERM) {
      break;
    }
  }

  std::cout << "\nShutting down HttpServer...\n";
  server->stop();
  io_worker.stop();
  accept_worker.stop();
  return 0;
}
