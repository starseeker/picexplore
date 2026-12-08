#include "archive_image_provider.h"
#include "lok_bridge.h"
#include "platform.h"
#include "utils.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <list>
#include <memory>
#include <mutex>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <xxhash.h>
#include <zlib.h>

#ifdef PICEXPLORE_HAVE_LIBARCHIVE
#include <archive.h>
#include <archive_entry.h>
#endif

namespace fs = std::filesystem;

namespace {

constexpr uint64_t MAX_ZIP_CD_BYTES = 64ULL * 1024 * 1024;
constexpr uint64_t MAX_MEMBER_BYTES = 128ULL * 1024 * 1024;
constexpr uint64_t MAX_SEQ_MEMBER_BYTES = 64ULL * 1024 * 1024;
constexpr uint64_t MAX_PER_ARCHIVE_CACHE_BYTES = 256ULL * 1024 * 1024;
constexpr uint64_t MAX_TOTAL_ARCHIVE_CACHE_BYTES = 512ULL * 1024 * 1024;

inline uint16_t rd_le16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

inline uint32_t rd_le32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

inline uint64_t rd_le64(const uint8_t* p) {
    return static_cast<uint64_t>(rd_le32(p)) |
           (static_cast<uint64_t>(rd_le32(p + 4)) << 32);
}

std::string to_lower_ascii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

bool is_supported_member_image_ext(const std::string& lower_ext) {
    return lower_ext == "jpg" || lower_ext == "jpeg" ||
           lower_ext == "png" || lower_ext == "webp" ||
           lower_ext == "tif" || lower_ext == "tiff" ||
           lower_ext == "bmp" || lower_ext == "tga" ||
           lower_ext == "gif" || lower_ext == "ppm" ||
           lower_ext == "pgm" || lower_ext == "pnm" ||
           lower_ext == "psd" || lower_ext == "hdr" ||
           lower_ext == "djvu" || lower_ext == "djv" ||
           lower_ext == "svg" ||
           lower_ext == "dng" || lower_ext == "cr2" || lower_ext == "cr3" ||
           lower_ext == "nef" || lower_ext == "arw" || lower_ext == "orf" ||
           lower_ext == "rw2" || lower_ext == "pef" || lower_ext == "srw" ||
           lower_ext == "raf"
#ifdef PICEXPLORE_HAVE_OPENJPEG
           || lower_ext == "jp2" || lower_ext == "j2k" ||
           lower_ext == "j2c" || lower_ext == "jpx"
#endif
#ifdef PICEXPLORE_HAVE_AVIF
           || lower_ext == "avif"
#endif
#ifdef PICEXPLORE_HAVE_JXL
           || lower_ext == "jxl"
#endif
#ifdef PICEXPLORE_HAVE_HEIF
           || lower_ext == "heic" || lower_ext == "heif" || lower_ext == "hif"
#endif
           ;
}

bool is_odf_container_ext(const std::string& container_path) {
    std::string lower = to_lower_ascii(container_path);
    auto ends = [&](const char* suf) {
        size_t sl = std::strlen(suf);
        return lower.size() >= sl && lower.compare(lower.size() - sl, sl, suf) == 0;
    };
    return ends(".odt") || ends(".odp") || ends(".ods") || ends(".odg");
}

// Sanitize an archive entry path. Returns false if unsafe, hidden OS junk, or non-image.
bool sanitize_image_member_path(const std::string& raw, bool is_odf,
                                std::string& clean_out, std::string& ext_out) {
    if (raw.empty()) return false;
    std::string s = raw;
    std::replace(s.begin(), s.end(), '\\', '/');
    while (!s.empty() && s.front() == '/') s.erase(s.begin());
    if (s.empty() || s.back() == '/') return false;

    // Split into clean path components, rejecting ".." and empty/junk components
    std::vector<std::string> parts;
    size_t start = 0;
    while (start < s.size()) {
        size_t slash = s.find('/', start);
        std::string comp = (slash == std::string::npos) ? s.substr(start) : s.substr(start, slash - start);
        if (comp == "..") return false;
        if (!comp.empty() && comp != ".") {
            if (comp.find('\0') != std::string::npos) return false;
            parts.push_back(std::move(comp));
        }
        if (slash == std::string::npos) break;
        start = slash + 1;
    }
    if (parts.empty()) return false;

    // Skip macOS/Windows metadata junk
    if (parts[0] == "__MACOSX") return false;
    const std::string& leaf = parts.back();
    if (leaf.rfind("._", 0) == 0) return false;
    const std::string lower_leaf = to_lower_ascii(leaf);
    if (lower_leaf == ".ds_store" || lower_leaf == "thumbs.db") return false;

    // For OpenDocument (.odt/.odp/.ods/.odg), skip the synthetic page thumbnail preview
    if (is_odf && parts.size() == 2 && to_lower_ascii(parts[0]) == "thumbnails" &&
        lower_leaf.rfind("thumbnail.", 0) == 0) {
        return false;
    }

    size_t dot = lower_leaf.find_last_of('.');
    if (dot == std::string::npos || dot + 1 >= lower_leaf.size()) return false;
    std::string ext = lower_leaf.substr(dot + 1);
    if (!is_supported_member_image_ext(ext)) return false;

    clean_out.clear();
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) clean_out.push_back('/');
        clean_out += parts[i];
    }
    ext_out = std::move(ext);
    return true;
}

