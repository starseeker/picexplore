/*
 * database.cpp - LMDB database and thumbnail operations for picexplore
 *
 * Copyright (c) 2025-2026 Clifford Yapp
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#include "database.h"
#include "djvu_image_reader.h"
#include "work_budget.h"
#include "sift_feature.h"
#include <filesystem>
#include <algorithm>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <unordered_set>
#include <unordered_map>
#include <sys/stat.h>

#include "stb_image.h"
#include "stb_image_resize2.h"

#define MAX_DB_SIZE 549755813888ULL

namespace fs = std::filesystem;

struct DatabaseEnvironment {
    MDB_env* env = nullptr;
    MDB_dbi dbi_meta = 0;
    MDB_dbi dbi_files = 0;
    MDB_dbi dbi_hashes = 0;
    MDB_dbi dbi_thumbs = 0;
    MDB_dbi dbi_sift = 0;
    MDB_dbi dbi_containers = 0;
    std::mutex write_mutex;

    ~DatabaseEnvironment() {
        if (env) mdb_env_close(env);
    }
};

namespace {

constexpr uint32_t META_MAGIC = 0x4154454D; // 'META'
constexpr uint32_t META_VERSION = 1;
constexpr size_t META_WIRE_SIZE_V1 = 32;
constexpr size_t META_WIRE_SIZE = 40;
constexpr uint32_t PDFC_MAGIC = 0x43464450; // 'PDFC'
constexpr uint32_t PDFC_VERSION = 2;

std::mutex environment_mutex;
std::unordered_map<std::string, std::weak_ptr<DatabaseEnvironment>> environments;

std::string database_identity(const std::string& path) {
    struct stat status{};
    if (stat(path.c_str(), &status) != 0) return "path:" + path;
    return "inode:" + std::to_string(status.st_dev) + ":" + std::to_string(status.st_ino);
}

struct ReadTransaction {
    MDB_txn* txn = nullptr;
    explicit ReadTransaction(MDB_env* env) {
        if (env) mdb_txn_begin(env, nullptr, MDB_RDONLY, &txn);
    }
    ~ReadTransaction() {
        if (txn) mdb_txn_abort(txn);
    }
    ReadTransaction(const ReadTransaction&) = delete;
    ReadTransaction& operator=(const ReadTransaction&) = delete;
};

void write_le32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFF);
}

void write_le64(uint8_t* p, uint64_t v) {
    for (int i = 0; i < 8; ++i) p[i] = static_cast<uint8_t>((v >> (i * 8)) & 0xFF);
}

uint32_t read_le32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t read_le64(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= (static_cast<uint64_t>(p[i]) << (i * 8));
    return v;
}

std::vector<uint8_t> serialize_metadata(const ImageMetadata& meta) {
    std::vector<uint8_t> buf(META_WIRE_SIZE, 0);
    write_le32(buf.data() + 0, META_MAGIC);
    write_le32(buf.data() + 4, META_VERSION);
    write_le64(buf.data() + 8, meta.file_size);
    write_le64(buf.data() + 16, meta.file_timestamp);
    write_le32(buf.data() + 24, static_cast<uint32_t>(meta.orig_width));
    write_le32(buf.data() + 28, static_cast<uint32_t>(meta.orig_height));
    write_le64(buf.data() + 32, static_cast<uint64_t>(meta.exif_timestamp));
    return buf;
}

bool deserialize_metadata(const void* data, size_t size, ImageMetadata& out) {
    if (!data || size < META_WIRE_SIZE_V1) return false;
    const auto* p = static_cast<const uint8_t*>(data);
    if (read_le32(p + 0) != META_MAGIC || read_le32(p + 4) != META_VERSION) return false;
    out.file_size = read_le64(p + 8);
    out.file_timestamp = read_le64(p + 16);
    out.orig_width = static_cast<int32_t>(read_le32(p + 24));
    out.orig_height = static_cast<int32_t>(read_le32(p + 28));
    out.exif_timestamp = (size >= META_WIRE_SIZE) ? static_cast<int64_t>(read_le64(p + 32)) : 0;
    return true;
}

void append_le16(std::vector<uint8_t>& buf, uint16_t v) {
    buf.push_back(static_cast<uint8_t>(v & 0xFF));
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
}

void append_le32(std::vector<uint8_t>& buf, uint32_t v) {
    uint8_t tmp[4];
    write_le32(tmp, v);
    buf.insert(buf.end(), tmp, tmp + 4);
}

void append_le64(std::vector<uint8_t>& buf, uint64_t v) {
    uint8_t tmp[8];
    write_le64(tmp, v);
    buf.insert(buf.end(), tmp, tmp + 8);
}

void append_short_str(std::vector<uint8_t>& buf, const std::string& s) {
    const uint16_t n = static_cast<uint16_t>(std::min<size_t>(s.size(), 65535));
    append_le16(buf, n);
    buf.insert(buf.end(), s.begin(), s.begin() + n);
}

bool read_short_str(const uint8_t* p, size_t size, size_t& off, std::string& out) {
    if (off + 2 > size) return false;
    const uint16_t n = static_cast<uint16_t>(p[off]) | (static_cast<uint16_t>(p[off + 1]) << 8);
    off += 2;
    if (off + n > size) return false;
    out.assign(reinterpret_cast<const char*>(p + off), n);
    off += n;
    return true;
}

std::vector<uint8_t> serialize_pdf_container(const FileStamp& stamp,
                                             const std::vector<PdfImageDescriptor>& images) {
    std::vector<uint8_t> buf;
    buf.reserve(56 + images.size() * 48);
    append_le32(buf, PDFC_MAGIC);
    append_le32(buf, PDFC_VERSION);
    append_le64(buf, stamp.device);
    append_le64(buf, stamp.inode);
    append_le64(buf, stamp.size);
    append_le64(buf, static_cast<uint64_t>(stamp.modified_ns));
    append_le64(buf, static_cast<uint64_t>(stamp.changed_ns));
    append_le32(buf, static_cast<uint32_t>(images.size()));
    for (const auto& img : images) {
        append_le32(buf, static_cast<uint32_t>(img.obj_num));
        append_le32(buf, static_cast<uint32_t>(img.page));
        append_le32(buf, static_cast<uint32_t>(img.width));
        append_le32(buf, static_cast<uint32_t>(img.height));
        append_le32(buf, static_cast<uint32_t>(img.bits_per_component));
        append_le64(buf, img.encoded_size);
        buf.push_back(img.has_smask ? 1 : 0);
        append_short_str(buf, img.ext);
        append_short_str(buf, img.filter);
        append_short_str(buf, img.colorspace);
    }
    return buf;
}

bool deserialize_pdf_container(const void* data, size_t size, CachedPdfContainer& out) {
    out = {};
    if (!data || size < 52) return false;
    const auto* p = static_cast<const uint8_t*>(data);
    if (read_le32(p + 0) != PDFC_MAGIC || read_le32(p + 4) != PDFC_VERSION) return false;
    size_t off = 8;
    out.stamp.device = read_le64(p + off); off += 8;
    out.stamp.inode = read_le64(p + off); off += 8;
    out.stamp.size = read_le64(p + off); off += 8;
    out.stamp.modified_ns = static_cast<int64_t>(read_le64(p + off)); off += 8;
    out.stamp.changed_ns = static_cast<int64_t>(read_le64(p + off)); off += 8;
    out.stamp.valid = true;
    const uint32_t count = read_le32(p + off); off += 4;
    if (count > 200000) return false;
    out.images.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        if (off + 29 > size) return false;
        PdfImageDescriptor d;
        d.obj_num = static_cast<int>(read_le32(p + off)); off += 4;
        d.page = static_cast<int>(read_le32(p + off)); off += 4;
        d.width = static_cast<int>(read_le32(p + off)); off += 4;
        d.height = static_cast<int>(read_le32(p + off)); off += 4;
        d.bits_per_component = static_cast<int>(read_le32(p + off)); off += 4;
        d.encoded_size = read_le64(p + off); off += 8;
        d.has_smask = (p[off++] & 1) != 0;
        if (!read_short_str(p, size, off, d.ext) ||
            !read_short_str(p, size, off, d.filter) ||
            !read_short_str(p, size, off, d.colorspace)) {
            return false;
        }
        out.images.push_back(std::move(d));
    }
    return true;
}

constexpr uint32_t ARCC_MAGIC = 0x43435241U; // "ARCC"
constexpr uint32_t ARCC_VERSION = 1;

void append_med_str(std::vector<uint8_t>& buf, const std::string& s) {
    const uint16_t n = static_cast<uint16_t>(std::min<size_t>(s.size(), 65535));
    buf.push_back(static_cast<uint8_t>(n & 0xFF));
    buf.push_back(static_cast<uint8_t>((n >> 8) & 0xFF));
    buf.insert(buf.end(), s.begin(), s.begin() + n);
}

bool read_med_str(const uint8_t* data, size_t size, size_t& off, std::string& out) {
    if (off + 2 > size) return false;
    const uint16_t n = static_cast<uint16_t>(data[off]) | (static_cast<uint16_t>(data[off + 1]) << 8);
    off += 2;
    if (off + n > size) return false;
    out.assign(reinterpret_cast<const char*>(data + off), n);
    off += n;
    return true;
}

std::vector<uint8_t> serialize_archive_container(const FileStamp& stamp,
                                                 const std::vector<ArchiveImageDescriptor>& images) {
    std::vector<uint8_t> buf;
    buf.reserve(56 + images.size() * 64);
    append_le32(buf, ARCC_MAGIC);
    append_le32(buf, ARCC_VERSION);
    append_le64(buf, stamp.device);
    append_le64(buf, stamp.inode);
    append_le64(buf, stamp.size);
    append_le64(buf, static_cast<uint64_t>(stamp.modified_ns));
    append_le64(buf, static_cast<uint64_t>(stamp.changed_ns));
    append_le32(buf, static_cast<uint32_t>(images.size()));
    for (const auto& img : images) {
        append_le64(buf, img.compressed_size);
        append_le64(buf, img.uncompressed_size);
        append_le32(buf, static_cast<uint32_t>(img.width));
        append_le32(buf, static_cast<uint32_t>(img.height));
        append_short_str(buf, img.ext);
        append_med_str(buf, img.member_path);
    }
    return buf;
}

bool deserialize_archive_container(const void* data, size_t size, CachedArchiveContainer& out) {
    out = {};
    if (!data || size < 52) return false;
    const auto* p = static_cast<const uint8_t*>(data);
    if (read_le32(p + 0) != ARCC_MAGIC || read_le32(p + 4) != ARCC_VERSION) return false;
    size_t off = 8;
    out.stamp.device = read_le64(p + off); off += 8;
    out.stamp.inode = read_le64(p + off); off += 8;
    out.stamp.size = read_le64(p + off); off += 8;
    out.stamp.modified_ns = static_cast<int64_t>(read_le64(p + off)); off += 8;
    out.stamp.changed_ns = static_cast<int64_t>(read_le64(p + off)); off += 8;
    out.stamp.valid = true;
    const uint32_t count = read_le32(p + off); off += 4;
    if (count > 200000) return false;
    out.images.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        if (off + 24 > size) return false;
        ArchiveImageDescriptor d;
        d.compressed_size = read_le64(p + off); off += 8;
        d.uncompressed_size = read_le64(p + off); off += 8;
        d.width = static_cast<int>(read_le32(p + off)); off += 4;
        d.height = static_cast<int>(read_le32(p + off)); off += 4;
        if (!read_short_str(p, size, off, d.ext) ||
            !read_med_str(p, size, off, d.member_path)) {
            return false;
        }
        out.images.push_back(std::move(d));
    }
    return true;
}

std::string archive_container_db_key(const std::string& path) {
    return "arc:" + path;
}

constexpr uint32_t DJVC_MAGIC = 0x43564A44U; // "DJVC"
constexpr uint32_t DJVC_VERSION = 1;

std::string djvu_container_db_key(const std::string& path) {
    return "djvu:" + path;
}

std::vector<uint8_t> serialize_djvu_container(const FileStamp& stamp,
                                              const std::vector<DjvuPageDescriptor>& pages,
                                              const std::vector<std::string>& siblings) {
    std::vector<uint8_t> buf;
    buf.reserve(60 + pages.size() * 20 + siblings.size() * 32);
    append_le32(buf, DJVC_MAGIC);
    append_le32(buf, DJVC_VERSION);
    append_le64(buf, stamp.device);
    append_le64(buf, stamp.inode);
    append_le64(buf, stamp.size);
    append_le64(buf, static_cast<uint64_t>(stamp.modified_ns));
    append_le64(buf, static_cast<uint64_t>(stamp.changed_ns));
    append_le32(buf, static_cast<uint32_t>(pages.size()));
    for (const auto& p : pages) {
        append_le32(buf, static_cast<uint32_t>(p.page));
        append_le32(buf, static_cast<uint32_t>(p.width));
        append_le32(buf, static_cast<uint32_t>(p.height));
        append_le64(buf, p.encoded_size);
    }
    append_le32(buf, static_cast<uint32_t>(siblings.size()));
    for (const auto& s : siblings) {
        append_med_str(buf, s);
    }
    return buf;
}

bool deserialize_djvu_container(const void* data, size_t size, CachedDjvuContainer& out) {
    out = {};
    if (!data || size < 56) return false;
    const auto* p = static_cast<const uint8_t*>(data);
    if (read_le32(p + 0) != DJVC_MAGIC || read_le32(p + 4) != DJVC_VERSION) return false;
    size_t off = 8;
    out.stamp.device = read_le64(p + off); off += 8;
    out.stamp.inode = read_le64(p + off); off += 8;
    out.stamp.size = read_le64(p + off); off += 8;
    out.stamp.modified_ns = static_cast<int64_t>(read_le64(p + off)); off += 8;
    out.stamp.changed_ns = static_cast<int64_t>(read_le64(p + off)); off += 8;
    out.stamp.valid = true;
    const uint32_t pcount = read_le32(p + off); off += 4;
    if (pcount > 200000 || off + static_cast<size_t>(pcount) * 20u + 4u > size) return false;
    out.pages.reserve(pcount);
    for (uint32_t i = 0; i < pcount; ++i) {
        DjvuPageDescriptor d;
        d.page = static_cast<int>(read_le32(p + off)); off += 4;
        d.width = static_cast<int>(read_le32(p + off)); off += 4;
        d.height = static_cast<int>(read_le32(p + off)); off += 4;
        d.encoded_size = read_le64(p + off); off += 8;
        out.pages.push_back(d);
    }
    const uint32_t scount = read_le32(p + off); off += 4;
    if (scount > 200000) return false;
    out.indirect_siblings.reserve(scount);
    for (uint32_t i = 0; i < scount; ++i) {
        std::string s;
        if (!read_med_str(p, size, off, s)) return false;
        out.indirect_siblings.push_back(std::move(s));
    }
    return true;
}

std::string serialize_file_record(const std::string& hash, const FileStamp& stamp) {
    std::ostringstream oss;
    oss << "v3 " << hash << ' ' << stamp.device << ' ' << stamp.inode << ' '
        << stamp.size << ' ' << stamp.modified_ns << ' ' << stamp.changed_ns;
    return oss.str();
}

bool parse_file_record(std::string_view raw, std::string& hash_out, FileStamp* stamp_out = nullptr) {
    std::istringstream iss(std::string(raw.data(), raw.size()));
    std::string version, hash;
    FileStamp st{};
    if (!(iss >> version >> hash >> st.device >> st.inode >> st.size >> st.modified_ns >> st.changed_ns)) {
        return false;
    }
    if (version != "v3" || hash.empty()) return false;
    st.valid = true;
    hash_out = std::move(hash);
    if (stamp_out) *stamp_out = st;
    return true;
}

std::vector<std::string> parse_paths(std::string_view val) {
    std::vector<std::string> result;
    if (val.empty()) return result;
    size_t start = 0;
    while (start < val.size()) {
        size_t end = val.find('\n', start);
        if (end == std::string_view::npos) {
            std::string_view p = val.substr(start);
            if (!p.empty()) result.emplace_back(p);
            break;
        }
        std::string_view p = val.substr(start, end - start);
        if (!p.empty()) result.emplace_back(p);
        start = end + 1;
    }
    return result;
}

std::string serialize_paths(const std::vector<std::string>& paths) {
    std::string result;
    for (size_t i = 0; i < paths.size(); ++i) {
        if (i > 0) result += '\n';
        result += paths[i];
    }
    return result;
}

bool mdb_get_val(MDB_txn* txn, MDB_dbi dbi, const std::string& key_str, MDB_val& val_out) {
    if (!txn) return false;
    MDB_val k{};
    k.mv_data = const_cast<char*>(key_str.data());
    k.mv_size = key_str.size();
    return mdb_get(txn, dbi, &k, &val_out) == 0;
}

bool load_image_info_in_txn(MDB_txn* txn, const DatabaseEnvironment& env,
                            const std::string& hash, ImageInfo& info) {
    if (!txn || hash.empty()) return false;
    info.hash = hash;
    info.thumb_data.clear();

    MDB_val val{};
    if (mdb_get_val(txn, env.dbi_hashes, hash + ":meta", val)) {
        ImageMetadata meta{};
        if (deserialize_metadata(val.mv_data, val.mv_size, meta) &&
            meta.orig_width > 0 && meta.orig_height > 0) {
            info.orig_width = meta.orig_width;
            info.orig_height = meta.orig_height;
            info.aspect_ratio = static_cast<double>(meta.orig_width) / meta.orig_height;
            info.file_size = meta.file_size;
            info.file_timestamp = meta.file_timestamp;
            info.exif_timestamp = meta.exif_timestamp;
            info.thumb_width = meta.orig_width;
            info.thumb_height = meta.orig_height;
            info.best_thumb_size = 0;
            for (int sz : {2048, 1024, 512, 256, 128, 64, 32}) {
                if (mdb_get_val(txn, env.dbi_thumbs, hash + ":" + std::to_string(sz), val) && val.mv_size > 0) {
                    info.best_thumb_size = sz;
                    break;
                }
            }
            return true;
        }
    }

    for (int sz : {2048, 1024, 512, 256, 128, 64, 32}) {
        if (mdb_get_val(txn, env.dbi_thumbs, hash + ":" + std::to_string(sz), val) && val.mv_size > 0) {
            int w = 0, h = 0, ch = 0;
            if (stbi_info_from_memory(static_cast<const stbi_uc*>(val.mv_data),
                                      static_cast<int>(val.mv_size), &w, &h, &ch) &&
                w > 0 && h > 0) {
                info.best_thumb_size = sz;
                info.thumb_width = w;
                info.thumb_height = h;
                info.aspect_ratio = static_cast<double>(w) / h;
                info.orig_width = w;
                info.orig_height = h;
                return true;
            }
        }
    }

    if (mdb_get_val(txn, env.dbi_thumbs, hash + ":sq128", val) ||
        mdb_get_val(txn, env.dbi_thumbs, hash + ":sq64", val)) {
        info.best_thumb_size = 128;
        info.thumb_width = 128;
        info.thumb_height = 128;
        info.aspect_ratio = 1.0;
        info.orig_width = 128;
        info.orig_height = 128;
        return true;
    }

    return false;
}

bool initialize_schema(DatabaseEnvironment& env) {
    const std::string expected_version = std::to_string(DatabaseManager::SCHEMA_VERSION);

    // Fast path: check if schema v3 is already initialized using a read-only transaction
    // so concurrent readers never block on an active external writer.
    // Note: in LMDB, mdb_dbi_open() handles must be committed via mdb_txn_commit()
    // (even on a read-only txn) to remain valid after the transaction ends.
    {
        MDB_txn* read_txn = nullptr;
        if (mdb_txn_begin(env.env, nullptr, MDB_RDONLY, &read_txn) == 0) {
            MDB_dbi meta = 0, files = 0, hashes = 0, thumbs = 0, sift = 0, containers = 0;
            bool ok = (mdb_dbi_open(read_txn, "meta", 0, &meta) == 0 &&
                       mdb_dbi_open(read_txn, "files", 0, &files) == 0 &&
                       mdb_dbi_open(read_txn, "hashes", 0, &hashes) == 0 &&
                       mdb_dbi_open(read_txn, "thumbs", 0, &thumbs) == 0 &&
                       mdb_dbi_open(read_txn, "sift", 0, &sift) == 0 &&
                       mdb_dbi_open(read_txn, "containers", 0, &containers) == 0);
            if (ok) {
                MDB_val v{};
                if (mdb_get_val(read_txn, meta, "schema_version", v) &&
                    std::string_view(static_cast<const char*>(v.mv_data), v.mv_size) == expected_version &&
                    mdb_txn_commit(read_txn) == 0) {
                    env.dbi_meta = meta;
                    env.dbi_files = files;
                    env.dbi_hashes = hashes;
                    env.dbi_thumbs = thumbs;
                    env.dbi_sift = sift;
                    env.dbi_containers = containers;
                    return true;
                }
            }
            mdb_txn_abort(read_txn);
        }
    }

    // Slow path: create or rebuild named sub-databases to schema v3.
    MDB_txn* txn = nullptr;
    if (mdb_txn_begin(env.env, nullptr, 0, &txn) != 0) return false;

    auto abort_and_fail = [&]() {
        if (txn) mdb_txn_abort(txn);
        return false;
    };

    bool needs_rebuild = true;
    MDB_dbi meta_check = 0;
    if (mdb_dbi_open(txn, "meta", 0, &meta_check) == 0) {
        MDB_val v{};
        if (mdb_get_val(txn, meta_check, "schema_version", v) &&
            std::string_view(static_cast<const char*>(v.mv_data), v.mv_size) == expected_version) {
            needs_rebuild = false;
        }
    }

    if (needs_rebuild) {
        // Clear any legacy v1/v2 keys in the unnamed default database.
        MDB_dbi unnamed = 0;
        if (mdb_dbi_open(txn, nullptr, 0, &unnamed) == 0) {
            // Only remove non-subdb entries? In LMDB, named sub-databases are stored as entries
            // in the unnamed DB, so dropping the unnamed DB removes all legacy keys AND old sub-DBs cleanly.
            if (mdb_drop(txn, unnamed, 0) != 0) return abort_and_fail();
        }
    }

    if (mdb_dbi_open(txn, "meta", MDB_CREATE, &env.dbi_meta) != 0 ||
        mdb_dbi_open(txn, "files", MDB_CREATE, &env.dbi_files) != 0 ||
        mdb_dbi_open(txn, "hashes", MDB_CREATE, &env.dbi_hashes) != 0 ||
        mdb_dbi_open(txn, "thumbs", MDB_CREATE, &env.dbi_thumbs) != 0 ||
        mdb_dbi_open(txn, "sift", MDB_CREATE, &env.dbi_sift) != 0 ||
        mdb_dbi_open(txn, "containers", MDB_CREATE, &env.dbi_containers) != 0) {
        return abort_and_fail();
    }

    if (needs_rebuild) {
        MDB_val k{}, v{};
        const char* kstr = "schema_version";
        k.mv_data = const_cast<char*>(kstr);
        k.mv_size = std::strlen(kstr);
        v.mv_data = const_cast<char*>(expected_version.data());
        v.mv_size = expected_version.size();
        if (mdb_put(txn, env.dbi_meta, &k, &v, 0) != 0) return abort_and_fail();
    }

    if (mdb_txn_commit(txn) != 0) return false;
    return true;
}

} // namespace

// -----------------------------------------------------------------------------
// WriteTransaction Implementation
// -----------------------------------------------------------------------------

DatabaseManager::WriteTransaction::WriteTransaction(DatabaseManager& db) {
    if (!db.is_open_ || !db.environment_) return;
    env_ = db.environment_;
    lock_ = std::unique_lock<std::mutex>(env_->write_mutex);
    if (mdb_txn_begin(env_->env, nullptr, 0, &txn_) != 0) {
        txn_ = nullptr;
        lock_.unlock();
        env_.reset();
    }
}

DatabaseManager::WriteTransaction::~WriteTransaction() {
    abort();
}

void DatabaseManager::WriteTransaction::abort() {
    if (txn_) {
        mdb_txn_abort(txn_);
        txn_ = nullptr;
    }
    if (lock_.owns_lock()) {
        lock_.unlock();
    }
}

bool DatabaseManager::WriteTransaction::commit() {
    if (!txn_) return false;
    if (error_ != 0) {
        abort();
        return false;
    }
    int rc = mdb_txn_commit(txn_);
    txn_ = nullptr;
    if (lock_.owns_lock()) lock_.unlock();
    return rc == 0;
}

bool DatabaseManager::WriteTransaction::record_error(int rc) {
    if (rc != 0 && error_ == 0) error_ = rc;
    return rc == 0;
}

bool DatabaseManager::WriteTransaction::put_bytes(MDB_dbi dbi, const std::string& key,
                                                  const void* data, size_t size) {
    if (!txn_) return false;
    MDB_val k{}, v{};
    k.mv_data = const_cast<char*>(key.data());
    k.mv_size = key.size();
    v.mv_data = const_cast<void*>(data);
    v.mv_size = size;
    return record_error(mdb_put(txn_, dbi, &k, &v, 0));
}

bool DatabaseManager::WriteTransaction::put_string(MDB_dbi dbi, const std::string& key,
                                                   const std::string& value) {
    return put_bytes(dbi, key, value.data(), value.size());
}

bool DatabaseManager::WriteTransaction::del_key(MDB_dbi dbi, const std::string& key) {
    if (!txn_) return false;
    MDB_val k{};
    k.mv_data = const_cast<char*>(key.data());
    k.mv_size = key.size();
    int rc = mdb_del(txn_, dbi, &k, nullptr);
    return record_error(rc == MDB_NOTFOUND ? 0 : rc);
}

bool DatabaseManager::WriteTransaction::delete_prefix(MDB_dbi dbi, const std::string& prefix) {
    if (!txn_ || prefix.empty()) return false;
    MDB_cursor* cursor = nullptr;
    int rc = mdb_cursor_open(txn_, dbi, &cursor);
    if (rc != 0) return record_error(rc);

    MDB_val k{}, v{};
    k.mv_data = const_cast<char*>(prefix.data());
    k.mv_size = prefix.size();
    rc = mdb_cursor_get(cursor, &k, &v, MDB_SET_RANGE);
    while (rc == 0) {
        std::string_view key_view(static_cast<const char*>(k.mv_data), k.mv_size);
        if (key_view.size() < prefix.size() || key_view.compare(0, prefix.size(), prefix) != 0) {
            break;
        }
        int del_rc = mdb_cursor_del(cursor, 0);
        if (del_rc != 0) {
            mdb_cursor_close(cursor);
            return record_error(del_rc);
        }
        rc = mdb_cursor_get(cursor, &k, &v, MDB_NEXT);
    }
    mdb_cursor_close(cursor);
    if (rc != 0 && rc != MDB_NOTFOUND) return record_error(rc);
    return true;
}

bool DatabaseManager::WriteTransaction::get_hash_for_path(const std::string& filepath,
                                                          std::string& hash_out) const {
    if (!txn_ || !env_) return false;
    MDB_val v{};
    if (!mdb_get_val(txn_, env_->dbi_files, filepath, v)) return false;
    return parse_file_record(std::string_view(static_cast<const char*>(v.mv_data), v.mv_size), hash_out);
}

std::vector<std::string> DatabaseManager::WriteTransaction::get_paths_for_hash(const std::string& hash) const {
    if (!txn_ || !env_ || hash.empty()) return {};
    MDB_val v{};
    if (!mdb_get_val(txn_, env_->dbi_hashes, hash + ":paths", v)) return {};
    return parse_paths(std::string_view(static_cast<const char*>(v.mv_data), v.mv_size));
}

bool DatabaseManager::WriteTransaction::get_image_metadata(const std::string& hash,
                                                           ImageMetadata& meta) const {
    if (!txn_ || !env_ || hash.empty()) return false;
    MDB_val v{};
    if (!mdb_get_val(txn_, env_->dbi_hashes, hash + ":meta", v)) return false;
    return deserialize_metadata(v.mv_data, v.mv_size, meta);
}

bool DatabaseManager::WriteTransaction::has_thumbnail(const std::string& hash,
                                                      const std::string& tier) const {
    if (!txn_ || !env_ || hash.empty() || tier.empty()) return false;
    MDB_val v{};
    return mdb_get_val(txn_, env_->dbi_thumbs, hash + ":" + tier, v) && v.mv_size > 0;
}

bool DatabaseManager::WriteTransaction::is_hash_ready(const std::string& hash) const {
    if (!txn_ || !env_ || hash.empty()) return false;
    MDB_val v{};
    return mdb_get_val(txn_, env_->dbi_hashes, hash + ":ready", v) && v.mv_size > 0;
}

bool DatabaseManager::WriteTransaction::set_paths_for_hash(const std::string& hash,
                                                           const std::vector<std::string>& paths) {
    if (!txn_ || !env_ || hash.empty()) return false;
    if (paths.empty()) {
        return del_key(env_->dbi_hashes, hash + ":paths");
    }
    return put_string(env_->dbi_hashes, hash + ":paths", serialize_paths(paths));
}

bool DatabaseManager::WriteTransaction::add_path_for_hash(const std::string& hash,
                                                          const std::string& filepath) {
    if (!txn_ || !env_ || hash.empty() || filepath.empty()) return false;
    auto paths = get_paths_for_hash(hash);
    for (const auto& p : paths) {
        if (p == filepath) return true;
    }
    paths.push_back(filepath);
    return set_paths_for_hash(hash, paths);
}

bool DatabaseManager::WriteTransaction::remove_path_for_hash(const std::string& hash,
                                                             const std::string& filepath) {
    if (!txn_ || !env_ || hash.empty() || filepath.empty()) return false;
    auto paths = get_paths_for_hash(hash);
    std::vector<std::string> remaining;
    remaining.reserve(paths.size());
    bool found = false;
    for (const auto& p : paths) {
        if (p == filepath) {
            found = true;
        } else {
            remaining.push_back(p);
        }
    }
    if (!found) return true;
    return set_paths_for_hash(hash, remaining);
}

bool DatabaseManager::WriteTransaction::store_file_record(const std::string& filepath,
                                                          const std::string& hash,
                                                          const FileStamp& stamp) {
    if (!txn_ || !env_ || filepath.empty() || hash.empty() || !stamp.valid) return false;
    std::string old_hash;
    if (get_hash_for_path(filepath, old_hash) && old_hash != hash) {
        if (!remove_path_for_hash(old_hash, filepath)) return false;
    }
    return put_string(env_->dbi_files, filepath, serialize_file_record(hash, stamp)) &&
           add_path_for_hash(hash, filepath);
}

bool DatabaseManager::WriteTransaction::remove_file_record(const std::string& filepath) {
    if (!txn_ || !env_ || filepath.empty()) return false;
    std::string old_hash;
    if (get_hash_for_path(filepath, old_hash)) {
        if (!remove_path_for_hash(old_hash, filepath)) return false;
    }
    return del_key(env_->dbi_files, filepath);
}

bool DatabaseManager::WriteTransaction::store_image_metadata(const std::string& hash,
                                                             const ImageMetadata& meta) {
    if (!txn_ || !env_ || hash.empty()) return false;
    auto bytes = serialize_metadata(meta);
    return put_bytes(env_->dbi_hashes, hash + ":meta", bytes.data(), bytes.size());
}

bool DatabaseManager::WriteTransaction::store_thumbnail(const std::string& hash,
                                                        const std::string& tier,
                                                        const std::vector<uint8_t>& jpeg) {
    if (!txn_ || !env_ || hash.empty() || tier.empty() || jpeg.empty()) return false;
    return put_bytes(env_->dbi_thumbs, hash + ":" + tier, jpeg.data(), jpeg.size());
}

bool DatabaseManager::WriteTransaction::store_sift_bytes(const std::string& hash,
                                                         int resolution,
                                                         const std::vector<uint8_t>& bytes) {
    if (!txn_ || !env_ || hash.empty() || resolution <= 0 || bytes.empty()) return false;
    return put_bytes(env_->dbi_sift, hash + ":" + std::to_string(resolution), bytes.data(), bytes.size());
}

bool DatabaseManager::WriteTransaction::store_sift_features(const std::string& hash,
                                                            int resolution,
                                                            const SiftFeatureData& data) {
    auto bytes = data.serialize();
    if (bytes.empty()) return false;
    return store_sift_bytes(hash, resolution, bytes);
}

bool DatabaseManager::WriteTransaction::mark_hash_ready(const std::string& hash) {
    if (!txn_ || !env_ || hash.empty()) return false;
    return put_string(env_->dbi_hashes, hash + ":ready", "1");
}

bool DatabaseManager::WriteTransaction::delete_hash_data(const std::string& hash) {
    if (!txn_ || !env_ || hash.empty()) return false;
    const std::string prefix = hash + ":";
    return delete_prefix(env_->dbi_hashes, prefix) &&
           delete_prefix(env_->dbi_thumbs, prefix) &&
           delete_prefix(env_->dbi_sift, prefix);
}

bool DatabaseManager::WriteTransaction::store_pdf_container(const std::string& pdf_path,
                                                            const FileStamp& stamp,
                                                            const std::vector<PdfImageDescriptor>& images) {
    if (!txn_ || !env_ || pdf_path.empty() || !stamp.valid) return false;
    auto bytes = serialize_pdf_container(stamp, images);
    return put_bytes(env_->dbi_containers, pdf_path, bytes.data(), bytes.size());
}

bool DatabaseManager::WriteTransaction::delete_pdf_container(const std::string& pdf_path) {
    if (!txn_ || !env_ || pdf_path.empty()) return false;
    return del_key(env_->dbi_containers, pdf_path);
}

bool DatabaseManager::WriteTransaction::get_pdf_container(const std::string& pdf_path,
                                                          CachedPdfContainer& out) const {
    if (!txn_ || !env_ || pdf_path.empty()) return false;
    MDB_val v{};
    if (!mdb_get_val(txn_, env_->dbi_containers, pdf_path, v)) return false;
    return deserialize_pdf_container(v.mv_data, v.mv_size, out);
}

bool DatabaseManager::WriteTransaction::store_archive_container(const std::string& container_path,
                                                                const FileStamp& stamp,
                                                                const std::vector<ArchiveImageDescriptor>& images) {
    if (!txn_ || !env_ || container_path.empty() || !stamp.valid) return false;
    auto bytes = serialize_archive_container(stamp, images);
    return put_bytes(env_->dbi_containers, archive_container_db_key(container_path), bytes.data(), bytes.size());
}

bool DatabaseManager::WriteTransaction::delete_archive_container(const std::string& container_path) {
    if (!txn_ || !env_ || container_path.empty()) return false;
    return del_key(env_->dbi_containers, archive_container_db_key(container_path));
}

bool DatabaseManager::WriteTransaction::get_archive_container(const std::string& container_path,
                                                              CachedArchiveContainer& out) const {
    if (!txn_ || !env_ || container_path.empty()) return false;
    MDB_val v{};
    if (!mdb_get_val(txn_, env_->dbi_containers, archive_container_db_key(container_path), v)) return false;
    return deserialize_archive_container(v.mv_data, v.mv_size, out);
}

bool DatabaseManager::WriteTransaction::store_djvu_container(const std::string& djvu_path,
                                                             const FileStamp& stamp,
                                                             const std::vector<DjvuPageDescriptor>& pages,
                                                             const std::vector<std::string>& indirect_siblings) {
    if (!txn_ || !env_ || djvu_path.empty() || !stamp.valid) return false;
    auto bytes = serialize_djvu_container(stamp, pages, indirect_siblings);
    return put_bytes(env_->dbi_containers, djvu_container_db_key(djvu_path), bytes.data(), bytes.size());
}

bool DatabaseManager::WriteTransaction::delete_djvu_container(const std::string& djvu_path) {
    if (!txn_ || !env_ || djvu_path.empty()) return false;
    return del_key(env_->dbi_containers, djvu_container_db_key(djvu_path));
}

bool DatabaseManager::WriteTransaction::get_djvu_container(const std::string& djvu_path,
                                                           CachedDjvuContainer& out) const {
    if (!txn_ || !env_ || djvu_path.empty()) return false;
    MDB_val v{};
    if (!mdb_get_val(txn_, env_->dbi_containers, djvu_container_db_key(djvu_path), v)) return false;
    return deserialize_djvu_container(v.mv_data, v.mv_size, out);
}

// -----------------------------------------------------------------------------
// DatabaseManager Implementation
// -----------------------------------------------------------------------------

DatabaseManager::DatabaseManager() = default;

DatabaseManager::~DatabaseManager() {
    close();
}

MDB_env* DatabaseManager::get_env() const {
    return environment_ ? environment_->env : nullptr;
}

bool DatabaseManager::open(const std::string& db_path) {
    close();
    std::error_code ec1, ec2;
    const auto abs_path = fs::absolute(db_path, ec1);
    if (ec1) return false;
    const auto canonical = fs::weakly_canonical(abs_path, ec2).string();
    if (ec2 || canonical.empty()) return false;

    std::lock_guard<std::mutex> lock(environment_mutex);
    const std::string identity = database_identity(canonical);
    auto existing = environments.find(identity);
    if (existing != environments.end()) {
        environment_ = existing->second.lock();
    }
    if (!environment_) {
        auto owner = std::make_shared<DatabaseEnvironment>();
        if (mdb_env_create(&owner->env) != 0 ||
            mdb_env_set_mapsize(owner->env, MAX_DB_SIZE) != 0 ||
            mdb_env_set_maxreaders(owner->env, 512) != 0 ||
            mdb_env_set_maxdbs(owner->env, 8) != 0) {
            return false;
        }
        if (mdb_env_open(owner->env, canonical.c_str(), MDB_NOSUBDIR | MDB_NOTLS, 0664) != 0) {
            return false;
        }
        if (!initialize_schema(*owner)) {
            return false;
        }
        environment_ = std::move(owner);
        for (auto it = environments.begin(); it != environments.end();) {
            if (it->second.expired()) it = environments.erase(it);
            else ++it;
        }
        environments[database_identity(canonical)] = environment_;
    }
    is_open_ = true;
    return true;
}

void DatabaseManager::close() {
    is_open_ = false;
    std::lock_guard<std::mutex> lock(environment_mutex);
    environment_.reset();
}

bool DatabaseManager::get_hash_for_path(const std::string& filepath, std::string& hash_out) const {
    if (!is_open_ || !environment_) return false;
    ReadTransaction read(environment_->env);
    if (!read.txn) return false;
    MDB_val v{};
    if (!mdb_get_val(read.txn, environment_->dbi_files, filepath, v)) return false;
    return parse_file_record(std::string_view(static_cast<const char*>(v.mv_data), v.mv_size), hash_out);
}

bool DatabaseManager::get_valid_hash_for_path(const std::string& filepath, std::string& hash_out,
                                              FileStamp* stamp_out) const {
    if (!is_open_ || !environment_) return false;
    FileStamp current;
    if (!read_file_stamp(filepath, current)) return false;

    ReadTransaction read(environment_->env);
    if (!read.txn) return false;
    MDB_val v{};
    if (!mdb_get_val(read.txn, environment_->dbi_files, filepath, v)) return false;
    std::string hash;
    FileStamp stored;
    if (!parse_file_record(std::string_view(static_cast<const char*>(v.mv_data), v.mv_size), hash, &stored)) {
        return false;
    }
    if (stored != current) return false;
    hash_out = std::move(hash);
    if (stamp_out) *stamp_out = current;
    return true;
}

bool DatabaseManager::get_cached_file_record(const std::string& filepath, const FileStamp& current_stamp,
                                             std::string& hash_out, ImageMetadata& meta_out,
                                             int& best_thumb_size_out, bool* had_stale_record) const {
    if (had_stale_record) *had_stale_record = false;
    if (!is_open_ || !environment_ || !current_stamp.valid) return false;

    ReadTransaction read(environment_->env);
    if (!read.txn) return false;

    MDB_val val{};
    if (!mdb_get_val(read.txn, environment_->dbi_files, filepath, val) || val.mv_size == 0) {
        return false;
    }

    std::string hash;
    FileStamp stored;
    if (!parse_file_record(std::string_view(static_cast<const char*>(val.mv_data), val.mv_size), hash, &stored) ||
        stored != current_stamp) {
        if (had_stale_record) *had_stale_record = true;
        return false;
    }

    if (!mdb_get_val(read.txn, environment_->dbi_hashes, hash + ":meta", val) ||
        !deserialize_metadata(val.mv_data, val.mv_size, meta_out) ||
        meta_out.orig_width <= 0 || meta_out.orig_height <= 0) {
        return false;
    }

    best_thumb_size_out = 0;
    for (int sz : {2048, 1024, 512, 256, 128, 64, 32}) {
        if (mdb_get_val(read.txn, environment_->dbi_thumbs, hash + ":" + std::to_string(sz), val) &&
            val.mv_size > 0) {
            best_thumb_size_out = sz;
            break;
        }
    }

    hash_out = std::move(hash);
    return true;
}

std::vector<std::string> DatabaseManager::get_paths_for_hash(const std::string& hash) const {
    if (!is_open_ || !environment_ || hash.empty()) return {};
    ReadTransaction read(environment_->env);
    if (!read.txn) return {};
    MDB_val v{};
    if (!mdb_get_val(read.txn, environment_->dbi_hashes, hash + ":paths", v)) return {};
    return parse_paths(std::string_view(static_cast<const char*>(v.mv_data), v.mv_size));
}

bool DatabaseManager::get_image_metadata(const std::string& hash, ImageMetadata& meta) const {
    if (!is_open_ || !environment_ || hash.empty()) return false;
    ReadTransaction read(environment_->env);
    if (!read.txn) return false;
    MDB_val v{};
    if (!mdb_get_val(read.txn, environment_->dbi_hashes, hash + ":meta", v)) return false;
    return deserialize_metadata(v.mv_data, v.mv_size, meta);
}

bool DatabaseManager::get_thumbnail(const std::string& hash, const std::string& tier,
                                    std::vector<uint8_t>& jpeg_out) const {
    if (!is_open_ || !environment_ || hash.empty() || tier.empty()) return false;
    ReadTransaction read(environment_->env);
    if (!read.txn) return false;
    MDB_val v{};
    if (!mdb_get_val(read.txn, environment_->dbi_thumbs, hash + ":" + tier, v) || v.mv_size == 0) {
        return false;
    }
    const auto* bytes = static_cast<const uint8_t*>(v.mv_data);
    jpeg_out.assign(bytes, bytes + v.mv_size);
    return true;
}

bool DatabaseManager::is_hash_ready(const std::string& hash) const {
    if (!is_open_ || !environment_ || hash.empty()) return false;
    ReadTransaction read(environment_->env);
    if (!read.txn) return false;
    MDB_val v{};
    return mdb_get_val(read.txn, environment_->dbi_hashes, hash + ":ready", v) && v.mv_size > 0;
}

bool DatabaseManager::load_image_info(const std::string& hash, ImageInfo& info) const {
    if (!is_open_ || !environment_ || hash.empty()) return false;
    ReadTransaction read(environment_->env);
    if (!read.txn) return false;
    return load_image_info_in_txn(read.txn, *environment_, hash, info);
}

std::vector<ImageInfo> DatabaseManager::get_images_for_directory(const std::string& directory) const {
    std::vector<ImageInfo> images;
    if (!is_open_ || !environment_) return images;

    std::string exact_dir;
    std::string prefix;
    if (!directory.empty()) {
        exact_dir = normalize_path(directory);
        prefix = exact_dir;
        if (!prefix.empty() && prefix.back() != '/' && prefix.back() != '\\') {
            prefix += '/';
        }
    }

    ReadTransaction read(environment_->env);
    if (!read.txn) return images;

    MDB_cursor* cursor = nullptr;
    if (mdb_cursor_open(read.txn, environment_->dbi_files, &cursor) != 0) return images;

    MDB_val key{}, data{};
    int rc = 0;
    if (prefix.empty()) {
        rc = mdb_cursor_get(cursor, &key, &data, MDB_FIRST);
    } else {
        // Pure O(log N + K) B-Tree range seek in the dedicated files DBI.
        key.mv_data = const_cast<char*>(prefix.data());
        key.mv_size = prefix.size();
        rc = mdb_cursor_get(cursor, &key, &data, MDB_SET_RANGE);
    }

    while (rc == 0) {
        std::string_view file_path(static_cast<const char*>(key.mv_data), key.mv_size);
        if (!prefix.empty()) {
            if (file_path.size() < prefix.size() || file_path.compare(0, prefix.size(), prefix) != 0) {
                break;
            }
        }

        std::string hash;
        if (parse_file_record(std::string_view(static_cast<const char*>(data.mv_data), data.mv_size), hash)) {
            ImageInfo info;
            info.path.assign(file_path.data(), file_path.size());
            info.hash = hash;
            if (load_image_info_in_txn(read.txn, *environment_, hash, info)) {
                images.push_back(std::move(info));
            }
        }
        rc = mdb_cursor_get(cursor, &key, &data, MDB_NEXT);
    }

    mdb_cursor_close(cursor);
    return images;
}

std::vector<ImageInfo> DatabaseManager::get_all_images() const {
    return get_images_for_directory("");
}

bool DatabaseManager::add_path_for_hash(const std::string& hash, const std::string& filepath) {
    WriteTransaction tx(*this);
    return tx && tx.add_path_for_hash(hash, filepath) && tx.commit();
}

bool DatabaseManager::remove_path_for_hash(const std::string& hash, const std::string& filepath) {
    WriteTransaction tx(*this);
    return tx && tx.remove_path_for_hash(hash, filepath) && tx.commit();
}

bool DatabaseManager::get_pdf_container(const std::string& pdf_path, CachedPdfContainer& out) const {
    if (!is_open_ || !environment_ || pdf_path.empty()) return false;
    ReadTransaction read(environment_->env);
    if (!read.txn) return false;
    MDB_val v{};
    if (!mdb_get_val(read.txn, environment_->dbi_containers, pdf_path, v)) return false;
    return deserialize_pdf_container(v.mv_data, v.mv_size, out);
}

bool DatabaseManager::store_pdf_container(const std::string& pdf_path, const FileStamp& stamp,
                                          const std::vector<PdfImageDescriptor>& images) {
    WriteTransaction tx(*this);
    return tx && tx.store_pdf_container(pdf_path, stamp, images) && tx.commit();
}

bool DatabaseManager::get_archive_container(const std::string& container_path, CachedArchiveContainer& out) const {
    if (!is_open_ || !environment_ || container_path.empty()) return false;
    ReadTransaction read(environment_->env);
    if (!read.txn) return false;
    MDB_val v{};
    if (!mdb_get_val(read.txn, environment_->dbi_containers, archive_container_db_key(container_path), v)) return false;
    return deserialize_archive_container(v.mv_data, v.mv_size, out);
}

bool DatabaseManager::store_archive_container(const std::string& container_path, const FileStamp& stamp,
                                              const std::vector<ArchiveImageDescriptor>& images) {
    WriteTransaction tx(*this);
    return tx && tx.store_archive_container(container_path, stamp, images) && tx.commit();
}

bool DatabaseManager::get_djvu_container(const std::string& djvu_path, CachedDjvuContainer& out) const {
    if (!is_open_ || !environment_ || djvu_path.empty()) return false;
    ReadTransaction read(environment_->env);
    if (!read.txn) return false;
    MDB_val v{};
    if (!mdb_get_val(read.txn, environment_->dbi_containers, djvu_container_db_key(djvu_path), v)) return false;
    return deserialize_djvu_container(v.mv_data, v.mv_size, out);
}

bool DatabaseManager::store_djvu_container(const std::string& djvu_path, const FileStamp& stamp,
                                           const std::vector<DjvuPageDescriptor>& pages,
                                           const std::vector<std::string>& indirect_siblings) {
    WriteTransaction tx(*this);
    return tx && tx.store_djvu_container(djvu_path, stamp, pages, indirect_siblings) && tx.commit();
}

bool DatabaseManager::store_sift_features(const std::string& hash, int resolution, const SiftFeatureData& data) {
    if (!is_open_ || hash.empty() || resolution <= 0) return false;
    WriteTransaction tx(*this);
    return tx && tx.store_sift_features(hash, resolution, data) && tx.commit();
}

bool DatabaseManager::get_sift_features(const std::string& hash, int resolution, SiftFeatureData& out_data) const {
    if (!is_open_ || !environment_ || hash.empty() || resolution <= 0) return false;
    ReadTransaction read(environment_->env);
    if (!read.txn) return false;
    MDB_val v{};
    const std::string key = hash + ":" + std::to_string(resolution);
    if (!mdb_get_val(read.txn, environment_->dbi_sift, key, v) || v.mv_size == 0) return false;
    return SiftFeatureData::deserialize(static_cast<const uint8_t*>(v.mv_data), v.mv_size, out_data);
}

bool DatabaseManager::extract_sift_from_cached_thumbnail(const std::string& hash,
                                                         SiftFeatureData& out_data,
                                                         int preferred_size) {
    if (hash.empty()) return false;
    const int target_res = (preferred_size >= 512) ? 512 : 256;

    if (get_sift_features(hash, target_res, out_data)) {
        return true;
    }

    // Never use cropped square thumbnails (:sq128, :sq64) for SIFT.
    std::vector<std::string> tiers;
    if (target_res >= 512) {
        tiers = {"512", "256", "1024", "2048", "128", "64"};
    } else {
        tiers = {"256", "512", "1024", "2048", "128", "64"};
    }

    std::vector<uint8_t> jpeg_bytes;
    for (const auto& tier : tiers) {
        if (get_thumbnail(hash, tier, jpeg_bytes) && !jpeg_bytes.empty()) {
            // Decode and resize to target_res if larger (e.g. falling back to :1024/:2048)
            std::vector<uint8_t> rgb;
            int w = 0, h = 0;
            if (!decode_jpeg_memory(jpeg_bytes.data(), jpeg_bytes.size(), rgb, w, h, false) ||
                w <= 0 || h <= 0) {
                continue;
            }
            if (std::max(w, h) > target_res) {
                const double scale = static_cast<double>(target_res) / std::max(w, h);
                const int rw = std::max(1, static_cast<int>(w * scale));
                const int rh = std::max(1, static_cast<int>(h * scale));
                std::vector<uint8_t> resized(static_cast<size_t>(rw) * rh * 3);
                if (stbir_resize_uint8_linear(rgb.data(), w, h, 0, resized.data(), rw, rh, 0, STBIR_RGB)) {
                    rgb = std::move(resized);
                    w = rw;
                    h = rh;
                }
            }
            if (SiftFeatureEngine::extract_from_rgb(rgb.data(), w, h, out_data)) {
                store_sift_features(hash, target_res, out_data);
                return true;
            }
        }
    }
    return false;
}

bool DatabaseManager::process_image_file(const std::string& filepath,
                                         std::vector<WriteTask>& write_tasks,
                                         Timer& timer, bool& should_skip) {
    WorkPermit work(&stop_processing_);
    if (!work) return false;
    should_skip = false;

    const std::string norm_path = normalize_path(filepath);
    FileStamp before, after;
    std::string hash_str;
    if (get_valid_hash_for_path(norm_path, hash_str) && is_hash_ready(hash_str)) {
        should_skip = true;
        return true;
    }

    if (!read_file_stamp(norm_path, before) || !compute_file_hash(norm_path, hash_str, &stop_processing_)) {
        return false;
    }

    // Duplicate content fast path: thumbnails, metadata, and SIFT are already cached for this hash!
    if (is_hash_ready(hash_str)) {
        if (!read_file_stamp(norm_path, after) || before != after) return false;
        WriteTask record;
        record.type = WriteTask::STORE_FILE_RECORD;
        record.key = norm_path;
        record.hash = hash_str;
        record.stamp = before;
        write_tasks.push_back(std::move(record));
        return true;
    }

    auto decoded = decode_image(norm_path, 2048, 2048, &stop_processing_);
    if (!decoded || !read_file_stamp(norm_path, after) || before != after) return false;

    const int width = decoded.width;
    const int height = decoded.height;
    const auto* image_data = decoded.rgb.data();

    {
        WriteTask meta_task;
        meta_task.type = WriteTask::STORE_METADATA;
        meta_task.hash = hash_str;
        meta_task.meta = ImageMetadata{
            decoded.source.encoded_size > 0 ? decoded.source.encoded_size : before.size,
            static_cast<uint64_t>(before.modified_ns / 1000000000),
            decoded.source.width,
            decoded.source.height,
            decoded.source.exif_timestamp
        };
        write_tasks.push_back(std::move(meta_task));
    }

    const int max_dim = std::max(width, height);
    bool stored_native = false;
    for (int size : {32, 64, 128, 256, 512, 1024, 2048}) {
        if (size > max_dim) {
            if (stored_native) break;
            stored_native = true;
        }
        const double scale = std::min({1.0, double(size) / width, double(size) / height});
        const int tw = std::max(1, int(width * scale));
        const int th = std::max(1, int(height * scale));
        std::vector<uint8_t> rgb(static_cast<size_t>(tw) * th * 3);
        if (!stbir_resize_uint8_linear(image_data, width, height, 0, rgb.data(), tw, th, 0, STBIR_RGB)) {
            return false;
        }
        auto jpeg = encode_jpeg(rgb.data(), tw, th, 90);
        if (jpeg.empty()) return false;
        WriteTask thumb_task;
        thumb_task.type = WriteTask::STORE_THUMBNAIL;
        thumb_task.hash = hash_str;
        thumb_task.key = std::to_string(size);
        thumb_task.data = std::move(jpeg);
        write_tasks.push_back(std::move(thumb_task));
        if (tw == width && th == height) stored_native = true;
    }

    // Center-cropped square thumbnails for Treemap / square mosaic modes
    if (image_data && width > 0 && height > 0) {
        int sq_dim = std::min(width, height);
        int crop_x = (width - sq_dim) / 2;
        int crop_y = (height - sq_dim) / 2;
        const unsigned char* crop_src = image_data + (static_cast<size_t>(crop_y) * width + crop_x) * 3;

        std::vector<uint8_t> sq128_rgb(128 * 128 * 3);
        stbir_resize_uint8_linear(crop_src, sq_dim, sq_dim, width * 3,
                                  sq128_rgb.data(), 128, 128, 0, STBIR_RGB);
        auto sq128_jpeg = encode_jpeg(sq128_rgb.data(), 128, 128, 85);
        if (!sq128_jpeg.empty()) {
            WriteTask t;
            t.type = WriteTask::STORE_THUMBNAIL;
            t.hash = hash_str;
            t.key = "sq128";
            t.data = std::move(sq128_jpeg);
            write_tasks.push_back(std::move(t));
        }

        std::vector<uint8_t> sq64_rgb(64 * 64 * 3);
        stbir_resize_uint8_linear(sq128_rgb.data(), 128, 128, 128 * 3,
                                  sq64_rgb.data(), 64, 64, 0, STBIR_RGB);
        auto sq64_jpeg = encode_jpeg(sq64_rgb.data(), 64, 64, 85);
        if (!sq64_jpeg.empty()) {
            WriteTask t;
            t.type = WriteTask::STORE_THUMBNAIL;
            t.hash = hash_str;
            t.key = "sq64";
            t.data = std::move(sq64_jpeg);
            write_tasks.push_back(std::move(t));
        }

        // Precompute SIFT features at 512px resolution
        int target_sift_dim = std::min(512, std::max(width, height));
        double aspect_ratio = static_cast<double>(width) / height;
        int sift_w = (width > height) ? target_sift_dim : std::max(1, static_cast<int>(target_sift_dim * aspect_ratio));
        int sift_h = (width > height) ? std::max(1, static_cast<int>(target_sift_dim / aspect_ratio)) : target_sift_dim;
        std::vector<uint8_t> sift_rgb(static_cast<size_t>(sift_w) * sift_h * 3);
        if (stbir_resize_uint8_linear(image_data, width, height, 0,
                                      sift_rgb.data(), sift_w, sift_h, 0, STBIR_RGB)) {
            SiftFeatureData sift_data;
            if (SiftFeatureEngine::extract_from_rgb(sift_rgb.data(), sift_w, sift_h, sift_data)) {
                auto sift_bytes = sift_data.serialize();
                if (!sift_bytes.empty()) {
                    WriteTask t;
                    t.type = WriteTask::STORE_SIFT;
                    t.hash = hash_str;
                    t.resolution = 512;
                    t.data = std::move(sift_bytes);
                    write_tasks.push_back(std::move(t));
                }
            }
        }
    }

    {
        WriteTask ready_task;
        ready_task.type = WriteTask::MARK_HASH_READY;
        ready_task.hash = hash_str;
        write_tasks.push_back(std::move(ready_task));
    }
    {
        WriteTask record;
        record.type = WriteTask::STORE_FILE_RECORD;
        record.key = norm_path;
        record.hash = hash_str;
        record.stamp = before;
        write_tasks.push_back(std::move(record));
    }
    return true;
}

void DatabaseManager::worker_thread(const std::vector<std::string>& files, size_t start_idx, size_t end_idx,
                                    moodycamel::ConcurrentQueue<WriteTask>& write_queue,
                                    Timer& timer, StatusReporter& reporter,
                                    std::atomic<int>& processed_count, std::atomic<int>& skipped_count) {
    for (size_t i = start_idx; i < end_idx && !stop_processing_.load(); ++i) {
        const std::string& filepath = files[i];
        std::vector<WriteTask> write_tasks;
        bool should_skip = false;
        bool success = process_image_file(filepath, write_tasks, timer, should_skip);

        if (should_skip) {
            skipped_count.fetch_add(1);
        } else if (success) {
            for (auto& task : write_tasks) {
                write_queue.enqueue(std::move(task));
            }
            processed_count.fetch_add(1);
        } else {
            skipped_count.fetch_add(1);
        }

        if ((i - start_idx) % 10 == 0) {
            reporter.set_current_count(processed_count.load() + skipped_count.load());
        }
    }
}

void DatabaseManager::writer_thread(moodycamel::ConcurrentQueue<WriteTask>& write_queue,
                                    std::atomic<bool>& workers_done,
                                    Timer& timer, StatusReporter& reporter,
                                    std::atomic<int>& write_count) {
    constexpr int BATCH_SIZE = 100;
    std::vector<WriteTask> batch;
    batch.reserve(BATCH_SIZE);

    while (!workers_done.load() || write_queue.size_approx() > 0) {
        batch.clear();
        WriteTask task;
        for (int i = 0; i < BATCH_SIZE && write_queue.try_dequeue(task); ++i) {
            batch.push_back(std::move(task));
        }
        if (batch.empty()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }

        WriteTransaction tx(*this);
        if (!tx) {
            fprintf(stderr, "Error: Failed to begin transaction for batch write\n");
            stop_processing_ = true;
            break;
        }

        bool batch_success = true;
        for (const auto& wt : batch) {
            bool ok = false;
            switch (wt.type) {
                case WriteTask::STORE_FILE_RECORD: {
                    FileStamp now;
                    ok = !read_file_stamp(wt.key, now) || now != wt.stamp ||
                         tx.store_file_record(wt.key, wt.hash, wt.stamp);
                    break;
                }
                case WriteTask::STORE_METADATA:
                    ok = tx.store_image_metadata(wt.hash, wt.meta);
                    break;
                case WriteTask::STORE_THUMBNAIL:
                    ok = tx.store_thumbnail(wt.hash, wt.key, wt.data);
                    break;
                case WriteTask::STORE_SIFT:
                    ok = tx.store_sift_bytes(wt.hash, wt.resolution, wt.data);
                    break;
                case WriteTask::MARK_HASH_READY:
                    ok = tx.mark_hash_ready(wt.hash);
                    break;
            }
            if (!ok) {
                fprintf(stderr, "Error: Failed to store key '%s'\n", wt.key.c_str());
                batch_success = false;
                break;
            }
        }

        if (batch_success && tx.commit()) {
            write_count.fetch_add(static_cast<int>(batch.size()));
        } else {
            stop_processing_ = true;
            break;
        }
    }
}

int DatabaseManager::scan_directory_parallel(const std::string& directory, Timer& timer,
                                             StatusReporter& reporter, int num_threads, bool recursive,
                                             bool include_pdfs, bool include_office, bool include_archives) {
    if (!is_open_) return -1;

    timer.start("Directory Scanning");
    reporter.update_status("Scanning directory for images...");

    std::vector<std::string> regular_files;
    std::vector<std::string> doc_containers;
    std::vector<std::string> zip_archives;
    std::vector<std::string> seq_archives;
    auto push_path = [&](std::string path) {
        if (is_cache_or_db_path(path)) return;
        if (is_image_file(path)) {
            if (!parse_virtual_image_path(path).is_virtual && is_tiff_file(path)) {
                const int npages = count_tiff_pages(path);
                if (npages > 1) {
                    for (int pg = 1; pg <= npages; ++pg) {
                        regular_files.push_back(make_virtual_tiff_path(path, pg));
                    }
                    return;
                }
            }
            regular_files.push_back(std::move(path));
            return;
        }
        const ContainerKind ck = classify_container_file(path);
        if (ck == ContainerKind::Djvu) {
            doc_containers.push_back(std::move(path));
        } else if (ck == ContainerKind::Pdf && include_pdfs) {
            doc_containers.push_back(std::move(path));
        } else if ((ck == ContainerKind::OfficeZip || ck == ContainerKind::LegacyDoc) && include_office) {
            doc_containers.push_back(std::move(path));
        } else if (ck == ContainerKind::Archive && include_archives) {
            if (is_sequential_archive_file(path)) {
                constexpr uint64_t MAX_AUTO_SEQ_ARCHIVE_BYTES = 256ULL * 1024 * 1024;
                std::error_code sz_ec;
                const auto fsz = fs::file_size(path, sz_ec);
                if (!sz_ec && fsz <= MAX_AUTO_SEQ_ARCHIVE_BYTES) {
                    seq_archives.push_back(std::move(path));
                }
            } else {
                zip_archives.push_back(std::move(path));
            }
        }
    };
    try {
        if (recursive) {
            fs::recursive_directory_iterator it(directory, fs::directory_options::skip_permission_denied), end;
            while (it != end) {
                const auto& entry = *it;
                std::string path = normalize_path(entry.path().string());
                std::error_code ec;
                if (entry.is_directory(ec)) {
                    if (is_cache_or_db_path(path) ||
                        is_ignored_directory_name(entry.path().filename().string())) {
                        it.disable_recursion_pending();
                    }
                } else if (entry.is_regular_file(ec)) {
                    push_path(std::move(path));
                }
                it.increment(ec);
            }
        } else {
            fs::directory_iterator it(directory, fs::directory_options::skip_permission_denied), end;
            while (it != end) {
                const auto& entry = *it;
                std::string path = normalize_path(entry.path().string());
                std::error_code ec;
                if (entry.is_regular_file(ec)) {
                    push_path(std::move(path));
                }
                it.increment(ec);
            }
        }
    } catch (const fs::filesystem_error&) {
        return -1;
    }

    std::vector<std::string> all_files;
    all_files.reserve(regular_files.size() + doc_containers.size() + zip_archives.size() + seq_archives.size());
    all_files.insert(all_files.end(), std::make_move_iterator(regular_files.begin()), std::make_move_iterator(regular_files.end()));
    all_files.insert(all_files.end(), std::make_move_iterator(doc_containers.begin()), std::make_move_iterator(doc_containers.end()));
    all_files.insert(all_files.end(), std::make_move_iterator(zip_archives.begin()), std::make_move_iterator(zip_archives.end()));
    all_files.insert(all_files.end(), std::make_move_iterator(seq_archives.begin()), std::make_move_iterator(seq_archives.end()));

    timer.stop("Directory Scanning");
    return scan_files_parallel(all_files, timer, reporter, num_threads, include_pdfs, include_office, include_archives);
}

int DatabaseManager::scan_files_parallel(const std::vector<std::string>& input_files, Timer& timer,
                                         StatusReporter& reporter, int num_threads,
                                         bool include_pdfs, bool include_office, bool include_archives) {
    if (!is_open_) return -1;

    // Expand container paths into their embedded virtual image paths (using dbi_containers cache).
    // Regular images first, then documents (PDF/Office), then generic archives (.zip, then .tar.*/.7z) last.
    std::vector<std::string> image_files;
    image_files.reserve(input_files.size());
    std::vector<std::string> deferred_djvu;
    std::vector<std::string> deferred_zip;
    std::vector<std::string> deferred_seq;

    auto expand_archive = [&](const std::string& norm) {
        FileStamp st;
        if (!read_file_stamp(norm, st)) return;
        CachedArchiveContainer cached;
        std::vector<ArchiveImageDescriptor> descs;
        if (get_archive_container(norm, cached) && cached.stamp == st) {
            descs = std::move(cached.images);
        } else {
            if (default_archive_image_provider().list_images(norm, descs)) {
                store_archive_container(norm, st, descs);
            }
        }
        for (const auto& d : descs) {
            image_files.push_back(make_virtual_archive_path(norm, d.member_path));
        }
    };

    for (const auto& raw_path : input_files) {
        std::string norm = normalize_path(raw_path);
        const ContainerKind ck = classify_container_file(norm);
        if (ck == ContainerKind::Djvu) {
            deferred_djvu.push_back(std::move(norm));
        } else if (ck == ContainerKind::Pdf) {
            if (!include_pdfs) continue;
            FileStamp st;
            if (!read_file_stamp(norm, st)) continue;
            CachedPdfContainer cached;
            std::vector<PdfImageDescriptor> descs;
            if (get_pdf_container(norm, cached) && cached.stamp == st) {
                descs = std::move(cached.images);
            } else {
                if (default_pdf_image_provider().list_images(norm, descs, 64)) {
                    store_pdf_container(norm, st, descs);
                }
            }
            for (const auto& d : descs) {
                image_files.push_back(make_virtual_pdf_path(norm, d.page, d.obj_num, d.ext));
            }
        } else if (ck == ContainerKind::OfficeZip || ck == ContainerKind::LegacyDoc) {
            if (!include_office) continue;
            expand_archive(norm);
        } else if (ck == ContainerKind::Archive) {
            if (!include_archives) continue;
            if (is_sequential_archive_file(norm)) deferred_seq.push_back(std::move(norm));
            else deferred_zip.push_back(std::move(norm));
        } else {
            image_files.push_back(std::move(norm));
        }
    }
    if (!deferred_djvu.empty()) {
        std::vector<std::pair<std::string, CachedDjvuContainer>> djvu_entries;
        djvu_entries.reserve(deferred_djvu.size());
        std::unordered_set<std::string> owned_siblings;
        for (const auto& dpath : deferred_djvu) {
            FileStamp st;
            if (!read_file_stamp(dpath, st)) continue;
            CachedDjvuContainer entry;
            if (!get_djvu_container(dpath, entry) || entry.stamp != st) {
                entry.stamp = st;
                entry.pages.clear();
                entry.indirect_siblings.clear();
                if (default_djvu_image_provider().list_pages(dpath, entry.pages, nullptr, &entry.indirect_siblings)) {
                    store_djvu_container(dpath, st, entry.pages, entry.indirect_siblings);
                }
            }
            for (const auto& sib : entry.indirect_siblings) owned_siblings.insert(sib);
            djvu_entries.emplace_back(dpath, std::move(entry));
        }
        for (const auto& [dpath, entry] : djvu_entries) {
            if (owned_siblings.count(dpath)) continue;
            for (const auto& p : entry.pages) {
                image_files.push_back(make_virtual_djvu_path(dpath, p.page));
            }
        }
    }
    for (const auto& zip_path : deferred_zip) {
        expand_archive(zip_path);
    }
    for (const auto& seq_path : deferred_seq) {
        expand_archive(seq_path);
    }

    if (num_threads <= 0) {
        num_threads = static_cast<int>(WorkPermit::limit());
        if (num_threads == 0) num_threads = 4;
    }
    num_threads = std::clamp(num_threads, 1, static_cast<int>(WorkPermit::limit()));

    if (image_files.empty()) {
        reporter.update_status("No image files found");
        return 0;
    }

    reporter.set_total_count(static_cast<int>(image_files.size()));
    reporter.update_status("Processing images in parallel...");

    std::cout << "Using " << num_threads << " worker threads for parallel processing" << std::endl;

    stop_processing_.store(false);
    std::atomic<int> processed_count(0);
    std::atomic<int> skipped_count(0);
    std::atomic<int> write_count(0);
    std::atomic<bool> workers_done(false);

    moodycamel::ConcurrentQueue<WriteTask> write_queue;
    timer.start("Parallel Image Processing");

    std::thread writer_thread_handle(&DatabaseManager::writer_thread, this,
        std::ref(write_queue), std::ref(workers_done),
        std::ref(timer), std::ref(reporter), std::ref(write_count));

    std::vector<std::thread> worker_threads;
    size_t files_per_thread = (image_files.size() + num_threads - 1) / num_threads;

    for (int t = 0; t < num_threads; ++t) {
        size_t start_idx = static_cast<size_t>(t) * files_per_thread;
        size_t end_idx = std::min(start_idx + files_per_thread, image_files.size());
        if (start_idx < end_idx) {
            worker_threads.emplace_back(&DatabaseManager::worker_thread, this,
                std::ref(image_files), start_idx, end_idx,
                std::ref(write_queue), std::ref(timer), std::ref(reporter),
                std::ref(processed_count), std::ref(skipped_count));
        }
    }

    for (auto& worker : worker_threads) worker.join();
    workers_done.store(true);
    writer_thread_handle.join();

    timer.stop("Parallel Image Processing");
    reporter.update_status("Scanning complete");
    return stop_processing_.load() ? -1 : processed_count.load();
}

