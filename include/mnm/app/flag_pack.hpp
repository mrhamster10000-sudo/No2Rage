#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace mnm {
// Read-only view of the embedded country flag bundle ("MNMFLAG1").
//
// Layout (little endian):
//   8 bytes  magic "MNMFLAG1"
//   uint16   entry count
//   entries  count * { char code[2]; uint16 reserved; uint32 offset; uint32 size; }
//   payload  PNG files addressed by offset/size from the start of the bundle
//
// Entries are sorted by uppercase two-letter code so lookup is a binary search.
// The parser validates the whole table against the buffer and never copies the
// PNG payload.
class FlagPack final {
public:
    // Returns std::nullopt for a truncated, malformed, or unsorted bundle.
    [[nodiscard]] static std::optional<FlagPack> parse(std::span<const std::uint8_t> bytes);

    // Returns PNG bytes for a two-letter code (case-insensitive) or an empty
    // span when the code is malformed or not part of the bundle.
    [[nodiscard]] std::span<const std::uint8_t> find(std::string_view code) const noexcept;
    [[nodiscard]] std::size_t size() const noexcept { return entries_.size(); }
    [[nodiscard]] std::vector<std::string_view> codes() const;

private:
    struct Entry {
        char code[2] = {'A', 'A'};
        std::uint32_t offset = 0;
        std::uint32_t size = 0;
    };

    std::span<const std::uint8_t> bytes_;
    std::vector<Entry> entries_;
};
}  // namespace mnm