std::string format_xxh128_hex(XXH128_hash_t h) {
    char buf[33];
    std::snprintf(buf, sizeof(buf), "%016llx%016llx",
                  static_cast<unsigned long long>(h.high64),
                  static_cast<unsigned long long>(h.low64));
    return std::string(buf, 32);
}

std::string container_stamp_key(const std::string& container_path, const FileStamp& stamp) {
    XXH3_state_t* st = XXH3_createState();
    if (!st) return "fallback";
    XXH3_128bits_reset(st);
    XXH3_128bits_update(st, container_path.data(), container_path.size());
    uint64_t meta[4] = {
        stamp.size,
        static_cast<uint64_t>(stamp.modified_ns),
        stamp.device,
        stamp.inode
    };
    XXH3_128bits_update(st, meta, sizeof(meta));
    XXH128_hash_t digest = XXH3_128bits_digest(st);
    XXH3_freeState(st);
    return format_xxh128_hex(digest);
}

// -----------------------------------------------------------------------------
// Built-in MIT Random-Access ZIP / ZIP64 Index & Thread-Safe LRU Cache
// -----------------------------------------------------------------------------

struct ZipMemberEntry {
    ArchiveImageDescriptor desc;
    uint64_t local_header_offset = 0;
    uint16_t method = 0;
};

struct ZipParsedIndex {
    FileStamp stamp;
    std::vector<ZipMemberEntry> entries;
    std::unordered_map<std::string, size_t> by_path;
};

class ZipIndexCache {
public:
    static constexpr size_t MAX_ENTRIES = 64;

    static ZipIndexCache& instance() {
        static ZipIndexCache cache;
        return cache;
    }

    std::shared_ptr<ZipParsedIndex> get(const std::string& path, const FileStamp& stamp) {
        if (!stamp.valid) return nullptr;
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = map_.find(path);
        if (it == map_.end()) return nullptr;
        if (it->second->second->stamp != stamp) {
            lru_.erase(it->second);
            map_.erase(it);
            return nullptr;
        }
        lru_.splice(lru_.begin(), lru_, it->second);
        return it->second->second;
    }

    void put(const std::string& path, std::shared_ptr<ZipParsedIndex> idx) {
        if (!idx || !idx->stamp.valid) return;
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = map_.find(path);
        if (it != map_.end()) {
            it->second->second = std::move(idx);
            lru_.splice(lru_.begin(), lru_, it->second);
            return;
        }
        if (lru_.size() >= MAX_ENTRIES) {
            map_.erase(lru_.back().first);
            lru_.pop_back();
        }
        lru_.emplace_front(path, std::move(idx));
        map_[path] = lru_.begin();
    }

private:
    using ListType = std::list<std::pair<std::string, std::shared_ptr<ZipParsedIndex>>>;
    std::mutex mutex_;
    ListType lru_;
    std::unordered_map<std::string, ListType::iterator> map_;
};

bool is_zip_container_file(const std::string& path) {
    const ContainerKind kind = classify_container_file(path);
    if (kind == ContainerKind::OfficeZip) return true;
    if (kind == ContainerKind::Archive && !is_sequential_archive_file(path)) return true;
    return false;
}

