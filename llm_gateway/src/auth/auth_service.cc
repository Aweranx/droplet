#include "llm_gateway/auth/auth_service.h"

#include <rapidjson/document.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

#include <array>
#include <bit>
#include <random>

namespace llm_gateway {
namespace {
constexpr char digits[] = "0123456789abcdef";
std::string sha256(std::string data) {
  constexpr std::array<std::uint32_t, 64> constants{
      0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu,
      0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u,
      0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u,
      0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
      0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u,
      0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
      0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
      0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
      0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u,
      0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u, 0x1e376c08u,
      0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu,
      0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
      0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};
  std::array<std::uint32_t, 8> state{0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u,
                                     0xa54ff53au, 0x510e527fu, 0x9b05688cu,
                                     0x1f83d9abu, 0x5be0cd19u};
  const auto bits = static_cast<std::uint64_t>(data.size()) * 8;
  data.push_back(static_cast<char>(0x80));
  while (data.size() % 64 != 56) data.push_back(0);
  for (int shift = 56; shift >= 0; shift -= 8)
    data.push_back(static_cast<char>(bits >> shift));
  for (std::size_t pos = 0; pos < data.size(); pos += 64) {
    std::array<std::uint32_t, 64> words{};
    for (unsigned i = 0; i < 64; ++i)
      words[i / 4] =
          (words[i / 4] << 8) | static_cast<unsigned char>(data[pos + i]);
    for (unsigned i = 16; i < 64; ++i) {
      auto x = words[i - 15], y = words[i - 2];
      words[i] =
          words[i - 16] + (std::rotr(x, 7) ^ std::rotr(x, 18) ^ (x >> 3)) +
          words[i - 7] + (std::rotr(y, 17) ^ std::rotr(y, 19) ^ (y >> 10));
    }
    auto [a, b, c, d, e, f, g, h] = state;
    for (unsigned i = 0; i < 64; ++i) {
      auto t = h + (std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25)) +
               ((e & f) ^ (~e & g)) + constants[i] + words[i];
      auto u = (std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22)) +
               ((a & b) ^ (a & c) ^ (b & c));
      h = g;
      g = f;
      f = e;
      e = d + t;
      d = c;
      c = b;
      b = a;
      a = t + u;
    }
    const std::array work{a, b, c, d, e, f, g, h};
    for (unsigned i = 0; i < 8; ++i) state[i] += work[i];
  }
  std::string hex;
  for (auto word : state)
    for (int shift = 28; shift >= 0; shift -= 4)
      hex += digits[(word >> shift) & 15];
  return hex;
}

std::string randomToken() {
  std::random_device entropy;
  std::uniform_int_distribution<unsigned> byte(0, 255);
  std::string token;
  for (unsigned i = 0; i < 32; ++i) {
    auto value = byte(entropy);
    token += digits[value >> 4];
    token += digits[value & 15];
  }
  return token;
}
}  // namespace

std::string HashPassword(std::string_view salt, std::string_view password) {
  std::string input;
  input.reserve(salt.size() + password.size());
  input.append(salt);
  input.append(password);
  return sha256(input);
}

std::string HashApiKey(std::string_view raw_key) {
  return sha256(std::string(raw_key));
}

std::string GenerateApiKey() {
  return "sk-" + randomToken().substr(0, 48);
}

std::string FormatKeyPrefix(std::string_view raw_key) {
  const std::size_t keep = std::min<std::size_t>(raw_key.size(), 11);
  return std::string(raw_key.substr(0, keep)) + "...";
}

void AuthService::handle(const HttpRequestData& request,
                         ResponseSink& sink) const {
  if (request.method != "POST") {
    sink.sendJson(405, R"({"error":"POST required"})");
    return;
  }
  const bool registration = request.path == "/v1/auth/register";
  if (!registration && request.path != "/v1/auth/login") {
    sink.sendJson(404, R"({"error":"not found"})");
    return;
  }
  rapidjson::Document doc;
  doc.Parse<rapidjson::kParseValidateEncodingFlag>(request.body.data(),
                                                   request.body.size());
  auto field = [&](const char* key) -> std::string {
    if (doc.HasParseError() || !doc.IsObject() || !doc.HasMember(key) || !doc[key].IsString())
      return {};
    return {doc[key].GetString(), doc[key].GetStringLength()};
  };
  auto username = field("username"), password = field("password");
  if (request.body.contains('\0') || username.empty() ||
      username.size() > 128 || password.empty()) {
    sink.sendJson(400, R"({"error":"invalid credentials"})");
    return;
  }
  auto hash = sha256(salt_ + password);
  auto token = randomToken();
  if (registration) {
    auto user = store_.createUser(username, hash, token);
    if (!user) {
      if (user.error() == std::errc::file_exists)
        sink.sendJson(409, R"({"error":"user exists"})");
      else
        sink.sendJson(500, R"({"error":"user store unavailable"})");
      return;
    }
  } else {
    auto user = store_.findByUsername(username);
    if (!user) {
      sink.sendJson(500, R"({"error":"user store unavailable"})");
      return;
    }
    if (!*user || !(**user).active || (**user).password_hash != hash) {
      sink.sendJson(401, R"({"error":"unauthorized"})");
      return;
    }
    if (!store_.updateToken((**user).id, token)) {
      sink.sendJson(500, R"({"error":"user store unavailable"})");
      return;
    }
  }
  rapidjson::StringBuffer buffer;
  rapidjson::Writer<rapidjson::StringBuffer> out(buffer);
  out.StartObject();
  out.Key("username");
  out.String(username.data(), username.size());
  out.Key("token");
  out.String(token.data(), token.size());
  out.EndObject();
  sink.sendJson(registration ? 201 : 200, buffer.GetString());
}

std::expected<std::string, int> ClientAuthMiddleware::authenticate(
    const HttpRequestData& request) const {
  auto header = request.headers.find("Authorization");
  if (header != request.headers.end() &&
      header->second.starts_with("Bearer ")) {
    const auto secret = std::string_view(header->second).substr(7);
    if (secret.starts_with("sk-")) {
      auto user = store_.findUserByApiKeyHash(HashApiKey(secret));
      if (!user) return std::unexpected(500);
      if (*user && (**user).active)
        return "user-" + std::to_string((**user).id);
    } else if (!secret.empty()) {
      auto user = store_.findByToken(secret);
      if (!user) return std::unexpected(500);
      if (*user && (**user).active && (**user).api_token == secret)
        return "user-" + std::to_string((**user).id);
    }
  }
  return std::unexpected(401);
}

void ClientAuthMiddleware::operator()(const HttpRequestData& request,
                                      ResponseSink& sink,
                                      const Next& next) const {
  auto client = authenticate(request);
  if (client) {
    next();
    return;
  }
  if (client.error() == 500) {
    sink.sendJson(500, R"({"error":"user store unavailable"})");
  } else {
    sink.sendJson(401, R"({"error":"unauthorized"})");
  }
}
}  // namespace llm_gateway
