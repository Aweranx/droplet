#include <droplet/stream/stream.h>

namespace droplet {

IoResult Stream::readFixSize(void* buffer, std::size_t length) {
  if (buffer == nullptr && length != 0) {
    return std::unexpected(std::make_error_code(std::errc::invalid_argument));
  }
  std::size_t offset = 0;
  while (offset < length) {
    const IoResult result =
        read(static_cast<char*>(buffer) + offset, length - offset);
    if (!result) {
      return result;
    }
    if (*result == 0) {
      return std::size_t{0};
    }
    offset += *result;
  }
  return length;
}

IoResult Stream::readFixSize(ByteArray::ptr buffer, std::size_t length) {
  if (!buffer && length != 0) {
    return std::unexpected(std::make_error_code(std::errc::invalid_argument));
  }
  std::size_t offset = 0;
  while (offset < length) {
    const IoResult result = read(buffer, length - offset);
    if (!result) {
      return result;
    }
    if (*result == 0) {
      return std::size_t{0};
    }
    offset += *result;
  }
  return length;
}

IoResult Stream::writeFixSize(const void* buffer, std::size_t length) {
  if (buffer == nullptr && length != 0) {
    return std::unexpected(std::make_error_code(std::errc::invalid_argument));
  }
  std::size_t offset = 0;
  while (offset < length) {
    const IoResult result =
        write(static_cast<const char*>(buffer) + offset, length - offset);
    if (!result) {
      return result;
    }
    if (*result == 0) {
      return std::size_t{0};
    }
    offset += *result;
  }
  return length;
}

IoResult Stream::writeFixSize(ByteArray::ptr buffer, std::size_t length) {
  if (!buffer && length != 0) {
    return std::unexpected(std::make_error_code(std::errc::invalid_argument));
  }
  std::size_t offset = 0;
  while (offset < length) {
    const IoResult result = write(buffer, length - offset);
    if (!result) {
      return result;
    }
    if (*result == 0) {
      return std::size_t{0};
    }
    offset += *result;
  }
  return length;
}

}  // namespace droplet