std::shared_ptr<ZipParsedIndex> load_zip_index(const std::string& path,
                                               std::string* error_out = nullptr) {
    FileStamp stamp;
    if (!read_file_stamp(path, stamp)) {
        if (error_out) *error_out = "Cannot stat ZIP container";
        return nullptr;
    }
    if (auto cached = ZipIndexCache::instance().get(path, stamp)) {
        return cached;
    }

    std::ifstream file(path, std::ios::binary);
    if (!file.is_open()) {
        if (error_out) *error_out = "Cannot open ZIP container";
        return nullptr;
    }
    file.seekg(0, std::ios::end);
    const std::streamoff end_pos = file.tellg();
    if (end_pos < 22) {
        if (error_out) *error_out = "File too small to be a ZIP archive";
        return nullptr;
    }
    const uint64_t file_size = static_cast<uint64_t>(end_pos);

    // Scan tail (up to 65557 bytes) for End-of-Central-Directory (PK\x05\x06)
    const size_t tail_len = static_cast<size_t>(std::min<uint64_t>(file_size, 65557ULL));
    const uint64_t tail_off = file_size - tail_len;
    std::vector<uint8_t> tail(tail_len);
    file.seekg(static_cast<std::streamoff>(tail_off), std::ios::beg);
    file.read(reinterpret_cast<char*>(tail.data()), static_cast<std::streamsize>(tail_len));
    if (static_cast<size_t>(file.gcount()) != tail_len) {
        if (error_out) *error_out = "Failed to read ZIP tail";
        return nullptr;
    }

    size_t eocd_pos = std::string::npos;
    for (size_t i = tail_len - 22 + 1; i-- > 0;) {
        if (tail[i] == 0x50 && tail[i + 1] == 0x4B && tail[i + 2] == 0x05 && tail[i + 3] == 0x06) {
            const uint16_t comment_len = rd_le16(tail.data() + i + 20);
            if (i + 22 + comment_len == tail_len) {
                eocd_pos = i;
                break;
            }
        }
    }
    if (eocd_pos == std::string::npos) {
        if (error_out) *error_out = "ZIP End-of-Central-Directory not found";
        return nullptr;
    }

    const uint8_t* eocd = tail.data() + eocd_pos;
    uint64_t entry_count = rd_le16(eocd + 10);
    uint64_t cd_size = rd_le32(eocd + 12);
    uint64_t cd_offset = rd_le32(eocd + 16);
    const uint64_t eocd_abs_off = tail_off + eocd_pos;

    // Handle ZIP64 EOCD Locator (20 bytes immediately preceding EOCD)
    if (eocd_abs_off >= 20 &&
        (entry_count == 0xFFFF || cd_size == 0xFFFFFFFFULL || cd_offset == 0xFFFFFFFFULL)) {
        uint8_t loc[20];
        file.seekg(static_cast<std::streamoff>(eocd_abs_off - 20), std::ios::beg);
        file.read(reinterpret_cast<char*>(loc), 20);
        if (file.gcount() == 20 && rd_le32(loc) == 0x07064B50U) {
            const uint64_t z64_eocd_off = rd_le64(loc + 8);
            if (z64_eocd_off + 56 <= file_size) {
                uint8_t z64[56];
                file.seekg(static_cast<std::streamoff>(z64_eocd_off), std::ios::beg);
                file.read(reinterpret_cast<char*>(z64), 56);
                if (file.gcount() == 56 && rd_le32(z64) == 0x06064B50U) {
                    entry_count = rd_le64(z64 + 32);
                    cd_size = rd_le64(z64 + 40);
                    cd_offset = rd_le64(z64 + 48);
                }
            }
        }
    }

    if (cd_size > MAX_ZIP_CD_BYTES || cd_offset > file_size || cd_size > file_size - cd_offset) {
        if (error_out) *error_out = "Invalid ZIP Central Directory bounds";
        return nullptr;
    }

    std::vector<uint8_t> cd(static_cast<size_t>(cd_size));
    if (cd_size > 0) {
        file.seekg(static_cast<std::streamoff>(cd_offset), std::ios::beg);
        file.read(reinterpret_cast<char*>(cd.data()), static_cast<std::streamsize>(cd_size));
        if (static_cast<uint64_t>(file.gcount()) != cd_size) {
            if (error_out) *error_out = "Failed to read ZIP Central Directory";
            return nullptr;
        }
    }

    auto idx = std::make_shared<ZipParsedIndex>();
    idx->stamp = stamp;
    const bool is_odf = is_odf_container_ext(path);

    size_t pos = 0;
    uint64_t parsed = 0;
    while (pos + 46 <= cd.size() && parsed < entry_count) {
        if (rd_le32(cd.data() + pos) != 0x02014B50U) break;
        const uint16_t flags = rd_le16(cd.data() + pos + 8);
        const uint16_t method = rd_le16(cd.data() + pos + 10);
        uint64_t comp_size = rd_le32(cd.data() + pos + 20);
        uint64_t uncomp_size = rd_le32(cd.data() + pos + 24);
        const uint16_t name_len = rd_le16(cd.data() + pos + 28);
        const uint16_t extra_len = rd_le16(cd.data() + pos + 30);
        const uint16_t comment_len = rd_le16(cd.data() + pos + 32);
        uint64_t local_off = rd_le32(cd.data() + pos + 42);

        const size_t next_pos = pos + 46 + name_len + extra_len + comment_len;
        if (next_pos > cd.size()) break;

        // Parse ZIP64 extra field if needed
        if (uncomp_size == 0xFFFFFFFFULL || comp_size == 0xFFFFFFFFULL || local_off == 0xFFFFFFFFULL) {
            size_t ep = pos + 46 + name_len;
            const size_t eend = ep + extra_len;
            while (ep + 4 <= eend) {
                const uint16_t hid = rd_le16(cd.data() + ep);
                const uint16_t hsz = rd_le16(cd.data() + ep + 2);
                ep += 4;
                if (ep + hsz > eend) break;
                if (hid == 0x0001) {
                    size_t fpos = ep;
                    if (uncomp_size == 0xFFFFFFFFULL && fpos + 8 <= ep + hsz) {
                        uncomp_size = rd_le64(cd.data() + fpos);
                        fpos += 8;
                    }
                    if (comp_size == 0xFFFFFFFFULL && fpos + 8 <= ep + hsz) {
                        comp_size = rd_le64(cd.data() + fpos);
                        fpos += 8;
                    }
                    if (local_off == 0xFFFFFFFFULL && fpos + 8 <= ep + hsz) {
                        local_off = rd_le64(cd.data() + fpos);
                        fpos += 8;
                    }
                    break;
                }
                ep += hsz;
            }
        }

        std::string raw_name(reinterpret_cast<const char*>(cd.data() + pos + 46), name_len);
        const bool encrypted = (flags & 0x0001) != 0;

        pos = next_pos;
        ++parsed;

        if (encrypted) continue;
        if (uncomp_size == 0 || uncomp_size > MAX_MEMBER_BYTES || comp_size > MAX_MEMBER_BYTES) continue;
        if (local_off + 30 > file_size) continue;

        std::string clean_path, ext;
        if (!sanitize_image_member_path(raw_name, is_odf, clean_path, ext)) continue;
        if (idx->by_path.count(clean_path)) continue;

        ZipMemberEntry entry;
        entry.desc.member_path = clean_path;
        entry.desc.compressed_size = comp_size;
        entry.desc.uncompressed_size = uncomp_size;
        entry.desc.ext = std::move(ext);
        entry.local_header_offset = local_off;
        entry.method = method;

        idx->by_path[clean_path] = idx->entries.size();
        idx->entries.push_back(std::move(entry));
    }

    ZipIndexCache::instance().put(path, idx);
    return idx;
}

