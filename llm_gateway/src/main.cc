#include <csignal>
#include <cstdint>
#include <iostream>
#include <memory>
#include <string>

#include <droplet/http/http_server.h>
#include <droplet/http/router.h>
#include <droplet/scheduler/iomanager.h>
#include <droplet/socket/address.h>

int main(int argc, char** argv) {
  std::string host = "0.0.0.0";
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

  sigset_t wait_set;
  sigemptyset(&wait_set);
  sigaddset(&wait_set, SIGINT);
  sigaddset(&wait_set, SIGTERM);
  sigaddset(&wait_set, SIGPIPE);
  if (pthread_sigmask(SIG_BLOCK, &wait_set, nullptr) != 0) {
    std::cerr << "pthread_sigmask failed\n";
    return 1;
  }

  auto addr = droplet::IPAddress::Create(host.c_str(), port);
  if (!addr) {
    std::cerr << "failed to create address for " << host << ':' << port << '\n';
    return 1;
  }

  droplet::IOManager io_worker(4, false, "gw_io");
  droplet::IOManager accept_worker(1, false, "gw_accept");

  auto server = std::make_shared<droplet::http::HttpServer>(
      true, &io_worker, &io_worker, &accept_worker);
  server->setName("droplet-llm-gateway");

  auto router = server->getRouter();
  router->get("/healthz", [](droplet::http::HttpContext& ctx) {
    ctx.json(droplet::http::HttpStatus::OK, "{\"status\":\"ok\"}\n");
  });

  if (!server->bind(addr) || !server->start()) {
    std::cerr << "failed to bind/start llm_gateway on " << addr->toString()
              << '\n';
    return 1;
  }

  std::cout << "llm_gateway listening on http://" << addr->toString() << '\n';

  int sig = 0;
  while (sigwait(&wait_set, &sig) == 0) {
    if (sig == SIGINT || sig == SIGTERM) {
      break;
    }
  }

  server->stop();
  io_worker.stop();
  accept_worker.stop();
  return 0;
}
