#pragma once

#include <cstdint>
#include <string>
#include <variant>
#include <vector>

namespace droplet::redis {

enum class RedisValueType {
  NIL,
  SIMPLE_STRING,
  ERROR,
  INTEGER,
  BULK_STRING,
  ARRAY,
};

struct RedisValue {
  using Array = std::vector<RedisValue>;

  RedisValueType type{RedisValueType::NIL};
  std::variant<std::monostate, std::int64_t, std::string, Array> payload{};

  static RedisValue MakeNil() { return {}; }
  static RedisValue MakeSimpleString(std::string s) {
    return {RedisValueType::SIMPLE_STRING, std::move(s)};
  }
  static RedisValue MakeError(std::string s) {
    return {RedisValueType::ERROR, std::move(s)};
  }
  static RedisValue MakeInteger(std::int64_t v) {
    return {RedisValueType::INTEGER, v};
  }
  static RedisValue MakeBulkString(std::string s) {
    return {RedisValueType::BULK_STRING, std::move(s)};
  }
  static RedisValue MakeArray(Array arr) {
    return {RedisValueType::ARRAY, std::move(arr)};
  }

  [[nodiscard]] bool isNil() const noexcept {
    return type == RedisValueType::NIL;
  }
  [[nodiscard]] bool isError() const noexcept {
    return type == RedisValueType::ERROR;
  }
  [[nodiscard]] bool isInteger() const noexcept {
    return type == RedisValueType::INTEGER;
  }
  [[nodiscard]] bool isString() const noexcept {
    return type == RedisValueType::SIMPLE_STRING ||
           type == RedisValueType::BULK_STRING;
  }
  [[nodiscard]] bool isArray() const noexcept {
    return type == RedisValueType::ARRAY;
  }

  [[nodiscard]] std::int64_t asInteger() const {
    return std::get<std::int64_t>(payload);
  }
  [[nodiscard]] const std::string& asString() const {
    return std::get<std::string>(payload);
  }
  [[nodiscard]] const Array& asArray() const {
    return std::get<Array>(payload);
  }
};

}  // namespace droplet::redis
