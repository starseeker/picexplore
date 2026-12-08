// MIT License — C++17 translation of matyushkin/djvu-rs (document, DIRM, FGbz, compositor)
#include "djvu_document.h"
#include "djvu_bzz.h"
#include "djvu_iw44.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>

namespace djvu {
namespace {

constexpr FourCC FOURCC_DJVU = make_fourcc("DJVU");
constexpr FourCC FOURCC_DJVM = make_fourcc("DJVM");
constexpr FourCC FOURCC_DJVI = make_fourcc("DJVI");
constexpr FourCC FOURCC_PM44 = make_fourcc("PM44");
constexpr FourCC FOURCC_BM44 = make_fourcc("BM44");
constexpr FourCC FOURCC_INFO = make_fourcc("INFO");
constexpr FourCC FOURCC_DIRM = make_fourcc("DIRM");
constexpr FourCC FOURCC_INCL = make_fourcc("INCL");
constexpr FourCC FOURCC_SJBZ = make_fourcc("Sjbz");
constexpr FourCC FOURCC_DJBZ = make_fourcc("Djbz");
constexpr FourCC FOURCC_BG44 = make_fourcc("BG44");
constexpr FourCC FOURCC_FG44 = make_fourcc("FG44");
constexpr FourCC FOURCC_FGBZ = make_fourcc("FGbz");
constexpr FourCC FOURCC_BGJP = make_fourcc("BGjp");
constexpr FourCC FOURCC_FGJP = make_fourcc("FGjp");
constexpr FourCC FOURCC_BG2K = make_fourcc("BG2k");
constexpr FourCC FOURCC_FG2K = make_fourcc("FG2k");

bool is_page_form_type(FourCC ft) {
    return ft == FOURCC_DJVU || ft == FOURCC_PM44 || ft == FOURCC_BM44;
}

std::string read_nt_string(const std::vector<uint8_t>& buf, size_t& pos) {
    if (pos >= buf.size()) return {};
    const size_t start = pos;
    while (pos < buf.size() && buf[pos] != 0) ++pos;
    std::string s(reinterpret_cast<const char*>(buf.data() + start), pos - start);
    if (pos < buf.size() && buf[pos] == 0) ++pos;
    return s;
}

std::string incl_target(const uint8_t* data, size_t len) {
    size_t end = len;
    while (end > 0) {
        const uint8_t c = data[end - 1];
        if (c == 0 || c == ' ' || c == '\t' || c == '\r' || c == '\n') --end;
        else break;
    }
    return std::string(reinterpret_cast<const char*>(data), end);
}

bool is_safe_sibling_id(const std::string& id) {
    if (id.empty()) return false;
    if (id.find('/') != std::string::npos || id.find('\\') != std::string::npos) return false;
    if (id == "." || id == ".." || id.find("..") != std::string::npos) return false;
    return true;
}

bool read_file_bytes(const std::string& path, std::vector<uint8_t>& out) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) return false;
    const std::streamoff sz = in.tellg();
    if (sz < 0 || static_cast<uint64_t>(sz) > 512ULL * 1024ULL * 1024ULL) return false;
    out.resize(static_cast<size_t>(sz));
    in.seekg(0, std::ios::beg);
    if (sz > 0 && !in.read(reinterpret_cast<char*>(out.data()), sz)) {
        out.clear();
        return false;
    }
    return true;
}

bool parse_iw44_first_chunk_info(const uint8_t* data, size_t size, PageInfo& out) {
    if (!data || size < 9u || data[0] != 0u) return false;
    const uint16_t w = read_u16_be(data + 4);
    const uint16_t h = read_u16_be(data + 6);
    if (w == 0u || h == 0u) return false;
    out = PageInfo{};
    out.width = w;
    out.height = h;
    out.dpi = 100;
    out.gamma = 2.2f;
    out.rotation = Rotation::None;
    return true;
}

bool extract_page_info_from_form(const IffChunk& form, PageInfo& out, bool& is_iw44_only) {
    is_iw44_only = false;
    if (!form.is_form) return false;
    if (form.form_type == FOURCC_PM44 || form.form_type == FOURCC_BM44) {
        is_iw44_only = true;
        const IffChunk* c = form.find_first(form.form_type);
        if (!c) c = form.find_first(FOURCC_PM44);
        if (!c) c = form.find_first(FOURCC_BM44);
        return c && parse_iw44_first_chunk_info(c->data, c->length, out);
    }
    if (form.form_type == FOURCC_DJVU) {
        const IffChunk* info_c = form.find_first(FOURCC_INFO);
        return info_c && parse_info_chunk(info_c->data, info_c->length, out);
    }
    return false;
}

void build_gamma_lut(float gamma, uint8_t lut[256], bool& is_identity) {
    constexpr float DISPLAY_GAMMA = 2.2f;
    const float exp_v = (gamma <= 0.0f || !std::isfinite(gamma)) ? 1.0f : (gamma / DISPLAY_GAMMA);
    if (std::fabs(exp_v - 1.0f) < 1e-4f) {
        for (int i = 0; i < 256; ++i) lut[i] = static_cast<uint8_t>(i);
        is_identity = true;
        return;
    }
    is_identity = false;
    for (int i = 0; i < 256; ++i) {
        const float lin = static_cast<float>(i) / 255.0f;
        const float corr = std::pow(lin, exp_v);
        const int v = static_cast<int>(corr * 255.0f + 0.5f);
        lut[i] = static_cast<uint8_t>(std::max(0, std::min(255, v)));
    }
}

uint32_t best_iw44_subsample(float scale) {
    if (scale <= 0.0f || !std::isfinite(scale) || scale >= 1.0f) return 1u;
    const uint32_t max_sub = static_cast<uint32_t>(std::lround(1.5f / scale));
    uint32_t s = 1u;
    while (s * 2u <= max_sub && s < 8u) s *= 2u;
    return s;
}

bool iw44_reduction_is_legal(uint32_t page_w, uint32_t page_h, uint32_t plane_w, uint32_t plane_h) {
    if (page_w == 0 || page_h == 0 || plane_w == 0 || plane_h == 0) return false;
    for (uint32_t red = 1u; red <= 12u; ++red) {
        if ((page_w + red - 1u) / red == plane_w && (page_h + red - 1u) / red == plane_h) {
            return true;
        }
    }
    return false;
}

