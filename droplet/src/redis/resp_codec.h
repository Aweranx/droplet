#pragma once

#include <droplet/redis/redis_error.h>
#include <droplet/redis/redis_value.h>

#include <cstddef>
#include <span>
#include <string>
#include <string_view>

namespace droplet::redis::detail {

enum class DecodeStatus {
  COMPLETE,
  INCOMPLETE,
  ERROR,
};

struct DecodeResult {
  DecodeStatus status{DecodeStatus::INCOMPLETE};
  std::size_t consumed{0};
  RedisValue value{};
  std::string error_message;
};

/** @brief 将命令参数数组编码为 RESP2 Array 帧。 */
[[nodiscard]] std::string EncodeCommand(std::span<const std::string_view> args);

/** @brief 增量解码单条 RESP2 响应；半包时返回 INCOMPLETE 且 consumed == 0。 */
[[nodiscard]] DecodeResult DecodeValue(std::string_view data);

}  // namespace droplet::redis::detail
