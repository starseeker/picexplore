#include "pdf_image_provider.h"
#include "pdf_internal.h"
#include "utils.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstring>
#include <fstream>
#include <list>
#include <map>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <xxhash.h>
#include <zlib.h>

#include "stb_image_resize2.h"

namespace {

using namespace pdf_internal;

// -----------------------------------------------------------------------------
// Bounded Thread-Safe LRU Cache for Parsed PDF XRef & Security Indexes
// -----------------------------------------------------------------------------

struct PdfXRefEntry {
    uint8_t type = 0;    // 1 = uncompressed offset, 2 = compressed in ObjStm
    uint64_t field2 = 0; // byte offset (type 1) or objstm obj_num (type 2)
    int field3 = 0;      // generation (type 1) or index in objstm (type 2)
};

struct PdfMosaicTile {
    int obj_num = 0;
    int dst_x = 0;
    int dst_y = 0;
    int dst_w = 0;
    int dst_h = 0;
    bool flip_x = false;
    bool flip_y = false;
};

struct PdfMosaicPlan {
    PdfImageDescriptor desc;
    std::vector<PdfMosaicTile> tiles;
};

struct PdfParsedIndex {
    FileStamp stamp;
    uint64_t file_size = 0;
    uint64_t pdf_base_offset = 0;
    PdfSecurityHandler security;
    PdfValue root_ref;
    std::unordered_map<int, PdfXRefEntry> xref;
    mutable std::mutex objstm_mutex;
    mutable std::unordered_map<int, std::unordered_map<int, PdfValue>> objstm_cache;
    mutable std::mutex mosaic_mutex;
    mutable std::unordered_map<int, PdfMosaicPlan> mosaics;
    mutable std::unordered_set<int> analyzed_mosaic_pages;
};

class PdfIndexCache {
public:
    static constexpr size_t MAX_ENTRIES = 64;

    static PdfIndexCache& instance() {
        static PdfIndexCache cache;
        return cache;
    }

