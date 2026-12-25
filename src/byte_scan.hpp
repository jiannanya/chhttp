#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace chhttp::detail {

inline bool invalid_url_bytes(std::string_view value) noexcept {
#if defined(__aarch64__) && defined(__ARM_NEON)
  while (value.size() >= 16) {
    const auto bytes = vld1q_u8(reinterpret_cast<const std::uint8_t *>(value.data()));
    const auto bad = vorrq_u8(vcleq_u8(bytes, vdupq_n_u8(0x20)),
                             vceqq_u8(bytes, vdupq_n_u8(0x7f)));
    if (vmaxvq_u8(bad)) return true;
    value.remove_prefix(16);
  }
#endif
  for (const unsigned char ch : value)
    if (ch <= 0x20 || ch == 0x7f) return true;
  return false;
}

// Return the first of two ASCII delimiters. Every load stays within the view.
template <char First, char Second>
std::size_t find_byte_pair(std::string_view bytes) noexcept {
  constexpr std::uint64_t ones = 0x0101010101010101ull;
  constexpr std::uint64_t highs = 0x8080808080808080ull;
  std::size_t offset = 0;
#if defined(__aarch64__) && defined(__ARM_NEON)
  while (bytes.size() - offset >= 16) {
    const auto chars = vld1q_u8(
        reinterpret_cast<const std::uint8_t *>(bytes.data() + offset));
    const auto ends = vorrq_u8(vceqq_u8(chars, vdupq_n_u8(First)),
                               vceqq_u8(chars, vdupq_n_u8(Second)));
    if constexpr (std::endian::native == std::endian::little) {
      // Narrow each matching byte to four bits, in input order.
      const auto nibbles = vshrn_n_u16(vreinterpretq_u16_u8(ends), 4);
      const auto mask = vget_lane_u64(vreinterpret_u64_u8(nibbles), 0);
      if (mask) return offset + std::countr_zero(mask) / 4;
    } else if (vmaxvq_u8(ends)) {
      break;
    }
    offset += 16;
  }
#endif
  for (; bytes.size() - offset >= 8; offset += 8) {
    std::uint64_t word;
    std::memcpy(&word, bytes.data() + offset, sizeof(word));
    const auto first = word ^ (ones * First);
    const auto second = word ^ (ones * Second);
    if (((first - ones) & ~first & highs) || ((second - ones) & ~second & highs)) break;
  }
  // Locate the first delimiter in the matching word, or inspect the short tail.
  for (; offset < bytes.size(); ++offset)
    if (bytes[offset] == First || bytes[offset] == Second) return offset;
  return std::string_view::npos;
}

} // namespace chhttp::detail
