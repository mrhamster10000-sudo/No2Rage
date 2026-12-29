#include "mnm/app/flag_pack.hpp"

#include <algorithm>
#include <array>
#include <cstring>

namespace mnm {
namespace {
constexpr char kMagic[8] = {'M', 'N', 'M', 'F', 'L', 'A', 'G', '1'};
constexpr std::size_t kHeaderBytes = 10;
constexpr std::size_t kEntryBytes = 12;
constexpr std::size_t kMaxEntries = 1024;

std::uint16_t read_u16(const std::uint8_t* data) noexcept {
    return static_cast<std::uint16_t>(static_cast<std::uint16_t>(data[0]) |
                                      (static_cast<std::uint16_t>(data[1]) << 8));
}

std::uint32_t read_u32(const std::uint8_t* data) noexcept {
    return static_cast<std::uint32_t>(data[0]) | (static_cast<std::uint32_t>(data[1]) << 8) |
           (static_cast<std::uint32_t>(data[2]) << 16) |
           (static_cast<std::uint32_t>(data[3]) << 24);
}

char upper_ascii(char c) noexcept {
    return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
}

bool valid_code_char(char c) noexcept {
    return c >= 'A' && c <= 'Z';
}
}  // namespace

std::optional<FlagPack> FlagPack::parse(std::span<const std::uint8_t> bytes) {
    if (bytes.size() < kHeaderBytes) return std::nullopt;
    if (std::memcmp(bytes.data(), kMagic, sizeof(kMagic)) != 0) return std::nullopt;
    const std::size_t count = read_u16(bytes.data() + 8);
    if (count > kMaxEntries) return std::nullopt;
    const std::size_t table_bytes = count * kEntryBytes;
    if (table_bytes > bytes.size() - kHeaderBytes) return std::nullopt;

    FlagPack pack;
    pack.bytes_ = bytes;
    pack.entries_.reserve(count);
    const std::uint8_t* table = bytes.data() + kHeaderBytes;
    for (std::size_t i = 0; i < count; ++i) {
        const std::uint8_t* raw = table + i * kEntryBytes;
        Entry entry;
        entry.code[0] = static_cast<char>(raw[0]);
        entry.code[1] = static_cast<char>(raw[1]);
        if (!valid_code_char(entry.code[0]) || !valid_code_char(entry.code[1])) {
            return std::nullopt;
        }
        if (read_u16(raw + 2) != 0) return std::nullopt;
        entry.offset = read_u32(raw + 4);
        entry.size = read_u32(raw + 8);
        if (entry.size == 0) return std::nullopt;
        if (static_cast<std::size_t>(entry.offset) > bytes.size() ||
            static_cast<std::size_t>(entry.size) > bytes.size() - entry.offset) {
            return std::nullopt;
        }
        if (!pack.entries_.empty()) {
            const Entry& previous = pack.entries_.back();
            const int order = std::memcmp(previous.code, entry.code, 2);
            if (order >= 0) return std::nullopt;  // strictly ascending, no duplicates
        }
        pack.entries_.push_back(entry);
    }
    return pack;
}

std::span<const std::uint8_t> FlagPack::find(std::string_view code) const noexcept {
    if (code.size() != 2) return {};
    const char first = upper_ascii(code[0]);
    const char second = upper_ascii(code[1]);
    if (!valid_code_char(first) || !valid_code_char(second)) return {};
    const auto it = std::lower_bound(
        entries_.begin(), entries_.end(), std::array<char, 2>{first, second},
        [](const Entry& entry, const std::array<char, 2>& key) {
            return std::memcmp(entry.code, key.data(), 2) < 0;
        });
    if (it == entries_.end() || it->code[0] != first || it->code[1] != second) return {};
    return bytes_.subspan(it->offset, it->size);
}

std::vector<std::string_view> FlagPack::codes() const {
    std::vector<std::string_view> result;
    result.reserve(entries_.size());
    // Codes live in the entry table inside the original buffer; view them in
    // place so callers do not need another allocation per code.
    for (std::size_t i = 0; i < entries_.size(); ++i) {
        const char* raw = reinterpret_cast<const char*>(bytes_.data() + kHeaderBytes + i * kEntryBytes);
        result.emplace_back(raw, 2);
    }
    return result;
}
}  // namespace mnm
