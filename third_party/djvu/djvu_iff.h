// MIT License — C++17 translation of matyushkin/djvu-rs (djvu-iff)
#pragma once

#include "djvu_types.h"
#include <cstddef>
#include <cstdint>
#include <vector>

namespace djvu {

// Zero-copy view of a parsed IFF85 chunk (either a FORM container or a leaf).
struct IffChunk {
    bool is_form = false;
    FourCC id{};            // Leaf chunk ID (e.g. "INFO", "Sjbz") or "FORM"
    FourCC form_type{};     // Secondary ID if is_form (e.g. "DJVU", "DJVM", "PM44", "BM44")
    const uint8_t* data = nullptr; // Leaf payload pointer (or FORM payload pointer)
    size_t length = 0;      // Payload length in bytes
    size_t file_offset = 0; // Offset of the 8-byte chunk header from start of input buffer
    std::vector<IffChunk> children;

    const IffChunk* find_first(FourCC target_id) const {
        for (const auto& c : children) {
            if (!c.is_form && c.id == target_id) return &c;
        }
        return nullptr;
    }

    std::vector<const IffChunk*> find_all(FourCC target_id) const {
        std::vector<const IffChunk*> out;
        for (const auto& c : children) {
            if (!c.is_form && c.id == target_id) out.push_back(&c);
        }
        return out;
    }
};

// Parse a DjVu IFF buffer (accepts "AT&TFORM..." or bare "FORM...") into a zero-copy tree.
// All `data` pointers inside `root` borrow from `[bytes, bytes + size)`.
bool parse_iff(const uint8_t* bytes, size_t size, IffChunk& root);

// Parse a single IFF chunk starting at `offset` within `[bytes, bytes + size)`.
bool parse_iff_chunk_at(const uint8_t* bytes, size_t size, size_t offset, IffChunk& out);

} // namespace djvu