bool inflate_raw_deflate(const uint8_t* src, size_t src_len,
                         size_t expected_uncomp_size,
                         std::vector<uint8_t>& out,
                         const std::atomic<bool>* cancelled) {
    z_stream zs{};
    if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) return false;

    zs.next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(src));
    zs.avail_in = static_cast<uInt>(src_len);

    out.clear();
    if (expected_uncomp_size > 0 && expected_uncomp_size <= MAX_MEMBER_BYTES) {
        out.reserve(expected_uncomp_size);
    }

    uint8_t chunk[32768];
    int ret = Z_OK;
    while (ret == Z_OK) {
        if (cancelled && cancelled->load(std::memory_order_relaxed)) {
            inflateEnd(&zs);
            out.clear();
            return false;
        }
        zs.next_out = chunk;
        zs.avail_out = sizeof(chunk);
        ret = inflate(&zs, Z_NO_FLUSH);
        const size_t produced = sizeof(chunk) - zs.avail_out;
        if (produced > 0) {
            if (out.size() + produced > MAX_MEMBER_BYTES) {
                inflateEnd(&zs);
                out.clear();
                return false;
            }
            out.insert(out.end(), chunk, chunk + produced);
        }
        if (ret == Z_STREAM_END) break;
        if (ret != Z_OK && ret != Z_BUF_ERROR) break;
        if (ret == Z_BUF_ERROR && produced == 0) break;
    }

    inflateEnd(&zs);
    return (ret == Z_STREAM_END) || (!out.empty() && out.size() == expected_uncomp_size);
}

bool extract_zip_member_native(const std::string& container_path,
                               const ZipMemberEntry& entry,
                               std::vector<uint8_t>& out_bytes,
                               const std::atomic<bool>* cancelled) {
    if (entry.method != 0 && entry.method != 8) return false;
    if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;

    std::ifstream file(container_path, std::ios::binary);
    if (!file.is_open()) return false;

    uint8_t lfh[30];
    file.seekg(static_cast<std::streamoff>(entry.local_header_offset), std::ios::beg);
    file.read(reinterpret_cast<char*>(lfh), 30);
    if (file.gcount() != 30 || rd_le32(lfh) != 0x04034B50U) return false;

    const uint16_t lname_len = rd_le16(lfh + 26);
    const uint16_t lextra_len = rd_le16(lfh + 28);
    const uint64_t data_off = entry.local_header_offset + 30ULL + lname_len + lextra_len;
    file.seekg(static_cast<std::streamoff>(data_off), std::ios::beg);

    std::vector<uint8_t> comp(static_cast<size_t>(entry.desc.compressed_size));
    if (!comp.empty()) {
        file.read(reinterpret_cast<char*>(comp.data()), static_cast<std::streamsize>(comp.size()));
        if (static_cast<size_t>(file.gcount()) != comp.size()) return false;
    }
    if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;

    if (entry.method == 0) {
        out_bytes = std::move(comp);
        return !out_bytes.empty();
    }
    return inflate_raw_deflate(comp.data(), comp.size(),
                               static_cast<size_t>(entry.desc.uncompressed_size),
                               out_bytes, cancelled);
}

// -----------------------------------------------------------------------------
// Bounded On-Disk Single-Pass Extraction Cache for Sequential Archives (libarchive)
// -----------------------------------------------------------------------------

struct CachedSeqArchive {
    FileStamp stamp;
    std::string cache_subdir;
    std::vector<ArchiveImageDescriptor> descriptors;
    std::unordered_map<std::string, std::string> member_to_disk; // member_path -> extracted file path
};

class SequentialArchiveCache {
public:
    static SequentialArchiveCache& instance() {
        static SequentialArchiveCache cache;
        return cache;
    }

    std::shared_ptr<std::mutex> lock_for(const std::string& path) {
        std::lock_guard<std::mutex> g(lock_map_mutex_);
        auto& ptr = container_locks_[path];
        if (!ptr) ptr = std::make_shared<std::mutex>();
        return ptr;
    }

