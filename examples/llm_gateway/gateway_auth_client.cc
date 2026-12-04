#include <future>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>

#include <droplet/http.h>
#include <rapidjson/document.h>
#include <droplet/scheduler/iomanager.h>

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

std::string ExtractJsonStringField(std::string_view json,
                                   std::string_view key) {
  const std::string needle = "\"" + std::string(key) + "\":\"";
  const std::size_t pos = json.find(needle);
  if (pos == std::string_view::npos) {
    return {};
  }
  const std::size_t start = pos + needle.size();
  const std::size_t end = json.find('"', start);
  if (end == std::string_view::npos) {
    return {};
  }
  return std::string(json.substr(start, end - start));
}

int RunAuthFlow(const std::string& origin, const std::string& username,
                const std::string& password, const std::string& model,
                const std::string& preset_api_key) {
  const HttpMap json_headers{{"Content-Type", "application/json"}};

  // 1. 未携带 Token 访问受保护的 /v1/models，验证网关返回 401
  std::cout << "[1] GET " << origin << "/v1/models (no token)\n";
  if (auto unauth = HttpConnection::DoGet(origin + "/v1/models", 5000);
      unauth && unauth->success() && unauth->response) {
    std::cout << "    status=" << static_cast<int>(unauth->response->getStatus())
              << " body=" << unauth->response->getBody() << '\n';
  } else {
    std::cerr << "    request failed: "
              << (unauth ? unauth->toString() : "null") << '\n';
    return 1;
  }

  std::string token = preset_api_key;
  if (token.empty()) {
    const std::string cred_body = "{\"username\":\"" + username +
                                  "\",\"password\":\"" + password + "\"}";

    // 2. 注册（已存在返回 409 时直接继续登录）
    std::cout << "[2] POST " << origin << "/v1/auth/register\n";
    if (auto reg = HttpConnection::DoPost(origin + "/v1/auth/register", 5000,
                                          json_headers, cred_body);
        reg && reg->success() && reg->response) {
      std::cout << "    status=" << static_cast<int>(reg->response->getStatus())
                << " body=" << reg->response->getBody() << '\n';
    } else {
      std::cerr << "    register failed: " << (reg ? reg->toString() : "null")
                << '\n';
      return 1;
    }

    // 3. 登录并获取最新轮换的 Bearer Token
    std::cout << "[3] POST " << origin << "/v1/auth/login\n";
    auto login = HttpConnection::DoPost(origin + "/v1/auth/login", 5000,
                                        json_headers, cred_body);
    if (!login || !login->success() || !login->response ||
        static_cast<int>(login->response->getStatus()) != 200) {
      std::cerr << "    login failed: "
                << (login ? login->toString() : "null") << '\n';
      return 1;
    }
    token = ExtractJsonStringField(login->response->getBody(), "token");
    std::cout << "    status=200 token=" << token << '\n';
    if (token.empty()) {
      std::cerr << "    failed to extract token from login response\n";
      return 1;
    }
  } else {
    std::cout << "[2] Using provided API key directly (skipping register/login)\n";
  }

  // 4. 携带 Bearer Token 访问 /v1/models
  std::cout << "[4] GET " << origin << "/v1/models (with Bearer token)\n";
  const HttpMap auth_headers{{"Authorization", "Bearer " + token}};
  auto models =
      HttpConnection::DoGet(origin + "/v1/models", 5000, auth_headers);
  if (!models || !models->success() || !models->response) {
    std::cerr << "    authorized /v1/models failed: "
              << (models ? models->toString() : "null") << '\n';
    return 1;
  }
  std::cout << "    status=" << static_cast<int>(models->response->getStatus())
            << " body=" << models->response->getBody() << '\n';

  if (model.empty()) {
    return 0;
  }

  // 5. 可选：携带 Bearer Token + X-Conversation-Id 发起一次流式 SSE 对话
  std::cout << "[5] POST " << origin << "/v1/chat/completions (model=" << model
            << ", stream=true)\n";
  auto uri = Uri::Create(origin);
  if (!uri || uri->getHost().empty()) {
    std::cerr << "    invalid origin: " << origin << '\n';
    return 1;
  }
  auto pool =
      HttpConnectionPool::Create(origin, uri->getHost(), 2, 60000, 100);
  if (!pool) {
    std::cerr << "    failed to create connection pool\n";
    return 1;
  }

  auto req = std::make_shared<HttpRequest>(0x11, false);
  req->setMethod(HttpMethod::POST);
  req->setPath("/v1/chat/completions");
  req->setHeader("Host", uri->getHost());
  req->setHeader("Authorization", "Bearer " + token);
  req->setHeader("Content-Type", "application/json");
  req->setHeader("Accept", "text/event-stream");
  req->setHeader("X-Conversation-Id", "auth-example-conv-1");
  req->setBody("{\"model\":\"" + model +
               "\",\"stream\":true,\"max_tokens\":256,"
               "\"messages\":[{\"role\":\"user\",\"content\":\"Hi!\"}]}");

  HttpTimeouts timeouts{3000, 30000, 30000};
  HttpStreamResponse::ptr stream = pool->sendStream(req, timeouts);
  if (!stream || !stream->header()) {
    std::cerr << "    stream request failed\n";
    return 1;
  }
  std::cout << "    status=" << static_cast<int>(stream->status()) << '\n';
  std::string sse_buf;
  std::string reasoning;
  std::string answer;
  std::string chunk;

  auto consume_line = [&](std::string_view line) {
    if (!line.empty() && line.back() == '\r') {
      line.remove_suffix(1);
    }
    if (!line.starts_with("data:")) {
      return;
    }
    line.remove_prefix(5);
    while (!line.empty() && line.front() == ' ') {
      line.remove_prefix(1);
    }
    if (line.empty() || line == "[DONE]") {
      return;
    }
    rapidjson::Document doc;
    doc.Parse(line.data(), line.size());
    if (doc.HasParseError() || !doc.IsObject() || !doc.HasMember("choices") ||
        !doc["choices"].IsArray() || doc["choices"].Empty()) {
      return;
    }
    const auto& choice = doc["choices"][0];
    if (!choice.IsObject() || !choice.HasMember("delta") ||
        !choice["delta"].IsObject()) {
      return;
    }
    const auto& delta = choice["delta"];
    if (delta.HasMember("reasoning_content") &&
        delta["reasoning_content"].IsString()) {
      reasoning.append(delta["reasoning_content"].GetString(),
                       delta["reasoning_content"].GetStringLength());
    }
    if (delta.HasMember("content") && delta["content"].IsString()) {
      answer.append(delta["content"].GetString(),
                    delta["content"].GetStringLength());
    }
  };

  while (stream->readChunk(chunk)) {
    std::cout << chunk << std::flush;
    sse_buf.append(chunk);
    std::size_t nl = 0;
    while ((nl = sse_buf.find('\n')) != std::string::npos) {
      consume_line(std::string_view(sse_buf.data(), nl));
      sse_buf.erase(0, nl + 1);
    }
  }
  if (!sse_buf.empty()) {
    consume_line(sse_buf);
  }

  std::cout << "\n========== Collected Output ==========\n";
  if (!reasoning.empty()) {
    std::cout << "[Thinking]\n" << reasoning << "\n\n";
  }
  std::cout << "[Reply]\n" << answer << "\n======================================\n";
  return stream->hasError() ? 1 : 0;
}

}  // namespace