    std::shared_ptr<PdfParsedIndex> get(const std::string& path, const FileStamp& stamp) {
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

    void put(const std::string& path, std::shared_ptr<PdfParsedIndex> idx) {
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
    std::mutex mutex_;
    std::list<std::pair<std::string, std::shared_ptr<PdfParsedIndex>>> lru_;
    std::unordered_map<std::string, std::list<std::pair<std::string, std::shared_ptr<PdfParsedIndex>>>::iterator> map_;
};

// -----------------------------------------------------------------------------
// PDF Document Reader (xref tables, xref streams, /ObjStm, page tree, XObjects)
// -----------------------------------------------------------------------------

class PdfDocumentReader {
public:
    using XRefEntry = PdfXRefEntry;

    bool open(const std::string& path, std::string* error_out = nullptr,
              const std::atomic<bool>* cancelled = nullptr) {
        cancelled_ = cancelled;
        if (is_cancelled()) {
            if (error_out) *error_out = "Cancelled";
            return false;
        }
        FileStamp stamp;
        read_file_stamp(path, stamp);

        // Fast path: reuse cached parsed xref + security handler for this PDF file stamp.
        if (stamp.valid) {
            if (auto cached = PdfIndexCache::instance().get(path, stamp)) {
                file_.open(path, std::ios::binary);
                if (!file_.is_open()) {
                    if (error_out) *error_out = "Unable to open PDF file";
                    return false;
                }
                index_ = std::move(cached);
                file_size_ = index_->file_size;
                pdf_base_offset_ = index_->pdf_base_offset;
                security_ = index_->security;
                root_ref_ = index_->root_ref;
                return !root_ref_.is_null();
            }
        }

        file_.open(path, std::ios::binary | std::ios::ate);
        if (!file_.is_open()) {
            if (error_out) *error_out = "Unable to open PDF file";
            return false;
        }
        const std::streampos end_pos = file_.tellg();
        if (end_pos <= 16) {
            if (error_out) *error_out = "File too small to be a PDF";
            return false;
        }
        index_ = std::make_shared<PdfParsedIndex>();
        index_->stamp = stamp;
        file_size_ = static_cast<uint64_t>(end_pos);
        index_->file_size = file_size_;

        // Locate %PDF- header within first 1024 bytes.
        std::vector<uint8_t> head(static_cast<size_t>(std::min<uint64_t>(file_size_, 1024)));
        file_.seekg(0, std::ios::beg);
        file_.read(reinterpret_cast<char*>(head.data()), static_cast<std::streamsize>(head.size()));
        const char* magic = "%PDF-";
        auto it = std::search(head.begin(), head.end(), magic, magic + 5);
        if (it == head.end()) {
            if (error_out) *error_out = "Missing %PDF- header";
            return false;
        }
        pdf_base_offset_ = static_cast<uint64_t>(std::distance(head.begin(), it));
        index_->pdf_base_offset = pdf_base_offset_;

        // Locate startxref in the trailing 4096 bytes.
        const size_t tail_len = static_cast<size_t>(std::min<uint64_t>(file_size_, 4096));
        std::vector<uint8_t> tail(tail_len);
        file_.seekg(static_cast<std::streamoff>(file_size_ - tail_len), std::ios::beg);
        file_.read(reinterpret_cast<char*>(tail.data()), static_cast<std::streamsize>(tail_len));

        const std::string tail_str(reinterpret_cast<const char*>(tail.data()), tail.size());
        const size_t sx_pos = tail_str.rfind("startxref");
        if (sx_pos == std::string::npos) {
            if (error_out) *error_out = "Missing startxref";
            return false;
        }

        PdfBufferParser tp(tail.data(), tail.size(), sx_pos + 9);
        std::string off_tok = tp.read_token();
        uint64_t startxref = 0;
        try {
            if (!off_tok.empty() && off_tok[0] == '-') {
                // Recover >2 GiB PDFs written by buggy 32-bit tools that signed-overflowed startxref.
                const int64_t signed_off = std::stoll(off_tok);
                startxref = static_cast<uint64_t>(static_cast<uint32_t>(static_cast<int32_t>(signed_off)));
            } else {
                startxref = std::stoull(off_tok);
            }
        } catch (...) {
            if (error_out) *error_out = "Invalid startxref offset";
            return false;
        }

        if (!load_xref_chain(startxref)) {
            if (error_out) *error_out = is_cancelled() ? "Cancelled" : "Failed to parse PDF xref table";
            return false;
        }

        if (is_cancelled()) {
            if (error_out) *error_out = "Cancelled";
            return false;
        }

        if (encrypted_) {
            if (!init_encryption(error_out)) {
                return false;
            }
        }

        if (root_ref_.is_null() || is_cancelled()) {
            if (is_cancelled() && error_out) *error_out = "Cancelled";
            return false;
        }
        index_->security = security_;
        index_->root_ref = root_ref_;
        if (stamp.valid) {
            PdfIndexCache::instance().put(path, index_);
        }
        return true;
    }

    bool list_images(std::vector<PdfImageDescriptor>& out, int min_dim,
                     const std::atomic<bool>* cancelled = nullptr,
                     std::string* error_out = nullptr) {
        cancelled_ = cancelled;
        out.clear();
        if (is_cancelled()) {
            if (error_out) *error_out = "Cancelled";
            return false;
        }
        PdfValue catalog;
        if (!resolve(root_ref_, catalog) || !catalog.is_dict()) {
            if (is_cancelled() && error_out) *error_out = "Cancelled";
            return false;
        }
        const PdfValue* pages_ref = catalog.dict_get("Pages");
        if (!pages_ref) return false;

        std::unordered_set<int> visited_pages;
        std::unordered_set<int> seen_images;
        std::unordered_set<int> smask_objs;
        int page_counter = 0;

        PdfValue empty_res;
        empty_res.type = PdfValue::Type::Dict;
        walk_page_tree(*pages_ref, empty_res, page_counter, 0,
                       visited_pages, seen_images, smask_objs, min_dim, out);
        if (is_cancelled()) {
            out.clear();
            if (error_out) *error_out = "Cancelled";
            return false;
        }

        // Remove any image that is referenced as an /SMask of another image.
        if (!smask_objs.empty()) {
            out.erase(std::remove_if(out.begin(), out.end(), [&](const PdfImageDescriptor& d) {
                return smask_objs.count(d.obj_num) > 0;
            }), out.end());
        }
        return true;
    }

    bool probe_image_obj(int obj_num, PdfImageDescriptor& desc) {
        if (is_pdf_mosaic_id(obj_num)) {
            PdfMosaicPlan plan;
            if (!ensure_mosaic_plan(obj_num, plan)) return false;
            desc = plan.desc;
            return true;
        }
        PdfValue obj;
        if (!get_object(obj_num, obj) || !obj.is_stream()) return false;
        return fill_image_descriptor(obj, obj_num, 0, desc);
    }

    bool get_native_image_stream(int obj_num, std::vector<uint8_t>& out_bytes,
                                 std::string& out_ext, int& out_w, int& out_h) {
        if (is_pdf_mosaic_id(obj_num)) return false;
        PdfValue obj;
        if (!get_object(obj_num, obj) || !obj.is_stream()) return false;
        PdfImageDescriptor desc;
        if (!fill_image_descriptor(obj, obj_num, 0, desc)) return false;

        // Only return native stream when there is no /SMask to composite and the final filter is DCTDecode or JPXDecode.
        if (desc.has_smask) return false;
        std::vector<std::string> filters;
        std::vector<PdfValue> parms;
        extract_filters(obj, filters, parms);
        if (filters.empty()) return false;
        const std::string& last_f = filters.back();
        if (last_f != "DCTDecode" && last_f != "DCT" &&
            last_f != "JPXDecode") {
            return false;
        }

        // Apply any pre-codec wrapper filters (e.g. FlateDecode wrapping DCTDecode).
        std::vector<uint8_t> data;
        if (!read_raw_stream(obj, data)) return false;
        for (size_t i = 0; i + 1 < filters.size(); ++i) {
            if (!apply_non_image_filter(filters[i], parms[i], data)) return false;
        }

        out_bytes = std::move(data);
        out_ext = (last_f == "JPXDecode") ? "jp2" : "jpg";
        out_w = desc.width;
        out_h = desc.height;
        return !out_bytes.empty();
    }

    PdfDecodedImage decode_image_obj(int obj_num, int target_w, int target_h,
                                     const std::atomic<bool>* cancelled) {
        if (is_pdf_mosaic_id(obj_num)) {
            return decode_mosaic_obj(obj_num, target_w, target_h, cancelled);
        }
        PdfDecodedImage res;
        PdfValue obj;
        if (!get_object(obj_num, obj) || !obj.is_stream()) {
            res.error = "PDF image object not found";
            return res;
        }

        PdfImageDescriptor desc;
        if (!fill_image_descriptor(obj, obj_num, 0, desc)) {
            res.error = "Unsupported or invalid PDF image object";
            return res;
        }

        const bool scaled = (target_w > 0 && target_h > 0);
        const bool can_stream_scale = PdfImageProvider::supports_streaming(desc);
        if (static_cast<uint64_t>(desc.width) * desc.height > MAX_DECODE_PIXELS && !(scaled && can_stream_scale)) {
            res.error = "PDF image exceeds 64 MP limit";
            return res;
        }

        res.orig_width = desc.width;
        res.orig_height = desc.height;

        std::vector<uint8_t> rgb;
        int dec_w = desc.width;
        int dec_h = desc.height;
        if (!decode_stream_to_rgb(obj, desc, target_w, target_h, rgb, dec_w, dec_h, cancelled)) {
            res.error = (cancelled && cancelled->load(std::memory_order_relaxed))
                ? "Cancelled"
                : ("Failed to decode PDF image (" + desc.filter + ")");
            return res;
        }

        // Composite /SMask alpha onto white background if present.
        if (const PdfValue* smask_ref = obj.dict_get("SMask")) {
            PdfValue smask_obj;
            if (resolve(*smask_ref, smask_obj) && smask_obj.is_stream()) {
                PdfImageDescriptor sdesc;
                if (fill_image_descriptor(smask_obj, smask_ref->is_ref() ? smask_ref->ref_obj : 0, 0, sdesc)) {
                    std::vector<uint8_t> smask_rgb;
                    int sw = sdesc.width, sh = sdesc.height;
                    if (decode_stream_to_rgb(smask_obj, sdesc, dec_w, dec_h, smask_rgb, sw, sh, cancelled) &&
                        !smask_rgb.empty() && sw > 0 && sh > 0) {
                        std::vector<uint8_t> alpha_buf;
                        const uint8_t* alpha_src = smask_rgb.data();
                        if (sw != dec_w || sh != dec_h) {
                            alpha_buf.resize(static_cast<size_t>(dec_w) * dec_h * 3);
                            if (stbir_resize_uint8_linear(smask_rgb.data(), sw, sh, 0,
                                                          alpha_buf.data(), dec_w, dec_h, 0, STBIR_RGB)) {
                                alpha_src = alpha_buf.data();
                            } else {
                                alpha_src = nullptr;
                            }
                        }
                        if (alpha_src) {
                            const size_t npix = static_cast<size_t>(dec_w) * dec_h;
                            for (size_t i = 0; i < npix; ++i) {
                                const int a = alpha_src[i * 3];
                                const int inv = 255 - a;
                                rgb[i * 3 + 0] = static_cast<uint8_t>((rgb[i * 3 + 0] * a + 255 * inv) / 255);
                                rgb[i * 3 + 1] = static_cast<uint8_t>((rgb[i * 3 + 1] * a + 255 * inv) / 255);
                                rgb[i * 3 + 2] = static_cast<uint8_t>((rgb[i * 3 + 2] * a + 255 * inv) / 255);
                            }
                        }
                    }
                }
            }
        }

        // Downscale if target_w/target_h requested and decoded image is still larger.
        if (target_w > 0 && target_h > 0 && (dec_w > target_w || dec_h > target_h)) {
            const double scale = std::min(static_cast<double>(target_w) / dec_w,
                                          static_cast<double>(target_h) / dec_h);
            const int rw = std::max(1, static_cast<int>(std::round(dec_w * scale)));
            const int rh = std::max(1, static_cast<int>(std::round(dec_h * scale)));
            std::vector<uint8_t> resized(static_cast<size_t>(rw) * rh * 3);
            if (stbir_resize_uint8_linear(rgb.data(), dec_w, dec_h, 0,
                                          resized.data(), rw, rh, 0, STBIR_RGB)) {
                rgb = std::move(resized);
                dec_w = rw;
                dec_h = rh;
            }
        }

        res.rgb = std::move(rgb);
        res.width = dec_w;
        res.height = dec_h;
        return res;
    }

    bool compute_fast_image_hash(int obj_num, std::string& hash_out, const std::atomic<bool>* cancelled) {
        if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;
        if (is_pdf_mosaic_id(obj_num)) {
            return compute_mosaic_hash(obj_num, hash_out, cancelled);
        }

        // Native JPEG / JP2 streams hash their exact embedded compressed bytes so
        // identical JPEGs match standalone files on disk byte-for-byte!
        std::vector<uint8_t> native_bytes;
        std::string ext;
        int w = 0, h = 0;
        if (get_native_image_stream(obj_num, native_bytes, ext, w, h)) {
            XXH128_hash_t digest = XXH3_128bits(native_bytes.data(), native_bytes.size());
            hash_out = format_xxh128_hex(digest);
            return true;
        }

        // For non-JPEG/non-JP2 streams (CCITT, Flate, LZW, JBIG2, SMask), hash the
        // decrypted raw stream bytes + canonical image dictionary parameters directly
        // without performing an expensive full-resolution pixel decode!
        PdfValue obj;
        if (!get_object(obj_num, obj) || !obj.is_stream()) return false;
        PdfImageDescriptor desc;
        if (!fill_image_descriptor(obj, obj_num, 0, desc)) return false;

        constexpr uint64_t MAX_STREAM_HASH_BYTES = 1024ULL * 1024 * 1024;
        const bool unencrypted = !security_.active ||
            security_.stream_cipher == PdfSecurityHandler::Cipher::None ||
            obj.owner_obj <= 0 || obj.owner_obj == security_.encrypt_obj_num ||
            stream_uses_identity_crypt(obj);
        const bool stream_from_file = unencrypted && obj.stream_length > MAX_STREAM_READ_BYTES &&
                                      obj.stream_length <= MAX_STREAM_HASH_BYTES;

        std::vector<uint8_t> raw_bytes;
        if (!stream_from_file) {
            if (!read_raw_stream(obj, raw_bytes)) return false;
        }

        XXH3_state_t* state = XXH3_createState();
        if (!state) return false;
        XXH3_128bits_reset(state);
        const char tag[8] = {'P','D','F','S','T','M','1','\0'};
        XXH3_128bits_update(state, tag, 8);
        uint32_t meta_u32[3] = {
            static_cast<uint32_t>(desc.width),
            static_cast<uint32_t>(desc.height),
            static_cast<uint32_t>(desc.bits_per_component)
        };
        XXH3_128bits_update(state, meta_u32, sizeof(meta_u32));
        XXH3_128bits_update(state, desc.filter.data(), desc.filter.size());
        XXH3_128bits_update(state, ":", 1);
        XXH3_128bits_update(state, desc.colorspace.data(), desc.colorspace.size());
        const auto decode_arr = parse_decode_array(obj);
        if (!decode_arr.empty()) {
            XXH3_128bits_update(state, decode_arr.data(), decode_arr.size() * sizeof(double));
        }
        // Include Indexed palette bytes if present so distinct palettes never collide.
        if (desc.colorspace == "Indexed") {
            const ColorSpaceInfo cs = parse_colorspace(obj.dict_get("ColorSpace"));
            if (!cs.palette.empty()) {
                XXH3_128bits_update(state, cs.palette.data(), cs.palette.size());
            }
        }
        if (stream_from_file) {
            uint64_t rem = obj.stream_length;
            uint64_t cur = obj.stream_offset;
            std::vector<uint8_t> hbuf;
            while (rem > 0) {
                if (cancelled && cancelled->load(std::memory_order_relaxed)) {
                    XXH3_freeState(state);
                    return false;
                }
                const size_t chunk_sz = static_cast<size_t>(std::min<uint64_t>(rem, 262144));
                if (!read_file_slice(cur, chunk_sz, hbuf) || hbuf.empty()) {
                    XXH3_freeState(state);
                    return false;
                }
                XXH3_128bits_update(state, hbuf.data(), hbuf.size());
                cur += hbuf.size();
                rem -= hbuf.size();
            }
        } else {
            XXH3_128bits_update(state, raw_bytes.data(), raw_bytes.size());
        }

        if (desc.filter == "JBIG2Decode") {
            std::vector<std::string> h_filters;
            std::vector<PdfValue> h_parms;
            extract_filters(obj, h_filters, h_parms);
            for (size_t i = 0; i < h_filters.size(); ++i) {
                if (h_filters[i] == "JBIG2Decode" && h_parms[i].is_dict()) {
                    if (const PdfValue* gref = h_parms[i].dict_get("JBIG2Globals")) {
                        PdfValue gobj;
                        std::vector<uint8_t> graw;
                        if (resolve(*gref, gobj) && gobj.is_stream() && read_raw_stream(gobj, graw)) {
                            XXH3_128bits_update(state, "JBIG2G", 6);
                            XXH3_128bits_update(state, graw.data(), graw.size());
                        }
                    }
                }
            }
        }

        if (const PdfValue* smask_ref = obj.dict_get("SMask")) {
            PdfValue smask_obj;
            std::vector<uint8_t> smask_raw;
            if (resolve(*smask_ref, smask_obj) && smask_obj.is_stream() && read_raw_stream(smask_obj, smask_raw)) {
                XXH3_128bits_update(state, "SMASK", 5);
                XXH3_128bits_update(state, smask_raw.data(), smask_raw.size());
            }
        }

        XXH128_hash_t digest = XXH3_128bits_digest(state);
        XXH3_freeState(state);
        hash_out = format_xxh128_hex(digest);
        return true;
    }

    bool stream_image_rows_obj(int obj_num, int& out_w, int& out_h,
                               const std::function<bool(int y, const uint8_t* rgb_row)>& row_cb,
                               const std::atomic<bool>* cancelled) {
        if (is_pdf_mosaic_id(obj_num)) {
            return stream_mosaic_rows_obj(obj_num, out_w, out_h, row_cb, cancelled);
        }
        PdfValue obj;
        if (!get_object(obj_num, obj) || !obj.is_stream()) return false;
        PdfImageDescriptor desc;
        if (!fill_image_descriptor(obj, obj_num, 0, desc)) return false;
        if (!PdfImageProvider::supports_streaming(desc)) return false;

        std::vector<std::string> filters;
        std::vector<PdfValue> parms;
        extract_filters(obj, filters, parms);
        const auto decode_arr = parse_decode_array(obj);
        const ColorSpaceInfo cs = parse_colorspace(obj.dict_get("ColorSpace"));

        // Strip any no-op /Crypt filter entries before inspecting pipeline
        std::vector<std::string> active_filters;
        std::vector<PdfValue> active_parms;
        for (size_t i = 0; i < filters.size(); ++i) {
            if (filters[i] == "Crypt") continue;
            active_filters.push_back(filters[i]);
            active_parms.push_back(parms[i]);
        }

        // Direct-from-file chunked Flate streaming: handles arbitrarily large (>128MB)
        // unencrypted FlateDecode streams with O(width) RAM!
        if (active_filters.size() == 1 && (active_filters[0] == "FlateDecode" || active_filters[0] == "Fl") &&
            can_stream_raw_unencrypted(obj)) {
            return stream_flate_from_file(obj, active_parms[0], desc.width, desc.height,
                                          desc.bits_per_component, cs, decode_arr, out_w, out_h, row_cb, cancelled);
        }

        std::vector<uint8_t> data;
        if (!read_raw_stream(obj, data)) return false;

        // Apply any pre-codec wrapper filters before the terminal filter
        if (!active_filters.empty()) {
            const std::string& last_f = active_filters.back();
            const PdfValue& last_p = active_parms.back();
            if (last_f == "DCTDecode" || last_f == "DCT") {
                for (size_t i = 0; i + 1 < active_filters.size(); ++i) {
                    if (!apply_non_image_filter(active_filters[i], active_parms[i], data)) return false;
                }
                return stream_pdf_jpeg_rows(data.data(), data.size(), false, decode_arr, out_w, out_h, row_cb, cancelled);
            }
            if (last_f == "CCITTFaxDecode" || last_f == "CCF") {
                for (size_t i = 0; i + 1 < active_filters.size(); ++i) {
                    if (!apply_non_image_filter(active_filters[i], active_parms[i], data)) return false;
                }
                int k = 0, cols = desc.width, rows = desc.height;
                bool black_is_1 = false, eol = false, byte_align = false;
                if (last_p.is_dict()) {
                    if (auto* v = last_p.dict_get("K")) k = static_cast<int>(v->as_int(0));
                    if (auto* v = last_p.dict_get("Columns")) cols = static_cast<int>(v->as_int(desc.width));
                    if (auto* v = last_p.dict_get("Rows")) { int rv = static_cast<int>(v->as_int(desc.height)); if (rv > 0) rows = rv; }
                    if (auto* v = last_p.dict_get("BlackIs1")) black_is_1 = v->bool_val;
                    if (auto* v = last_p.dict_get("EndOfLine")) eol = v->bool_val;
                    if (auto* v = last_p.dict_get("EncodedByteAlign")) byte_align = v->bool_val;
                }
                const bool invert_decode = (decode_arr.size() >= 2 && decode_arr[0] > decode_arr[1]);
                out_w = cols;
                out_h = rows;
                return stream_pdf_ccitt_rows(data, cols, rows, k, black_is_1, eol, byte_align, invert_decode, row_cb, cancelled);
            }
            if (active_filters.size() == 1 && (last_f == "FlateDecode" || last_f == "Fl")) {
                return stream_flate_sample_rows(data, last_p, desc.width, desc.height, desc.bits_per_component,
                                                cs, decode_arr, out_w, out_h, row_cb, cancelled);
            }
#ifdef PICEXPLORE_HAVE_JBIG2
            if (last_f == "JBIG2Decode") {
                for (size_t i = 0; i + 1 < active_filters.size(); ++i) {
                    if (!apply_non_image_filter(active_filters[i], active_parms[i], data)) return false;
                }
                std::vector<uint8_t> globals;
                if (last_p.is_dict()) {
                    if (const PdfValue* gref = last_p.dict_get("JBIG2Globals")) {
                        PdfValue gobj;
                        if (resolve(*gref, gobj) && gobj.is_stream()) {
                            decode_non_image_stream(gobj, globals);
                        }
                    }
                }
                const bool invert_decode = (decode_arr.size() >= 2 && decode_arr[0] > decode_arr[1]);
                out_w = desc.width;
                out_h = desc.height;
                return stream_pdf_jbig2_rows(data.data(), data.size(),
                                             globals.empty() ? nullptr : globals.data(), globals.size(),
                                             desc.width, desc.height, invert_decode, row_cb, cancelled);
            }
#endif
#ifdef PICEXPLORE_HAVE_OPENJPEG
            if (last_f == "JPXDecode") {
                for (size_t i = 0; i + 1 < active_filters.size(); ++i) {
                    if (!apply_non_image_filter(active_filters[i], active_parms[i], data)) return false;
                }
                return stream_pdf_jpx_rows(data.data(), data.size(), out_w, out_h, row_cb, cancelled);
            }
#endif
            for (size_t i = 0; i < active_filters.size(); ++i) {
                if (!apply_non_image_filter(active_filters[i], active_parms[i], data)) return false;
            }
        }

        // Raw uncompressed sample rows
        const int w = desc.width, h = desc.height, bpc = desc.bits_per_component, nc = cs.num_components;
        if (bpc != 1 && bpc != 2 && bpc != 4 && bpc != 8 && bpc != 16) return false;
        const size_t row_bytes = (static_cast<size_t>(w) * nc * bpc + 7) / 8;
        if (row_bytes == 0 || data.size() < row_bytes) return false;
        out_w = w;
        out_h = h;
        std::vector<uint8_t> rgb_row(static_cast<size_t>(w) * 3, 255);
        const int avail_rows = std::min(h, static_cast<int>(data.size() / row_bytes));
        for (int y = 0; y < h; ++y) {
            if ((y & 31) == 0 && cancelled && cancelled->load(std::memory_order_relaxed)) return false;
            if (y < avail_rows) {
                convert_sample_row_to_rgb(data.data() + static_cast<size_t>(y) * row_bytes,
                                          w, bpc, cs, decode_arr, rgb_row.data());
            } else {
                std::fill(rgb_row.begin(), rgb_row.end(), 255);
            }
            if (!row_cb(y, rgb_row.data())) return false;
        }
        return true;
    }

private:
    bool read_file_slice(uint64_t offset, size_t len, std::vector<uint8_t>& out) {
        if (offset >= file_size_) return false;
        size_t actual = static_cast<size_t>(std::min<uint64_t>(len, file_size_ - offset));
        out.resize(actual);
        file_.clear();
        file_.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
        file_.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(actual));
        const std::streamsize got = file_.gcount();
        if (got < 0) return false;
        out.resize(static_cast<size_t>(got));
        return true;
    }

    static uint64_t read_be_uint(const uint8_t* p, int nbytes) {
        uint64_t v = 0;
        for (int i = 0; i < nbytes; ++i) v = (v << 8) | p[i];
        return v;
    }

    bool load_xref_chain(uint64_t offset) {
        std::unordered_set<uint64_t> visited;
        std::vector<uint64_t> queue;
        queue.push_back(offset);

        int steps = 0;
        while (!queue.empty() && steps < MAX_XREF_CHAIN) {
            if (is_cancelled()) return false;
            uint64_t cur = queue.back();
            queue.pop_back();
            uint64_t abs_off = pdf_base_offset_ + cur;
            if (abs_off >= file_size_ || !visited.insert(abs_off).second) continue;
            ++steps;

            std::vector<uint8_t> probe;
            if (!read_file_slice(abs_off, 64, probe) || probe.empty()) return false;
            PdfBufferParser p(probe.data(), probe.size());
            std::string first = p.read_token();

            if (first == "xref") {
                if (!parse_classic_xref(abs_off, queue)) return false;
            } else {
                if (!parse_xref_stream(abs_off, queue)) return false;
            }
        }
        return !index_->xref.empty();
    }

    bool parse_classic_xref(uint64_t abs_off, std::vector<uint64_t>& next_offsets) {
        // Read enough bytes to cover classic xref + trailer (grow if needed).
        size_t chunk_sz = static_cast<size_t>(std::min<uint64_t>(file_size_ - abs_off, 2ULL * 1024 * 1024));
        std::vector<uint8_t> buf;
        if (!read_file_slice(abs_off, chunk_sz, buf)) return false;

        PdfBufferParser p(buf.data(), buf.size());
        if (p.read_token() != "xref") return false;

        while (!p.eof()) {
            if (is_cancelled()) return false;
            size_t saved = p.pos();
            std::string tok = p.read_token();
            if (tok == "trailer") {
                PdfValue trailer;
                if (!p.parse_value(trailer) || !trailer.is_dict()) return false;
                if (const PdfValue* enc = trailer.dict_get("Encrypt")) {
                    encrypted_ = true;
                    if (encrypt_ref_.is_null()) encrypt_ref_ = *enc;
                }
                if (file_id0_.empty()) {
                    if (const PdfValue* id_v = trailer.dict_get("ID");
                        id_v && id_v->is_array() && !id_v->array_val.empty() && id_v->array_val[0].is_string()) {
                        file_id0_ = id_v->array_val[0].str_val;
                    }
                }
                if (root_ref_.is_null()) {
                    if (const PdfValue* r = trailer.dict_get("Root")) root_ref_ = *r;
                }
                if (const PdfValue* xstm = trailer.dict_get("XRefStm")) {
                    if (xstm->is_int() && xstm->int_val > 0) {
                        next_offsets.push_back(static_cast<uint64_t>(xstm->int_val));
                    }
                }
                if (const PdfValue* prev = trailer.dict_get("Prev")) {
                    if (prev->is_int() && prev->int_val > 0) {
                        next_offsets.push_back(static_cast<uint64_t>(prev->int_val));
                    }
                }
                return true;
            }
            if (tok.empty()) return false;

            int64_t first_obj = 0, count = 0;
            try {
                first_obj = std::stoll(tok);
                std::string count_tok = p.read_token();
                count = std::stoll(count_tok);
            } catch (...) {
                p.set_pos(saved);
                return false;
            }
            if (first_obj < 0 || count < 0 || count > 2000000) return false;

            for (int64_t i = 0; i < count; ++i) {
                if ((i & 1023) == 0 && is_cancelled()) return false;
                std::string off_s = p.read_token();
                std::string gen_s = p.read_token();
                std::string flag_s = p.read_token();
                if (flag_s.empty()) return false;
                if (flag_s == "n") {
                    int obj_id = static_cast<int>(first_obj + i);
                    if (index_->xref.find(obj_id) == index_->xref.end()) {
                        XRefEntry e;
                        e.type = 1;
                        if (!off_s.empty() && off_s[0] == '-') {
                            e.field2 = static_cast<uint64_t>(static_cast<uint32_t>(static_cast<int32_t>(std::stoll(off_s))));
                        } else {
                            e.field2 = std::stoull(off_s);
                        }
                        e.field3 = std::stoi(gen_s);
                        index_->xref[obj_id] = e;
                    }
                }
            }
        }
        return false;
    }

    bool parse_xref_stream(uint64_t abs_off, std::vector<uint64_t>& next_offsets) {
        PdfValue xobj;
        if (!parse_indirect_object_at(abs_off, xobj) || !xobj.is_stream()) return false;

        if (const PdfValue* enc = xobj.dict_get("Encrypt")) {
            encrypted_ = true;
            if (encrypt_ref_.is_null()) encrypt_ref_ = *enc;
        }
        if (file_id0_.empty()) {
            if (const PdfValue* id_v = xobj.dict_get("ID");
                id_v && id_v->is_array() && !id_v->array_val.empty() && id_v->array_val[0].is_string()) {
                file_id0_ = id_v->array_val[0].str_val;
            }
        }
        if (root_ref_.is_null()) {
            if (const PdfValue* r = xobj.dict_get("Root")) root_ref_ = *r;
        }
        if (const PdfValue* prev = xobj.dict_get("Prev")) {
            if (prev->is_int() && prev->int_val > 0) {
                next_offsets.push_back(static_cast<uint64_t>(prev->int_val));
            }
        }

        const PdfValue* w_arr = xobj.dict_get("W");
        if (!w_arr || !w_arr->is_array() || w_arr->array_val.size() != 3) return false;
        const int w1 = static_cast<int>(w_arr->array_val[0].as_int());
        const int w2 = static_cast<int>(w_arr->array_val[1].as_int());
        const int w3 = static_cast<int>(w_arr->array_val[2].as_int());
        if (w1 < 0 || w2 < 0 || w3 < 0 || w1 > 8 || w2 > 8 || w3 > 8 || (w1 + w2 + w3) == 0) return false;
        const int entry_sz = w1 + w2 + w3;

        std::vector<uint8_t> raw;
        if (!decode_non_image_stream(xobj, raw)) return false;

        std::vector<std::pair<int64_t, int64_t>> ranges;
        if (const PdfValue* idx = xobj.dict_get("Index"); idx && idx->is_array() && idx->array_val.size() >= 2) {
            for (size_t i = 0; i + 1 < idx->array_val.size(); i += 2) {
                ranges.emplace_back(idx->array_val[i].as_int(), idx->array_val[i + 1].as_int());
            }
        } else {
            int64_t sz = xobj.dict_get("Size") ? xobj.dict_get("Size")->as_int() : 0;
            ranges.emplace_back(0, sz);
        }

        size_t pos = 0;
        for (const auto& [first_obj, count] : ranges) {
            for (int64_t i = 0; i < count; ++i) {
                if ((i & 1023) == 0 && is_cancelled()) return false;
                if (pos + static_cast<size_t>(entry_sz) > raw.size()) break;
                const uint8_t* ep = raw.data() + pos;
                pos += static_cast<size_t>(entry_sz);
                uint64_t type = (w1 == 0) ? 1 : read_be_uint(ep, w1);
                uint64_t f2 = (w2 == 0) ? 0 : read_be_uint(ep + w1, w2);
                uint64_t f3 = (w3 == 0) ? 0 : read_be_uint(ep + w1 + w2, w3);
                if (type == 1 || type == 2) {
                    int obj_id = static_cast<int>(first_obj + i);
                    if (index_->xref.find(obj_id) == index_->xref.end()) {
                        index_->xref[obj_id] = XRefEntry{static_cast<uint8_t>(type), f2, static_cast<int>(f3)};
                    }
                }
            }
        }
        return true;
    }

    bool parse_indirect_object_at(uint64_t abs_off, PdfValue& out) {
        if (abs_off >= file_size_) return false;
        // Read header + dictionary slice (64 KB covers virtually all non-stream headers; grow if needed).
        std::vector<uint8_t> buf;
        if (!read_file_slice(abs_off, 65536, buf) || buf.empty()) return false;

        PdfBufferParser p(buf.data(), buf.size());
        std::string obj_s = p.read_token();
        std::string gen_s = p.read_token();
        std::string kw = p.read_token();
        if (kw != "obj") return false;

        int parsed_obj = 0, parsed_gen = 0;
        try {
            parsed_obj = std::stoi(obj_s);
            parsed_gen = std::stoi(gen_s);
        } catch (...) {}

        if (!p.parse_value(out)) return false;
        out.owner_obj = parsed_obj;
        out.owner_gen = parsed_gen;

        if (security_.active && parsed_obj > 0 && parsed_obj != security_.encrypt_obj_num) {
            security_.decrypt_strings_recursive(out, parsed_obj, parsed_gen);
        }

        // Check for optional "stream" keyword following a dictionary
        if (out.type == PdfValue::Type::Dict) {
            size_t after_dict = p.pos();
            std::string maybe_stream = p.read_token();
            if (maybe_stream == "stream") {
                size_t stream_rel = p.pos();
                // Skip exact single EOL after "stream": \r\n or \n (or \r)
                if (stream_rel < buf.size() && buf[stream_rel] == '\r') {
                    ++stream_rel;
                    if (stream_rel < buf.size() && buf[stream_rel] == '\n') ++stream_rel;
                } else if (stream_rel < buf.size() && buf[stream_rel] == '\n') {
                    ++stream_rel;
                }
                out.type = PdfValue::Type::Stream;
                out.stream_offset = abs_off + stream_rel;

                // Resolve /Length (may be direct Int or indirect Ref!).
                uint64_t resolved_len = 0;
                bool has_len = false;
                if (const PdfValue* len_v = out.dict_get("Length")) {
                    if (len_v->is_int() && len_v->int_val >= 0) {
                        resolved_len = static_cast<uint64_t>(len_v->int_val);
                        has_len = true;
                    } else if (len_v->is_ref()) {
                        PdfValue len_obj;
                        if (get_object(len_v->ref_obj, len_obj) && len_obj.is_int() && len_obj.int_val >= 0) {
                            resolved_len = static_cast<uint64_t>(len_obj.int_val);
                            has_len = true;
                        }
                    }
                }
                if (!has_len) {
                    resolved_len = scan_for_endstream(out.stream_offset);
                }
                if (out.stream_offset + resolved_len > file_size_) {
                    resolved_len = (file_size_ > out.stream_offset) ? (file_size_ - out.stream_offset) : 0;
                }
                out.stream_length = resolved_len;
            } else {
                p.set_pos(after_dict);
            }
        }
        return true;
    }

    uint64_t scan_for_endstream(uint64_t start_off) {
        const size_t max_scan = static_cast<size_t>(std::min<uint64_t>(file_size_ - start_off, 16ULL * 1024 * 1024));
        std::vector<uint8_t> buf;
        if (!read_file_slice(start_off, max_scan, buf)) return 0;
        const char* needle = "endstream";
        auto it = std::search(buf.begin(), buf.end(), needle, needle + 9);
        if (it == buf.end()) return 0;
        size_t len = static_cast<size_t>(std::distance(buf.begin(), it));
        while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r')) --len;
        return len;
    }

    bool load_obj_stream(int objstm_num, std::unordered_map<int, PdfValue>& out_objs) {
        {
            std::lock_guard<std::mutex> lock(index_->objstm_mutex);
            auto cached = index_->objstm_cache.find(objstm_num);
            if (cached != index_->objstm_cache.end()) {
                out_objs = cached->second;
                return true;
            }
        }
        auto xit = index_->xref.find(objstm_num);
        if (xit == index_->xref.end() || xit->second.type != 1) return false;

        PdfValue stm;
        if (!parse_indirect_object_at(pdf_base_offset_ + xit->second.field2, stm) || !stm.is_stream()) {
            return false;
        }
        const int n_objs = stm.dict_get("N") ? static_cast<int>(stm.dict_get("N")->as_int()) : 0;
        const size_t first = stm.dict_get("First") ? static_cast<size_t>(stm.dict_get("First")->as_int()) : 0;
        if (n_objs <= 0 || n_objs > 100000) return false;

        std::vector<uint8_t> raw;
        if (!decode_non_image_stream(stm, raw) || first > raw.size()) return false;

        PdfBufferParser hdr(raw.data(), first);
        std::vector<std::pair<int, size_t>> index_pairs;
        index_pairs.reserve(static_cast<size_t>(n_objs));
        for (int i = 0; i < n_objs; ++i) {
            std::string num_s = hdr.read_token();
            std::string off_s = hdr.read_token();
            if (num_s.empty() || off_s.empty()) break;
            try {
                index_pairs.emplace_back(std::stoi(num_s), static_cast<size_t>(std::stoull(off_s)));
            } catch (...) {
                break;
            }
        }

        std::unordered_map<int, PdfValue> parsed;
        size_t parsed_idx = 0;
        for (const auto& [oid, rel_off] : index_pairs) {
            if ((parsed_idx++ & 255) == 0 && is_cancelled()) return false;
            if (first + rel_off >= raw.size()) continue;
            PdfBufferParser op(raw.data(), raw.size(), first + rel_off);
            PdfValue v;
            if (op.parse_value(v)) {
                parsed[oid] = std::move(v);
            }
        }

        {
            std::lock_guard<std::mutex> lock(index_->objstm_mutex);
            index_->objstm_cache[objstm_num] = parsed;
        }
        out_objs = std::move(parsed);
        return true;
    }

    bool get_object(int obj_num, PdfValue& out) {
        if (obj_num <= 0 || !index_) return false;
        auto xit = index_->xref.find(obj_num);
        if (xit == index_->xref.end()) return false;
        if (xit->second.type == 1) {
            if (parse_indirect_object_at(pdf_base_offset_ + xit->second.field2, out) &&
                out.owner_obj == obj_num) {
                return true;
            }
            // Recover >2 GiB PDFs whose 32-bit writer wrote abs(int32_t(offset)) instead of uint64.
            if (file_size_ > 0x80000000ULL && xit->second.field2 > 0 && xit->second.field2 < 0x80000000ULL) {
                const uint64_t alt = (1ULL << 32) - xit->second.field2;
                if (pdf_base_offset_ + alt < file_size_ &&
                    parse_indirect_object_at(pdf_base_offset_ + alt, out) &&
                    out.owner_obj == obj_num) {
                    return true;
                }
            }
            return false;
        }
        if (xit->second.type == 2) {
            int stm_id = static_cast<int>(xit->second.field2);
            {
                std::lock_guard<std::mutex> lock(index_->objstm_mutex);
                auto cached = index_->objstm_cache.find(stm_id);
                if (cached != index_->objstm_cache.end()) {
                    auto oit = cached->second.find(obj_num);
                    if (oit == cached->second.end()) return false;
                    out = oit->second;
                    return true;
                }
            }
            std::unordered_map<int, PdfValue> objs;
            if (!load_obj_stream(stm_id, objs)) return false;
            auto oit = objs.find(obj_num);
            if (oit == objs.end()) return false;
            out = oit->second;
            return true;
        }
        return false;
    }

    bool resolve(const PdfValue& val, PdfValue& out, int depth = 0) {
        if (depth > 8) return false;
        if (!val.is_ref()) {
            out = val;
            return true;
        }
        PdfValue target;
        if (!get_object(val.ref_obj, target)) return false;
        if (target.is_ref()) return resolve(target, out, depth + 1);
        out = std::move(target);
        return true;
    }

    bool init_encryption(std::string* error_out) {
        if (encrypt_ref_.is_null()) {
            if (error_out) *error_out = "Missing PDF /Encrypt dictionary";
            return false;
        }
        PdfValue enc_dict;
        int enc_obj_num = encrypt_ref_.is_ref() ? encrypt_ref_.ref_obj : 0;
        if (!resolve(encrypt_ref_, enc_dict) || !enc_dict.is_dict()) {
            if (error_out) *error_out = "Could not resolve PDF /Encrypt dictionary";
            return false;
        }
        return security_.init_empty_password(enc_dict, file_id0_, enc_obj_num, error_out);
    }

    bool stream_uses_identity_crypt(const PdfValue& stm) {
        std::vector<std::string> filters;
        std::vector<PdfValue> parms;
        extract_filters(stm, filters, parms);
        for (size_t i = 0; i < filters.size(); ++i) {
            if (filters[i] == "Crypt") {
                if (i < parms.size() && parms[i].is_dict()) {
                    if (const PdfValue* nm = parms[i].dict_get("Name"); nm && nm->is_name() && nm->str_val == "Identity") {
                        return true;
                    }
                } else {
                    return true; // Spec default /Name for /Crypt filter is /Identity
                }
            }
        }
        return false;
    }

    bool read_raw_stream(const PdfValue& stm, std::vector<uint8_t>& out) {
        if (!stm.is_stream() || stm.stream_length > MAX_STREAM_READ_BYTES) return false;
        if (!read_file_slice(stm.stream_offset, static_cast<size_t>(stm.stream_length), out)) return false;
        if (security_.active && security_.stream_cipher != PdfSecurityHandler::Cipher::None &&
            stm.owner_obj > 0 && stm.owner_obj != security_.encrypt_obj_num &&
            !stream_uses_identity_crypt(stm)) {
            if (!security_.decrypt_bytes(security_.stream_cipher, stm.owner_obj, stm.owner_gen, out)) {
                return false;
            }
        }
        return true;
    }

    void extract_filters(const PdfValue& stm, std::vector<std::string>& filters, std::vector<PdfValue>& parms) {
        filters.clear();
        parms.clear();
        if (const PdfValue* f = stm.dict_get("Filter")) {
            PdfValue rf;
            if (resolve(*f, rf)) {
                if (rf.is_name()) {
                    filters.push_back(rf.str_val);
                } else if (rf.is_array()) {
                    for (const auto& elem : rf.array_val) {
                        PdfValue re;
                        if (resolve(elem, re) && re.is_name()) filters.push_back(re.str_val);
                    }
                }
            }
        }
        parms.resize(filters.size());
        if (const PdfValue* dp = stm.dict_get("DecodeParms")) {
            PdfValue rdp;
            if (resolve(*dp, rdp)) {
                if (rdp.is_dict() && !parms.empty()) {
                    parms[0] = std::move(rdp);
                } else if (rdp.is_array()) {
                    for (size_t i = 0; i < rdp.array_val.size() && i < parms.size(); ++i) {
                        PdfValue ep;
                        if (resolve(rdp.array_val[i], ep) && ep.is_dict()) {
                            parms[i] = std::move(ep);
                        }
                    }
                }
            }
        }
    }

    bool apply_non_image_filter(const std::string& filter, const PdfValue& parm, std::vector<uint8_t>& data) {
        if (filter == "Crypt") {
            return true; // Decryption already handled in read_raw_stream()
        }
        std::vector<uint8_t> next;
        if (filter == "FlateDecode" || filter == "Fl") {
            if (!decode_flate(data, next)) return false;
        } else if (filter == "LZWDecode" || filter == "LZW") {
            int early = parm.dict_get("EarlyChange") ? static_cast<int>(parm.dict_get("EarlyChange")->as_int(1)) : 1;
            if (!decode_lzw(data, next, early)) return false;
        } else if (filter == "ASCII85Decode" || filter == "A85") {
            if (!decode_ascii85(data, next)) return false;
        } else if (filter == "ASCIIHexDecode" || filter == "AHx") {
            if (!decode_ascii_hex(data, next)) return false;
        } else if (filter == "RunLengthDecode" || filter == "RL") {
            if (!decode_run_length(data, next)) return false;
        } else {
            return false;
        }

        if (parm.is_dict()) {
            int pred = parm.dict_get("Predictor") ? static_cast<int>(parm.dict_get("Predictor")->as_int(1)) : 1;
            if (pred > 1) {
                int cols = parm.dict_get("Columns") ? static_cast<int>(parm.dict_get("Columns")->as_int(1)) : 1;
                int colors = parm.dict_get("Colors") ? static_cast<int>(parm.dict_get("Colors")->as_int(1)) : 1;
                int bpc = parm.dict_get("BitsPerComponent") ? static_cast<int>(parm.dict_get("BitsPerComponent")->as_int(8)) : 8;
                if (!apply_pdf_predictor(next, pred, colors, bpc, cols)) return false;
            }
        }
        data = std::move(next);
        return true;
    }

    bool decode_non_image_stream(const PdfValue& stm, std::vector<uint8_t>& out) {
        if (!read_raw_stream(stm, out)) return false;
        std::vector<std::string> filters;
        std::vector<PdfValue> parms;
        extract_filters(stm, filters, parms);
        for (size_t i = 0; i < filters.size(); ++i) {
            if (!apply_non_image_filter(filters[i], parms[i], out)) return false;
        }
        return true;
    }

    std::string summarize_colorspace(const PdfValue* cs_raw) {
        if (!cs_raw) return "DeviceRGB";
        PdfValue cs;
        if (!resolve(*cs_raw, cs)) return "DeviceRGB";
        if (cs.is_name()) return cs.str_val;
        if (cs.is_array() && !cs.array_val.empty()) {
            PdfValue first;
            if (resolve(cs.array_val[0], first) && first.is_name()) {
                return first.str_val;
            }
        }
        return "DeviceRGB";
    }

    bool is_filter_supported(const std::string& filter) const {
        if (filter.empty() || filter == "None" || filter == "Crypt" ||
            filter == "FlateDecode" || filter == "Fl" ||
            filter == "LZWDecode" || filter == "LZW" ||
            filter == "ASCII85Decode" || filter == "A85" ||
            filter == "ASCIIHexDecode" || filter == "AHx" ||
            filter == "RunLengthDecode" || filter == "RL" ||
            filter == "DCTDecode" || filter == "DCT" ||
            filter == "CCITTFaxDecode" || filter == "CCF") {
            return true;
        }
#ifdef PICEXPLORE_HAVE_OPENJPEG
        if (filter == "JPXDecode") return true;
#endif
#ifdef PICEXPLORE_HAVE_JBIG2
        if (filter == "JBIG2Decode") return true;
#endif
        return false;
    }

    bool fill_image_descriptor(const PdfValue& obj, int obj_num, int page, PdfImageDescriptor& desc) {
        if (!obj.is_stream()) return false;
        const PdfValue* subtype = obj.dict_get("Subtype");
        if (!subtype || !subtype->is_name() || subtype->str_val != "Image") return false;
        if (const PdfValue* imask = obj.dict_get("ImageMask"); imask && imask->is_bool() && imask->bool_val) {
            return false;
        }

        const PdfValue* wv = obj.dict_get("Width");
        const PdfValue* hv = obj.dict_get("Height");
        if (!wv || !hv) return false;
        PdfValue rw, rh;
        if (!resolve(*wv, rw) || !resolve(*hv, rh)) return false;
        const int w = static_cast<int>(rw.as_int());
        const int h = static_cast<int>(rh.as_int());
        if (w <= 0 || h <= 0 || w > MAX_IMAGE_DIM || h > MAX_IMAGE_DIM) return false;

        std::vector<std::string> filters;
        std::vector<PdfValue> parms;
        extract_filters(obj, filters, parms);
        for (const auto& f : filters) {
            if (!is_filter_supported(f)) return false;
        }

        desc.page = page;
        desc.obj_num = obj_num;
        desc.width = w;
        desc.height = h;
        desc.bits_per_component = obj.dict_get("BitsPerComponent")
            ? static_cast<int>(obj.dict_get("BitsPerComponent")->as_int(8))
            : 8;
        desc.encoded_size = obj.stream_length;
        desc.filter = filters.empty() ? "Raw" : filters.back();
        desc.colorspace = summarize_colorspace(obj.dict_get("ColorSpace"));
        desc.has_smask = (obj.dict_get("SMask") != nullptr);

        if ((desc.filter == "DCTDecode" || desc.filter == "DCT") && !desc.has_smask) {
            desc.ext = "jpg";
        } else if (desc.filter == "JPXDecode" && !desc.has_smask) {
            desc.ext = "jp2";
        } else {
            desc.ext = "png";
        }
        return true;
    }

    void walk_xobject_dict(const PdfValue& resources, int page, int form_depth,
                           std::unordered_set<int>& visited_forms,
                           std::unordered_set<int>& seen_images,
                           std::unordered_set<int>& smask_objs,
                           int min_dim,
                           std::vector<PdfImageDescriptor>& out) {
        if (form_depth > MAX_FORM_DEPTH || !resources.is_dict()) return;
        const PdfValue* xobj_ref = resources.dict_get("XObject");
        if (!xobj_ref) return;
        PdfValue xobjs;
        if (!resolve(*xobj_ref, xobjs) || !xobjs.is_dict()) return;

        for (const auto& [name, val] : xobjs.dict_val) {
            if (is_cancelled()) return;
            const int obj_num = val.is_ref() ? val.ref_obj : 0;
            PdfValue obj;
            if (!resolve(val, obj) || !obj.is_stream()) continue;

            const PdfValue* sub = obj.dict_get("Subtype");
            if (!sub || !sub->is_name()) continue;

            if (sub->str_val == "Form") {
                if (obj_num > 0 && !visited_forms.insert(obj_num).second) continue;
                if (const PdfValue* form_res_ref = obj.dict_get("Resources")) {
                    PdfValue form_res;
                    if (resolve(*form_res_ref, form_res)) {
                        walk_xobject_dict(form_res, page, form_depth + 1,
                                          visited_forms, seen_images, smask_objs, min_dim, out);
                    }
                }
            } else if (sub->str_val == "Image") {
                if (const PdfValue* sm = obj.dict_get("SMask"); sm && sm->is_ref()) {
                    smask_objs.insert(sm->ref_obj);
                }
                if (obj_num <= 0) continue;
                if (!seen_images.insert(obj_num).second) continue;

                PdfImageDescriptor desc;
                if (fill_image_descriptor(obj, obj_num, page, desc)) {
                    if (desc.width >= min_dim && desc.height >= min_dim) {
                        out.push_back(std::move(desc));
                    }
                }
            }
        }
    }

    void walk_page_tree(const PdfValue& node_ref, const PdfValue& inherited_res,
                        int& page_counter, int depth,
                        std::unordered_set<int>& visited_nodes,
                        std::unordered_set<int>& seen_images,
                        std::unordered_set<int>& smask_objs,
                        int min_dim,
                        std::vector<PdfImageDescriptor>& out) {
        if (is_cancelled() || depth > MAX_PAGE_TREE_DEPTH) return;
        if (node_ref.is_ref() && !visited_nodes.insert(node_ref.ref_obj).second) return;

        PdfValue node;
        if (!resolve(node_ref, node) || !node.is_dict()) return;

        PdfValue cur_res = inherited_res;
        if (const PdfValue* r = node.dict_get("Resources")) {
            PdfValue resolved_r;
            if (resolve(*r, resolved_r) && resolved_r.is_dict()) {
                cur_res = std::move(resolved_r);
            }
        }

        const PdfValue* type_v = node.dict_get("Type");
        const std::string tname = (type_v && type_v->is_name()) ? type_v->str_val : "";

        if (tname == "Pages" || node.dict_get("Kids") != nullptr) {
            const PdfValue* kids_ref = node.dict_get("Kids");
            if (!kids_ref) return;
            PdfValue kids;
            if (!resolve(*kids_ref, kids) || !kids.is_array()) return;
            for (const auto& kid : kids.array_val) {
                if (is_cancelled()) return;
                walk_page_tree(kid, cur_res, page_counter, depth + 1,
                               visited_nodes, seen_images, smask_objs, min_dim, out);
            }
        } else if (tname == "Page") {
            ++page_counter;
            if (!process_page_with_mosaics(node, cur_res, page_counter,
                                           seen_images, smask_objs, min_dim, out)) {
                std::unordered_set<int> visited_forms;
                walk_xobject_dict(cur_res, page_counter, 0,
                                  visited_forms, seen_images, smask_objs, min_dim, out);
            }
        }
    }

    // -------------------------------------------------------------------------
    // PDF Strip / 2D Tile Mosaic Recognition, Reassembly, Decode & Streaming
    // -------------------------------------------------------------------------

    struct PdfMat {
        double a = 1.0, b = 0.0, c = 0.0, d = 1.0, e = 0.0, f = 0.0;
        static PdfMat mul(const PdfMat& m, const PdfMat& cur) {
            PdfMat r;
            r.a = m.a * cur.a + m.b * cur.c;
            r.b = m.a * cur.b + m.b * cur.d;
            r.c = m.c * cur.a + m.d * cur.c;
            r.d = m.c * cur.b + m.d * cur.d;
            r.e = m.e * cur.a + m.f * cur.c + cur.e;
            r.f = m.e * cur.b + m.f * cur.d + cur.f;
            return r;
        }
    };

    struct PlacedImage {
        int obj_num = 0;
        PdfImageDescriptor desc;
        double x0 = 0.0, y0 = 0.0, x1 = 0.0, y1 = 0.0;
        double dpi_x = 0.0, dpi_y = 0.0;
        bool flip_x = false;
        bool flip_y = false;
        bool axis_aligned = false;
    };

    bool page_may_have_mosaic(const PdfValue& resources) {
        if (!resources.is_dict()) return false;
        const PdfValue* xobj_ref = resources.dict_get("XObject");
        if (!xobj_ref) return false;
        PdfValue xobjs;
        if (!resolve(*xobj_ref, xobjs) || !xobjs.is_dict()) return false;
        if (xobjs.dict_val.size() >= 2) return true;
        // Single XObject could still be a Form XObject containing multiple tiled images.
        for (const auto& [name, val] : xobjs.dict_val) {
            PdfValue obj;
            if (resolve(val, obj) && obj.is_stream()) {
                if (const PdfValue* sub = obj.dict_get("Subtype"); sub && sub->is_name() && sub->str_val == "Form") {
                    return true;
                }
            }
        }
        return false;
    }

    bool collect_page_contents(const PdfValue& page_node, std::vector<uint8_t>& out_bytes) {
        constexpr size_t MAX_CONTENT_BYTES = 8ULL * 1024 * 1024;
        out_bytes.clear();
        const PdfValue* contents_ref = page_node.dict_get("Contents");
        if (!contents_ref) return false;
        PdfValue contents;
        if (!resolve(*contents_ref, contents)) return false;

        auto append_stream = [&](const PdfValue& stm) -> bool {
            if (!stm.is_stream()) return true;
            std::vector<uint8_t> part;
            if (!decode_non_image_stream(stm, part)) return false;
            if (out_bytes.size() + part.size() + 1 > MAX_CONTENT_BYTES) return false;
            if (!out_bytes.empty()) out_bytes.push_back('\n');
            out_bytes.insert(out_bytes.end(), part.begin(), part.end());
            return true;
        };

        if (contents.is_stream()) {
            return append_stream(contents);
        }
        if (contents.is_array()) {
            for (const auto& elem : contents.array_val) {
                if (is_cancelled()) return false;
                PdfValue stm;
                if (resolve(elem, stm) && stm.is_stream()) {
                    if (!append_stream(stm)) return false;
                }
            }
            return !out_bytes.empty();
        }
        return false;
    }

    static bool is_pdf_ws(uint8_t c) {
        return c == 0 || c == '\t' || c == '\n' || c == '\f' || c == '\r' || c == ' ';
    }
    static bool is_pdf_delim(uint8_t c) {
        return c == '(' || c == ')' || c == '<' || c == '>' || c == '[' || c == ']' ||
               c == '{' || c == '}' || c == '/' || c == '%';
    }

    void parse_content_stream_placements(const uint8_t* data, size_t size,
                                         const PdfValue& resources, int page, int form_depth,
                                         PdfMat ctm,
                                         std::unordered_set<int>& visited_forms,
                                         std::unordered_set<int>& smask_objs,
                                         std::vector<PlacedImage>& placements) {
        if (!data || size == 0 || form_depth > MAX_FORM_DEPTH || is_cancelled()) return;

        // Pre-resolve /Resources /XObject once for this stream scope.
        PdfValue xobjs;
        bool has_xobjs = false;
        if (resources.is_dict()) {
            if (const PdfValue* xref = resources.dict_get("XObject")) {
                if (resolve(*xref, xobjs) && xobjs.is_dict()) {
                    has_xobjs = true;
                }
            }
        }

        std::vector<PdfMat> ctm_stack;
        ctm_stack.reserve(16);

        struct Operand {
            bool is_num = false;
            bool is_name = false;
            double num = 0.0;
            std::string name;
        };
        std::vector<Operand> ops;
        ops.reserve(16);

        size_t pos = 0;
        size_t op_count = 0;

        auto skip_ws_comments = [&]() {
            while (pos < size) {
                if (is_pdf_ws(data[pos])) {
                    ++pos;
                } else if (data[pos] == '%') {
                    while (pos < size && data[pos] != '\n' && data[pos] != '\r') ++pos;
                } else {
                    break;
                }
            }
        };

        auto skip_balanced = [&](uint8_t open_c, uint8_t close_c) {
            int depth = 1;
            ++pos;
            while (pos < size && depth > 0) {
                uint8_t c = data[pos++];
                if (open_c == '(' && c == '\\') {
                    if (pos < size) ++pos;
                } else if (c == open_c) {
                    ++depth;
                } else if (c == close_c) {
                    --depth;
                }
            }
        };

        while (pos < size) {
            if ((++op_count & 255) == 0 && is_cancelled()) return;
            skip_ws_comments();
            if (pos >= size) break;

            const uint8_t ch = data[pos];
            if (ch == '(') {
                skip_balanced('(', ')');
                ops.push_back({});
                continue;
            }
            if (ch == '<') {
                if (pos + 1 < size && data[pos + 1] == '<') {
                    pos += 2;
                    int d = 1;
                    while (pos + 1 < size && d > 0) {
                        if (data[pos] == '<' && data[pos + 1] == '<') { ++d; pos += 2; }
                        else if (data[pos] == '>' && data[pos + 1] == '>') { --d; pos += 2; }
                        else if (data[pos] == '(') { skip_balanced('(', ')'); }
                        else { ++pos; }
                    }
                    ops.push_back({});
                } else {
                    ++pos;
                    while (pos < size && data[pos] != '>') ++pos;
                    if (pos < size) ++pos;
                    ops.push_back({});
                }
                continue;
            }
            if (ch == '[') {
                skip_balanced('[', ']');
                ops.push_back({});
                continue;
            }
            if (ch == '/') {
                ++pos;
                std::string nm;
                while (pos < size && !is_pdf_ws(data[pos]) && !is_pdf_delim(data[pos])) {
                    if (data[pos] == '#' && pos + 2 < size) {
                        auto hexv = [](uint8_t x) -> int {
                            if (x >= '0' && x <= '9') return x - '0';
                            if (x >= 'a' && x <= 'f') return 10 + (x - 'a');
                            if (x >= 'A' && x <= 'F') return 10 + (x - 'A');
                            return -1;
                        };
                        int h1 = hexv(data[pos + 1]), h2 = hexv(data[pos + 2]);
                        if (h1 >= 0 && h2 >= 0) {
                            nm.push_back(static_cast<char>((h1 << 4) | h2));
                            pos += 3;
                            continue;
                        }
                    }
                    nm.push_back(static_cast<char>(data[pos++]));
                }
                Operand o;
                o.is_name = true;
                o.name = std::move(nm);
                if (ops.size() < 32) ops.push_back(std::move(o));
                continue;
            }
            if (is_pdf_delim(ch)) {
                ++pos;
                continue;
            }

            // Read regular token (number or operator).
            const size_t start = pos;
            while (pos < size && !is_pdf_ws(data[pos]) && !is_pdf_delim(data[pos])) ++pos;
            const size_t len = pos - start;
            if (len == 0) continue;

            // Fast numeric check.
            const uint8_t c0 = data[start];
            if ((c0 >= '0' && c0 <= '9') || c0 == '-' || c0 == '+' || c0 == '.') {
                char numbuf[64];
                if (len < sizeof(numbuf)) {
                    std::memcpy(numbuf, data + start, len);
                    numbuf[len] = '\0';
                    char* endp = nullptr;
                    double v = std::strtod(numbuf, &endp);
                    if (endp == numbuf + len) {
                        Operand o;
                        o.is_num = true;
                        o.num = v;
                        if (ops.size() < 32) ops.push_back(o);
                        continue;
                    }
                }
            }

            // Operator token
            std::string_view op(reinterpret_cast<const char*>(data + start), len);
            if (op == "q") {
                if (ctm_stack.size() < 64) ctm_stack.push_back(ctm);
            } else if (op == "Q") {
                if (!ctm_stack.empty()) {
                    ctm = ctm_stack.back();
                    ctm_stack.pop_back();
                }
            } else if (op == "cm") {
                if (ops.size() >= 6) {
                    const size_t base = ops.size() - 6;
                    if (ops[base].is_num && ops[base + 1].is_num && ops[base + 2].is_num &&
                        ops[base + 3].is_num && ops[base + 4].is_num && ops[base + 5].is_num) {
                        PdfMat m{ops[base].num, ops[base + 1].num, ops[base + 2].num,
                                 ops[base + 3].num, ops[base + 4].num, ops[base + 5].num};
                        ctm = PdfMat::mul(m, ctm);
                    }
                }
            } else if (op == "Do" && has_xobjs && !ops.empty() && ops.back().is_name) {
                const std::string& xname = ops.back().name;
                if (const PdfValue* val = xobjs.dict_get(xname)) {
                    const int obj_num = val->is_ref() ? val->ref_obj : 0;
                    PdfValue obj;
                    if (resolve(*val, obj) && obj.is_stream()) {
                        const PdfValue* sub = obj.dict_get("Subtype");
                        if (sub && sub->is_name()) {
                            if (sub->str_val == "Form") {
                                if (obj_num <= 0 || visited_forms.insert(obj_num).second) {
                                    PdfMat form_ctm = ctm;
                                    if (const PdfValue* mat_v = obj.dict_get("Matrix")) {
                                        PdfValue mat;
                                        if (resolve(*mat_v, mat) && mat.is_array() && mat.array_val.size() == 6) {
                                            PdfMat fm{mat.array_val[0].as_double(1.0), mat.array_val[1].as_double(0.0),
                                                      mat.array_val[2].as_double(0.0), mat.array_val[3].as_double(1.0),
                                                      mat.array_val[4].as_double(0.0), mat.array_val[5].as_double(0.0)};
                                            form_ctm = PdfMat::mul(fm, ctm);
                                        }
                                    }
                                    PdfValue form_res = resources;
                                    if (const PdfValue* fr_ref = obj.dict_get("Resources")) {
                                        PdfValue fr;
                                        if (resolve(*fr_ref, fr) && fr.is_dict()) form_res = std::move(fr);
                                    }
                                    std::vector<uint8_t> form_bytes;
                                    if (decode_non_image_stream(obj, form_bytes) && !form_bytes.empty()) {
                                        parse_content_stream_placements(
                                            form_bytes.data(), form_bytes.size(), form_res, page,
                                            form_depth + 1, form_ctm, visited_forms, smask_objs, placements);
                                    }
                                    if (obj_num > 0) visited_forms.erase(obj_num);
                                }
                            } else if (sub->str_val == "Image") {
                                if (const PdfValue* sm = obj.dict_get("SMask"); sm && sm->is_ref()) {
                                    smask_objs.insert(sm->ref_obj);
                                }
                                PdfImageDescriptor desc;
                                if (obj_num > 0 && fill_image_descriptor(obj, obj_num, page, desc)) {
                                    PlacedImage pl;
                                    pl.obj_num = obj_num;
                                    pl.desc = std::move(desc);
                                    const double aa = std::abs(ctm.a);
                                    const double dd = std::abs(ctm.d);
                                    pl.axis_aligned = (aa > 1e-3 && dd > 1e-3 &&
                                                       std::abs(ctm.b) <= 1e-3 * aa &&
                                                       std::abs(ctm.c) <= 1e-3 * dd);
                                    pl.x0 = std::min(ctm.e, ctm.e + ctm.a);
                                    pl.x1 = std::max(ctm.e, ctm.e + ctm.a);
                                    pl.y0 = std::min(ctm.f, ctm.f + ctm.d);
                                    pl.y1 = std::max(ctm.f, ctm.f + ctm.d);
                                    pl.flip_x = (ctm.a < 0.0);
                                    pl.flip_y = (ctm.d < 0.0);
                                    if (pl.axis_aligned) {
                                        pl.dpi_x = pl.desc.width * 72.0 / aa;
                                        pl.dpi_y = pl.desc.height * 72.0 / dd;
                                    }
                                    placements.push_back(std::move(pl));
                                }
                            }
                        }
                    }
                }
            } else if (op == "BI") {
                // Skip inline image payload safely until whitespace + "EI" + whitespace/EOF.
                while (pos + 2 < size) {
                    if (is_pdf_ws(data[pos]) && data[pos + 1] == 'I' && data[pos + 2] == 'D' &&
                        (pos + 3 >= size || is_pdf_ws(data[pos + 3]))) {
                        pos += 4;
                        break;
                    }
                    ++pos;
                }
                while (pos + 2 < size) {
                    if (is_pdf_ws(data[pos]) && data[pos + 1] == 'E' && data[pos + 2] == 'I' &&
                        (pos + 3 >= size || is_pdf_ws(data[pos + 3]))) {
                        pos += 3;
                        break;
                    }
                    ++pos;
                }
            }
            ops.clear();
        }
    }

    // Analyze one page for strip/tile mosaics. Caches discovered mosaic plans in index_->mosaics.
    // Returns false if the page had no multi-image placements (caller should fall back to walk_xobject_dict).
    bool analyze_page_mosaics(const PdfValue& page_node, const PdfValue& resources, int page,
                              std::vector<PdfMosaicPlan>& out_mosaics,
                              std::unordered_set<int>& absorbed_objs,
                              std::unordered_set<int>& smask_objs) {
        out_mosaics.clear();
        absorbed_objs.clear();
        if (!page_may_have_mosaic(resources)) return false;

        std::vector<uint8_t> content_bytes;
        if (!collect_page_contents(page_node, content_bytes) || content_bytes.empty()) return false;

        std::vector<PlacedImage> placements;
        std::unordered_set<int> visited_forms;
        parse_content_stream_placements(content_bytes.data(), content_bytes.size(),
                                        resources, page, 0, PdfMat{},
                                        visited_forms, smask_objs, placements);
        if (is_cancelled() || placements.size() < 2) return false;

        // Collect valid axis-aligned tile candidates (excluding SMasks).
        std::vector<size_t> cands;
        cands.reserve(placements.size());
        for (size_t i = 0; i < placements.size(); ++i) {
            const auto& pl = placements[i];
            if (!pl.axis_aligned) continue;
            if (smask_objs.count(pl.obj_num)) continue;
            if (pl.dpi_x < 10.0 || pl.dpi_x > 2400.0 || pl.dpi_y < 10.0 || pl.dpi_y > 2400.0) continue;
            cands.push_back(i);
        }
        if (cands.size() < 2) return false;

        // Sort candidates by y0 ascending for O(M log M) sweep-line adjacency.
        std::sort(cands.begin(), cands.end(), [&](size_t a, size_t b) {
            if (placements[a].y0 != placements[b].y0) return placements[a].y0 < placements[b].y0;
            return placements[a].x0 < placements[b].x0;
        });

        const size_t m = cands.size();
        std::vector<size_t> parent(m);
        for (size_t i = 0; i < m; ++i) parent[i] = i;
        auto uf_find = [&](size_t x) {
            while (parent[x] != x) {
                parent[x] = parent[parent[x]];
                x = parent[x];
            }
            return x;
        };
        auto uf_unite = [&](size_t a, size_t b) {
            a = uf_find(a);
            b = uf_find(b);
            if (a != b) parent[b] = a;
        };

        auto rel_close = [](double a, double b, double tol) {
            const double mx = std::max(a, b);
            return mx > 0.0 && (std::abs(a - b) / mx) <= tol;
        };

        constexpr double TOUCH_TOL_PT = 2.5;
        constexpr double MIN_OVERLAP_PT = 0.5;
        for (size_t i = 0; i < m; ++i) {
            const auto& A = placements[cands[i]];
            for (size_t j = i + 1; j < m; ++j) {
                const auto& B = placements[cands[j]];
                if (B.y0 > A.y1 + TOUCH_TOL_PT) break; // sorted by y0!
                if (!rel_close(A.dpi_x, B.dpi_x, 0.06) || !rel_close(A.dpi_y, B.dpi_y, 0.06)) continue;

                const double x_ov = std::min(A.x1, B.x1) - std::max(A.x0, B.x0);
                const double y_ov = std::min(A.y1, B.y1) - std::max(A.y0, B.y0);
                const double x_gap = std::max(A.x0, B.x0) - std::min(A.x1, B.x1);
                const double y_gap = std::max(A.y0, B.y0) - std::min(A.y1, B.y1);
                const bool touching =
                    (x_ov >= MIN_OVERLAP_PT && y_gap <= TOUCH_TOL_PT) ||
                    (y_ov >= MIN_OVERLAP_PT && x_gap <= TOUCH_TOL_PT);
                if (touching) {
                    uf_unite(i, j);
                }
            }
        }

        // Second pass for whitespace-cropped 1-bit monochrome scanned pages (CCITT/JBIG2/1-bit
        // Flate strips separated by blank paper margins): unite 1-bit tiles on the same page
        // that share identical DPI (within 2%). Never merges spaced 8-bit color/gray photos.
        for (size_t i = 0; i < m; ++i) {
            const auto& A = placements[cands[i]];
            if (A.desc.bits_per_component != 1) continue;
            for (size_t j = i + 1; j < m; ++j) {
                const auto& B = placements[cands[j]];
                if (B.desc.bits_per_component != 1 || uf_find(i) == uf_find(j)) continue;
                if (rel_close(A.dpi_x, B.dpi_x, 0.02) && rel_close(A.dpi_y, B.dpi_y, 0.02)) {
                    uf_unite(i, j);
                }
            }
        }

        // Gather connected components.
        std::unordered_map<size_t, std::vector<size_t>> comps;
        for (size_t i = 0; i < m; ++i) {
            comps[uf_find(i)].push_back(cands[i]);
        }

        // Absorb any stray same-DPI single tile whose bounding box sits inside an existing
        // multi-tile mosaic component's bounding box (e.g. an isolated tile in a white cutout).
        for (size_t i = 0; i < m; ++i) {
            const size_t ri = uf_find(i);
            if (comps[ri].size() != 1) continue;
            const auto& T = placements[cands[i]];
            for (auto& [root, idxs] : comps) {
                if (root == ri || idxs.size() < 2) continue;
                double min_x = 1e30, min_y = 1e30, max_x = -1e30, max_y = -1e30;
                double ref_dx = placements[idxs[0]].dpi_x, ref_dy = placements[idxs[0]].dpi_y;
                if (!rel_close(T.dpi_x, ref_dx, 0.06) || !rel_close(T.dpi_y, ref_dy, 0.06)) continue;
                for (size_t idx : idxs) {
                    min_x = std::min(min_x, placements[idx].x0);
                    min_y = std::min(min_y, placements[idx].y0);
                    max_x = std::max(max_x, placements[idx].x1);
                    max_y = std::max(max_y, placements[idx].y1);
                }
                if (T.x0 >= min_x - TOUCH_TOL_PT && T.x1 <= max_x + TOUCH_TOL_PT &&
                    T.y0 >= min_y - TOUCH_TOL_PT && T.y1 <= max_y + TOUCH_TOL_PT) {
                    idxs.push_back(cands[i]);
                    comps[ri].clear();
                    break;
                }
            }
        }

        struct RawGroup {
            std::vector<size_t> indices;
            double min_x = 0, min_y = 0, max_x = 0, max_y = 0;
            double dpi_x = 0, dpi_y = 0;
        };
        std::vector<RawGroup> groups;
        for (auto& [root, idxs] : comps) {
            if (idxs.size() < 2) continue;
            double min_x = 1e30, min_y = 1e30, max_x = -1e30, max_y = -1e30;
            double max_tile_area = 0.0;
            double weight_sum = 0.0, dpi_x_sum = 0.0, dpi_y_sum = 0.0;
            for (size_t idx : idxs) {
                const auto& pl = placements[idx];
                min_x = std::min(min_x, pl.x0);
                min_y = std::min(min_y, pl.y0);
                max_x = std::max(max_x, pl.x1);
                max_y = std::max(max_y, pl.y1);
                const double area = (pl.x1 - pl.x0) * (pl.y1 - pl.y0);
                max_tile_area = std::max(max_tile_area, area);
                weight_sum += area;
                dpi_x_sum += pl.dpi_x * area;
                dpi_y_sum += pl.dpi_y * area;
            }
            const double union_area = (max_x - min_x) * (max_y - min_y);
            if (weight_sum <= 0.0 || union_area <= 1.05 * max_tile_area) continue;
            RawGroup g;
            g.indices = std::move(idxs);
            g.min_x = min_x; g.min_y = min_y; g.max_x = max_x; g.max_y = max_y;
            g.dpi_x = dpi_x_sum / weight_sum;
            g.dpi_y = dpi_y_sum / weight_sum;
            groups.push_back(std::move(g));
        }
        if (groups.empty()) return false;

        // Deterministic top-to-bottom, left-to-right ordering of mosaic groups on the page.
        std::sort(groups.begin(), groups.end(), [](const RawGroup& a, const RawGroup& b) {
            if (std::abs(a.max_y - b.max_y) > 2.0) return a.max_y > b.max_y;
            return a.min_x < b.min_x;
        });

        const size_t max_groups = std::min<size_t>(groups.size(), 64);
        for (size_t gi = 0; gi < max_groups; ++gi) {
            const auto& g = groups[gi];
            const int canvas_w = static_cast<int>(std::llround((g.max_x - g.min_x) * g.dpi_x / 72.0));
            const int canvas_h = static_cast<int>(std::llround((g.max_y - g.min_y) * g.dpi_y / 72.0));
            if (canvas_w < 1 || canvas_h < 1 || canvas_w > 65536 || canvas_h > 65536) continue;

            PdfMosaicPlan plan;
            plan.desc.page = page;
            plan.desc.obj_num = make_pdf_mosaic_id(page, static_cast<int>(gi));
            plan.desc.width = canvas_w;
            plan.desc.height = canvas_h;
            plan.desc.bits_per_component = 8;
            plan.desc.filter = "Mosaic";
            plan.desc.ext = "png";
            plan.desc.has_smask = false;

            bool all_gray = true;
            std::unordered_set<int> counted_objs;
            // Preserve original content stream draw order for proper layering!
            std::vector<size_t> ordered = g.indices;
            std::sort(ordered.begin(), ordered.end());
            plan.tiles.reserve(ordered.size());

            for (size_t idx : ordered) {
                const auto& pl = placements[idx];
                if (pl.desc.colorspace != "DeviceGray") all_gray = false;
                if (counted_objs.insert(pl.obj_num).second) {
                    plan.desc.encoded_size += pl.desc.encoded_size;
                }
                absorbed_objs.insert(pl.obj_num);

                PdfMosaicTile t;
                t.obj_num = pl.obj_num;
                const int px0 = std::clamp(static_cast<int>(std::llround((pl.x0 - g.min_x) * g.dpi_x / 72.0)), 0, canvas_w - 1);
                const int py0 = std::clamp(static_cast<int>(std::llround((g.max_y - pl.y1) * g.dpi_y / 72.0)), 0, canvas_h - 1);
                const int px1 = std::clamp(static_cast<int>(std::llround((pl.x1 - g.min_x) * g.dpi_x / 72.0)), px0 + 1, canvas_w);
                const int py1 = std::clamp(static_cast<int>(std::llround((g.max_y - pl.y0) * g.dpi_y / 72.0)), py0 + 1, canvas_h);
                t.dst_x = px0;
                t.dst_y = py0;
                t.dst_w = px1 - px0;
                t.dst_h = py1 - py0;
                t.flip_x = pl.flip_x;
                t.flip_y = pl.flip_y;
                plan.tiles.push_back(t);
            }
            plan.desc.colorspace = all_gray ? "DeviceGray" : "DeviceRGB";
            out_mosaics.push_back(std::move(plan));
        }

        if (index_) {
            std::lock_guard<std::mutex> lock(index_->mosaic_mutex);
            for (const auto& plan : out_mosaics) {
                index_->mosaics[plan.desc.obj_num] = plan;
            }
            index_->analyzed_mosaic_pages.insert(page);
        }
        return !out_mosaics.empty();
    }

    bool process_page_with_mosaics(const PdfValue& page_node, const PdfValue& resources, int page,
                                   std::unordered_set<int>& seen_images,
                                   std::unordered_set<int>& smask_objs,
                                   int min_dim,
                                   std::vector<PdfImageDescriptor>& out) {
        std::vector<PdfMosaicPlan> mosaics;
        std::unordered_set<int> absorbed_objs;
        if (!analyze_page_mosaics(page_node, resources, page, mosaics, absorbed_objs, smask_objs)) {
            return false;
        }
        for (const auto& plan : mosaics) {
            if (plan.desc.width >= min_dim && plan.desc.height >= min_dim) {
                out.push_back(plan.desc);
            }
        }
        // Mark absorbed tiles as seen so they aren't also emitted as loose fragments,
        // then still walk the page's XObjects for any un-grouped standalone photos!
        for (int obj_num : absorbed_objs) {
            seen_images.insert(obj_num);
        }
        std::unordered_set<int> visited_forms;
        walk_xobject_dict(resources, page, 0, visited_forms, seen_images, smask_objs, min_dim, out);
        return true;
    }

    bool find_page_by_number(const PdfValue& node_ref, const PdfValue& inherited_res,
                             int target_page, int& cur_page, int depth,
                             std::unordered_set<int>& visited_nodes,
                             PdfValue& out_page_node, PdfValue& out_page_res) {
        if (is_cancelled() || depth > MAX_PAGE_TREE_DEPTH) return false;
        if (node_ref.is_ref() && !visited_nodes.insert(node_ref.ref_obj).second) return false;

        PdfValue node;
        if (!resolve(node_ref, node) || !node.is_dict()) return false;

        PdfValue cur_res = inherited_res;
        if (const PdfValue* r = node.dict_get("Resources")) {
            PdfValue resolved_r;
            if (resolve(*r, resolved_r) && resolved_r.is_dict()) cur_res = std::move(resolved_r);
        }

        const PdfValue* type_v = node.dict_get("Type");
        const std::string tname = (type_v && type_v->is_name()) ? type_v->str_val : "";
        if (tname == "Pages" || node.dict_get("Kids") != nullptr) {
            // O(log N) subtree skip using /Count when reliable.
            if (const PdfValue* cnt_v = node.dict_get("Count"); cnt_v && cnt_v->is_int() && cnt_v->int_val > 0) {
                if (cur_page + static_cast<int>(cnt_v->int_val) < target_page) {
                    cur_page += static_cast<int>(cnt_v->int_val);
                    return false;
                }
            }
            const PdfValue* kids_ref = node.dict_get("Kids");
            if (!kids_ref) return false;
            PdfValue kids;
            if (!resolve(*kids_ref, kids) || !kids.is_array()) return false;
            for (const auto& kid : kids.array_val) {
                if (find_page_by_number(kid, cur_res, target_page, cur_page, depth + 1,
                                        visited_nodes, out_page_node, out_page_res)) {
                    return true;
                }
                if (cur_page >= target_page || is_cancelled()) return false;
            }
            return false;
        }
        if (tname == "Page") {
            ++cur_page;
            if (cur_page == target_page) {
                out_page_node = std::move(node);
                out_page_res = std::move(cur_res);
                return true;
            }
        }
        return false;
    }

    bool ensure_mosaic_plan(int mosaic_id, PdfMosaicPlan& out_plan) {
        if (!is_pdf_mosaic_id(mosaic_id) || !index_) return false;
        const int target_page = pdf_mosaic_page(mosaic_id);
        {
            std::lock_guard<std::mutex> lock(index_->mosaic_mutex);
            auto it = index_->mosaics.find(mosaic_id);
            if (it != index_->mosaics.end()) {
                out_plan = it->second;
                return true;
            }
            if (index_->analyzed_mosaic_pages.count(target_page)) return false;
        }

        PdfValue catalog;
        if (!resolve(root_ref_, catalog) || !catalog.is_dict()) return false;
        const PdfValue* pages_ref = catalog.dict_get("Pages");
        if (!pages_ref) return false;

        PdfValue empty_res;
        empty_res.type = PdfValue::Type::Dict;
        PdfValue page_node, page_res;
        std::unordered_set<int> visited_nodes;
        int cur_page = 0;
        if (!find_page_by_number(*pages_ref, empty_res, target_page, cur_page, 0,
                                 visited_nodes, page_node, page_res)) {
            return false;
        }

        std::vector<PdfMosaicPlan> mosaics;
        std::unordered_set<int> absorbed, smasks;
        analyze_page_mosaics(page_node, page_res, target_page, mosaics, absorbed, smasks);

        std::lock_guard<std::mutex> lock(index_->mosaic_mutex);
        auto it = index_->mosaics.find(mosaic_id);
        if (it == index_->mosaics.end()) return false;
        out_plan = it->second;
        return true;
    }

    static void blit_tile_rgb(const uint8_t* src, int sw, int sh,
                              uint8_t* dst, int dst_stride_w, int dst_x, int dst_y,
                              int dst_w, int dst_h, bool flip_x, bool flip_y,
                              int clip_y0 = 0, int clip_y1 = -1) {
        if (!src || !dst || sw <= 0 || sh <= 0 || dst_w <= 0 || dst_h <= 0) return;
        std::vector<uint8_t> resized;
        const uint8_t* use_src = src;
        if (sw != dst_w || sh != dst_h) {
            resized.resize(static_cast<size_t>(dst_w) * dst_h * 3);
            if (!stbir_resize_uint8_linear(src, sw, sh, 0, resized.data(), dst_w, dst_h, 0, STBIR_RGB)) {
                return;
            }
            use_src = resized.data();
        }
        if (clip_y1 < 0) clip_y1 = dst_y + dst_h;
        const int y_start = std::max(dst_y, clip_y0);
        const int y_end = std::min(dst_y + dst_h, clip_y1);
        for (int y = y_start; y < y_end; ++y) {
            const int ly = y - dst_y;
            const int sy = flip_y ? (dst_h - 1 - ly) : ly;
            const uint8_t* srow = use_src + static_cast<size_t>(sy) * dst_w * 3;
            uint8_t* drow = dst + (static_cast<size_t>(y - clip_y0) * dst_stride_w + dst_x) * 3;
            if (!flip_x) {
                std::memcpy(drow, srow, static_cast<size_t>(dst_w) * 3);
            } else {
                for (int x = 0; x < dst_w; ++x) {
                    const int sx = dst_w - 1 - x;
                    drow[x * 3 + 0] = srow[sx * 3 + 0];
                    drow[x * 3 + 1] = srow[sx * 3 + 1];
                    drow[x * 3 + 2] = srow[sx * 3 + 2];
                }
            }
        }
    }

    PdfDecodedImage decode_mosaic_obj(int mosaic_id, int target_w, int target_h,
                                      const std::atomic<bool>* cancelled) {
        PdfDecodedImage res;
        cancelled_ = cancelled;
        PdfMosaicPlan plan;
        if (!ensure_mosaic_plan(mosaic_id, plan)) {
            res.error = "PDF mosaic group not found";
            return res;
        }
        const int src_w = plan.desc.width;
        const int src_h = plan.desc.height;
        res.orig_width = src_w;
        res.orig_height = src_h;

        int out_w = src_w;
        int out_h = src_h;
        if (target_w > 0 && target_h > 0 && (src_w > target_w || src_h > target_h)) {
            const double scale = std::min(static_cast<double>(target_w) / src_w,
                                          static_cast<double>(target_h) / src_h);
            out_w = std::max(1, static_cast<int>(std::llround(src_w * scale)));
            out_h = std::max(1, static_cast<int>(std::llround(src_h * scale)));
        }
        if (static_cast<uint64_t>(out_w) * out_h > MAX_DECODE_PIXELS) {
            res.error = "PDF image exceeds 64 MP limit";
            return res;
        }

        const double sx = static_cast<double>(out_w) / src_w;
        const double sy = static_cast<double>(out_h) / src_h;
        std::vector<uint8_t> canvas(static_cast<size_t>(out_w) * out_h * 3, 255);

        for (const auto& t : plan.tiles) {
            if (cancelled && cancelled->load(std::memory_order_relaxed)) {
                res.error = "Cancelled";
                return res;
            }
            const int cx0 = std::clamp(static_cast<int>(std::floor(t.dst_x * sx)), 0, out_w - 1);
            const int cy0 = std::clamp(static_cast<int>(std::floor(t.dst_y * sy)), 0, out_h - 1);
            const int cx1 = std::clamp(static_cast<int>(std::ceil((t.dst_x + t.dst_w) * sx)), cx0 + 1, out_w);
            const int cy1 = std::clamp(static_cast<int>(std::ceil((t.dst_y + t.dst_h) * sy)), cy0 + 1, out_h);
            const int tw = cx1 - cx0;
            const int th = cy1 - cy0;

            PdfDecodedImage tile_dec = decode_image_obj(t.obj_num, tw, th, cancelled);
            if (!tile_dec) {
                if (cancelled && cancelled->load(std::memory_order_relaxed)) {
                    res.error = "Cancelled";
                    return res;
                }
                continue;
            }
            blit_tile_rgb(tile_dec.rgb.data(), tile_dec.width, tile_dec.height,
                          canvas.data(), out_w, cx0, cy0, tw, th, t.flip_x, t.flip_y);
        }

        res.rgb = std::move(canvas);
        res.width = out_w;
        res.height = out_h;
        return res;
    }

    bool compute_mosaic_hash(int mosaic_id, std::string& hash_out, const std::atomic<bool>* cancelled) {
        cancelled_ = cancelled;
        PdfMosaicPlan plan;
        if (!ensure_mosaic_plan(mosaic_id, plan)) return false;

        XXH3_state_t* state = XXH3_createState();
        if (!state) return false;
        XXH3_128bits_reset(state);
        const char tag[8] = {'P','D','F','M','O','S','1','\0'};
        XXH3_128bits_update(state, tag, 8);
        const uint32_t dims[2] = {
            static_cast<uint32_t>(plan.desc.width),
            static_cast<uint32_t>(plan.desc.height)
        };
        XXH3_128bits_update(state, dims, sizeof(dims));

        for (const auto& t : plan.tiles) {
            if (cancelled && cancelled->load(std::memory_order_relaxed)) {
                XXH3_freeState(state);
                return false;
            }
            const int32_t geom[6] = {t.dst_x, t.dst_y, t.dst_w, t.dst_h, t.flip_x ? 1 : 0, t.flip_y ? 1 : 0};
            XXH3_128bits_update(state, geom, sizeof(geom));
            std::string thash;
            if (compute_fast_image_hash(t.obj_num, thash, cancelled)) {
                XXH3_128bits_update(state, thash.data(), thash.size());
            }
        }
        XXH128_hash_t digest = XXH3_128bits_digest(state);
        XXH3_freeState(state);
        hash_out = format_xxh128_hex(digest);
        return true;
    }

    bool stream_mosaic_rows_obj(int mosaic_id, int& out_w, int& out_h,
                                const std::function<bool(int y, const uint8_t* rgb_row)>& row_cb,
                                const std::atomic<bool>* cancelled) {
        cancelled_ = cancelled;
        PdfMosaicPlan plan;
        if (!ensure_mosaic_plan(mosaic_id, plan)) return false;
        out_w = plan.desc.width;
        out_h = plan.desc.height;
        if (out_w <= 0 || out_h <= 0) return false;

        constexpr int BAND_H = 256;
        std::vector<uint8_t> band;
        std::unordered_map<size_t, PdfDecodedImage> active_tiles;

        for (int y0 = 0; y0 < out_h; y0 += BAND_H) {
            if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;
            const int y1 = std::min(out_h, y0 + BAND_H);
            const int bh = y1 - y0;
            band.assign(static_cast<size_t>(out_w) * bh * 3, 255);

            for (size_t ti = 0; ti < plan.tiles.size(); ++ti) {
                const auto& t = plan.tiles[ti];
                if (t.dst_y >= y1 || (t.dst_y + t.dst_h) <= y0) continue;
                if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;

                auto it = active_tiles.find(ti);
                if (it == active_tiles.end()) {
                    PdfDecodedImage dec = decode_image_obj(t.obj_num, t.dst_w, t.dst_h, cancelled);
                    if (!dec) {
                        if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;
                        continue;
                    }
                    it = active_tiles.emplace(ti, std::move(dec)).first;
                }
                blit_tile_rgb(it->second.rgb.data(), it->second.width, it->second.height,
                              band.data(), out_w, t.dst_x, t.dst_y, t.dst_w, t.dst_h,
                              t.flip_x, t.flip_y, y0, y1);
                // Evict tile immediately once we have passed its bottom edge.
                if (t.dst_y + t.dst_h <= y1) {
                    active_tiles.erase(it);
                }
            }

            for (int y = y0; y < y1; ++y) {
                if (!row_cb(y, band.data() + static_cast<size_t>(y - y0) * out_w * 3)) {
                    return false;
                }
            }
        }
        return true;
    }

    struct ColorSpaceInfo {
        enum class Kind { Gray, RGB, CMYK, Indexed, Lab } kind = Kind::RGB;
        int num_components = 3;
        // For Indexed:
        Kind base_kind = Kind::RGB;
        int base_components = 3;
        int hival = 255;
        std::vector<uint8_t> palette;
    };

    ColorSpaceInfo parse_colorspace(const PdfValue* cs_raw) {
        ColorSpaceInfo info;
        if (!cs_raw) return info;
        PdfValue cs;
        if (!resolve(*cs_raw, cs)) return info;

        auto parse_simple = [&](const PdfValue& v, ColorSpaceInfo::Kind& k, int& nc) {
            if (v.is_name()) {
                if (v.str_val == "DeviceGray" || v.str_val == "G") { k = ColorSpaceInfo::Kind::Gray; nc = 1; }
                else if (v.str_val == "DeviceCMYK" || v.str_val == "CMYK") { k = ColorSpaceInfo::Kind::CMYK; nc = 4; }
                else { k = ColorSpaceInfo::Kind::RGB; nc = 3; }
                return;
            }
            if (v.is_array() && !v.array_val.empty()) {
                PdfValue nm;
                if (!resolve(v.array_val[0], nm) || !nm.is_name()) return;
                if (nm.str_val == "CalGray" || nm.str_val == "Separation") {
                    k = ColorSpaceInfo::Kind::Gray; nc = 1;
                } else if (nm.str_val == "CalRGB") {
                    k = ColorSpaceInfo::Kind::RGB; nc = 3;
                } else if (nm.str_val == "Lab") {
                    k = ColorSpaceInfo::Kind::Lab; nc = 3;
                } else if (nm.str_val == "ICCBased" && v.array_val.size() >= 2) {
                    PdfValue prof;
                    if (resolve(v.array_val[1], prof) && prof.is_dict()) {
                        int n = prof.dict_get("N") ? static_cast<int>(prof.dict_get("N")->as_int(3)) : 3;
                        if (n == 1) { k = ColorSpaceInfo::Kind::Gray; nc = 1; }
                        else if (n == 4) { k = ColorSpaceInfo::Kind::CMYK; nc = 4; }
                        else { k = ColorSpaceInfo::Kind::RGB; nc = 3; }
                    }
                } else if (nm.str_val == "DeviceN" && v.array_val.size() >= 2) {
                    PdfValue names;
                    if (resolve(v.array_val[1], names) && names.is_array()) {
                        nc = std::max(1, static_cast<int>(names.array_val.size()));
                        k = (nc == 1) ? ColorSpaceInfo::Kind::Gray
                            : (nc == 4 ? ColorSpaceInfo::Kind::CMYK : ColorSpaceInfo::Kind::RGB);
                    }
                }
            }
        };

        if (cs.is_array() && cs.array_val.size() >= 4) {
            PdfValue nm;
            if (resolve(cs.array_val[0], nm) && nm.is_name() &&
                (nm.str_val == "Indexed" || nm.str_val == "I")) {
                info.kind = ColorSpaceInfo::Kind::Indexed;
                info.num_components = 1;
                PdfValue base_v;
                if (resolve(cs.array_val[1], base_v)) {
                    parse_simple(base_v, info.base_kind, info.base_components);
                }
                PdfValue hv;
                if (resolve(cs.array_val[2], hv)) {
                    info.hival = std::clamp(static_cast<int>(hv.as_int(255)), 0, 255);
                }
                PdfValue lut;
                if (resolve(cs.array_val[3], lut)) {
                    if (lut.is_string()) {
                        info.palette.assign(lut.str_val.begin(), lut.str_val.end());
                    } else if (lut.is_stream()) {
                        decode_non_image_stream(lut, info.palette);
                    }
                }
                return info;
            }
        }

        parse_simple(cs, info.kind, info.num_components);
        return info;
    }

    std::vector<double> parse_decode_array(const PdfValue& obj) {
        std::vector<double> out;
        if (const PdfValue* d = obj.dict_get("Decode")) {
            PdfValue rd;
            if (resolve(*d, rd) && rd.is_array()) {
                for (const auto& elem : rd.array_val) {
                    if (elem.is_num()) out.push_back(elem.as_double());
                }
            }
        }
        return out;
    }

    static void convert_sample_row_to_rgb(const uint8_t* row, int w, int bpc,
                                          const ColorSpaceInfo& cs,
                                          const std::vector<double>& decode_arr,
                                          uint8_t* dst) {
        const int max_sample = (1 << std::min(bpc, 16)) - 1;
        auto sample_to_u8 = [&](int raw_val, int comp_idx) -> uint8_t {
            double norm = static_cast<double>(raw_val) / max_sample;
            if (decode_arr.size() >= static_cast<size_t>(comp_idx * 2 + 2)) {
                double dmin = decode_arr[static_cast<size_t>(comp_idx * 2)];
                double dmax = decode_arr[static_cast<size_t>(comp_idx * 2 + 1)];
                norm = dmin + norm * (dmax - dmin);
            }
            return static_cast<uint8_t>(std::clamp(std::round(norm * 255.0), 0.0, 255.0));
        };
        auto read_row_sample = [&](int sample_idx) -> int {
            if (bpc == 8) return row[sample_idx];
            if (bpc == 16) return (static_cast<int>(row[sample_idx * 2]) << 8) | row[sample_idx * 2 + 1];
            const int bit_off = sample_idx * bpc;
            const int byte_idx = bit_off >> 3;
            const int shift = 8 - bpc - (bit_off & 7);
            return (row[byte_idx] >> shift) & ((1 << bpc) - 1);
        };

        for (int x = 0; x < w; ++x) {
            if (cs.kind == ColorSpaceInfo::Kind::Gray) {
                uint8_t g = sample_to_u8(read_row_sample(x), 0);
                dst[x * 3 + 0] = g; dst[x * 3 + 1] = g; dst[x * 3 + 2] = g;
            } else if (cs.kind == ColorSpaceInfo::Kind::RGB) {
                dst[x * 3 + 0] = sample_to_u8(read_row_sample(x * 3 + 0), 0);
                dst[x * 3 + 1] = sample_to_u8(read_row_sample(x * 3 + 1), 1);
                dst[x * 3 + 2] = sample_to_u8(read_row_sample(x * 3 + 2), 2);
            } else if (cs.kind == ColorSpaceInfo::Kind::CMYK) {
                int c = sample_to_u8(read_row_sample(x * 4 + 0), 0);
                int m = sample_to_u8(read_row_sample(x * 4 + 1), 1);
                int yv = sample_to_u8(read_row_sample(x * 4 + 2), 2);
                int k = sample_to_u8(read_row_sample(x * 4 + 3), 3);
                dst[x * 3 + 0] = static_cast<uint8_t>(((255 - c) * (255 - k)) / 255);
                dst[x * 3 + 1] = static_cast<uint8_t>(((255 - m) * (255 - k)) / 255);
                dst[x * 3 + 2] = static_cast<uint8_t>(((255 - yv) * (255 - k)) / 255);
            } else if (cs.kind == ColorSpaceInfo::Kind::Indexed) {
                int idx = std::clamp(read_row_sample(x), 0, cs.hival);
                size_t poff = static_cast<size_t>(idx) * cs.base_components;
                if (poff + static_cast<size_t>(cs.base_components) <= cs.palette.size()) {
                    if (cs.base_kind == ColorSpaceInfo::Kind::Gray) {
                        uint8_t g = cs.palette[poff];
                        dst[x * 3 + 0] = g; dst[x * 3 + 1] = g; dst[x * 3 + 2] = g;
                    } else if (cs.base_kind == ColorSpaceInfo::Kind::CMYK) {
                        int c = cs.palette[poff + 0], m = cs.palette[poff + 1], yv = cs.palette[poff + 2], k = cs.palette[poff + 3];
                        dst[x * 3 + 0] = static_cast<uint8_t>(((255 - c) * (255 - k)) / 255);
                        dst[x * 3 + 1] = static_cast<uint8_t>(((255 - m) * (255 - k)) / 255);
                        dst[x * 3 + 2] = static_cast<uint8_t>(((255 - yv) * (255 - k)) / 255);
                    } else {
                        dst[x * 3 + 0] = cs.palette[poff + 0];
                        dst[x * 3 + 1] = cs.palette[poff + 1];
                        dst[x * 3 + 2] = cs.palette[poff + 2];
                    }
                }
            } else if (cs.kind == ColorSpaceInfo::Kind::Lab) {
                double L = (read_row_sample(x * 3 + 0) / static_cast<double>(max_sample)) * 100.0;
                double a = (read_row_sample(x * 3 + 1) / static_cast<double>(max_sample)) * 255.0 - 128.0;
                double b = (read_row_sample(x * 3 + 2) / static_cast<double>(max_sample)) * 255.0 - 128.0;
                double fy = (L + 16.0) / 116.0;
                double fx = a / 500.0 + fy;
                double fz = fy - b / 200.0;
                auto finv = [](double t) { return (t > 6.0 / 29.0) ? (t * t * t) : (3.0 * (6.0 / 29.0) * (6.0 / 29.0) * (t - 4.0 / 29.0)); };
                double X = 0.95047 * finv(fx), Y = 1.00000 * finv(fy), Z = 1.08883 * finv(fz);
                auto lin_to_srgb = [](double c) -> uint8_t {
                    c = std::clamp(c, 0.0, 1.0);
                    double s = (c <= 0.0031308) ? (12.92 * c) : (1.055 * std::pow(c, 1.0 / 2.4) - 0.055);
                    return static_cast<uint8_t>(std::clamp(std::round(s * 255.0), 0.0, 255.0));
                };
                dst[x * 3 + 0] = lin_to_srgb( 3.2406 * X - 1.5372 * Y - 0.4986 * Z);
                dst[x * 3 + 1] = lin_to_srgb(-0.9689 * X + 1.8758 * Y + 0.0415 * Z);
                dst[x * 3 + 2] = lin_to_srgb( 0.0557 * X - 0.2040 * Y + 1.0570 * Z);
            }
        }
    }

    static bool stream_flate_sample_rows(const std::vector<uint8_t>& compressed,
                                         const PdfValue& parm,
                                         int w, int h, int bpc,
                                         const ColorSpaceInfo& cs,
                                         const std::vector<double>& decode_arr,
                                         int& out_w, int& out_h,
                                         const std::function<bool(int y, const uint8_t* rgb_row)>& row_cb,
                                         const std::atomic<bool>* cancelled) {
        if (w <= 0 || h <= 0 || (bpc != 1 && bpc != 2 && bpc != 4 && bpc != 8 && bpc != 16)) return false;
        const int nc = cs.num_components;
        const size_t row_bytes = (static_cast<size_t>(w) * nc * bpc + 7) / 8;
        if (row_bytes == 0) return false;

        int pred = 1, p_cols = w, p_colors = nc, p_bpc = bpc;
        if (parm.is_dict()) {
            if (auto* v = parm.dict_get("Predictor")) pred = static_cast<int>(v->as_int(1));
            if (auto* v = parm.dict_get("Columns")) p_cols = static_cast<int>(v->as_int(w));
            if (auto* v = parm.dict_get("Colors")) p_colors = static_cast<int>(v->as_int(nc));
            if (auto* v = parm.dict_get("BitsPerComponent")) p_bpc = static_cast<int>(v->as_int(bpc));
        }

        const bool png_pred = (pred >= 10 && pred <= 15 && p_cols == w && p_colors == nc && p_bpc == bpc);
        const bool tiff_pred = (pred == 2 && p_cols == w && p_colors == nc && p_bpc == 8);
        if (pred > 1 && !png_pred && !tiff_pred) {
            // Uncommon predictor parameters: fall back to buffered decode.
            std::vector<uint8_t> dec;
            if (!decode_flate(compressed, dec)) return false;
            if (!apply_pdf_predictor(dec, pred, p_colors, p_bpc, p_cols)) return false;
            out_w = w; out_h = h;
            std::vector<uint8_t> rgb_row(static_cast<size_t>(w) * 3, 255);
            const int avail = std::min(h, static_cast<int>(dec.size() / row_bytes));
            for (int y = 0; y < h; ++y) {
                if ((y & 31) == 0 && cancelled && cancelled->load(std::memory_order_relaxed)) return false;
                if (y < avail) convert_sample_row_to_rgb(dec.data() + static_cast<size_t>(y) * row_bytes, w, bpc, cs, decode_arr, rgb_row.data());
                else std::fill(rgb_row.begin(), rgb_row.end(), 255);
                if (!row_cb(y, rgb_row.data())) return false;
            }
            return true;
        }

        const size_t stride = row_bytes + (png_pred ? 1 : 0);
        const size_t bpp = std::max<size_t>(1, (static_cast<size_t>(p_colors) * p_bpc + 7) / 8);

        z_stream zs{};
        zs.next_in = const_cast<Bytef*>(compressed.data());
        zs.avail_in = static_cast<uInt>(compressed.size());
        bool raw_deflate = false;
        if (inflateInit(&zs) != Z_OK) return false;

        std::vector<uint8_t> chunk(65536);
        std::vector<uint8_t> line_buf;
        line_buf.reserve(stride * 2);
        std::vector<uint8_t> decoded_row(row_bytes, 0);
        std::vector<uint8_t> prev_row(row_bytes, 0);
        std::vector<uint8_t> rgb_row(static_cast<size_t>(w) * 3, 255);

        out_w = w;
        out_h = h;
        int y = 0;
        bool ok = true;

        auto emit_line = [&](const uint8_t* src_line) -> bool {
            if (png_pred) {
                const uint8_t ftype = src_line[0];
                const uint8_t* raw = src_line + 1;
                for (size_t x = 0; x < row_bytes; ++x) {
                    uint8_t left = (x >= bpp) ? decoded_row[x - bpp] : 0;
                    uint8_t up = prev_row[x];
                    uint8_t up_left = (x >= bpp) ? prev_row[x - bpp] : 0;
                    switch (ftype) {
                        case 0: decoded_row[x] = raw[x]; break;
                        case 1: decoded_row[x] = static_cast<uint8_t>(raw[x] + left); break;
                        case 2: decoded_row[x] = static_cast<uint8_t>(raw[x] + up); break;
                        case 3: decoded_row[x] = static_cast<uint8_t>(raw[x] + ((int(left) + int(up)) >> 1)); break;
                        case 4: decoded_row[x] = static_cast<uint8_t>(raw[x] + paeth_predictor(left, up, up_left)); break;
                        default: decoded_row[x] = raw[x]; break;
                    }
                }
                std::memcpy(prev_row.data(), decoded_row.data(), row_bytes);
            } else if (tiff_pred) {
                std::memcpy(decoded_row.data(), src_line, row_bytes);
                for (int x = 1; x < w; ++x) {
                    for (int c = 0; c < nc; ++c) {
                        decoded_row[static_cast<size_t>(x) * nc + c] = static_cast<uint8_t>(
                            decoded_row[static_cast<size_t>(x) * nc + c] +
                            decoded_row[static_cast<size_t>(x - 1) * nc + c]);
                    }
                }
            } else {
                std::memcpy(decoded_row.data(), src_line, row_bytes);
            }
            convert_sample_row_to_rgb(decoded_row.data(), w, bpc, cs, decode_arr, rgb_row.data());
            return row_cb(y++, rgb_row.data());
        };

        while (y < h) {
            if ((y & 31) == 0 && cancelled && cancelled->load(std::memory_order_relaxed)) {
                ok = false;
                break;
            }
            zs.next_out = chunk.data();
            zs.avail_out = static_cast<uInt>(chunk.size());
            int rc = inflate(&zs, Z_NO_FLUSH);
            if (rc == Z_DATA_ERROR && !raw_deflate && y == 0 && line_buf.empty()) {
                inflateEnd(&zs);
                zs = {};
                zs.next_in = const_cast<Bytef*>(compressed.data());
                zs.avail_in = static_cast<uInt>(compressed.size());
                if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) return false;
                raw_deflate = true;
                continue;
            }
            const size_t produced = chunk.size() - zs.avail_out;
            if (produced > 0) {
                line_buf.insert(line_buf.end(), chunk.data(), chunk.data() + produced);
                size_t consumed = 0;
                while (y < h && line_buf.size() - consumed >= stride) {
                    if (!emit_line(line_buf.data() + consumed)) {
                        ok = false;
                        break;
                    }
                    consumed += stride;
                }
                if (consumed > 0) {
                    line_buf.erase(line_buf.begin(), line_buf.begin() + static_cast<std::ptrdiff_t>(consumed));
                }
                if (!ok) break;
            }
            if (rc == Z_STREAM_END) break;
            if (rc != Z_OK && rc != Z_BUF_ERROR) {
                if (y == 0) ok = false;
                break;
            }
            if (produced == 0 && zs.avail_in == 0) break;
        }
        inflateEnd(&zs);
        if (!ok || y == 0) return false;
        // Pad any minor trailing truncation with white
        std::fill(rgb_row.begin(), rgb_row.end(), 255);
        while (y < h) {
            if (!row_cb(y++, rgb_row.data())) return false;
        }
        return true;
    }