inline void sample_bilinear_rgb(const RgbImage& src, float sx, float sy,
                                uint8_t& r, uint8_t& g, uint8_t& b) {
    const float max_x = static_cast<float>(src.width - 1u);
    const float max_y = static_cast<float>(src.height - 1u);
    if (sx < 0.0f) sx = 0.0f; else if (sx > max_x) sx = max_x;
    if (sy < 0.0f) sy = 0.0f; else if (sy > max_y) sy = max_y;

    const uint32_t x0 = static_cast<uint32_t>(sx);
    const uint32_t y0 = static_cast<uint32_t>(sy);
    const uint32_t x1 = std::min(x0 + 1u, src.width - 1u);
    const uint32_t y1 = std::min(y0 + 1u, src.height - 1u);
    const float fx = sx - static_cast<float>(x0);
    const float fy = sy - static_cast<float>(y0);
    const float w00 = (1.0f - fx) * (1.0f - fy);
    const float w10 = fx * (1.0f - fy);
    const float w01 = (1.0f - fx) * fy;
    const float w11 = fx * fy;

    const uint8_t* p00 = src.rgb.data() + (static_cast<size_t>(y0) * src.width + x0) * 3u;
    const uint8_t* p10 = src.rgb.data() + (static_cast<size_t>(y0) * src.width + x1) * 3u;
    const uint8_t* p01 = src.rgb.data() + (static_cast<size_t>(y1) * src.width + x0) * 3u;
    const uint8_t* p11 = src.rgb.data() + (static_cast<size_t>(y1) * src.width + x1) * 3u;

    r = static_cast<uint8_t>(std::min(255, std::max(0, static_cast<int>(p00[0] * w00 + p10[0] * w10 + p01[0] * w01 + p11[0] * w11 + 0.5f))));
    g = static_cast<uint8_t>(std::min(255, std::max(0, static_cast<int>(p00[1] * w00 + p10[1] * w10 + p01[1] * w01 + p11[1] * w11 + 0.5f))));
    b = static_cast<uint8_t>(std::min(255, std::max(0, static_cast<int>(p00[2] * w00 + p10[2] * w10 + p01[2] * w01 + p11[2] * w11 + 0.5f))));
}

inline void sample_area_rgb(const RgbImage& src, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1,
                            uint8_t& r, uint8_t& g, uint8_t& b) {
    x0 = std::min(x0, src.width - 1u);
    y0 = std::min(y0, src.height - 1u);
    x1 = std::max(x0 + 1u, std::min(x1, src.width));
    y1 = std::max(y0 + 1u, std::min(y1, src.height));
    uint64_t sr = 0, sg = 0, sb = 0, cnt = 0;
    for (uint32_t y = y0; y < y1; ++y) {
        const uint8_t* row = src.rgb.data() + (static_cast<size_t>(y) * src.width + x0) * 3u;
        for (uint32_t x = x0; x < x1; ++x, row += 3) {
            sr += row[0];
            sg += row[1];
            sb += row[2];
            ++cnt;
        }
    }
    if (cnt == 0u) { r = g = b = 255; return; }
    r = static_cast<uint8_t>((sr + cnt / 2u) / cnt);
    g = static_cast<uint8_t>((sg + cnt / 2u) / cnt);
    b = static_cast<uint8_t>((sb + cnt / 2u) / cnt);
}

inline PaletteColor lookup_fgbz_color(const FgbzPalette& pal,
                                      const std::vector<int32_t>& blit_map,
                                      uint32_t mask_w, uint32_t px, uint32_t py) {
    const size_t mi = static_cast<size_t>(py) * mask_w + px;
    if (mi < blit_map.size()) {
        const int32_t bidx = blit_map[mi];
        if (bidx >= 0) {
            if (!pal.indices.empty()) {
                const size_t bi = static_cast<size_t>(bidx);
                if (bi < pal.indices.size() && pal.indices[bi] >= 0) {
                    const size_t ci = static_cast<size_t>(pal.indices[bi]);
                    if (ci < pal.colors.size()) return pal.colors[ci];
                }
            } else {
                const size_t ci = static_cast<size_t>(bidx);
                if (ci < pal.colors.size()) return pal.colors[ci];
            }
        }
    }
    return pal.colors.empty() ? PaletteColor{0, 0, 0} : pal.colors[0];
}

struct DirmEntry {
    uint8_t kind = 0; // 1=page, 2=thumb, 3=shared_anno, 0=shared
    std::string id;
    uint32_t offset = 0;
    uint32_t size = 0;
};

bool parse_dirm_chunk(const uint8_t* data, size_t size, bool& is_bundled,
                      std::vector<DirmEntry>& entries) {
    entries.clear();
    if (!data || size < 3u) return false;
    const uint8_t flags = data[0];
    const uint16_t nfiles = read_u16_be(data + 1);
    is_bundled = (flags & 0x80u) != 0u;
    size_t pos = 3u;
    std::vector<uint32_t> offsets;
    if (is_bundled) {
        const size_t need = static_cast<size_t>(nfiles) * 4u;
        if (need > size - pos) return false;
        offsets.resize(nfiles);
        for (uint16_t i = 0; i < nfiles; ++i) {
            offsets[i] = read_u32_be(data + pos + static_cast<size_t>(i) * 4u);
        }
        pos += need;
    }

    std::vector<uint8_t> meta;
    (void)bzz_decode(data + pos, size - pos, meta);

    const size_t n = nfiles;
    const size_t flags_start = n * 3u;
    entries.resize(n);
    if (flags_start + n > meta.size()) {
        for (size_t i = 0; i < n; ++i) {
            entries[i].kind = 1u;
            entries[i].id = "p" + std::to_string(i);
            entries[i].offset = is_bundled ? offsets[i] : 0u;
        }
        return true;
    }

    size_t mpos = flags_start + n;
    for (size_t i = 0; i < n; ++i) {
        const uint8_t f = meta[flags_start + i];
        entries[i].kind = f & 0x3Fu;
        entries[i].size = read_u24_be(meta.data() + i * 3u);
        entries[i].offset = is_bundled ? offsets[i] : 0u;
        entries[i].id = read_nt_string(meta, mpos);
        if ((f & 0x80u) != 0u) (void)read_nt_string(meta, mpos); // name
        if ((f & 0x40u) != 0u) (void)read_nt_string(meta, mpos); // title
    }
    return true;
}

} // namespace

