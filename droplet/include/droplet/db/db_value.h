#pragma once

#include <cstdint>
#include <string>
#include <variant>

namespace droplet::db {
using DbValue = std::variant<std::monostate, std::int64_t, std::uint64_t,
                             double, std::string>;
inline bool isNull(const DbValue& v) {
  return std::holds_alternative<std::monostate>(v);
}
template <typename T>
const T& as(const DbValue& v) {
  return std::get<T>(v);
}
}  // namespace droplet::db