    bool can_stream_raw_unencrypted(const PdfValue& stm) {
        constexpr uint64_t MAX_DIRECT_STREAM_BYTES = 1024ULL * 1024 * 1024;
        if (!stm.is_stream() || stm.stream_length == 0 || stm.stream_length > MAX_DIRECT_STREAM_BYTES) {
            return false;
        }
        return !security_.active ||
               security_.stream_cipher == PdfSecurityHandler::Cipher::None ||
               stm.owner_obj <= 0 || stm.owner_obj == security_.encrypt_obj_num ||
               stream_uses_identity_crypt(stm);
    }

    bool stream_flate_from_file(const PdfValue& stm,
                                const PdfValue& parm,
                                int w, int h, int bpc,
                                const ColorSpaceInfo& cs,
                                const std::vector<double>& decode_arr,
                                int& out_w, int& out_h,
                                const std::function<bool(int y, const uint8_t* rgb_row)>& row_cb,
                                const std::atomic<bool>* cancelled) {
        if (w <= 0 || h <= 0 || (bpc != 1 && bpc != 2 && bpc != 4 && bpc != 8 && bpc != 16)) return false;
        const int nc = cs.num_components;
        const size_t row_bytes = (static_cast<size_t>(w) * nc * bpc + 7) / 8;
        if (row_bytes == 0) return false;

        int pred = 1, p_cols = w, p_colors = nc, p_bpc = bpc;
        if (parm.is_dict()) {
            if (auto* v = parm.dict_get("Predictor")) pred = static_cast<int>(v->as_int(1));
            if (auto* v = parm.dict_get("Columns")) p_cols = static_cast<int>(v->as_int(w));
            if (auto* v = parm.dict_get("Colors")) p_colors = static_cast<int>(v->as_int(nc));
            if (auto* v = parm.dict_get("BitsPerComponent")) p_bpc = static_cast<int>(v->as_int(bpc));
        }

        const bool png_pred = (pred >= 10 && pred <= 15 && p_cols == w && p_colors == nc && p_bpc == bpc);
        const bool tiff_pred = (pred == 2 && p_cols == w && p_colors == nc && p_bpc == 8);
        if (pred > 1 && !png_pred && !tiff_pred) {
            std::vector<uint8_t> comp;
            if (!read_raw_stream(stm, comp)) return false;
            return stream_flate_sample_rows(comp, parm, w, h, bpc, cs, decode_arr, out_w, out_h, row_cb, cancelled);
        }

        const size_t stride = row_bytes + (png_pred ? 1 : 0);
        const size_t bpp = std::max<size_t>(1, (static_cast<size_t>(p_colors) * p_bpc + 7) / 8);

        z_stream zs{};
        bool raw_deflate = false;
        if (inflateInit(&zs) != Z_OK) return false;

        std::vector<uint8_t> in_buf;
        std::vector<uint8_t> out_chunk(65536);
        std::vector<uint8_t> line_buf;
        line_buf.reserve(stride * 2);
        std::vector<uint8_t> decoded_row(row_bytes, 0);
        std::vector<uint8_t> prev_row(row_bytes, 0);
        std::vector<uint8_t> rgb_row(static_cast<size_t>(w) * 3, 255);

        uint64_t file_cur = stm.stream_offset;
        uint64_t file_rem = stm.stream_length;
        auto refill = [&]() -> bool {
            if (file_rem == 0) return false;
            const size_t n = static_cast<size_t>(std::min<uint64_t>(file_rem, 65536));
            if (!read_file_slice(file_cur, n, in_buf) || in_buf.empty()) return false;
            file_cur += in_buf.size();
            file_rem -= in_buf.size();
            zs.next_in = in_buf.data();
            zs.avail_in = static_cast<uInt>(in_buf.size());
            return true;
        };

        out_w = w;
        out_h = h;
        int y = 0;
        bool ok = true;

        auto emit_line = [&](const uint8_t* src_line) -> bool {
            if (png_pred) {
                const uint8_t ftype = src_line[0];
                const uint8_t* raw = src_line + 1;
                for (size_t x = 0; x < row_bytes; ++x) {
                    uint8_t left = (x >= bpp) ? decoded_row[x - bpp] : 0;
                    uint8_t up = prev_row[x];
                    uint8_t up_left = (x >= bpp) ? prev_row[x - bpp] : 0;
                    switch (ftype) {
                        case 0: decoded_row[x] = raw[x]; break;
                        case 1: decoded_row[x] = static_cast<uint8_t>(raw[x] + left); break;
                        case 2: decoded_row[x] = static_cast<uint8_t>(raw[x] + up); break;
                        case 3: decoded_row[x] = static_cast<uint8_t>(raw[x] + ((int(left) + int(up)) >> 1)); break;
                        case 4: decoded_row[x] = static_cast<uint8_t>(raw[x] + paeth_predictor(left, up, up_left)); break;
                        default: decoded_row[x] = raw[x]; break;
                    }
                }
                std::memcpy(prev_row.data(), decoded_row.data(), row_bytes);
            } else if (tiff_pred) {
                std::memcpy(decoded_row.data(), src_line, row_bytes);
                for (int x = 1; x < w; ++x) {
                    for (int c = 0; c < nc; ++c) {
                        decoded_row[static_cast<size_t>(x) * nc + c] = static_cast<uint8_t>(
                            decoded_row[static_cast<size_t>(x) * nc + c] +
                            decoded_row[static_cast<size_t>(x - 1) * nc + c]);
                    }
                }
            } else {
                std::memcpy(decoded_row.data(), src_line, row_bytes);
            }
            convert_sample_row_to_rgb(decoded_row.data(), w, bpc, cs, decode_arr, rgb_row.data());
            return row_cb(y++, rgb_row.data());
        };

        while (y < h) {
            if ((y & 31) == 0 && cancelled && cancelled->load(std::memory_order_relaxed)) {
                ok = false;
                break;
            }
            if (zs.avail_in == 0 && !refill()) {
                // No more compressed input; allow inflate to flush remaining output once.
            }
            zs.next_out = out_chunk.data();
            zs.avail_out = static_cast<uInt>(out_chunk.size());
            int rc = inflate(&zs, Z_NO_FLUSH);
            if (rc == Z_DATA_ERROR && !raw_deflate && y == 0 && line_buf.empty()) {
                inflateEnd(&zs);
                zs = {};
                file_cur = stm.stream_offset;
                file_rem = stm.stream_length;
                if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) return false;
                raw_deflate = true;
                continue;
            }
            const size_t produced = out_chunk.size() - zs.avail_out;
            if (produced > 0) {
                line_buf.insert(line_buf.end(), out_chunk.data(), out_chunk.data() + produced);
                size_t consumed = 0;
                while (y < h && line_buf.size() - consumed >= stride) {
                    if (!emit_line(line_buf.data() + consumed)) {
                        ok = false;
                        break;
                    }
                    consumed += stride;
                }
                if (consumed > 0) {
                    line_buf.erase(line_buf.begin(), line_buf.begin() + static_cast<std::ptrdiff_t>(consumed));
                }
                if (!ok) break;
            }
            if (rc == Z_STREAM_END) break;
            if (rc != Z_OK && rc != Z_BUF_ERROR) {
                if (y == 0) ok = false;
                break;
            }
            if (produced == 0 && zs.avail_in == 0 && file_rem == 0) break;
        }
        inflateEnd(&zs);
        if (!ok || y == 0) return false;
        std::fill(rgb_row.begin(), rgb_row.end(), 255);
        while (y < h) {
            if (!row_cb(y++, rgb_row.data())) return false;
        }
        return true;
    }

