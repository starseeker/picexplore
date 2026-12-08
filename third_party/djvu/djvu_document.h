// MIT License — C++17 translation of matyushkin/djvu-rs (document, DIRM, FGbz, compositor)
#pragma once

#include "djvu_iff.h"
#include "djvu_jb2.h"
#include "djvu_types.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace djvu {

enum class Rotation : uint8_t {
    None = 0,
    Cw90 = 1,
    Rot180 = 2,
    Ccw90 = 3,
};

struct PageInfo {
    uint16_t width = 0;      // raw unrotated width
    uint16_t height = 0;     // raw unrotated height
    uint16_t dpi = 300;
    float gamma = 2.2f;
    Rotation rotation = Rotation::None;

    uint32_t display_width() const {
        return (rotation == Rotation::Cw90 || rotation == Rotation::Ccw90) ? height : width;
    }
    uint32_t display_height() const {
        return (rotation == Rotation::Cw90 || rotation == Rotation::Ccw90) ? width : height;
    }
};

struct PageDesc {
    uint32_t page_index = 0; // 0-based
    PageInfo info;
    std::string id;          // DIRM id (or "page0001")
    size_t form_offset = 0;  // byte offset in bundled file (0 if single-page or indirect)
    size_t form_size = 0;    // byte size of FORM including 8-byte header
    bool is_indirect = false;
    bool is_iw44_only = false; // legacy FORM:PM44 / FORM:BM44
};

// Optional callback for decoding embedded BGjp/FGjp (JPEG) or BG2k/FG2k (JP2) chunks.
// `is_jp2 == false` -> JPEG, `is_jp2 == true` -> JPEG 2000.
using ExternalCodecFn = std::function<bool(const uint8_t* data, size_t size, bool is_jp2, RgbImage& out)>;

// Parse a DjVu INFO chunk (4..10+ bytes).
bool parse_info_chunk(const uint8_t* data, size_t size, PageInfo& out);

// Parse a DjVu FGbz foreground color palette chunk.
struct PaletteColor {
    uint8_t r = 0, g = 0, b = 0;
};
struct FgbzPalette {
    std::vector<PaletteColor> colors;
    std::vector<int16_t> indices;
};
bool parse_fgbz_chunk(const uint8_t* data, size_t size, FgbzPalette& out);

// Parsed DjVu document index (supports single-page DJVU/PM44/BM44, bundled DJVM, indirect DJVM).
class DjvuDocument {
public:
    // Open from an in-memory buffer. `base_dir` is used only for resolving indirect DJVM siblings.
    bool open_memory(std::vector<uint8_t> bytes, const std::string& base_dir = "");

    // Open from disk (reads the index file; indirect sibling files are loaded on demand).
    bool open_file(const std::string& path);

    size_t page_count() const { return pages_.size(); }
    const PageDesc& page_desc(size_t idx) const { return pages_[idx]; }
    const std::vector<PageDesc>& pages() const { return pages_; }
    bool is_indirect_doc() const { return is_indirect_doc_; }
    const std::vector<std::string>& indirect_siblings() const { return indirect_siblings_; }

    // Render page `page_idx` (0-based) into RGB24 `out`.
    // If max_w > 0 && max_h > 0, renders efficiently at a resolution fitting within (max_w, max_h)
    // (preserving aspect ratio, with anti-aliased bitonal downscaling and IW44 subsampling).
    // If max_w == 0 || max_h == 0, renders at full native page resolution.
    bool render_page(size_t page_idx, RgbImage& out,
                     uint32_t max_w = 0, uint32_t max_h = 0,
                     const ExternalCodecFn& ext_codec = nullptr,
                     const std::atomic<bool>* cancelled = nullptr) const;

    // Stream full-resolution RGB24 rows top-to-bottom for bounded-memory tile pyramid building.
    // Uses banded IW44 reconstruction (256-row bands) so large scans stream without a full-page RGB buffer.
    using RowCallback = std::function<bool(uint32_t y, const uint8_t* rgb_row)>;
    bool stream_page_rows(size_t page_idx, uint32_t& out_w, uint32_t& out_h,
                          const RowCallback& on_row,
                          const ExternalCodecFn& ext_codec = nullptr,
                          const std::atomic<bool>* cancelled = nullptr) const;

    // Fast probe of a DjVu file header without decoding any page pixels (returns page count + first page info).
    static bool probe_file(const std::string& path, std::vector<PageDesc>& out_pages);

private:
    struct SharedComponent {
        std::string id;
        size_t form_offset = 0;
        size_t form_size = 0;
        bool is_indirect = false;
    };

    bool parse_root();
    bool load_component_bytes(size_t offset, size_t size, bool is_indirect,
                              const std::string& id, std::vector<uint8_t>& out,
                              const uint8_t*& view_ptr, size_t& view_len) const;
    bool resolve_shared_dict(const IffChunk& page_form,
                             std::shared_ptr<Jb2Dict>& out_dict,
                             const std::atomic<bool>* cancelled,
                             int depth = 0) const;

    std::vector<uint8_t> file_bytes_;
    std::string base_dir_;
    std::vector<PageDesc> pages_;
    bool is_indirect_doc_ = false;
    std::vector<std::string> indirect_siblings_;
    std::unordered_map<std::string, SharedComponent> shared_components_;
    mutable std::unordered_map<std::string, std::shared_ptr<Jb2Dict>> dict_cache_;
};

} // namespace djvu
