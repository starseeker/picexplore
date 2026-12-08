#include "djvu_image_reader.h"
#include "djvu_document.h"
#include "xxhash.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <list>
#include <mutex>
#include <unordered_map>

namespace {

std::string format_xxh128(XXH128_hash_t h) {
    char buf[33];
    std::snprintf(buf, sizeof(buf), "%016llx%016llx",
                  static_cast<unsigned long long>(h.high64),
                  static_cast<unsigned long long>(h.low64));
    return std::string(buf, 32);
}

bool decode_djvu_external_codec(const uint8_t* data, size_t size, bool is_jp2, djvu::RgbImage& out) {
    if (!data || size == 0) return false;
    if (!is_jp2) {
        std::vector<uint8_t> rgb;
        int w = 0, h = 0;
        if (!decode_jpeg_memory(data, size, rgb, w, h, false) || w <= 0 || h <= 0) {
            return false;
        }
        out.width = static_cast<uint32_t>(w);
        out.height = static_cast<uint32_t>(h);
        out.rgb = std::move(rgb);
        return true;
    }
    DecodeResult dr = decode_image_memory(data, size, "jp2", 0, 0, nullptr);
    if (!dr || dr.width <= 0 || dr.height <= 0) return false;
    out.width = static_cast<uint32_t>(dr.width);
    out.height = static_cast<uint32_t>(dr.height);
    out.rgb = std::move(dr.rgb);
    return true;
}

} // namespace

struct DjvuImageProvider::Impl {
    static constexpr size_t MAX_CACHED_DOCS = 8;

    struct CachedDoc {
        std::string path;
        FileStamp stamp;
        djvu::DjvuDocument doc;
        std::mutex render_mu;
    };

    std::mutex cache_mu;
    std::list<std::shared_ptr<CachedDoc>> lru;
    std::unordered_map<std::string, std::list<std::shared_ptr<CachedDoc>>::iterator> index;

    std::shared_ptr<CachedDoc> get_or_open(const std::string& path) {
        FileStamp stamp;
        if (!read_file_stamp(path, stamp)) return nullptr;

        {
            std::lock_guard<std::mutex> lk(cache_mu);
            auto it = index.find(path);
            if (it != index.end()) {
                auto entry = *(it->second);
                if (entry->stamp == stamp) {
                    lru.splice(lru.begin(), lru, it->second);
                    return entry;
                }
                lru.erase(it->second);
                index.erase(it);
            }
        }

        auto fresh = std::make_shared<CachedDoc>();
        fresh->path = path;
        fresh->stamp = stamp;
        if (!fresh->doc.open_file(path)) return nullptr;

        FileStamp after;
        if (!read_file_stamp(path, after) || after != stamp) return nullptr;

        {
            std::lock_guard<std::mutex> lk(cache_mu);
            auto it = index.find(path);
            if (it != index.end()) {
                lru.erase(it->second);
                index.erase(it);
            }
            lru.push_front(fresh);
            index[path] = lru.begin();
            while (lru.size() > MAX_CACHED_DOCS) {
                auto back = lru.back();
                index.erase(back->path);
                lru.pop_back();
            }
        }
        return fresh;
    }
};

DjvuImageProvider::DjvuImageProvider() : impl_(std::make_unique<Impl>()) {}
DjvuImageProvider::~DjvuImageProvider() = default;

void DjvuImageProvider::clear_cache() {
    std::lock_guard<std::mutex> lk(impl_->cache_mu);
    impl_->lru.clear();
    impl_->index.clear();
}

bool DjvuImageProvider::list_pages(const std::string& djvu_path,
                                   std::vector<DjvuPageDescriptor>& out,
                                   const std::atomic<bool>* cancelled,
                                   std::vector<std::string>* indirect_siblings_out) {
    out.clear();
    if (indirect_siblings_out) indirect_siblings_out->clear();
    if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;
    auto entry = impl_->get_or_open(djvu_path);
    if (!entry) return false;
    const auto& pages = entry->doc.pages();
    out.reserve(pages.size());
    for (size_t i = 0; i < pages.size(); ++i) {
        if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;
        const auto& p = pages[i];
        DjvuPageDescriptor d;
        d.page = static_cast<int>(i + 1);
        d.width = static_cast<int>(p.info.display_width());
        d.height = static_cast<int>(p.info.display_height());
        d.encoded_size = p.form_size;
        out.push_back(d);
    }
    if (indirect_siblings_out && entry->doc.is_indirect_doc()) {
        for (const auto& sib : entry->doc.indirect_siblings()) {
            indirect_siblings_out->push_back(normalize_path(sib));
        }
    }
    return !out.empty();
}

bool DjvuImageProvider::probe_page(const std::string& djvu_path, int page_1based,
                                   DjvuPageDescriptor& out) {
    if (page_1based < 1) return false;
    auto entry = impl_->get_or_open(djvu_path);
    if (!entry) return false;
    const size_t idx = static_cast<size_t>(page_1based - 1);
    if (idx >= entry->doc.page_count()) return false;
    const auto& p = entry->doc.page_desc(idx);
    out.page = page_1based;
    out.width = static_cast<int>(p.info.display_width());
    out.height = static_cast<int>(p.info.display_height());
    out.encoded_size = p.form_size;
    return out.width > 0 && out.height > 0;
}