    bool decode_stream_to_rgb(const PdfValue& obj, const PdfImageDescriptor& desc,
                              int target_w, int target_h,
                              std::vector<uint8_t>& rgb_out, int& out_w, int& out_h,
                              const std::atomic<bool>* cancelled) {
        std::vector<std::string> filters;
        std::vector<PdfValue> parms;
        extract_filters(obj, filters, parms);
        const auto decode_arr = parse_decode_array(obj);
        const ColorSpaceInfo cs = parse_colorspace(obj.dict_get("ColorSpace"));

        // Strip /Crypt no-op entries
        std::vector<std::string> active_filters;
        std::vector<PdfValue> active_parms;
        for (size_t i = 0; i < filters.size(); ++i) {
            if (filters[i] == "Crypt") continue;
            active_filters.push_back(filters[i]);
            active_parms.push_back(parms[i]);
        }

        // Streaming box-downsample helper for large FlateDecode images when scaled thumbnails are requested.
        // Streams directly from file when unencrypted so even >128MB compressed streams decode with O(width) RAM!
        const bool downscale = (target_w > 0 && target_h > 0 && (desc.width > target_w || desc.height > target_h));
        if (active_filters.size() == 1 && (active_filters[0] == "FlateDecode" || active_filters[0] == "Fl") && downscale) {
            const double sc = std::min({1.0, static_cast<double>(target_w) / desc.width, static_cast<double>(target_h) / desc.height});
            const int tw = std::max(1, static_cast<int>(std::round(desc.width * sc)));
            const int th = std::max(1, static_cast<int>(std::round(desc.height * sc)));
            if (static_cast<uint64_t>(tw) * th <= MAX_DECODE_PIXELS) {
                rgb_out.resize(static_cast<size_t>(tw) * th * 3);
                std::vector<uint64_t> sums(static_cast<size_t>(tw) * 4, 0);
                int cur_ty = 0;
                auto flush_row = [&](int ty) {
                    uint8_t* dst = rgb_out.data() + static_cast<size_t>(ty) * tw * 3;
                    for (int tx = 0; tx < tw; ++tx) {
                        const uint64_t cnt = sums[static_cast<size_t>(tx) * 4 + 3];
                        for (int c = 0; c < 3; ++c) {
                            dst[tx * 3 + c] = cnt ? static_cast<uint8_t>(sums[static_cast<size_t>(tx) * 4 + c] / cnt) : 255;
                        }
                    }
                    std::fill(sums.begin(), sums.end(), 0);
                };
                int sw = 0, sh = 0;
                auto on_row = [&](int y, const uint8_t* rgb_row) -> bool {
                    const int ty = std::min(th - 1, static_cast<int>((static_cast<int64_t>(y) * th) / desc.height));
                    if (ty != cur_ty) { flush_row(cur_ty); cur_ty = ty; }
                    for (int x = 0; x < desc.width; ++x) {
                        const int tx = std::min(tw - 1, static_cast<int>((static_cast<int64_t>(x) * tw) / desc.width));
                        uint64_t* s = sums.data() + static_cast<size_t>(tx) * 4;
                        s[0] += rgb_row[static_cast<size_t>(x) * 3 + 0];
                        s[1] += rgb_row[static_cast<size_t>(x) * 3 + 1];
                        s[2] += rgb_row[static_cast<size_t>(x) * 3 + 2];
                        s[3] += 1;
                    }
                    return true;
                };
                bool flate_ok = false;
                if (can_stream_raw_unencrypted(obj)) {
                    flate_ok = stream_flate_from_file(obj, active_parms[0], desc.width, desc.height,
                                                      desc.bits_per_component, cs, decode_arr, sw, sh, on_row, cancelled);
                } else {
                    std::vector<uint8_t> comp_data;
                    if (read_raw_stream(obj, comp_data)) {
                        flate_ok = stream_flate_sample_rows(comp_data, active_parms[0], desc.width, desc.height,
                                                            desc.bits_per_component, cs, decode_arr, sw, sh, on_row, cancelled);
                    }
                }
                if (flate_ok) {
                    flush_row(cur_ty);
                    out_w = tw;
                    out_h = th;
                    return true;
                }
                return false;
            }
        }

        std::vector<uint8_t> data;
        if (!read_raw_stream(obj, data)) return false;

        // Run filter pipeline up to any image-specific terminal filter.
        for (size_t i = 0; i < active_filters.size(); ++i) {
            const std::string& f = active_filters[i];
            if (f == "DCTDecode" || f == "DCT") {
                return decode_pdf_jpeg(data.data(), data.size(), target_w, target_h,
                                       false, decode_arr, rgb_out, out_w, out_h, cancelled);
            }
            if (f == "CCITTFaxDecode" || f == "CCF") {
                int k = 0;
                int cols = desc.width;
                int rows = desc.height;
                bool black_is_1 = false;
                bool eol = false;
                bool byte_align = false;
                if (active_parms[i].is_dict()) {
                    if (auto* v = active_parms[i].dict_get("K")) k = static_cast<int>(v->as_int(0));
                    if (auto* v = active_parms[i].dict_get("Columns")) cols = static_cast<int>(v->as_int(desc.width));
                    if (auto* v = active_parms[i].dict_get("Rows")) {
                        int rv = static_cast<int>(v->as_int(desc.height));
                        if (rv > 0) rows = rv;
                    }
                    if (auto* v = active_parms[i].dict_get("BlackIs1")) black_is_1 = v->bool_val;
                    if (auto* v = active_parms[i].dict_get("EndOfLine")) eol = v->bool_val;
                    if (auto* v = active_parms[i].dict_get("EncodedByteAlign")) byte_align = v->bool_val;
                }
                const bool invert_decode = (decode_arr.size() >= 2 && decode_arr[0] > decode_arr[1]);
                return decode_pdf_ccitt(data, cols, rows, k, black_is_1, eol, byte_align,
                                        invert_decode, target_w, target_h, rgb_out, out_w, out_h, cancelled);
            }
            if (f == "JPXDecode") {
#ifdef PICEXPLORE_HAVE_OPENJPEG
                return decode_pdf_jpx(data.data(), data.size(), target_w, target_h,
                                      rgb_out, out_w, out_h, cancelled);
#else
                return false;
#endif
            }
            if (f == "JBIG2Decode") {
#ifdef PICEXPLORE_HAVE_JBIG2
                std::vector<uint8_t> globals;
                if (active_parms[i].is_dict()) {
                    if (const PdfValue* gref = active_parms[i].dict_get("JBIG2Globals")) {
                        PdfValue gobj;
                        if (resolve(*gref, gobj) && gobj.is_stream()) {
                            decode_non_image_stream(gobj, globals);
                        }
                    }
                }
                const bool invert_decode = (decode_arr.size() >= 2 && decode_arr[0] > decode_arr[1]);
                return decode_pdf_jbig2(data.data(), data.size(),
                                        globals.empty() ? nullptr : globals.data(), globals.size(),
                                        desc.width, desc.height, invert_decode,
                                        target_w, target_h, rgb_out, out_w, out_h, cancelled);
#else
                return false;
#endif
            }
            if (!apply_non_image_filter(f, active_parms[i], data)) return false;
        }

        // Convert uncompressed sample buffer (1/2/4/8/16 bpc) to 8-bit RGB.
        const int w = desc.width;
        const int h = desc.height;
        const int bpc = desc.bits_per_component;
        const int nc = cs.num_components;
        if (bpc != 1 && bpc != 2 && bpc != 4 && bpc != 8 && bpc != 16) return false;

        const size_t row_bytes = (static_cast<size_t>(w) * nc * bpc + 7) / 8;
        if (row_bytes == 0 || data.size() < row_bytes) return false;
        if (static_cast<uint64_t>(w) * h > MAX_DECODE_PIXELS) return false;

        out_w = w;
        out_h = h;
        rgb_out.assign(static_cast<size_t>(w) * h * 3, 255);

        const int avail_rows = std::min(h, static_cast<int>(data.size() / row_bytes));
        for (int y = 0; y < avail_rows; ++y) {
            if ((y & 63) == 0 && cancelled && cancelled->load(std::memory_order_relaxed)) {
                return false;
            }
            convert_sample_row_to_rgb(data.data() + static_cast<size_t>(y) * row_bytes,
                                      w, bpc, cs, decode_arr,
                                      rgb_out.data() + static_cast<size_t>(y) * w * 3);
        }
        return true;
    }