    std::shared_ptr<CachedSeqArchive> get_mem(const std::string& path, const FileStamp& stamp) {
        std::lock_guard<std::mutex> g(mem_mutex_);
        auto it = mem_map_.find(path);
        if (it == mem_map_.end()) return nullptr;
        if (it->second->second->stamp != stamp) {
            mem_lru_.erase(it->second);
            mem_map_.erase(it);
            return nullptr;
        }
        mem_lru_.splice(mem_lru_.begin(), mem_lru_, it->second);
        return it->second->second;
    }

    void put_mem(const std::string& path, std::shared_ptr<CachedSeqArchive> rec) {
        std::lock_guard<std::mutex> g(mem_mutex_);
        auto it = mem_map_.find(path);
        if (it != mem_map_.end()) {
            it->second->second = std::move(rec);
            mem_lru_.splice(mem_lru_.begin(), mem_lru_, it->second);
            return;
        }
        if (mem_lru_.size() >= 32) {
            mem_map_.erase(mem_lru_.back().first);
            mem_lru_.pop_back();
        }
        mem_lru_.emplace_front(path, std::move(rec));
        mem_map_[path] = mem_lru_.begin();
    }

    static fs::path cache_root() {
        return fs::path(get_picexplore_cache_dir(true)) / "archive_cache";
    }

    // Load previously extracted manifest from disk if present and valid.
    std::shared_ptr<CachedSeqArchive> try_load_disk(const std::string& container_path,
                                                    const FileStamp& stamp) {
        const std::string key = container_stamp_key(container_path, stamp);
        const fs::path subdir = cache_root() / key;
        const fs::path manifest_path = subdir / "manifest.v1";
        std::ifstream in(manifest_path, std::ios::binary);
        if (!in.is_open()) return nullptr;

        auto rec = std::make_shared<CachedSeqArchive>();
        rec->stamp = stamp;
        rec->cache_subdir = subdir.string();

        std::string line;
        while (std::getline(in, line)) {
            if (line.empty()) continue;
            // Format: idx\tcomp\tuncomp\tw\th\text\tcached\tmember_path
            std::vector<std::string> cols;
            size_t start = 0;
            for (int c = 0; c < 7; ++c) {
                size_t tab = line.find('\t', start);
                if (tab == std::string::npos) { cols.clear(); break; }
                cols.push_back(line.substr(start, tab - start));
                start = tab + 1;
            }
            if (cols.size() != 7 || start >= line.size()) continue;
            std::string mpath = line.substr(start);
            ArchiveImageDescriptor d;
            try {
                uint64_t idx = std::stoull(cols[0]);
                d.compressed_size = std::stoull(cols[1]);
                d.uncompressed_size = std::stoull(cols[2]);
                d.width = std::stoi(cols[3]);
                d.height = std::stoi(cols[4]);
                d.ext = cols[5];
                bool cached = (cols[6] == "1");
                d.member_path = mpath;
                if (cached) {
                    fs::path fpath = subdir / (std::to_string(idx) + "." + d.ext);
                    std::error_code ec;
                    if (fs::is_regular_file(fpath, ec) && !ec) {
                        rec->member_to_disk[mpath] = fpath.string();
                    }
                }
                rec->descriptors.push_back(std::move(d));
            } catch (...) {
                continue;
            }
        }
        put_mem(container_path, rec);
        return rec;
    }

    // Prune oldest archive_cache subdirectories when total disk usage exceeds 512 MB.
    void prune_disk_cache_if_needed(const std::string& keep_subdir_name) {
        std::lock_guard<std::mutex> g(prune_mutex_);
        const fs::path root = cache_root();
        std::error_code ec;
        if (!fs::is_directory(root, ec)) return;

        struct SubInfo {
            fs::path path;
            fs::file_time_type mtime;
            uint64_t bytes = 0;
        };
        std::vector<SubInfo> subs;
        uint64_t total_bytes = 0;
        for (const auto& entry : fs::directory_iterator(root, ec)) {
            if (!entry.is_directory(ec)) continue;
            const std::string dname = entry.path().filename().string();
            // Clean up orphaned .tmp.<pid> directories left behind by killed/crashed runs
            const size_t tmp_pos = dname.find(".tmp.");
            if (tmp_pos != std::string::npos) {
                const auto age = fs::file_time_type::clock::now() - entry.last_write_time(ec);
                if (!ec && age > std::chrono::minutes(10)) {
                    fs::remove_all(entry.path(), ec);
                    continue;
                }
            }
            SubInfo info;
            info.path = entry.path();
            info.mtime = entry.last_write_time(ec);
            for (const auto& f : fs::recursive_directory_iterator(entry.path(), ec)) {
                if (f.is_regular_file(ec)) {
                    info.bytes += f.file_size(ec);
                }
            }
            total_bytes += info.bytes;
            subs.push_back(std::move(info));
        }

        if (total_bytes <= MAX_TOTAL_ARCHIVE_CACHE_BYTES) return;
        std::sort(subs.begin(), subs.end(), [](const SubInfo& a, const SubInfo& b) {
            return a.mtime < b.mtime;
        });
        for (const auto& s : subs) {
            if (total_bytes <= (MAX_TOTAL_ARCHIVE_CACHE_BYTES * 3) / 4) break;
            if (s.path.filename().string() == keep_subdir_name) continue;
            fs::remove_all(s.path, ec);
            total_bytes = (total_bytes > s.bytes) ? (total_bytes - s.bytes) : 0;
        }
    }

private:
    using ListType = std::list<std::pair<std::string, std::shared_ptr<CachedSeqArchive>>>;
    std::mutex lock_map_mutex_;
    std::unordered_map<std::string, std::shared_ptr<std::mutex>> container_locks_;
    std::mutex mem_mutex_;
    ListType mem_lru_;
    std::unordered_map<std::string, ListType::iterator> mem_map_;
    std::mutex prune_mutex_;
};

