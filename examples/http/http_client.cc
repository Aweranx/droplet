#include <future>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>

#include <droplet/http.h>
#include "droplet/scheduler/iomanager.h"

namespace {

using droplet::IOManager;
using droplet::Uri;
using droplet::http::HttpConnection;
using droplet::http::HttpConnectionPool;
using droplet::http::HttpMap;
using droplet::http::HttpMethod;
using droplet::http::HttpRequest;
using droplet::http::HttpResult;
using droplet::http::HttpStreamResponse;
using droplet::http::HttpTimeouts;

void PrintUsage(const char* prog) {
  std::cerr << "Usage:\n"
            << "  " << prog << " <url>\n"
            << "  " << prog << " <url> --post <body>\n"
            << "  " << prog << " <url> --stream [--post <body>]\n"
            << "Example:\n"
            << "  " << prog << " http://127.0.0.1:8080/hello?name=droplet\n"
            << "  " << prog << " http://127.0.0.1:8080/stream --stream\n"
            << "  " << prog
            << " http://127.0.0.1:8080/v1/chat/completions --stream --post "
               "'{\"stream\":true}'\n";
}

int RunUnaryRequest(const std::string& url, bool is_post,
                    const std::string& body) {
  HttpMap headers;
  if (is_post) {
    headers["Content-Type"] = "text/plain; charset=utf-8";
  }

  HttpResult::ptr result = is_post
                               ? HttpConnection::DoPost(url, 5000, headers, body)
                               : HttpConnection::DoGet(url, 5000, headers);
  if (!result) {
    std::cerr << "request failed: null result\n";
    return 1;
  }

  if (!result->success() || !result->response) {
    std::cerr << "request failed: " << result->toString() << '\n';
    return 1;
  }

  std::cout << "HTTP/1.1 " << static_cast<int>(result->response->getStatus())
            << ' ' << result->response->getReason() << '\n';
  for (const auto& [key, value] : result->response->getHeaders()) {
    std::cout << key << ": " << value << '\n';
  }
  std::cout << '\n' << result->response->getBody();
  if (!result->response->getBody().empty() &&
      result->response->getBody().back() != '\n') {
    std::cout << '\n';
  }
  return 0;
}

// FOCUSPOINT: 两段式流式消费（HttpConnectionPool::sendStream + readChunk）。
// 收到响应头后立即返回句柄，随后每到达一个 chunk 就实时输出，避免整包缓冲。
int RunStreamRequest(const std::string& url, bool is_post,
                     const std::string& body) {
  Uri::ptr uri = Uri::Create(url);
  if (!uri || uri->getHost().empty()) {
    std::cerr << "invalid url: " << url << '\n';
    return 1;
  }

  const std::string scheme =
      uri->getScheme().empty() ? "http" : uri->getScheme();
  const std::string origin =
      scheme + "://" + uri->getHost() + ":" + std::to_string(uri->getPort());
  auto pool = HttpConnectionPool::Create(origin, uri->getHost(), 4, 60000, 100);
  if (!pool) {
    std::cerr << "failed to create connection pool for " << origin << '\n';
    return 1;
  }

  auto req = std::make_shared<HttpRequest>(0x11, false);
  req->setMethod(is_post ? HttpMethod::POST : HttpMethod::GET);
  req->setPath(uri->getPath().empty() ? "/" : uri->getPath());
  req->setQuery(uri->getQuery());
  req->setFragment(uri->getFragment());
  req->setHeader("Host", uri->getHost());
  req->setHeader("Accept", "text/event-stream");
  req->setHeader("Connection", "keep-alive");
  if (is_post) {
    req->setHeader("Content-Type", "application/json; charset=utf-8");
    req->setBody(body);
  }

  HttpTimeouts timeouts;
  timeouts.connect_ms = 3000;
  timeouts.header_ms = 10000;
  timeouts.body_idle_ms = 10000;

  HttpStreamResponse::ptr stream = pool->sendStream(req, timeouts);
  if (!stream || !stream->header()) {
    std::cerr << "stream request failed\n";
    return 1;
  }

  std::cout << "HTTP/1.1 " << static_cast<int>(stream->status()) << ' '
            << stream->header()->getReason() << '\n';
  for (const auto& [key, value] : stream->header()->getHeaders()) {
    std::cout << key << ": " << value << '\n';
  }
  std::cout << '\n' << std::flush;

  std::string chunk;
  while (stream->readChunk(chunk)) {
    std::cout << chunk << std::flush;
  }

  if (stream->hasError()) {
    std::cerr << "\nstream error: " << stream->getErrorMessage() << '\n';
    return 1;
  }
  return 0;
}

}  // namespace

// Usage:
//   ./bin/examples/http_client <url> [--stream] [--post <body>]
// Example:
//   ./bin/examples/http_client 'http://127.0.0.1:8080/hello?name=droplet'
//   ./bin/examples/http_client 'http://127.0.0.1:8080/echo' --post 'ping-pong'
//   ./bin/examples/http_client 'http://127.0.0.1:8080/stream' --stream
int main(int argc, char** argv) {
  if (argc < 2) {
    PrintUsage(argv[0]);
    return 1;
  }

  const std::string url = argv[1];
  bool is_post = false;
  bool is_stream = false;
  std::string body;

  for (int i = 2; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg == "--stream") {
      is_stream = true;
    } else if (arg == "--post") {
      if (i + 1 >= argc) {
        std::cerr << "--post requires a body argument\n";
        PrintUsage(argv[0]);
        return 1;
      }
      is_post = true;
      body = argv[++i];
    } else {
      std::cerr << "unknown argument: " << arg << '\n';
      PrintUsage(argv[0]);
      return 1;
    }
  }

  // IOManager 构造时自动启动工作线程并开启 hook，使用 addTask 投递协程任务。
  IOManager io(1, false, "http_client");

  std::promise<int> done;
  auto future = done.get_future();

  io.addTask([&]() {
    const int rc = is_stream ? RunStreamRequest(url, is_post, body)
                             : RunUnaryRequest(url, is_post, body);
    done.set_value(rc);
  });

  const int rc = future.get();
  io.stop();
  return rc;
}
