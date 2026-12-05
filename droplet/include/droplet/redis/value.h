#ifndef DROPLET_REDIS_VALUE_H_
#define DROPLET_REDIS_VALUE_H_

#include <cstdint>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace droplet::redis {

// RESP2 响应值（二进制安全，支持 SimpleString / BulkString / Integer / Error / Array / Nil）
class Value {
 public:
  enum class Type {
    NIL,
    SIMPLE_STRING,
    BULK_STRING,
    INTEGER,
    ERROR,
    ARRAY,
  };

  using Array = std::vector<Value>;

  Value() = default;

  static Value Nil() { return {}; }

  static Value SimpleString(std::string s) {
    Value v;
    v.type_ = Type::SIMPLE_STRING;
    v.data_ = std::move(s);
    return v;
  }

  static Value BulkString(std::string s) {
    Value v;
    v.type_ = Type::BULK_STRING;
    v.data_ = std::move(s);
    return v;
  }

  static Value Integer(std::int64_t n) {
    Value v;
    v.type_ = Type::INTEGER;
    v.data_ = n;
    return v;
  }

  static Value Error(std::string msg) {
    Value v;
    v.type_ = Type::ERROR;
    v.data_ = std::move(msg);
    return v;
  }

  static Value FromArray(Array arr) {
    Value v;
    v.type_ = Type::ARRAY;
    v.data_ = std::move(arr);
    return v;
  }

  [[nodiscard]] Type type() const noexcept { return type_; }
  [[nodiscard]] bool isNil() const noexcept { return type_ == Type::NIL; }
  [[nodiscard]] bool isError() const noexcept { return type_ == Type::ERROR; }
  [[nodiscard]] bool isInteger() const noexcept { return type_ == Type::INTEGER; }
  [[nodiscard]] bool isArray() const noexcept { return type_ == Type::ARRAY; }
  [[nodiscard]] bool isString() const noexcept {
    return type_ == Type::SIMPLE_STRING || type_ == Type::BULK_STRING;
  }

  [[nodiscard]] const std::string& asString() const {
    return std::get<std::string>(data_);
  }
  [[nodiscard]] std::int64_t asInteger() const {
    return std::get<std::int64_t>(data_);
  }
  [[nodiscard]] const Array& asArray() const {
    return std::get<Array>(data_);
  }

 private:
  Type type_{Type::NIL};
  std::variant<std::monostate, std::int64_t, std::string, Array> data_{};
};

}  // namespace droplet::redis

#endif  // DROPLET_REDIS_VALUE_H_