bool parse_info_chunk(const uint8_t* data, size_t size, PageInfo& out) {
    if (!data || size < 4u) return false;
    out = PageInfo{};
    out.width = read_u16_be(data + 0);
    out.height = read_u16_be(data + 2);
    if (out.width == 0u || out.height == 0u) return false;

    uint16_t version = 0;
    if (size >= 6u && data[5] != 0xFFu) {
        version = static_cast<uint16_t>((static_cast<uint16_t>(data[5]) << 8) | data[4]);
    } else if (size >= 5u) {
        version = data[4];
    }
    if (version >= 50u) return false;

    if (size >= 8u) {
        out.dpi = static_cast<uint16_t>(data[6] | (static_cast<uint16_t>(data[7]) << 8));
    } else {
        out.dpi = 300;
    }
    if (size >= 9u) {
        const float g = static_cast<float>(data[8]) / 10.0f;
        out.gamma = std::max(0.3f, std::min(5.0f, g));
    } else {
        out.gamma = 2.2f;
    }
    const uint8_t flags = (size >= 10u) ? data[9] : 0u;
    switch (flags & 0x07u) {
        case 5: out.rotation = Rotation::Cw90; break;
        case 2: out.rotation = Rotation::Rot180; break;
        case 6: out.rotation = Rotation::Ccw90; break;
        default: out.rotation = Rotation::None; break;
    }
    return true;
}

bool parse_fgbz_chunk(const uint8_t* data, size_t size, FgbzPalette& out) {
    out.colors.clear();
    out.indices.clear();
    if (!data || size < 3u) return true;

    const uint8_t version = data[0];
    const bool has_indices = (version & 0x80u) != 0u;
    const size_t n_colors = read_u16_be(data + 1);
    if (n_colors == 0u) return true;

    const size_t color_bytes = n_colors * 3u;
    out.colors.reserve(n_colors);
    for (size_t i = 0; i < n_colors; ++i) {
        const size_t base = 3u + i * 3u;
        if (base + 2u < size) {
            out.colors.push_back(PaletteColor{data[base + 2u], data[base + 1u], data[base]});
        } else {
            out.colors.push_back(PaletteColor{0, 0, 0});
        }
    }

    if (has_indices) {
        const size_t idx_start = 3u + color_bytes;
        if (idx_start + 3u <= size) {
            const uint32_t num_indices = read_u24_be(data + idx_start);
            std::vector<uint8_t> decoded;
            if (!bzz_decode(data + idx_start + 3u, size - (idx_start + 3u), decoded)) {
                return false;
            }
            const size_t count = std::min<size_t>(num_indices, decoded.size() / 2u);
            out.indices.reserve(count);
            for (size_t i = 0; i < count; ++i) {
                const uint16_t raw = read_u16_be(decoded.data() + i * 2u);
                out.indices.push_back(static_cast<int16_t>(raw));
            }
        }
    }
    return true;
}

bool DjvuDocument::open_memory(std::vector<uint8_t> bytes, const std::string& base_dir) {
    file_bytes_ = std::move(bytes);
    base_dir_ = base_dir;
    pages_.clear();
    is_indirect_doc_ = false;
    indirect_siblings_.clear();
    shared_components_.clear();
    dict_cache_.clear();
    return parse_root();
}

bool DjvuDocument::open_file(const std::string& path) {
    std::vector<uint8_t> bytes;
    if (!read_file_bytes(path, bytes)) return false;
    std::error_code ec;
    const std::string parent = std::filesystem::path(path).parent_path().string();
    return open_memory(std::move(bytes), parent);
}

bool DjvuDocument::probe_file(const std::string& path, std::vector<PageDesc>& out_pages) {
    DjvuDocument doc;
    if (!doc.open_file(path)) return false;
    out_pages = doc.pages();
    return !out_pages.empty();
}

bool DjvuDocument::parse_root() {
    IffChunk root;
    if (!parse_iff(file_bytes_.data(), file_bytes_.size(), root)) return false;

    if (is_page_form_type(root.form_type)) {
        PageInfo info;
        bool is_iw44 = false;
        if (!extract_page_info_from_form(root, info, is_iw44)) return false;
        PageDesc pd;
        pd.page_index = 0;
        pd.info = info;
        pd.id = "page0001";
        pd.form_offset = root.file_offset;
        pd.form_size = 8u + root.length;
        pd.is_indirect = false;
        pd.is_iw44_only = is_iw44;
        pages_.push_back(std::move(pd));
        return true;
    }

    if (root.form_type != FOURCC_DJVM) return false;
    const IffChunk* dirm = root.find_first(FOURCC_DIRM);
    if (!dirm) return false;

    bool is_bundled = false;
    std::vector<DirmEntry> entries;
    if (!parse_dirm_chunk(dirm->data, dirm->length, is_bundled, entries)) return false;
    is_indirect_doc_ = !is_bundled;

    // Collect direct FORM children for bundled fallback when DIRM offsets are zero.
    std::vector<const IffChunk*> child_forms;
    for (const auto& ch : root.children) {
        if (ch.is_form) child_forms.push_back(&ch);
    }

    uint32_t page_idx = 0;
    for (size_t i = 0; i < entries.size(); ++i) {
        const auto& e = entries[i];
        if (e.kind == 2u) continue; // thumbnail component

        if (is_bundled) {
            size_t off = e.offset;
            size_t fsz = 0;
            IffChunk comp;
            bool ok = false;
            if (off > 0u && off < file_bytes_.size()) {
                ok = parse_iff_chunk_at(file_bytes_.data(), file_bytes_.size(), off, comp) && comp.is_form;
                if (ok) fsz = 8u + comp.length;
            }
            if (!ok && i < child_forms.size()) {
                comp = *child_forms[i];
                off = comp.file_offset;
                fsz = 8u + comp.length;
                ok = comp.is_form;
            }
            if (!ok) continue;

            if (comp.form_type == FOURCC_DJVI) {
                SharedComponent sc;
                sc.id = e.id;
                sc.form_offset = off;
                sc.form_size = fsz;
                sc.is_indirect = false;
                if (!sc.id.empty()) shared_components_[sc.id] = std::move(sc);
            } else if (is_page_form_type(comp.form_type)) {
                PageInfo info;
                bool is_iw44 = false;
                if (extract_page_info_from_form(comp, info, is_iw44)) {
                    PageDesc pd;
                    pd.page_index = page_idx++;
                    pd.info = info;
                    pd.id = e.id.empty() ? ("page" + std::to_string(page_idx)) : e.id;
                    pd.form_offset = off;
                    pd.form_size = fsz;
                    pd.is_indirect = false;
                    pd.is_iw44_only = is_iw44;
                    pages_.push_back(std::move(pd));
                }
            }
        } else {
            // Indirect DJVM
            if (!base_dir_.empty() && is_safe_sibling_id(e.id)) {
                indirect_siblings_.push_back((std::filesystem::path(base_dir_) / e.id).lexically_normal().string());
            }
            if (e.kind == 0u || e.kind == 3u) {
                SharedComponent sc;
                sc.id = e.id;
                sc.is_indirect = true;
                if (!sc.id.empty()) shared_components_[sc.id] = std::move(sc);
            } else if (e.kind == 1u) {
                if (base_dir_.empty() || !is_safe_sibling_id(e.id)) continue;
                const std::string sib = (std::filesystem::path(base_dir_) / e.id).string();
                std::vector<uint8_t> sbytes;
                IffChunk sform;
                PageInfo info;
                bool is_iw44 = false;
                if (read_file_bytes(sib, sbytes) &&
                    parse_iff(sbytes.data(), sbytes.size(), sform) &&
                    extract_page_info_from_form(sform, info, is_iw44)) {
                    PageDesc pd;
                    pd.page_index = page_idx++;
                    pd.info = info;
                    pd.id = e.id;
                    pd.is_indirect = true;
                    pd.is_iw44_only = is_iw44;
                    pages_.push_back(std::move(pd));
                }
            }
        }
    }
    return !pages_.empty();
}

