#pragma once

#include <droplet/export.h>
#include <droplet/stream/bytearray.h>

#include <cstddef>
#include <expected>
#include <memory>
#include <system_error>

namespace droplet {

/**
 * @brief 流式 I/O 操作结果（C++23 std::expected）。
 *
 * - 有值且 >0：实际读写的字节数；
 * - 有值且 ==0：对端正常关闭（EOF）或请求长度为 0；
 * - unexpected(std::error_code)：底层 I/O 或参数错误（不依赖全局 errno）。
 */
using IoResult = std::expected<std::size_t, std::error_code>;

/**
 * @brief 字节流的统一读写接口。
 *
 * 抽象底层传输载体（TCP Socket、TLS、文件、压缩流等），并在基类统一实现
 * readFixSize / writeFixSize 解决 TCP 短读/短写问题。
 */
class DROPLET_API Stream {
 public:
  using ptr = std::shared_ptr<Stream>;

  virtual ~Stream() = default;

  virtual IoResult read(void* buffer, std::size_t length) = 0;
  virtual IoResult read(ByteArray::ptr buffer, std::size_t length) = 0;
  virtual IoResult write(const void* buffer, std::size_t length) = 0;
  virtual IoResult write(ByteArray::ptr buffer, std::size_t length) = 0;

  /** @brief 循环读，直到读满 length 字节，或遇到对端关闭(0)/错误(unexpected)。 */
  virtual IoResult readFixSize(void* buffer, std::size_t length);
  virtual IoResult readFixSize(ByteArray::ptr buffer, std::size_t length);
  /** @brief 循环写，直到写完 length 字节，或遇到对端关闭(0)/错误(unexpected)。 */
  virtual IoResult writeFixSize(const void* buffer, std::size_t length);
  virtual IoResult writeFixSize(ByteArray::ptr buffer, std::size_t length);

  virtual void close() = 0;
};

}  // namespace droplet
