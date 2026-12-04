#pragma once
#include "llm_gateway/auth/user_store.h"
#include "llm_gateway/middleware/middleware.h"

namespace llm_gateway {

std::string HashPassword(std::string_view salt, std::string_view password);
std::string HashApiKey(std::string_view raw_key);
std::string GenerateApiKey();
std::string FormatKeyPrefix(std::string_view raw_key);

class AuthService {
 public:
  AuthService(UserStore& store, std::string salt)
      : store_(store), salt_(std::move(salt)) {}
  void handle(const HttpRequestData& request, ResponseSink& sink) const;

 private:
  UserStore& store_;
  std::string salt_;
};

class ClientAuthMiddleware {
 public:
  explicit ClientAuthMiddleware(UserStore& store) : store_(store) {}
  std::expected<std::string, int> authenticate(
      const HttpRequestData& request) const;
  void operator()(const HttpRequestData&, ResponseSink&, const Next&) const;

 private:
  UserStore& store_;
};
}  // namespace llm_gateway
