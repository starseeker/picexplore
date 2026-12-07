// MIT License — C++17 translation of matyushkin/djvu-rs (djvu-iff)
#include "djvu_iff.h"

namespace djvu {
namespace {

constexpr uint32_t MAX_IFF_DEPTH = 64;
constexpr FourCC FOURCC_ATT  = make_fourcc("AT&T");
constexpr FourCC FOURCC_FORM = make_fourcc("FORM");

bool parse_chunk_impl(const uint8_t* base, size_t limit, size_t offset,
                      uint32_t depth, IffChunk& out, size_t& next_offset) {
    if (depth > MAX_IFF_DEPTH) return false;
    if (offset > limit || limit - offset < 8u) return false;

    FourCC id = {base[offset], base[offset + 1], base[offset + 2], base[offset + 3]};
    const uint32_t length = read_u32_be(base + offset + 4);
    const size_t payload_start = offset + 8u;
    if (length > limit - payload_start) return false;
    const size_t payload_end = payload_start + length;

    out = IffChunk{};
    out.id = id;
    out.data = base + payload_start;
    out.length = length;
    out.file_offset = offset;

    if (id == FOURCC_FORM) {
        if (length < 4u) return false;
        out.is_form = true;
        out.form_type = {base[payload_start], base[payload_start + 1],
                         base[payload_start + 2], base[payload_start + 3]};
        size_t pos = payload_start + 4u;
        while (pos < payload_end) {
            if (payload_end - pos < 8u) break; // tolerate trailing junk inside FORM
            IffChunk child;
            size_t child_next = 0;
            if (!parse_chunk_impl(base, payload_end, pos, depth + 1u, child, child_next)) {
                return false;
            }
            out.children.push_back(std::move(child));
            pos = child_next;
        }
    }

    const size_t pad = length & 1u;
    next_offset = (payload_end <= limit - pad) ? (payload_end + pad) : payload_end;
    return true;
}

} // namespace

bool parse_iff(const uint8_t* bytes, size_t size, IffChunk& root) {
    if (!bytes || size < 12u) return false;
    size_t start = 0;
    const FourCC magic = {bytes[0], bytes[1], bytes[2], bytes[3]};
    if (magic == FOURCC_ATT) {
        start = 4u;
    }
    size_t next = 0;
    return parse_chunk_impl(bytes, size, start, 0u, root, next) && root.is_form;
}

bool parse_iff_chunk_at(const uint8_t* bytes, size_t size, size_t offset, IffChunk& out) {
    if (!bytes || offset >= size) return false;
    size_t next = 0;
    return parse_chunk_impl(bytes, size, offset, 0u, out, next);
}

} // namespace djvu
