#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace chhttp::detail {

// One table for the parser and outbound field-name validation.
constexpr std::array<bool, 256> make_token_character_table() {
  std::array<bool, 256> table{};
  constexpr std::string_view separators = "()<>@,;:\\\"/[]?={} \t";
  for (std::size_t code = 0; code < table.size(); ++code) {
    const auto ch = static_cast<char>(code);
    table[code] = code > 0x20 && code < 0x7f &&
                  separators.find(ch) == std::string_view::npos;
  }
  return table;
}

inline constexpr auto token_characters = make_token_character_table();

template <char Byte>
std::size_t count_byte(std::string_view bytes) noexcept {
  std::size_t total = 0;
#if defined(__aarch64__) && defined(__ARM_NEON)
  const auto *ptr = reinterpret_cast<const std::uint8_t *>(bytes.data());
  std::size_t blocks = bytes.size() / 16;
  while (blocks) {
    // An 8-bit lane can count 255 matches before being widened.
    const auto batch = (std::min)(blocks, std::size_t{255});
    auto counts = vdupq_n_u8(0);
    for (std::size_t i = 0; i < batch; ++i, ptr += 16)
      counts = vsubq_u8(counts, vceqq_u8(vld1q_u8(ptr), vdupq_n_u8(Byte)));
    total += vaddlvq_u8(counts);
    blocks -= batch;
  }
  bytes.remove_prefix(bytes.size() & ~std::size_t{15});
#else
  constexpr std::uint64_t one = 0x0101010101010101ull;
  constexpr std::uint64_t high = one * 0x80;
  while (bytes.size() >= 8) {
    std::uint64_t word;
    std::memcpy(&word, bytes.data(), sizeof(word));
    const auto diff = word ^ (static_cast<unsigned char>(Byte) * one);
    // Adding 127 sets the high bit of every nonzero low seven bits.
    const auto nonzero = ((diff & ~high) + one * 0x7f) | diff;
    total += std::popcount(~nonzero & high);
    bytes.remove_prefix(8);
  }
#endif
  return total + static_cast<std::size_t>(std::count(bytes.begin(), bytes.end(), Byte));
}

#if defined(__aarch64__) && defined(__ARM_NEON)
// On little-endian AArch64 this packs a vector comparison into four
// consecutive bits per byte, with the earliest bytes in the low bits.
inline std::uint64_t match_mask(uint8x16_t flags) noexcept {
  const auto nibbles = vshrn_n_u16(vreinterpretq_u16_u8(flags), 4);
  return vget_lane_u64(vreinterpret_u64_u8(nibbles), 0);
}

inline uint8x16_t invalid_value_bytes(const char *p) noexcept {
  const auto bytes = vld1q_u8(reinterpret_cast<const std::uint8_t *>(p));
  const auto controls = vbicq_u8(vcltq_u8(bytes, vdupq_n_u8(' ')),
                                  vceqq_u8(bytes, vdupq_n_u8('\t')));
  return vorrq_u8(controls, vceqq_u8(bytes, vdupq_n_u8(0x7f)));
}
#endif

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
      const auto mask = match_mask(ends);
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