    bool is_cancelled() const {
        return cancelled_ && cancelled_->load(std::memory_order_relaxed);
    }

    std::ifstream file_;
    uint64_t file_size_ = 0;
    uint64_t pdf_base_offset_ = 0;
    bool encrypted_ = false;
    PdfValue encrypt_ref_;
    std::string file_id0_;
    PdfSecurityHandler security_;
    PdfValue root_ref_;
    std::shared_ptr<PdfParsedIndex> index_;
    const std::atomic<bool>* cancelled_ = nullptr;
};

// -----------------------------------------------------------------------------
// Built-in MIT PdfImageProvider Implementation
// -----------------------------------------------------------------------------

class BuiltinPdfImageProvider final : public PdfImageProvider {
public:
    bool list_images(const std::string& pdf_path,
                     std::vector<PdfImageDescriptor>& out_images,
                     int min_dim,
                     std::string* error_out,
                     const std::atomic<bool>* cancelled) const override {
        if (cancelled && cancelled->load(std::memory_order_relaxed)) {
            out_images.clear();
            if (error_out) *error_out = "Cancelled";
            return false;
        }
        PdfDocumentReader reader;
        if (!reader.open(pdf_path, error_out, cancelled)) return false;
        return reader.list_images(out_images, min_dim, cancelled, error_out);
    }