bool DjvuDocument::load_component_bytes(size_t offset, size_t size, bool is_indirect,
                                        const std::string& id, std::vector<uint8_t>& out,
                                        const uint8_t*& view_ptr, size_t& view_len) const {
    if (!is_indirect) {
        if (offset >= file_bytes_.size() || size == 0u || offset + size > file_bytes_.size()) {
            return false;
        }
        view_ptr = file_bytes_.data() + offset;
        view_len = size;
        return true;
    }
    if (base_dir_.empty() || !is_safe_sibling_id(id)) return false;
    const std::string sib = (std::filesystem::path(base_dir_) / id).string();
    if (!read_file_bytes(sib, out)) return false;
    view_ptr = out.data();
    view_len = out.size();
    return true;
}

bool DjvuDocument::resolve_shared_dict(const IffChunk& page_form,
                                       std::shared_ptr<Jb2Dict>& out_dict,
                                       const std::atomic<bool>* cancelled,
                                       int depth) const {
    out_dict.reset();
    if (depth > 8) return false;

    // Check for inline Djbz inside the page itself first.
    if (const IffChunk* inline_djbz = page_form.find_first(FOURCC_DJBZ)) {
        auto d = std::make_shared<Jb2Dict>();
        if (decode_jb2_dict(inline_djbz->data, inline_djbz->length, nullptr, *d, cancelled)) {
            out_dict = std::move(d);
            return true;
        }
        return false;
    }

    // Check INCL references to shared DJVI components.
    for (const IffChunk* incl : page_form.find_all(FOURCC_INCL)) {
        const std::string target = incl_target(incl->data, incl->length);
        if (target.empty()) continue;

        auto cit = dict_cache_.find(target);
        if (cit != dict_cache_.end()) {
            out_dict = cit->second;
            return true;
        }

        auto sit = shared_components_.find(target);
        if (sit == shared_components_.end()) continue;

        std::vector<uint8_t> owned;
        const uint8_t* ptr = nullptr;
        size_t len = 0;
        if (!load_component_bytes(sit->second.form_offset, sit->second.form_size,
                                  sit->second.is_indirect, sit->second.id, owned, ptr, len)) {
            continue;
        }
        IffChunk djvi;
        const bool parsed = sit->second.is_indirect
                                ? parse_iff(ptr, len, djvi)
                                : parse_iff_chunk_at(ptr, len, 0u, djvi);
        if (!parsed || !djvi.is_form) continue;

        const IffChunk* djbz = djvi.find_first(FOURCC_DJBZ);
        if (!djbz) continue;

        // Shared DJVI can itself inherit another DJVI via INCL.
        std::shared_ptr<Jb2Dict> inherited;
        (void)resolve_shared_dict(djvi, inherited, cancelled, depth + 1);

        auto decoded = std::make_shared<Jb2Dict>();
        if (decode_jb2_dict(djbz->data, djbz->length, inherited.get(), *decoded, cancelled)) {
            dict_cache_[target] = decoded;
            out_dict = std::move(decoded);
            return true;
        }
    }
    return false;
}

