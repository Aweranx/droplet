#include "redis/resp_codec.h"

#include <charconv>

namespace droplet::redis::detail {
namespace {

constexpr std::size_t kMaxNestingDepth = 32;
constexpr std::size_t kMaxBulkBytes = 64 * 1024 * 1024;
constexpr std::size_t kMaxArrayElements = 1'000'000;

bool ParseInt64(std::string_view sv, std::int64_t& out) noexcept {
  if (sv.empty()) return false;
  const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), out);
  return ec == std::errc{} && ptr == sv.data() + sv.size();
}

DecodeResult DecodeImpl(std::string_view data, std::size_t depth) {
  if (depth > kMaxNestingDepth) {
    return {DecodeStatus::ERROR, 0, {}, "RESP nesting depth exceeded"};
  }
  if (data.empty()) {
    return {DecodeStatus::INCOMPLETE, 0, {}, {}};
  }

  const char prefix = data[0];
  const std::size_t crlf = data.find("\r\n", 1);
  if (crlf == std::string_view::npos) {
    return {DecodeStatus::INCOMPLETE, 0, {}, {}};
  }
  const std::string_view line = data.substr(1, crlf - 1);
  const std::size_t after_line = crlf + 2;

  switch (prefix) {
    case '+':
      return {DecodeStatus::COMPLETE, after_line,
              RedisValue::MakeSimpleString(std::string(line)), {}};
    case '-':
      return {DecodeStatus::COMPLETE, after_line,
              RedisValue::MakeError(std::string(line)), {}};
    case ':': {
      std::int64_t num = 0;
      if (!ParseInt64(line, num)) {
        return {DecodeStatus::ERROR, 0, {}, "invalid RESP integer"};
      }
      return {DecodeStatus::COMPLETE, after_line, RedisValue::MakeInteger(num),
              {}};
    }
    case '$': {
      std::int64_t len = 0;
      if (!ParseInt64(line, len) || len < -1) {
        return {DecodeStatus::ERROR, 0, {}, "invalid RESP bulk length"};
      }
      if (len == -1) {
        return {DecodeStatus::COMPLETE, after_line, RedisValue::MakeNil(), {}};
      }
      const auto ulen = static_cast<std::size_t>(len);
      if (ulen > kMaxBulkBytes) {
        return {DecodeStatus::ERROR, 0, {}, "RESP bulk string too large"};
      }
      if (data.size() < after_line + ulen + 2) {
        return {DecodeStatus::INCOMPLETE, 0, {}, {}};
      }
      if (data[after_line + ulen] != '\r' ||
          data[after_line + ulen + 1] != '\n') {
        return {DecodeStatus::ERROR, 0, {},
                "missing CRLF after RESP bulk payload"};
      }
      return {DecodeStatus::COMPLETE, after_line + ulen + 2,
              RedisValue::MakeBulkString(std::string(data.substr(after_line, ulen))),
              {}};
    }
    case '*': {
      std::int64_t count = 0;
      if (!ParseInt64(line, count) || count < -1) {
        return {DecodeStatus::ERROR, 0, {}, "invalid RESP array length"};
      }
      if (count == -1) {
        return {DecodeStatus::COMPLETE, after_line, RedisValue::MakeNil(), {}};
      }
      const auto ucount = static_cast<std::size_t>(count);
      if (ucount > kMaxArrayElements) {
        return {DecodeStatus::ERROR, 0, {}, "RESP array too large"};
      }
      RedisValue::Array items;
      items.reserve(ucount);
      std::size_t offset = after_line;
      for (std::size_t i = 0; i < ucount; ++i) {
        auto elem = DecodeImpl(data.substr(offset), depth + 1);
        if (elem.status != DecodeStatus::COMPLETE) {
          return elem;
        }
        offset += elem.consumed;
        items.push_back(std::move(elem.value));
      }
      return {DecodeStatus::COMPLETE, offset,
              RedisValue::MakeArray(std::move(items)), {}};
    }
    default:
      return {DecodeStatus::ERROR, 0, {},
              std::string("unknown RESP type prefix: ") + prefix};
  }
}

}  // namespace

std::string EncodeCommand(std::span<const std::string_view> args) {
  std::size_t estimated = 16;
  for (auto arg : args) estimated += arg.size() + 16;

  std::string out;
  out.reserve(estimated);
  out.push_back('*');
  out.append(std::to_string(args.size()));
  out.append("\r\n");
  for (auto arg : args) {
    out.push_back('$');
    out.append(std::to_string(arg.size()));
    out.append("\r\n");
    out.append(arg);
    out.append("\r\n");
  }
  return out;
}

DecodeResult DecodeValue(std::string_view data) { return DecodeImpl(data, 0); }

}  // namespace droplet::redis::detail