    bool probe_image(const std::string& pdf_path,
                     int obj_num,
                     PdfImageDescriptor& out_desc) const override {
        PdfDocumentReader reader;
        if (!reader.open(pdf_path)) return false;
        return reader.probe_image_obj(obj_num, out_desc);
    }

    PdfDecodedImage decode_image(const std::string& pdf_path,
                                 int obj_num,
                                 int target_w,
                                 int target_h,
                                 const std::atomic<bool>* cancelled) const override {
        PdfDecodedImage result;
        PdfDocumentReader reader;
        if (!reader.open(pdf_path, &result.error, cancelled)) return result;
        return reader.decode_image_obj(obj_num, target_w, target_h, cancelled);
    }

    PdfExtractedImage extract_image(const std::string& pdf_path,
                                    int obj_num,
                                    const std::atomic<bool>* cancelled) const override {
        PdfExtractedImage out;
        PdfDocumentReader reader;
        if (!reader.open(pdf_path, &out.error, cancelled)) return out;

        if (reader.get_native_image_stream(obj_num, out.bytes, out.ext, out.width, out.height)) {
            out.is_native = true;
            return out;
        }

        auto decoded = reader.decode_image_obj(obj_num, 0, 0, cancelled);
        if (!decoded) {
            out.error = decoded.error.empty() ? "Failed to decode PDF image" : decoded.error;
            return out;
        }
        if (!encode_rgb_to_png(decoded.rgb.data(), decoded.width, decoded.height, out.bytes)) {
            out.error = "Failed to encode extracted PNG";
            return out;
        }
        out.ext = "png";
        out.is_native = false;
        out.width = decoded.width;
        out.height = decoded.height;
        return out;
    }

    bool compute_image_hash(const std::string& pdf_path,
                            int obj_num,
                            std::string& hash_out,
                            const std::atomic<bool>* cancelled) const override {
        if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;
        PdfDocumentReader reader;
        if (!reader.open(pdf_path, nullptr, cancelled)) return false;
        return reader.compute_fast_image_hash(obj_num, hash_out, cancelled);
    }

    bool stream_image_rows(const std::string& pdf_path,
                           int obj_num,
                           int& out_width,
                           int& out_height,
                           const std::function<bool(int y, const uint8_t* rgb_row)>& row_cb,
                           const std::atomic<bool>* cancelled) const override {
        if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;
        PdfDocumentReader reader;
        if (!reader.open(pdf_path, nullptr, cancelled)) return false;
        return reader.stream_image_rows_obj(obj_num, out_width, out_height, row_cb, cancelled);
    }
};

} // namespace

const PdfImageProvider& default_pdf_image_provider() {
    static const BuiltinPdfImageProvider instance;
    return instance;
}