bool DjvuImageProvider::compute_page_hash(const std::string& djvu_path, int page_1based,
                                          std::string& hash_out,
                                          const std::atomic<bool>* cancelled) {
    hash_out.clear();
    if (page_1based < 1) return false;
    if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;
    auto entry = impl_->get_or_open(djvu_path);
    if (!entry) return false;
    const size_t idx = static_cast<size_t>(page_1based - 1);
    if (idx >= entry->doc.page_count()) return false;
    const auto& p = entry->doc.page_desc(idx);

    XXH3_state_t* st = XXH3_createState();
    if (!st) return false;
    XXH3_128bits_reset(st);
    const char tag[] = "DJVU_PAGE_V1";
    XXH3_128bits_update(st, tag, sizeof(tag));

    bool hashed_bytes = false;
    if (!p.is_indirect && p.form_size > 0) {
        std::ifstream in(djvu_path, std::ios::binary);
        if (in) {
            in.seekg(static_cast<std::streamoff>(p.form_offset), std::ios::beg);
            uint8_t buf[65536];
            size_t rem = p.form_size;
            hashed_bytes = true;
            while (rem > 0) {
                if (cancelled && cancelled->load(std::memory_order_relaxed)) {
                    XXH3_freeState(st);
                    return false;
                }
                const size_t chunk = std::min(rem, sizeof(buf));
                in.read(reinterpret_cast<char*>(buf), static_cast<std::streamsize>(chunk));
                const std::streamsize got = in.gcount();
                if (got <= 0) { hashed_bytes = false; break; }
                XXH3_128bits_update(st, buf, static_cast<size_t>(got));
                rem -= static_cast<size_t>(got);
            }
        }
    }
    if (!hashed_bytes) {
        // Fallback for indirect sibling or truncated form: hash page metadata + index + file stamp
        XXH3_128bits_update(st, djvu_path.data(), djvu_path.size());
        XXH3_128bits_update(st, &page_1based, sizeof(page_1based));
        XXH3_128bits_update(st, p.id.data(), p.id.size());
        XXH3_128bits_update(st, &entry->stamp.size, sizeof(entry->stamp.size));
        XXH3_128bits_update(st, &entry->stamp.modified_ns, sizeof(entry->stamp.modified_ns));
    }
    const XXH128_hash_t h = XXH3_128bits_digest(st);
    XXH3_freeState(st);
    hash_out = format_xxh128(h);
    return true;
}

bool DjvuImageProvider::decode_page(const std::string& djvu_path, int page_1based,
                                    int max_w, int max_h,
                                    std::vector<uint8_t>& rgb_out, int& out_w, int& out_h,
                                    const std::atomic<bool>* cancelled) {
    rgb_out.clear();
    out_w = out_h = 0;
    if (page_1based < 1) return false;
    if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;
    auto entry = impl_->get_or_open(djvu_path);
    if (!entry) return false;
    const size_t idx = static_cast<size_t>(page_1based - 1);
    if (idx >= entry->doc.page_count()) return false;

    djvu::RgbImage img;
    {
        std::lock_guard<std::mutex> lk(entry->render_mu);
        if (!entry->doc.render_page(idx, img,
                                    max_w > 0 ? static_cast<uint32_t>(max_w) : 0u,
                                    max_h > 0 ? static_cast<uint32_t>(max_h) : 0u,
                                    decode_djvu_external_codec, cancelled)) {
            return false;
        }
    }
    if (img.empty()) return false;
    out_w = static_cast<int>(img.width);
    out_h = static_cast<int>(img.height);
    rgb_out = std::move(img.rgb);
    return true;
}

bool DjvuImageProvider::stream_page_rows(const std::string& djvu_path, int page_1based,
                                         int& out_w, int& out_h,
                                         const std::function<bool(int y, const uint8_t* rgb_row)>& on_row,
                                         const std::atomic<bool>* cancelled) {
    out_w = out_h = 0;
    if (!on_row || page_1based < 1) return false;
    if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;
    auto entry = impl_->get_or_open(djvu_path);
    if (!entry) return false;
    const size_t idx = static_cast<size_t>(page_1based - 1);
    if (idx >= entry->doc.page_count()) return false;

    uint32_t uw = 0, uh = 0;
    std::lock_guard<std::mutex> lk(entry->render_mu);
    const bool ok = entry->doc.stream_page_rows(
        idx, uw, uh,
        [&](uint32_t y, const uint8_t* row) -> bool {
            if (out_w == 0) {
                out_w = static_cast<int>(uw);
                out_h = static_cast<int>(uh);
            }
            return on_row(static_cast<int>(y), row);
        },
        decode_djvu_external_codec, cancelled);
    if (ok) {
        out_w = static_cast<int>(uw);
        out_h = static_cast<int>(uh);
    }
    return ok;
}

DjvuImageProvider& default_djvu_image_provider() {
    static DjvuImageProvider instance;
    return instance;
}