bool DjvuDocument::render_page(size_t page_idx, RgbImage& out,
                               uint32_t max_w, uint32_t max_h,
                               const ExternalCodecFn& ext_codec,
                               const std::atomic<bool>* cancelled) const {
    if (page_idx >= pages_.size()) return false;
    const PageDesc& pd = pages_[page_idx];
    const PageInfo& info = pd.info;
    const uint32_t page_w = info.width;
    const uint32_t page_h = info.height;
    if (page_w == 0u || page_h == 0u) return false;

    std::vector<uint8_t> owned;
    const uint8_t* ptr = nullptr;
    size_t len = 0;
    if (!load_component_bytes(pd.form_offset, pd.form_size, pd.is_indirect, pd.id, owned, ptr, len)) {
        return false;
    }

    IffChunk page_form;
    const bool parsed = pd.is_indirect
                            ? parse_iff(ptr, len, page_form)
                            : parse_iff_chunk_at(ptr, len, 0u, page_form);
    if (!parsed || !page_form.is_form) return false;

    // Determine target unrotated output dimensions based on (max_w, max_h).
    uint32_t out_w = page_w;
    uint32_t out_h = page_h;
    if (max_w > 0u && max_h > 0u) {
        const bool swapped = (info.rotation == Rotation::Cw90 || info.rotation == Rotation::Ccw90);
        const uint32_t lim_w = swapped ? max_h : max_w;
        const uint32_t lim_h = swapped ? max_w : max_h;
        if (page_w > lim_w || page_h > lim_h) {
            const double sc = std::min(static_cast<double>(lim_w) / page_w,
                                       static_cast<double>(lim_h) / page_h);
            out_w = std::max<uint32_t>(1u, static_cast<uint32_t>(page_w * sc));
            out_h = std::max<uint32_t>(1u, static_cast<uint32_t>(page_h * sc));
        }
    }

    const float render_scale = std::min(static_cast<float>(out_w) / static_cast<float>(page_w),
                                        static_cast<float>(out_h) / static_cast<float>(page_h));
    const uint32_t iw44_sub = best_iw44_subsample(render_scale);

    // 1. Legacy standalone IW44 image (FORM:PM44 / FORM:BM44)
    if (pd.is_iw44_only) {
        auto chunks = page_form.find_all(page_form.form_type);
        if (chunks.empty()) return false;
        Iw44Image iw;
        for (const IffChunk* c : chunks) {
            if (!iw.decode_chunk(c->data, c->length, cancelled)) return false;
        }
        RgbImage raw;
        if (!iw.to_rgb(raw, iw44_sub, cancelled)) return false;
        if (raw.width == out_w && raw.height == out_h) {
            out = std::move(raw);
        } else {
            if (!out.allocate(out_w, out_h, 255, 255, 255)) return false;
            const bool downscale = (raw.width > out_w || raw.height > out_h);
            for (uint32_t oy = 0; oy < out_h; ++oy) {
                uint8_t* dst = out.rgb.data() + static_cast<size_t>(oy) * out_w * 3u;
                for (uint32_t ox = 0; ox < out_w; ++ox) {
                    uint8_t r, g, b;
                    if (downscale) {
                        const uint32_t x0 = static_cast<uint32_t>((static_cast<uint64_t>(ox) * raw.width) / out_w);
                        const uint32_t x1 = static_cast<uint32_t>((static_cast<uint64_t>(ox + 1u) * raw.width) / out_w);
                        const uint32_t y0 = static_cast<uint32_t>((static_cast<uint64_t>(oy) * raw.height) / out_h);
                        const uint32_t y1 = static_cast<uint32_t>((static_cast<uint64_t>(oy + 1u) * raw.height) / out_h);
                        sample_area_rgb(raw, x0, y0, x1, y1, r, g, b);
                    } else {
                        const float sx = ((static_cast<float>(ox) + 0.5f) * static_cast<float>(raw.width) / static_cast<float>(out_w)) - 0.5f;
                        const float sy = ((static_cast<float>(oy) + 0.5f) * static_cast<float>(raw.height) / static_cast<float>(out_h)) - 0.5f;
                        sample_bilinear_rgb(raw, sx, sy, r, g, b);
                    }
                    dst[ox * 3u + 0u] = r;
                    dst[ox * 3u + 1u] = g;
                    dst[ox * 3u + 2u] = b;
                }
            }
        }
        return true;
    }

    // 2. Decode Background layer (BG44, BGjp, or BG2k)
    RgbImage bg_img;
    const auto bg44_chunks = page_form.find_all(FOURCC_BG44);
    if (!bg44_chunks.empty()) {
        Iw44Image iw;
        const size_t limit_chunks = (iw44_sub >= 4u) ? 1u : bg44_chunks.size();
        for (size_t i = 0; i < limit_chunks; ++i) {
            if (!iw.decode_chunk(bg44_chunks[i]->data, bg44_chunks[i]->length, cancelled)) {
                return false;
            }
        }
        if (!iw44_reduction_is_legal(page_w, page_h, iw.width(), iw.height())) {
            return false;
        }
        // Account for BG44's built-in reduction relative to page dimensions when picking IW44 subsample.
        const uint32_t bg_red = std::max<uint32_t>(1u, (page_w + iw.width() - 1u) / iw.width());
        const uint32_t eff_bg_sub = best_iw44_subsample(render_scale * static_cast<float>(bg_red));
        if (!iw.to_rgb(bg_img, eff_bg_sub, cancelled)) return false;
    } else if (const IffChunk* bgjp = page_form.find_first(FOURCC_BGJP)) {
        if (ext_codec) (void)ext_codec(bgjp->data, bgjp->length, false, bg_img);
    } else if (const IffChunk* bg2k = page_form.find_first(FOURCC_BG2K)) {
        if (ext_codec) (void)ext_codec(bg2k->data, bg2k->length, true, bg_img);
    }

    if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;

    // 3. Decode Foreground color layer (FGbz palette OR FG44/FGjp/FG2k image)
    bool has_fgbz = false;
    FgbzPalette fgbz;
    if (const IffChunk* fgbz_c = page_form.find_first(FOURCC_FGBZ)) {
        if (parse_fgbz_chunk(fgbz_c->data, fgbz_c->length, fgbz) && !fgbz.colors.empty()) {
            has_fgbz = true;
        }
    }

    RgbImage fg_img;
    if (!has_fgbz) {
        const auto fg44_chunks = page_form.find_all(FOURCC_FG44);
        if (!fg44_chunks.empty()) {
            Iw44Image iw;
            for (const IffChunk* c : fg44_chunks) {
                if (!iw.decode_chunk(c->data, c->length, cancelled)) return false;
            }
            if (!iw.to_rgb(fg_img, 1u, cancelled)) return false;
        } else if (const IffChunk* fgjp = page_form.find_first(FOURCC_FGJP)) {
            if (ext_codec) (void)ext_codec(fgjp->data, fgjp->length, false, fg_img);
        } else if (const IffChunk* fg2k = page_form.find_first(FOURCC_FG2K)) {
            if (ext_codec) (void)ext_codec(fg2k->data, fg2k->length, true, fg_img);
        }
    }

    if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;

    // 4. Decode JB2 foreground mask (Sjbz)
    Bitmap mask;
    std::vector<int32_t> blit_map;
    if (const IffChunk* sjbz = page_form.find_first(FOURCC_SJBZ)) {
        std::shared_ptr<Jb2Dict> shared_dict;
        (void)resolve_shared_dict(page_form, shared_dict, cancelled);
        if (has_fgbz) {
            if (!decode_jb2_image_indexed(sjbz->data, sjbz->length, shared_dict.get(),
                                          mask, blit_map, cancelled)) {
                return false;
            }
        } else {
            if (!decode_jb2_image(sjbz->data, sjbz->length, shared_dict.get(),
                                  mask, 0u, cancelled)) {
                return false;
            }
        }
    }

    if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;

    // 5. Composite layers into (out_w x out_h) RGB24
    if (!out.allocate(out_w, out_h, 255, 255, 255)) return false;

    uint8_t gamma_lut[256];
    bool gamma_identity = true;
    build_gamma_lut(info.gamma, gamma_lut, gamma_identity);

    const bool has_bg = !bg_img.empty();
    const bool has_fg = !fg_img.empty();
    const bool has_mask = !mask.empty();

    const bool exact_1to1 = (out_w == page_w && out_h == page_h);
    const bool bg_1to1 = has_bg && (bg_img.width == out_w && bg_img.height == out_h);
    const bool bg_down = has_bg && (bg_img.width > out_w || bg_img.height > out_h);

    for (uint32_t oy = 0; oy < out_h; ++oy) {
        if ((oy & 63u) == 0u && cancelled && cancelled->load(std::memory_order_relaxed)) {
            return false;
        }
        uint8_t* dst = out.rgb.data() + static_cast<size_t>(oy) * out_w * 3u;

        // Precompute page-space Y range for this output row.
        const uint32_t py0 = exact_1to1 ? oy : static_cast<uint32_t>((static_cast<uint64_t>(oy) * page_h) / out_h);
        const uint32_t py1 = exact_1to1 ? (oy + 1u) : std::max(py0 + 1u, static_cast<uint32_t>((static_cast<uint64_t>(oy + 1u) * page_h) / out_h));
        const float bg_sy = has_bg ? (((static_cast<float>(oy) + 0.5f) * static_cast<float>(bg_img.height) / static_cast<float>(out_h)) - 0.5f) : 0.0f;
        const uint32_t bg_y0 = bg_down ? static_cast<uint32_t>((static_cast<uint64_t>(oy) * bg_img.height) / out_h) : 0u;
        const uint32_t bg_y1 = bg_down ? static_cast<uint32_t>((static_cast<uint64_t>(oy + 1u) * bg_img.height) / out_h) : 0u;
        const uint32_t fg_y = has_fg ? std::min<uint32_t>(fg_img.height - 1u,
                                  static_cast<uint32_t>((static_cast<uint64_t>(py0) * fg_img.height) / page_h)) : 0u;

        for (uint32_t ox = 0; ox < out_w; ++ox) {
            // Background color
            uint8_t br = 255, bg = 255, bb = 255;
            if (has_bg) {
                if (bg_1to1) {
                    const uint8_t* p = bg_img.rgb.data() + (static_cast<size_t>(oy) * out_w + ox) * 3u;
                    br = p[0]; bg = p[1]; bb = p[2];
                } else if (bg_down) {
                    const uint32_t bx0 = static_cast<uint32_t>((static_cast<uint64_t>(ox) * bg_img.width) / out_w);
                    const uint32_t bx1 = static_cast<uint32_t>((static_cast<uint64_t>(ox + 1u) * bg_img.width) / out_w);
                    sample_area_rgb(bg_img, bx0, bg_y0, bx1, bg_y1, br, bg, bb);
                } else {
                    const float bg_sx = ((static_cast<float>(ox) + 0.5f) * static_cast<float>(bg_img.width) / static_cast<float>(out_w)) - 0.5f;
                    sample_bilinear_rgb(bg_img, bg_sx, bg_sy, br, bg, bb);
                }
            }

            uint8_t r = br, g = bg, b = bb;
            if (has_mask) {
                if (exact_1to1) {
                    if (ox < mask.width && oy < mask.height && mask.get(ox, oy)) {
                        if (has_fgbz) {
                            const PaletteColor pc = lookup_fgbz_color(fgbz, blit_map, mask.width, ox, oy);
                            r = pc.r; g = pc.g; b = pc.b;
                        } else if (has_fg) {
                            const uint32_t fx = std::min<uint32_t>(fg_img.width - 1u,
                                static_cast<uint32_t>((static_cast<uint64_t>(ox) * fg_img.width) / page_w));
                            const uint8_t* fp = fg_img.rgb.data() + (static_cast<size_t>(fg_y) * fg_img.width + fx) * 3u;
                            r = fp[0]; g = fp[1]; b = fp[2];
                        } else {
                            r = g = b = 0;
                        }
                    }
                } else {
                    // Anti-aliased area coverage of the bilevel mask over [px0, px1) x [py0, py1)
                    const uint32_t px0 = static_cast<uint32_t>((static_cast<uint64_t>(ox) * page_w) / out_w);
                    const uint32_t px1 = std::max(px0 + 1u, static_cast<uint32_t>((static_cast<uint64_t>(ox + 1u) * page_w) / out_w));
                    const uint32_t my0 = std::min(py0, mask.height);
                    const uint32_t my1 = std::min(py1, mask.height);
                    const uint32_t mx0 = std::min(px0, mask.width);
                    const uint32_t mx1 = std::min(px1, mask.width);
                    uint32_t fg_hits = 0;
                    uint32_t total_px = 0;
                    uint64_t fr_sum = 0, fg_sum = 0, fb_sum = 0;
                    for (uint32_t my = my0; my < my1; ++my) {
                        for (uint32_t mx = mx0; mx < mx1; ++mx) {
                            ++total_px;
                            if (mask.get(mx, my)) {
                                ++fg_hits;
                                if (has_fgbz) {
                                    const PaletteColor pc = lookup_fgbz_color(fgbz, blit_map, mask.width, mx, my);
                                    fr_sum += pc.r; fg_sum += pc.g; fb_sum += pc.b;
                                }
                            }
                        }
                    }
                    if (fg_hits > 0u && total_px > 0u) {
                        uint8_t fr = 0, fg_c = 0, fb = 0;
                        if (has_fgbz) {
                            fr = static_cast<uint8_t>((fr_sum + fg_hits / 2u) / fg_hits);
                            fg_c = static_cast<uint8_t>((fg_sum + fg_hits / 2u) / fg_hits);
                            fb = static_cast<uint8_t>((fb_sum + fg_hits / 2u) / fg_hits);
                        } else if (has_fg) {
                            const uint32_t fx = std::min<uint32_t>(fg_img.width - 1u,
                                static_cast<uint32_t>((static_cast<uint64_t>(px0) * fg_img.width) / page_w));
                            const uint8_t* fp = fg_img.rgb.data() + (static_cast<size_t>(fg_y) * fg_img.width + fx) * 3u;
                            fr = fp[0]; fg_c = fp[1]; fb = fp[2];
                        }
                        const uint32_t bg_w = total_px - fg_hits;
                        r = static_cast<uint8_t>((fr * fg_hits + br * bg_w + total_px / 2u) / total_px);
                        g = static_cast<uint8_t>((fg_c * fg_hits + bg * bg_w + total_px / 2u) / total_px);
                        b = static_cast<uint8_t>((fb * fg_hits + bb * bg_w + total_px / 2u) / total_px);
                    }
                }
            }

            if (!gamma_identity) {
                r = gamma_lut[r];
                g = gamma_lut[g];
                b = gamma_lut[b];
            }
            dst[ox * 3u + 0u] = r;
            dst[ox * 3u + 1u] = g;
            dst[ox * 3u + 2u] = b;
        }
    }

    // 6. Apply INFO rotation
    switch (info.rotation) {
        case Rotation::Cw90:   out = out.rotate_cw90(); break;
        case Rotation::Rot180: out = out.rotate_180(); break;
        case Rotation::Ccw90:  out = out.rotate_ccw90(); break;
        case Rotation::None:   break;
    }
    return !out.empty();
}