#ifdef PICEXPLORE_HAVE_LIBARCHIVE
std::shared_ptr<CachedSeqArchive> scan_and_cache_libarchive(const std::string& container_path,
                                                            const FileStamp& stamp,
                                                            const std::atomic<bool>* cancelled,
                                                            std::string* error_out) {
    auto& cache = SequentialArchiveCache::instance();
    if (auto mem = cache.get_mem(container_path, stamp)) return mem;

    auto per_lock = cache.lock_for(container_path);
    std::lock_guard<std::mutex> guard(*per_lock);

    if (auto mem = cache.get_mem(container_path, stamp)) return mem;
    if (auto disk = cache.try_load_disk(container_path, stamp)) return disk;

    struct archive* a = archive_read_new();
    if (!a) return nullptr;
    archive_read_support_filter_all(a);
    archive_read_support_format_all(a);

    if (archive_read_open_filename(a, container_path.c_str(), 65536) != ARCHIVE_OK) {
        if (error_out) *error_out = archive_error_string(a) ? archive_error_string(a) : "Cannot open archive";
        archive_read_free(a);
        return nullptr;
    }

    const std::string key = container_stamp_key(container_path, stamp);
    const fs::path final_dir = SequentialArchiveCache::cache_root() / key;
    const fs::path tmp_dir = SequentialArchiveCache::cache_root() /
                             (key + ".tmp." + std::to_string(platform::current_process_id()));
    std::error_code ec;
    fs::remove_all(tmp_dir, ec);
    fs::create_directories(tmp_dir, ec);

    auto rec = std::make_shared<CachedSeqArchive>();
    rec->stamp = stamp;
    rec->cache_subdir = final_dir.string();

    const bool is_odf = is_odf_container_ext(container_path);
    std::unordered_set<std::string> seen_members;
    std::ostringstream manifest;
    uint64_t cached_bytes = 0;
    uint64_t member_idx = 0;
    bool aborted = false;

    struct archive_entry* ae = nullptr;
    while (archive_read_next_header(a, &ae) == ARCHIVE_OK) {
        if (cancelled && cancelled->load(std::memory_order_relaxed)) {
            aborted = true;
            break;
        }
        if (archive_entry_filetype(ae) != AE_IFREG) {
            archive_read_data_skip(a);
            continue;
        }
        const char* raw_p = archive_entry_pathname(ae);
        if (!raw_p) {
            archive_read_data_skip(a);
            continue;
        }
        std::string clean_path, ext;
        if (!sanitize_image_member_path(raw_p, is_odf, clean_path, ext) ||
            !seen_members.insert(clean_path).second) {
            archive_read_data_skip(a);
            continue;
        }

        const la_int64_t declared_sz = archive_entry_size_is_set(ae) ? archive_entry_size(ae) : -1;
        if (declared_sz == 0 || (declared_sz > 0 && static_cast<uint64_t>(declared_sz) > MAX_SEQ_MEMBER_BYTES)) {
            archive_read_data_skip(a);
            continue;
        }

        // Read member data once in this single streaming pass
        std::vector<uint8_t> buf;
        if (declared_sz > 0) buf.reserve(static_cast<size_t>(declared_sz));
        uint8_t chunk[32768];
        bool too_big = false;
        for (;;) {
            if (cancelled && cancelled->load(std::memory_order_relaxed)) {
                aborted = true;
                break;
            }
            la_ssize_t n = archive_read_data(a, chunk, sizeof(chunk));
            if (n < 0) {
                buf.clear();
                break;
            }
            if (n == 0) break;
            if (buf.size() + static_cast<size_t>(n) > MAX_SEQ_MEMBER_BYTES) {
                too_big = true;
                buf.clear();
                break;
            }
            buf.insert(buf.end(), chunk, chunk + n);
        }
        if (aborted) break;
        if (too_big || buf.empty()) continue;

        const ImageProbe probed = probe_image_memory(buf.data(), buf.size(), ext);
        if (!probed) continue;

        ArchiveImageDescriptor d;
        d.member_path = clean_path;
        d.compressed_size = buf.size();
        d.uncompressed_size = buf.size();
        d.width = probed.width;
        d.height = probed.height;
        d.ext = ext;

        bool wrote_file = false;
        const uint64_t idx_now = member_idx++;
        if (cached_bytes + buf.size() <= MAX_PER_ARCHIVE_CACHE_BYTES) {
            const fs::path out_file = tmp_dir / (std::to_string(idx_now) + "." + ext);
            std::ofstream out(out_file, std::ios::binary | std::ios::trunc);
            if (out.is_open()) {
                out.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
                out.close();
                if (out.good()) {
                    wrote_file = true;
                    cached_bytes += buf.size();
                    rec->member_to_disk[clean_path] = (final_dir / (std::to_string(idx_now) + "." + ext)).string();
                }
            }
        }

        manifest << idx_now << '\t' << d.compressed_size << '\t' << d.uncompressed_size << '\t'
                 << d.width << '\t' << d.height << '\t' << d.ext << '\t'
                 << (wrote_file ? '1' : '0') << '\t' << d.member_path << '\n';
        rec->descriptors.push_back(std::move(d));
    }

    archive_read_free(a);

    if (aborted) {
        fs::remove_all(tmp_dir, ec);
        return nullptr;
    }

    // Write manifest and atomically publish cache directory
    {
        std::ofstream mf(tmp_dir / "manifest.v1", std::ios::binary | std::ios::trunc);
        mf << manifest.str();
        mf.close();
    }
    if (fs::exists(final_dir, ec)) {
        fs::remove_all(final_dir, ec);
    }
    fs::rename(tmp_dir, final_dir, ec);
    if (ec) {
        // Fallback: keep descriptors in memory without disk cache
        rec->member_to_disk.clear();
        fs::remove_all(tmp_dir, ec);
    } else {
        cache.prune_disk_cache_if_needed(key);
    }

    cache.put_mem(container_path, rec);
    return rec;
}

