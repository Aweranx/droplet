#ifndef DROPLET_SRC_REDIS_RESP_CODEC_H_
#define DROPLET_SRC_REDIS_RESP_CODEC_H_

#include <droplet/redis/value.h>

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
  Value value;
  std::size_t consumed{0};
  std::string error_message;
};

// 将命令参数编码为 RESP2 Array of Bulk Strings: *<argc>\r\n$<len>\r\n<arg>\r\n...
std::string EncodeCommand(std::span<const std::string_view> args);

// 增量解码单条 RESP2 响应；数据不足时返回 INCOMPLETE
DecodeResult DecodeValue(std::string_view input);

}  // namespace droplet::redis::detail

#endif  // DROPLET_SRC_REDIS_RESP_CODEC_H_