// Usage:
//   ./bin/examples/gateway_auth_client [gateway_origin] [username] [password] [model]
//   ./bin/examples/gateway_auth_client [gateway_origin] --api-key <sk-...> [model]
// Example:
//   ./bin/examples/gateway_auth_client http://127.0.0.1:8943 demo pass1234
//   ./bin/examples/gateway_auth_client http://127.0.0.1:8943 --api-key sk-... qwen3-0.6b
int main(int argc, char** argv) {
  std::string origin = argc >= 2 ? argv[1] : "http://127.0.0.1:8943";
  while (!origin.empty() && origin.back() == '/') {
    origin.pop_back();
  }
  std::string username = "demo_user";
  std::string password = "pass1234";
  std::string model;
  std::string api_key;

  if (argc >= 4 && std::string_view(argv[2]) == "--api-key") {
    api_key = argv[3];
    if (argc >= 5) model = argv[4];
  } else {
    if (argc >= 3) username = argv[2];
    if (argc >= 4) password = argv[3];
    if (argc >= 5) model = argv[4];
  }

  IOManager io(1, false, "gw_auth_client");
  std::promise<int> done;
  auto fut = done.get_future();

  io.addTask([&]() {
    done.set_value(RunAuthFlow(origin, username, password, model, api_key));
  });

  const int rc = fut.get();
  io.stop();
  return rc;
}