bool extract_member_via_libarchive_direct(const std::string& container_path,
                                          const std::string& target_member,
                                          std::vector<uint8_t>& out_bytes,
                                          const std::atomic<bool>* cancelled) {
    struct archive* a = archive_read_new();
    if (!a) return false;
    archive_read_support_filter_all(a);
    archive_read_support_format_all(a);
    if (archive_read_open_filename(a, container_path.c_str(), 65536) != ARCHIVE_OK) {
        archive_read_free(a);
        return false;
    }

    const bool is_odf = is_odf_container_ext(container_path);
    struct archive_entry* ae = nullptr;
    bool found = false;
    while (archive_read_next_header(a, &ae) == ARCHIVE_OK) {
        if (cancelled && cancelled->load(std::memory_order_relaxed)) break;
        if (archive_entry_filetype(ae) != AE_IFREG) {
            archive_read_data_skip(a);
            continue;
        }
        const char* raw_p = archive_entry_pathname(ae);
        std::string clean_path, ext;
        if (!raw_p || !sanitize_image_member_path(raw_p, is_odf, clean_path, ext) ||
            clean_path != target_member) {
            archive_read_data_skip(a);
            continue;
        }

        out_bytes.clear();
        uint8_t chunk[32768];
        for (;;) {
            if (cancelled && cancelled->load(std::memory_order_relaxed)) {
                out_bytes.clear();
                archive_read_free(a);
                return false;
            }
            la_ssize_t n = archive_read_data(a, chunk, sizeof(chunk));
            if (n < 0) { out_bytes.clear(); break; }
            if (n == 0) { found = !out_bytes.empty(); break; }
            if (out_bytes.size() + static_cast<size_t>(n) > MAX_MEMBER_BYTES) {
                out_bytes.clear();
                break;
            }
            out_bytes.insert(out_bytes.end(), chunk, chunk + n);
        }
        break;
    }
    archive_read_free(a);
    return found;
}
#endif // PICEXPLORE_HAVE_LIBARCHIVE

bool read_entire_file(const std::string& path, std::vector<uint8_t>& out_bytes) {
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) return false;
    in.seekg(0, std::ios::end);
    const std::streamoff sz = in.tellg();
    if (sz <= 0 || static_cast<uint64_t>(sz) > MAX_MEMBER_BYTES) return false;
    in.seekg(0, std::ios::beg);
    out_bytes.resize(static_cast<size_t>(sz));
    in.read(reinterpret_cast<char*>(out_bytes.data()), sz);
    return in.gcount() == sz;
}

class BuiltinArchiveImageProvider final : public ArchiveImageProvider {
public:
    bool list_images(const std::string& container_path,
                     std::vector<ArchiveImageDescriptor>& out_images,
                     const std::atomic<bool>* cancelled,
                     std::string* error_out) const override {
        out_images.clear();
        if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;

        if (classify_container_file(container_path) == ContainerKind::LegacyDoc) {
            std::string odf_path;
            if (!LokDocumentBridge::instance().ensure_converted_odf(container_path, odf_path, cancelled, error_out)) {
                return false;
            }
            auto idx = load_zip_index(odf_path, error_out);
            if (!idx) return false;
            out_images.reserve(idx->entries.size());
            for (const auto& e : idx->entries) {
                out_images.push_back(e.desc);
            }
            return true;
        }

        if (is_zip_container_file(container_path)) {
            auto idx = load_zip_index(container_path, error_out);
            if (!idx) return false;
            out_images.reserve(idx->entries.size());
            for (const auto& e : idx->entries) {
                out_images.push_back(e.desc);
            }
            return true;
        }

#ifdef PICEXPLORE_HAVE_LIBARCHIVE
        FileStamp stamp;
        if (!read_file_stamp(container_path, stamp)) {
            if (error_out) *error_out = "Cannot stat archive";
            return false;
        }
        auto rec = scan_and_cache_libarchive(container_path, stamp, cancelled, error_out);
        if (!rec) return false;
        out_images = rec->descriptors;
        return true;
#else
        if (error_out) *error_out = "Archive format requires libarchive support";
        return false;
#endif
    }