bool DjvuDocument::stream_page_rows(size_t page_idx, uint32_t& out_w, uint32_t& out_h,
                                    const RowCallback& on_row,
                                    const ExternalCodecFn& ext_codec,
                                    const std::atomic<bool>* cancelled) const {
    out_w = 0;
    out_h = 0;
    if (!on_row || page_idx >= pages_.size()) return false;
    const PageDesc& pd = pages_[page_idx];
    const PageInfo& info = pd.info;
    const uint32_t page_w = info.width;
    const uint32_t page_h = info.height;
    if (page_w == 0u || page_h == 0u) return false;

    // For 90/270 degree rotations, delegate to full render_page when within safe memory bounds.
    if (info.rotation == Rotation::Cw90 || info.rotation == Rotation::Ccw90) {
        if (static_cast<uint64_t>(page_w) * page_h > RgbImage::MAX_PIXELS) return false;
        RgbImage full;
        if (!render_page(page_idx, full, 0, 0, ext_codec, cancelled) || full.empty()) return false;
        out_w = full.width;
        out_h = full.height;
        for (uint32_t y = 0; y < full.height; ++y) {
            if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;
            if (!on_row(y, full.rgb.data() + static_cast<size_t>(y) * full.width * 3u)) return false;
        }
        return true;
    }

    std::vector<uint8_t> owned;
    const uint8_t* ptr = nullptr;
    size_t len = 0;
    if (!load_component_bytes(pd.form_offset, pd.form_size, pd.is_indirect, pd.id, owned, ptr, len)) {
        return false;
    }
    IffChunk page_form;
    const bool parsed = pd.is_indirect
                            ? parse_iff(ptr, len, page_form)
                            : parse_iff_chunk_at(ptr, len, 0u, page_form);
    if (!parsed || !page_form.is_form) return false;

    out_w = page_w;
    out_h = page_h;
    const bool rot180 = (info.rotation == Rotation::Rot180);
    constexpr uint32_t kBandRows = 256u;

    auto flip_row_horiz = [](uint8_t* row, uint32_t w) {
        for (uint32_t x = 0; x < w / 2u; ++x) {
            uint8_t* a = row + static_cast<size_t>(x) * 3u;
            uint8_t* b = row + static_cast<size_t>(w - 1u - x) * 3u;
            std::swap(a[0], b[0]);
            std::swap(a[1], b[1]);
            std::swap(a[2], b[2]);
        }
    };

    // 1. Standalone IW44 image (FORM:PM44 / FORM:BM44) — stream directly via banded IW44
    if (pd.is_iw44_only) {
        auto chunks = page_form.find_all(page_form.form_type);
        if (chunks.empty()) return false;
        Iw44Image iw;
        for (const IffChunk* c : chunks) {
            if (!iw.decode_chunk(c->data, c->length, cancelled)) return false;
        }
        if (iw.width() != page_w || iw.height() != page_h) return false;
        std::vector<uint8_t> band;
        for (uint32_t dy0 = 0; dy0 < page_h; dy0 += kBandRows) {
            if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;
            const uint32_t dy1 = std::min(page_h, dy0 + kBandRows);
            const uint32_t sy0 = rot180 ? (page_h - dy1) : dy0;
            const uint32_t sy1 = rot180 ? (page_h - dy0) : dy1;
            if (!iw.to_rgb_band(sy0, sy1, band, cancelled)) return false;
            const uint32_t bh = dy1 - dy0;
            for (uint32_t i = 0; i < bh; ++i) {
                const uint32_t src_i = rot180 ? (bh - 1u - i) : i;
                uint8_t* rptr = band.data() + static_cast<size_t>(src_i) * page_w * 3u;
                if (rot180) flip_row_horiz(rptr, page_w);
                if (!on_row(dy0 + i, rptr)) return false;
            }
        }
        return true;
    }

    // 2. Compound / bitonal FORM:DJVU — decode sparse IW44 BG44 (or external BG), FG, JB2 mask
    Iw44Image bg_iw;
    bool has_bg_iw = false;
    RgbImage bg_ext;
    const auto bg44_chunks = page_form.find_all(FOURCC_BG44);
    if (!bg44_chunks.empty()) {
        for (const IffChunk* c : bg44_chunks) {
            if (!bg_iw.decode_chunk(c->data, c->length, cancelled)) return false;
        }
        if (!iw44_reduction_is_legal(page_w, page_h, bg_iw.width(), bg_iw.height())) return false;
        has_bg_iw = true;
    } else if (const IffChunk* bgjp = page_form.find_first(FOURCC_BGJP)) {
        if (ext_codec) (void)ext_codec(bgjp->data, bgjp->length, false, bg_ext);
    } else if (const IffChunk* bg2k = page_form.find_first(FOURCC_BG2K)) {
        if (ext_codec) (void)ext_codec(bg2k->data, bg2k->length, true, bg_ext);
    }
    if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;

    bool has_fgbz = false;
    FgbzPalette fgbz;
    if (const IffChunk* fgbz_c = page_form.find_first(FOURCC_FGBZ)) {
        if (parse_fgbz_chunk(fgbz_c->data, fgbz_c->length, fgbz) && !fgbz.colors.empty()) {
            has_fgbz = true;
        }
    }
    RgbImage fg_img;
    if (!has_fgbz) {
        const auto fg44_chunks = page_form.find_all(FOURCC_FG44);
        if (!fg44_chunks.empty()) {
            Iw44Image fg_iw;
            for (const IffChunk* c : fg44_chunks) {
                if (!fg_iw.decode_chunk(c->data, c->length, cancelled)) return false;
            }
            if (!fg_iw.to_rgb(fg_img, 1u, cancelled)) return false;
        } else if (const IffChunk* fgjp = page_form.find_first(FOURCC_FGJP)) {
            if (ext_codec) (void)ext_codec(fgjp->data, fgjp->length, false, fg_img);
        } else if (const IffChunk* fg2k = page_form.find_first(FOURCC_FG2K)) {
            if (ext_codec) (void)ext_codec(fg2k->data, fg2k->length, true, fg_img);
        }
    }
    if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;

    Bitmap mask;
    std::vector<int32_t> blit_map;
    if (const IffChunk* sjbz = page_form.find_first(FOURCC_SJBZ)) {
        std::shared_ptr<Jb2Dict> shared_dict;
        (void)resolve_shared_dict(page_form, shared_dict, cancelled);
        if (has_fgbz) {
            if (!decode_jb2_image_indexed(sjbz->data, sjbz->length, shared_dict.get(),
                                          mask, blit_map, cancelled)) return false;
        } else {
            if (!decode_jb2_image(sjbz->data, sjbz->length, shared_dict.get(),
                                  mask, 0u, cancelled)) return false;
        }
    }
    if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;

    uint8_t gamma_lut[256];
    bool gamma_identity = true;
    build_gamma_lut(info.gamma, gamma_lut, gamma_identity);

    const bool has_fg = !fg_img.empty();
    const bool has_mask = !mask.empty();
    const bool has_bg_ext = !bg_ext.empty();
    const bool bg_iw_1to1 = has_bg_iw && (bg_iw.width() == page_w && bg_iw.height() == page_h);
    const bool bg_ext_1to1 = has_bg_ext && (bg_ext.width == page_w && bg_ext.height == page_h);

    std::vector<uint8_t> row_rgb(static_cast<size_t>(page_w) * 3u);
    RgbImage bg_band_img;

    for (uint32_t dy0 = 0; dy0 < page_h; dy0 += kBandRows) {
        if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;
        const uint32_t dy1 = std::min(page_h, dy0 + kBandRows);
        const uint32_t sy0 = rot180 ? (page_h - dy1) : dy0;
        const uint32_t sy1 = rot180 ? (page_h - dy0) : dy1;

        uint32_t bg_band_y0 = 0;
        if (has_bg_iw) {
            const uint32_t bg_w = bg_iw.width();
            const uint32_t bg_h = bg_iw.height();
            uint32_t by0 = 0, by1 = bg_h;
            if (bg_iw_1to1) {
                by0 = sy0;
                by1 = sy1;
            } else {
                const float f0 = ((static_cast<float>(sy0) + 0.5f) * static_cast<float>(bg_h) / static_cast<float>(page_h)) - 0.5f;
                const float f1 = ((static_cast<float>(sy1 - 1u) + 0.5f) * static_cast<float>(bg_h) / static_cast<float>(page_h)) - 0.5f;
                const int i0 = std::max(0, static_cast<int>(std::floor(f0)));
                const int i1 = std::min(static_cast<int>(bg_h), static_cast<int>(std::floor(f1)) + 2);
                by0 = static_cast<uint32_t>(i0);
                by1 = std::max(by0 + 1u, static_cast<uint32_t>(i1));
            }
            bg_band_y0 = by0;
            bg_band_img.width = bg_w;
            bg_band_img.height = by1 - by0;
            if (!bg_iw.to_rgb_band(by0, by1, bg_band_img.rgb, cancelled)) return false;
        }

        const uint32_t bh = dy1 - dy0;
        for (uint32_t i = 0; i < bh; ++i) {
            if ((i & 63u) == 0u && cancelled && cancelled->load(std::memory_order_relaxed)) return false;
            const uint32_t oy = rot180 ? (sy1 - 1u - i) : (sy0 + i);
            const uint32_t fg_y = has_fg ? std::min<uint32_t>(fg_img.height - 1u,
                                      static_cast<uint32_t>((static_cast<uint64_t>(oy) * fg_img.height) / page_h)) : 0u;
            const float bg_sy_iw = has_bg_iw
                ? ((((static_cast<float>(oy) + 0.5f) * static_cast<float>(bg_iw.height()) / static_cast<float>(page_h)) - 0.5f) -
                   static_cast<float>(bg_band_y0))
                : 0.0f;
            const float bg_sy_ext = has_bg_ext
                ? (((static_cast<float>(oy) + 0.5f) * static_cast<float>(bg_ext.height) / static_cast<float>(page_h)) - 0.5f)
                : 0.0f;

            uint8_t* dst = row_rgb.data();
            for (uint32_t ox = 0; ox < page_w; ++ox) {
                uint8_t br = 255, bg = 255, bb = 255;
                if (has_bg_iw) {
                    if (bg_iw_1to1) {
                        const uint8_t* p = bg_band_img.rgb.data() +
                            (static_cast<size_t>(oy - bg_band_y0) * page_w + ox) * 3u;
                        br = p[0]; bg = p[1]; bb = p[2];
                    } else {
                        const float bg_sx = ((static_cast<float>(ox) + 0.5f) * static_cast<float>(bg_iw.width()) / static_cast<float>(page_w)) - 0.5f;
                        sample_bilinear_rgb(bg_band_img, bg_sx, bg_sy_iw, br, bg, bb);
                    }
                } else if (has_bg_ext) {
                    if (bg_ext_1to1) {
                        const uint8_t* p = bg_ext.rgb.data() + (static_cast<size_t>(oy) * page_w + ox) * 3u;
                        br = p[0]; bg = p[1]; bb = p[2];
                    } else {
                        const float bg_sx = ((static_cast<float>(ox) + 0.5f) * static_cast<float>(bg_ext.width) / static_cast<float>(page_w)) - 0.5f;
                        sample_bilinear_rgb(bg_ext, bg_sx, bg_sy_ext, br, bg, bb);
                    }
                }

                uint8_t r = br, g = bg, b = bb;
                if (has_mask && ox < mask.width && oy < mask.height && mask.get(ox, oy)) {
                    if (has_fgbz) {
                        const PaletteColor pc = lookup_fgbz_color(fgbz, blit_map, mask.width, ox, oy);
                        r = pc.r; g = pc.g; b = pc.b;
                    } else if (has_fg) {
                        const uint32_t fx = std::min<uint32_t>(fg_img.width - 1u,
                            static_cast<uint32_t>((static_cast<uint64_t>(ox) * fg_img.width) / page_w));
                        const uint8_t* fp = fg_img.rgb.data() + (static_cast<size_t>(fg_y) * fg_img.width + fx) * 3u;
                        r = fp[0]; g = fp[1]; b = fp[2];
                    } else {
                        r = g = b = 0;
                    }
                }

                if (!gamma_identity) {
                    r = gamma_lut[r];
                    g = gamma_lut[g];
                    b = gamma_lut[b];
                }
                dst[ox * 3u + 0u] = r;
                dst[ox * 3u + 1u] = g;
                dst[ox * 3u + 2u] = b;
            }
            if (rot180) flip_row_horiz(dst, page_w);
            if (!on_row(dy0 + i, dst)) return false;
        }
    }
    return true;
}

} // namespace djvu