int DatabaseManager::garbage_collect(const std::string& tile_cache_dir,
                                     std::function<void(int, int, int)> progress_cb,
                                     std::atomic<bool>* stop_flag) {
    if (!is_open_ || !environment_) return -1;

    // Collect candidate hashes by scanning ONLY the lightweight files and hashes DBIs
    // (never reading thumbnail or SIFT blobs).
    std::map<std::string, std::vector<std::string>> candidates;
    {
        ReadTransaction read(environment_->env);
        if (!read.txn) return -1;

        MDB_cursor* cursor = nullptr;
        if (mdb_cursor_open(read.txn, environment_->dbi_files, &cursor) != 0) return -1;
        MDB_val k{}, v{};
        int rc = mdb_cursor_get(cursor, &k, &v, MDB_FIRST);
        while (rc == 0) {
            if (stop_flag && stop_flag->load()) { mdb_cursor_close(cursor); return 0; }
            std::string path(static_cast<const char*>(k.mv_data), k.mv_size);
            std::string hash;
            if (parse_file_record(std::string_view(static_cast<const char*>(v.mv_data), v.mv_size), hash)) {
                candidates[hash].push_back(std::move(path));
            }
            rc = mdb_cursor_get(cursor, &k, &v, MDB_NEXT);
        }
        mdb_cursor_close(cursor);
        if (rc != MDB_NOTFOUND) return -1;

        if (mdb_cursor_open(read.txn, environment_->dbi_hashes, &cursor) != 0) return -1;
        rc = mdb_cursor_get(cursor, &k, &v, MDB_FIRST);
        while (rc == 0) {
            if (stop_flag && stop_flag->load()) { mdb_cursor_close(cursor); return 0; }
            std::string_view key_view(static_cast<const char*>(k.mv_data), k.mv_size);
            size_t colon = key_view.find(':');
            if (colon != std::string_view::npos && colon > 0) {
                candidates[std::string(key_view.substr(0, colon))];
            }
            rc = mdb_cursor_get(cursor, &k, &v, MDB_NEXT);
        }
        mdb_cursor_close(cursor);
        if (rc != MDB_NOTFOUND) return -1;
    }

    // Batch commits to avoid per-hash fsync overhead while keeping transactions short.
    constexpr size_t GC_BATCH_SIZE = 256;
    std::vector<std::pair<std::string, std::vector<std::string>>> work_list(
        std::make_move_iterator(candidates.begin()),
        std::make_move_iterator(candidates.end()));

    int checked = 0;
    int pruned = 0;
    const int total = static_cast<int>(work_list.size());

    size_t idx = 0;
    while (idx < work_list.size()) {
        if (stop_flag && stop_flag->load()) break;
        if (progress_cb) progress_cb(checked, total, pruned);

        const size_t batch_end = std::min(work_list.size(), idx + GC_BATCH_SIZE);
        std::vector<std::string> pruned_hashes_in_batch;

        {
            WriteTransaction tx(*this);
            if (!tx) return -1;

            for (size_t i = idx; i < batch_end; ++i) {
                if (stop_flag && stop_flag->load()) break;
                const auto& hash = work_list[i].first;
                const auto& snap_paths = work_list[i].second;

                // Re-read live reverse paths under writer lock so concurrent additions are preserved.
                auto existing_paths = tx.get_paths_for_hash(hash);
                auto paths = existing_paths;
                paths.insert(paths.end(), snap_paths.begin(), snap_paths.end());
                std::sort(paths.begin(), paths.end());
                paths.erase(std::unique(paths.begin(), paths.end()), paths.end());

                std::vector<std::string> retained;
                retained.reserve(paths.size());
                for (const auto& path : paths) {
                    std::string mapped;
                    const bool mapped_here = tx.get_hash_for_path(path, mapped) && mapped == hash;
                    if (!mapped.empty() && mapped != hash) continue;

                    const auto vp = parse_virtual_image_path(path);
                    bool missing = false;
                    if (vp.is_virtual) {
                        FileStamp c_stamp;
                        if (!read_file_stamp(vp.container_path, c_stamp)) {
                            missing = true;
                        } else if (vp.kind == ContainerKind::MultiTiff) {
                            const int npages = count_tiff_pages(vp.container_path);
                            missing = (vp.page < 1 || vp.page > npages);
                        } else if (vp.kind == ContainerKind::Djvu) {
                            CachedDjvuContainer cached;
                            if (tx.get_djvu_container(vp.container_path, cached) && cached.stamp == c_stamp) {
                                missing = (vp.page < 1 || static_cast<size_t>(vp.page) > cached.pages.size());
                            } else {
                                DjvuPageDescriptor desc;
                                missing = !default_djvu_image_provider().probe_page(vp.container_path, vp.page, desc);
                            }
                        } else if (vp.kind == ContainerKind::Pdf) {
                            CachedPdfContainer cached;
                            if (tx.get_pdf_container(vp.container_path, cached) && cached.stamp == c_stamp) {
                                bool found_obj = false;
                                for (const auto& d : cached.images) {
                                    if (d.obj_num == vp.obj_num) { found_obj = true; break; }
                                }
                                missing = !found_obj;
                            } else {
                                PdfImageDescriptor desc;
                                missing = !default_pdf_image_provider().probe_image(vp.container_path, vp.obj_num, desc);
                            }
                        } else {
                            CachedArchiveContainer cached;
                            if (tx.get_archive_container(vp.container_path, cached) && cached.stamp == c_stamp) {
                                bool found_member = false;
                                for (const auto& d : cached.images) {
                                    if (d.member_path == vp.member_path) { found_member = true; break; }
                                }
                                missing = !found_member;
                            } else {
                                std::vector<uint8_t> tmp;
                                missing = !default_archive_image_provider().extract_member(vp.container_path, vp.member_path, tmp);
                            }
                        }
                    } else {
                        std::error_code ec;
                        const auto status = fs::status(path, ec);
                        missing = ec == std::errc::no_such_file_or_directory ||
                                  ec == std::errc::not_a_directory ||
                                  (!ec && !fs::exists(status));
                    }
                    if (missing) {
                        if (mapped_here && !tx.remove_file_record(path)) return -1;
                    } else {
                        retained.push_back(path);
                    }
                }

                if (retained.empty()) {
                    if (!tx.delete_hash_data(hash)) return -1;
                    pruned_hashes_in_batch.push_back(hash);
                } else if (retained != existing_paths) {
                    if (!tx.set_paths_for_hash(hash, retained)) return -1;
                }
                ++checked;
            }

            if (!tx.commit()) return -1;
        }

        for (const auto& hash : pruned_hashes_in_batch) {
            ++pruned;
            if (!tile_cache_dir.empty() && !hash.empty() && hash != "." && hash != ".." &&
                hash.find_first_of("/\\") == std::string::npos) {
                std::error_code ec;
                fs::remove_all(fs::path(tile_cache_dir) / "tiles" / hash, ec);
                if (ec) return -1;
            }
        }

        idx = batch_end;
    }

    // Also prune stale container index records whose backing file no longer exists.
    if (!(stop_flag && stop_flag->load())) {
        std::vector<std::string> stale_keys;
        {
            ReadTransaction read(environment_->env);
            if (read.txn) {
                MDB_cursor* cursor = nullptr;
                if (mdb_cursor_open(read.txn, environment_->dbi_containers, &cursor) == 0) {
                    MDB_val k{}, v{};
                    int rc = mdb_cursor_get(cursor, &k, &v, MDB_FIRST);
                    while (rc == 0) {
                        if (stop_flag && stop_flag->load()) break;
                        std::string raw_key(static_cast<const char*>(k.mv_data), k.mv_size);
                        std::string check_path = raw_key;
                        if (raw_key.rfind("arc:", 0) == 0) check_path = raw_key.substr(4);
                        else if (raw_key.rfind("djvu:", 0) == 0) check_path = raw_key.substr(5);
                        FileStamp st;
                        if (!read_file_stamp(check_path, st)) {
                            stale_keys.push_back(std::move(raw_key));
                        }
                        rc = mdb_cursor_get(cursor, &k, &v, MDB_NEXT);
                    }
                    mdb_cursor_close(cursor);
                }
            }
        }
        if (!stale_keys.empty()) {
            WriteTransaction tx(*this);
            if (tx) {
                for (const auto& key : stale_keys) {
                    if (key.rfind("arc:", 0) == 0) tx.delete_archive_container(key.substr(4));
                    else if (key.rfind("djvu:", 0) == 0) tx.delete_djvu_container(key.substr(5));
                    else tx.delete_pdf_container(key);
                }
                tx.commit();
            }
        }
    }

    if (progress_cb) progress_cb(checked, total, pruned);
    return pruned;
}
