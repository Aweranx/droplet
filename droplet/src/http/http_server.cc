#include <droplet/http/http_server.h>

#include "http/http_session.h"
#include <droplet/logger/log.h>

#include <exception>
#include <mutex>
#include <utility>

namespace droplet::http {
namespace {

LoggerPtr HttpServerLogger() {
  static auto logger = GetLogger("system");
  return logger;
}

} // namespace

HttpServer::HttpServer(bool keep_alive, IOManager *worker, IOManager *io_worker,
                       IOManager *accept_worker)
    : TcpServer(worker, io_worker, accept_worker), keep_alive_(keep_alive),
      router_(std::make_shared<HttpRouter>()) {
  setType("http");
}

HttpRouter::ptr HttpServer::getRouter() const {
  std::shared_lock lock(router_mutex_);
  return router_;
}

void HttpServer::setRouter(HttpRouter::ptr router) {
  std::unique_lock lock(router_mutex_);
  router_ = router ? std::move(router) : std::make_shared<HttpRouter>();
}

void HttpServer::handleClient(Socket::ptr client) {
  auto session = std::make_shared<HttpSession>(std::move(client));
  while (session->isConnected()) {
    auto request = session->recvRequest();
    if (!request) {
      break;
    }

    auto response = request->createResponse();
    response->setHeader("Server", getName());
    const bool server_allows_keep_alive = isKeepAlive();
    response->setClose(request->isClose() || !server_allows_keep_alive);

    bool response_written = false;
    bool stream_incomplete = false;
    try {
      const auto router = getRouter();
      HttpContext ctx(request, response, session);
      router->dispatch(ctx);
      response_written = ctx.isResponseWritten();
      stream_incomplete = ctx.isStreamStarted() && !ctx.isStreamFinished();
    } catch (const std::exception &exception) {
      DROPLET_LOG_ERROR(HttpServerLogger())
          << "HTTP handler threw an exception: " << exception.what();
      if (!response_written) {
        response->setStatus(HttpStatus::INTERNAL_SERVER_ERROR);
        response->setBody("Internal Server Error");
      } else {
        stream_incomplete = true;
      }
    } catch (...) {
      DROPLET_LOG_ERROR(HttpServerLogger())
          << "HTTP handler threw an unknown exception";
      if (!response_written) {
        response->setStatus(HttpStatus::INTERNAL_SERVER_ERROR);
        response->setBody("Internal Server Error");
      } else {
        stream_incomplete = true;
      }
    }

    const bool close_after_response = stream_incomplete ||
        response->isClose() || request->isClose() || !server_allows_keep_alive;
    response->setClose(close_after_response);
    if (!response_written) {
      // HEAD 只发送与 GET 对应的响应头，不能把正文留在持久连接中污染下一条响应。
      if (request->getMethod() == HttpMethod::HEAD) {
        response->setBody({});
      }
      const auto sent = session->sendResponse(response);
      if (!sent || *sent == 0 || close_after_response) {
        break;
      }
    } else if (close_after_response) {
      break;
    }
  }
  session->close();
}

} // namespace droplet::http
