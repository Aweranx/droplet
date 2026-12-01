#pragma once

#include <droplet/export.h>
#include <droplet/stream/bytearray.h>

#include <cstddef>
#include <memory>

namespace droplet {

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

  virtual int read(void* buffer, std::size_t length) = 0;
  virtual int read(ByteArray::ptr buffer, std::size_t length) = 0;
  virtual int write(const void* buffer, std::size_t length) = 0;
  virtual int write(ByteArray::ptr buffer, std::size_t length) = 0;

  /** @brief 循环读，直到读满 length 字节，或遇到对端关闭(0)/错误(<0)。 */
  virtual int readFixSize(void* buffer, std::size_t length);
  virtual int readFixSize(ByteArray::ptr buffer, std::size_t length);
  /** @brief 循环写，直到写完 length 字节，或遇到对端关闭(0)/错误(<0)。 */
  virtual int writeFixSize(const void* buffer, std::size_t length);
  virtual int writeFixSize(ByteArray::ptr buffer, std::size_t length);

  virtual void close() = 0;
};

}  // namespace droplet
