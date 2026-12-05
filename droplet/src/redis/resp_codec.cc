#include "redis/resp_codec.h"

#include <charconv>
#include <limits>

namespace droplet::redis::detail {

namespace {

constexpr std::size_t kMaxNestingDepth = 32;

bool ParseInt64(std::string_view sv, std::int64_t& out) noexcept {
  if (sv.empty()) return false;
  const char* begin = sv.data();
  const char* end = sv.data() + sv.size();
  auto [ptr, ec] = std::from_chars(begin, end, out);
  return ec == std::errc{} && ptr == end;
}

DecodeResult DecodeImpl(std::string_view input, std::size_t depth) {
  if (depth > kMaxNestingDepth) {
    return {DecodeStatus::ERROR, {}, 0, "RESP nesting depth exceeded"};
  }
  if (input.empty()) {
    return {DecodeStatus::INCOMPLETE, {}, 0, {}};
  }

  const char prefix = input[0];
  const std::size_t crlf = input.find("\r\n", 1);
  if (crlf == std::string_view::npos) {
    return {DecodeStatus::INCOMPLETE, {}, 0, {}};
  }
  const std::string_view line = input.substr(1, crlf - 1);
  const std::size_t next_pos = crlf + 2;

  switch (prefix) {
    case '+':
      return {DecodeStatus::COMPLETE, Value::SimpleString(std::string(line)),
              next_pos, {}};
    case '-':
      return {DecodeStatus::COMPLETE, Value::Error(std::string(line)),
              next_pos, {}};
    case ':': {
      std::int64_t num = 0;
      if (!ParseInt64(line, num)) {
        return {DecodeStatus::ERROR, {}, 0, "invalid RESP integer"};
      }
      return {DecodeStatus::COMPLETE, Value::Integer(num), next_pos, {}};
    }
    case '$': {
      std::int64_t len = 0;
      if (!ParseInt64(line, len) || len < -1) {
        return {DecodeStatus::ERROR, {}, 0, "invalid RESP bulk length"};
      }
      if (len == -1) {
        return {DecodeStatus::COMPLETE, Value::Nil(), next_pos, {}};
      }
      const auto ulen = static_cast<std::size_t>(len);
      if (input.size() < next_pos + ulen + 2) {
        return {DecodeStatus::INCOMPLETE, {}, 0, {}};
      }
      if (input[next_pos + ulen] != '\r' || input[next_pos + ulen + 1] != '\n') {
        return {DecodeStatus::ERROR, {}, 0, "missing CRLF after bulk payload"};
      }
      return {DecodeStatus::COMPLETE,
              Value::BulkString(std::string(input.substr(next_pos, ulen))),
              next_pos + ulen + 2,
              {}};
    }
    case '*': {
      std::int64_t count = 0;
      if (!ParseInt64(line, count) || count < -1) {
        return {DecodeStatus::ERROR, {}, 0, "invalid RESP array length"};
      }
      if (count == -1) {
        return {DecodeStatus::COMPLETE, Value::Nil(), next_pos, {}};
      }
      Value::Array arr;
      arr.reserve(static_cast<std::size_t>(count));
      std::size_t offset = next_pos;
      for (std::int64_t i = 0; i < count; ++i) {
        auto elem = DecodeImpl(input.substr(offset), depth + 1);
        if (elem.status != DecodeStatus::COMPLETE) {
          return elem;
        }
        offset += elem.consumed;
        arr.push_back(std::move(elem.value));
      }
      return {DecodeStatus::COMPLETE, Value::FromArray(std::move(arr)), offset,
              {}};
    }
    default:
      return {DecodeStatus::ERROR, {}, 0, "unknown RESP type prefix"};
  }
}

}  // namespace

std::string EncodeCommand(std::span<const std::string_view> args) {
  std::size_t reserve_bytes = 16;
  for (auto arg : args) reserve_bytes += arg.size() + 16;

  std::string out;
  out.reserve(reserve_bytes);
  out.push_back('*');
  out.append(std::to_string(args.size()));
  out.append("\r\n");
  for (auto arg : args) {
    out.push_back('$');
    out.append(std::to_string(arg.size()));
    out.append("\r\n");
    out.append(arg.data(), arg.size());
    out.append("\r\n");
  }
  return out;
}

DecodeResult DecodeValue(std::string_view input) { return DecodeImpl(input, 0); }

}  // namespace droplet::redis::detail
