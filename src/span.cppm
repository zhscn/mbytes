export module mbytes:span;

import std;

namespace mbytes {
export using byte_span = std::span<const std::byte>;
export using mutable_byte_span = std::span<std::byte>;

export template <class R>
concept byte_range =
    std::ranges::contiguous_range<R> && std::ranges::sized_range<R> &&
    std::ranges::borrowed_range<R> &&
    !std::is_volatile_v<
        std::remove_reference_t<std::ranges::range_reference_t<R>>> &&
    (std::same_as<std::ranges::range_value_t<R>, std::byte> ||
     std::same_as<std::ranges::range_value_t<R>, char> ||
     std::same_as<std::ranges::range_value_t<R>, unsigned char> ||
     std::same_as<std::ranges::range_value_t<R>, signed char> ||
     std::same_as<std::ranges::range_value_t<R>, char8_t>);

export template <byte_range R> [[nodiscard]] byte_span as_byte_span(R &&data) {
  return std::as_bytes(std::span{data});
}
} // namespace mbytes
