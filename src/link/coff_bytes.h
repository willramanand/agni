#ifndef AGNI_SRC_LINK_COFF_BYTES_H_
#define AGNI_SRC_LINK_COFF_BYTES_H_

#include <cstdint>

namespace Agni {

namespace link_internal {
inline std::uint16_t ReadLe16(const unsigned char* p) {
  return static_cast<std::uint16_t>(static_cast<std::uint16_t>(p[0]) |
                                    (static_cast<std::uint16_t>(p[1]) << 8U));
}

inline std::uint32_t ReadLe32(const unsigned char* p) {
  return static_cast<std::uint32_t>(p[0]) |
         (static_cast<std::uint32_t>(p[1]) << 8U) |
         (static_cast<std::uint32_t>(p[2]) << 16U) |
         (static_cast<std::uint32_t>(p[3]) << 24U);
}
}  // namespace link_internal

}  // namespace Agni

#endif  // AGNI_SRC_LINK_COFF_BYTES_H_