    bool extract_member(const std::string& container_path,
                        const std::string& member_path,
                        std::vector<uint8_t>& out_bytes,
                        const std::atomic<bool>* cancelled) const override {
        out_bytes.clear();
        if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;

        std::string effective_path = container_path;
        bool use_zip = is_zip_container_file(container_path);
        if (classify_container_file(container_path) == ContainerKind::LegacyDoc) {
            if (!LokDocumentBridge::instance().ensure_converted_odf(container_path, effective_path, cancelled)) {
                return false;
            }
            use_zip = true;
        }

        if (use_zip) {
            auto idx = load_zip_index(effective_path);
            if (!idx) return false;
            auto it = idx->by_path.find(member_path);
            if (it == idx->by_path.end()) return false;
            const auto& entry = idx->entries[it->second];
            if (extract_zip_member_native(effective_path, entry, out_bytes, cancelled)) {
                return true;
            }
#ifdef PICEXPLORE_HAVE_LIBARCHIVE
            // Fallback for non-Store/Deflate ZIP compression methods (LZMA, BZip2, Zstd, etc.)
            return extract_member_via_libarchive_direct(effective_path, member_path, out_bytes, cancelled);
#else
            return false;
#endif
        }

#ifdef PICEXPLORE_HAVE_LIBARCHIVE
        FileStamp stamp;
        if (!read_file_stamp(container_path, stamp)) return false;
        auto rec = scan_and_cache_libarchive(container_path, stamp, cancelled, nullptr);
        if (rec) {
            auto it = rec->member_to_disk.find(member_path);
            if (it != rec->member_to_disk.end() && read_entire_file(it->second, out_bytes)) {
                return true;
            }
        }
        return extract_member_via_libarchive_direct(container_path, member_path, out_bytes, cancelled);
#else
        return false;
#endif
    }

    bool materialize_member_file(const std::string& container_path,
                                 const std::string& member_path,
                                 std::string& out_disk_path,
                                 const std::atomic<bool>* cancelled) const override {
        out_disk_path.clear();
        if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;

        FileStamp stamp;
        if (!read_file_stamp(container_path, stamp)) return false;

#ifdef PICEXPLORE_HAVE_LIBARCHIVE
        if (!is_zip_container_file(container_path) &&
            classify_container_file(container_path) != ContainerKind::LegacyDoc) {
            auto rec = scan_and_cache_libarchive(container_path, stamp, cancelled, nullptr);
            if (rec) {
                auto it = rec->member_to_disk.find(member_path);
                if (it != rec->member_to_disk.end()) {
                    std::error_code ec;
                    if (fs::is_regular_file(it->second, ec) && !ec) {
                        out_disk_path = it->second;
                        return true;
                    }
                }
            }
        }
#endif

        // Extract bytes and cache to a deterministic bounded file under archive_cache/mat/
        std::vector<uint8_t> bytes;
        if (!extract_member(container_path, member_path, bytes, cancelled) || bytes.empty()) {
            return false;
        }
        std::string ext = "bin";
        size_t dot = member_path.find_last_of('.');
        if (dot != std::string::npos && dot + 1 < member_path.size()) {
            ext = to_lower_ascii(member_path.substr(dot + 1));
        }

        const std::string key = container_stamp_key(container_path + "#" + member_path, stamp);
        const fs::path mat_dir = SequentialArchiveCache::cache_root() / "mat";
        std::error_code ec;
        fs::create_directories(mat_dir, ec);
        const fs::path final_path = mat_dir / (key + "." + ext);
        if (fs::is_regular_file(final_path, ec) && !ec) {
            out_disk_path = final_path.string();
            return true;
        }
        const fs::path tmp_path = mat_dir / (key + ".tmp." + std::to_string(platform::current_process_id()));
        std::ofstream out(tmp_path, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) return false;
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        out.close();
        if (!out.good()) {
            fs::remove(tmp_path, ec);
            return false;
        }
        fs::rename(tmp_path, final_path, ec);
        if (ec) {
            fs::remove(tmp_path, ec);
            return false;
        }
        SequentialArchiveCache::instance().prune_disk_cache_if_needed("mat");
        out_disk_path = final_path.string();
        return true;
    }
};

} // namespace

const ArchiveImageProvider& default_archive_image_provider() {
    static const BuiltinArchiveImageProvider instance;
    return instance;
}
