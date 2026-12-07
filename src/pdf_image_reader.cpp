#include "pdf_image_provider.h"
#include "utils.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <jpeglib.h>
#include <list>
#include <map>
#include <mutex>
#include <png.h>
#include <setjmp.h>
#include <sstream>
#include <tiffio.h>
#include <unordered_map>
#include <unordered_set>
#include <xxhash.h>
#include <zlib.h>

#include "stb_image_resize2.h"

#ifdef PICEXPLORE_HAVE_OPENJPEG
#include <openjpeg.h>
#endif

#ifdef PICEXPLORE_HAVE_JBIG2
#include "jbig2/JBig2_Context.h"
#include "jbig2/JBig2_Image.h"
#include "support/module.h"
#endif

namespace {

constexpr int MAX_PARSE_DEPTH = 48;
constexpr int MAX_PAGE_TREE_DEPTH = 64;
constexpr int MAX_FORM_DEPTH = 16;
constexpr int MAX_XREF_CHAIN = 64;
constexpr int MAX_IMAGE_DIM = 65536;
constexpr uint64_t MAX_DECODE_PIXELS = 64000000ULL; // 64 MP cap matching FullResLoader
constexpr size_t MAX_STREAM_READ_BYTES = 128ULL * 1024 * 1024;
constexpr size_t MAX_DECOMP_BYTES = 256ULL * 1024 * 1024;

// -----------------------------------------------------------------------------
// Minimal PDF Value AST & Lexer
// -----------------------------------------------------------------------------

struct PdfValue {
    enum class Type {
        Null, Bool, Int, Real, Name, String, Array, Dict, Ref, Stream
    };

    Type type = Type::Null;
    bool bool_val = false;
    int64_t int_val = 0;
    double real_val = 0.0;
    std::string str_val;
    std::vector<PdfValue> array_val;
    std::map<std::string, PdfValue> dict_val;
    int ref_obj = 0;
    int ref_gen = 0;
    int owner_obj = 0;
    int owner_gen = 0;
    uint64_t stream_offset = 0; // Byte offset in file where raw stream starts
    uint64_t stream_length = 0; // Resolved or scanned byte length

    bool is_null() const { return type == Type::Null; }
    bool is_bool() const { return type == Type::Bool; }
    bool is_int() const { return type == Type::Int; }
    bool is_num() const { return type == Type::Int || type == Type::Real; }
    bool is_name() const { return type == Type::Name; }
    bool is_string() const { return type == Type::String; }
    bool is_array() const { return type == Type::Array; }
    bool is_dict() const { return type == Type::Dict || type == Type::Stream; }
    bool is_ref() const { return type == Type::Ref; }
    bool is_stream() const { return type == Type::Stream; }

    int64_t as_int(int64_t def = 0) const {
        if (type == Type::Int) return int_val;
        if (type == Type::Real) return static_cast<int64_t>(real_val);
        return def;
    }

    double as_double(double def = 0.0) const {
        if (type == Type::Real) return real_val;
        if (type == Type::Int) return static_cast<double>(int_val);
        return def;
    }

    const PdfValue* dict_get(const std::string& key) const {
        if (!is_dict()) return nullptr;
        auto it = dict_val.find(key);
        return (it != dict_val.end()) ? &it->second : nullptr;
    }
};

inline bool is_pdf_ws(unsigned char c) {
    return c == 0x00 || c == 0x09 || c == 0x0A || c == 0x0C || c == 0x0D || c == 0x20;
}

inline bool is_pdf_delim(unsigned char c) {
    return c == '(' || c == ')' || c == '<' || c == '>' ||
           c == '[' || c == ']' || c == '{' || c == '}' ||
           c == '/' || c == '%';
}

inline int hex_digit(unsigned char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

class PdfBufferParser {
public:
    PdfBufferParser(const uint8_t* data, size_t size, size_t pos = 0)
        : data_(data), size_(size), pos_(pos) {}

    size_t pos() const { return pos_; }
    void set_pos(size_t p) { pos_ = std::min(p, size_); }
    bool eof() const { return pos_ >= size_; }

    void skip_ws_and_comments() {
        while (pos_ < size_) {
            unsigned char c = data_[pos_];
            if (is_pdf_ws(c)) {
                ++pos_;
            } else if (c == '%') {
                while (pos_ < size_ && data_[pos_] != '\n' && data_[pos_] != '\r') ++pos_;
            } else {
                break;
            }
        }
    }

    std::string read_token() {
        skip_ws_and_comments();
        size_t start = pos_;
        while (pos_ < size_ && !is_pdf_ws(data_[pos_]) && !is_pdf_delim(data_[pos_])) {
            ++pos_;
        }
        return std::string(reinterpret_cast<const char*>(data_ + start), pos_ - start);
    }

    bool parse_value(PdfValue& out, int depth = 0) {
        if (depth > MAX_PARSE_DEPTH) return false;
        skip_ws_and_comments();
        if (pos_ >= size_) return false;

        unsigned char c = data_[pos_];
        if (c == '/') {
            return parse_name(out);
        }
        if (c == '(') {
            return parse_literal_string(out);
        }
        if (c == '<') {
            if (pos_ + 1 < size_ && data_[pos_ + 1] == '<') {
                return parse_dict(out, depth + 1);
            }
            return parse_hex_string(out);
        }
        if (c == '[') {
            return parse_array(out, depth + 1);
        }
        if (c == ']' || c == '>' || c == ')') {
            return false;
        }

        // Number, indirect reference (N G R), boolean, null, or keyword
        size_t tok_start = pos_;
        std::string tok = read_token();
        if (tok.empty()) return false;

        if (tok == "true") {
            out = PdfValue{};
            out.type = PdfValue::Type::Bool;
            out.bool_val = true;
            return true;
        }
        if (tok == "false") {
            out = PdfValue{};
            out.type = PdfValue::Type::Bool;
            out.bool_val = false;
            return true;
        }
        if (tok == "null") {
            out = PdfValue{};
            out.type = PdfValue::Type::Null;
            return true;
        }

        // Check numeric token
        bool is_int = false;
        int64_t ival = 0;
        double dval = 0.0;
        if (parse_number(tok, is_int, ival, dval)) {
            if (is_int && ival >= 0) {
                // Look ahead for "<gen> R"
                size_t saved = pos_;
                std::string tok2 = read_token();
                bool g_is_int = false;
                int64_t gval = 0;
                double gdval = 0.0;
                if (!tok2.empty() && parse_number(tok2, g_is_int, gval, gdval) && g_is_int && gval >= 0) {
                    std::string tok3 = read_token();
                    if (tok3 == "R") {
                        out = PdfValue{};
                        out.type = PdfValue::Type::Ref;
                        out.ref_obj = static_cast<int>(ival);
                        out.ref_gen = static_cast<int>(gval);
                        return true;
                    }
                }
                pos_ = saved;
            }
            out = PdfValue{};
            if (is_int) {
                out.type = PdfValue::Type::Int;
                out.int_val = ival;
            } else {
                out.type = PdfValue::Type::Real;
                out.real_val = dval;
            }
            return true;
        }

        // Unexpected keyword (e.g. endobj, stream, etc.) -> rewind
        pos_ = tok_start;
        return false;
    }

private:
    static bool parse_number(const std::string& tok, bool& is_int, int64_t& ival, double& dval) {
        if (tok.empty()) return false;
        size_t i = 0;
        if (tok[i] == '+' || tok[i] == '-') ++i;
        if (i >= tok.size()) return false;
        bool has_dot = false;
        bool has_digit = false;
        for (; i < tok.size(); ++i) {
            if (tok[i] == '.') {
                if (has_dot) return false;
                has_dot = true;
            } else if (tok[i] >= '0' && tok[i] <= '9') {
                has_digit = true;
            } else {
                return false;
            }
        }
        if (!has_digit) return false;
        try {
            if (!has_dot) {
                ival = std::stoll(tok);
                dval = static_cast<double>(ival);
                is_int = true;
                return true;
            } else {
                std::istringstream iss(tok);
                iss.imbue(std::locale::classic());
                iss >> dval;
                is_int = false;
                return !iss.fail();
            }
        } catch (...) {
            return false;
        }
    }

    bool parse_name(PdfValue& out) {
        if (pos_ >= size_ || data_[pos_] != '/') return false;
        ++pos_;
        std::string name;
        while (pos_ < size_ && !is_pdf_ws(data_[pos_]) && !is_pdf_delim(data_[pos_])) {
            if (data_[pos_] == '#' && pos_ + 2 < size_) {
                int h1 = hex_digit(data_[pos_ + 1]);
                int h2 = hex_digit(data_[pos_ + 2]);
                if (h1 >= 0 && h2 >= 0) {
                    name.push_back(static_cast<char>((h1 << 4) | h2));
                    pos_ += 3;
                    continue;
                }
            }
            name.push_back(static_cast<char>(data_[pos_++]));
        }
        out = PdfValue{};
        out.type = PdfValue::Type::Name;
        out.str_val = std::move(name);
        return true;
    }

    bool parse_literal_string(PdfValue& out) {
        if (pos_ >= size_ || data_[pos_] != '(') return false;
        ++pos_;
        std::string s;
        int paren_depth = 1;
        while (pos_ < size_ && paren_depth > 0) {
            unsigned char c = data_[pos_++];
            if (c == '\\') {
                if (pos_ >= size_) break;
                unsigned char e = data_[pos_++];
                switch (e) {
                    case 'n': s.push_back('\n'); break;
                    case 'r': s.push_back('\r'); break;
                    case 't': s.push_back('\t'); break;
                    case 'b': s.push_back('\b'); break;
                    case 'f': s.push_back('\f'); break;
                    case '(': s.push_back('('); break;
                    case ')': s.push_back(')'); break;
                    case '\\': s.push_back('\\'); break;
                    case '\r':
                        if (pos_ < size_ && data_[pos_] == '\n') ++pos_;
                        break;
                    case '\n':
                        break;
                    default:
                        if (e >= '0' && e <= '7') {
                            int oct = e - '0';
                            for (int k = 0; k < 2 && pos_ < size_ && data_[pos_] >= '0' && data_[pos_] <= '7'; ++k) {
                                oct = (oct << 3) | (data_[pos_++] - '0');
                            }
                            s.push_back(static_cast<char>(oct & 0xFF));
                        } else {
                            s.push_back(static_cast<char>(e));
                        }
                        break;
                }
            } else if (c == '(') {
                ++paren_depth;
                s.push_back('(');
            } else if (c == ')') {
                --paren_depth;
                if (paren_depth > 0) s.push_back(')');
            } else {
                s.push_back(static_cast<char>(c));
            }
        }
        out = PdfValue{};
        out.type = PdfValue::Type::String;
        out.str_val = std::move(s);
        return true;
    }

    bool parse_hex_string(PdfValue& out) {
        if (pos_ >= size_ || data_[pos_] != '<') return false;
        ++pos_;
        std::string s;
        int hi = -1;
        while (pos_ < size_) {
            unsigned char c = data_[pos_++];
            if (c == '>') break;
            if (is_pdf_ws(c)) continue;
            int d = hex_digit(c);
            if (d < 0) continue;
            if (hi < 0) {
                hi = d;
            } else {
                s.push_back(static_cast<char>((hi << 4) | d));
                hi = -1;
            }
        }
        if (hi >= 0) {
            s.push_back(static_cast<char>(hi << 4));
        }
        out = PdfValue{};
        out.type = PdfValue::Type::String;
        out.str_val = std::move(s);
        return true;
    }

    bool parse_array(PdfValue& out, int depth) {
        if (pos_ >= size_ || data_[pos_] != '[') return false;
        ++pos_;
        out = PdfValue{};
        out.type = PdfValue::Type::Array;
        while (pos_ < size_) {
            skip_ws_and_comments();
            if (pos_ < size_ && data_[pos_] == ']') {
                ++pos_;
                return true;
            }
            PdfValue elem;
            if (!parse_value(elem, depth)) return false;
            out.array_val.push_back(std::move(elem));
        }
        return false;
    }

    bool parse_dict(PdfValue& out, int depth) {
        if (pos_ + 1 >= size_ || data_[pos_] != '<' || data_[pos_ + 1] != '<') return false;
        pos_ += 2;
        out = PdfValue{};
        out.type = PdfValue::Type::Dict;
        while (pos_ < size_) {
            skip_ws_and_comments();
            if (pos_ + 1 < size_ && data_[pos_] == '>' && data_[pos_ + 1] == '>') {
                pos_ += 2;
                return true;
            }
            PdfValue key;
            if (!parse_name(key)) return false;
            PdfValue val;
            if (!parse_value(val, depth)) return false;
            out.dict_val[key.str_val] = std::move(val);
        }
        return false;
    }

    const uint8_t* data_;
    size_t size_;
    size_t pos_;
};

// -----------------------------------------------------------------------------
// Stream Filter Pipeline (ASCIIHex, ASCII85, RunLength, Flate, LZW, Predictors)
// -----------------------------------------------------------------------------

bool decode_ascii_hex(const std::vector<uint8_t>& in, std::vector<uint8_t>& out) {
    out.clear();
    out.reserve(in.size() / 2);
    int hi = -1;
    for (uint8_t c : in) {
        if (c == '>') break;
        if (is_pdf_ws(c)) continue;
        int d = hex_digit(c);
        if (d < 0) continue;
        if (hi < 0) {
            hi = d;
        } else {
            out.push_back(static_cast<uint8_t>((hi << 4) | d));
            hi = -1;
        }
    }
    if (hi >= 0) out.push_back(static_cast<uint8_t>(hi << 4));
    return true;
}

bool decode_ascii85(const std::vector<uint8_t>& in, std::vector<uint8_t>& out) {
    out.clear();
    out.reserve(in.size());
    uint32_t group[5];
    int count = 0;
    for (size_t i = 0; i < in.size(); ++i) {
        uint8_t c = in[i];
        if (is_pdf_ws(c)) continue;
        if (c == '~') break;
        if (c == 'z' && count == 0) {
            out.insert(out.end(), 4, 0);
            continue;
        }
        if (c < '!' || c > 'u') return false;
        group[count++] = static_cast<uint32_t>(c - '!');
        if (count == 5) {
            uint64_t val = 0;
            for (int k = 0; k < 5; ++k) val = val * 85ULL + group[k];
            if (val > 0xFFFFFFFFULL) return false;
            out.push_back(static_cast<uint8_t>((val >> 24) & 0xFF));
            out.push_back(static_cast<uint8_t>((val >> 16) & 0xFF));
            out.push_back(static_cast<uint8_t>((val >> 8) & 0xFF));
            out.push_back(static_cast<uint8_t>(val & 0xFF));
            count = 0;
        }
    }
    if (count > 1) {
        for (int k = count; k < 5; ++k) group[k] = 84;
        uint64_t val = 0;
        for (int k = 0; k < 5; ++k) val = val * 85ULL + group[k];
        if (val > 0xFFFFFFFFULL) return false;
        for (int k = 0; k < count - 1; ++k) {
            out.push_back(static_cast<uint8_t>((val >> (24 - 8 * k)) & 0xFF));
        }
    }
    return true;
}

bool decode_run_length(const std::vector<uint8_t>& in, std::vector<uint8_t>& out) {
    out.clear();
    size_t i = 0;
    while (i < in.size()) {
        uint8_t len = in[i++];
        if (len == 128) break;
        if (len < 128) {
            size_t n = static_cast<size_t>(len) + 1;
            if (i + n > in.size() || out.size() + n > MAX_DECOMP_BYTES) return false;
            out.insert(out.end(), in.begin() + static_cast<std::ptrdiff_t>(i),
                       in.begin() + static_cast<std::ptrdiff_t>(i + n));
            i += n;
        } else {
            size_t n = 257 - static_cast<size_t>(len);
            if (i >= in.size() || out.size() + n > MAX_DECOMP_BYTES) return false;
            uint8_t val = in[i++];
            out.insert(out.end(), n, val);
        }
    }
    return true;
}

bool decode_flate_raw(const std::vector<uint8_t>& in, std::vector<uint8_t>& out, int window_bits) {
    out.clear();
    if (in.empty()) return true;
    z_stream zs{};
    if (inflateInit2(&zs, window_bits) != Z_OK) return false;

    zs.next_in = const_cast<Bytef*>(in.data());
    zs.avail_in = static_cast<uInt>(std::min<size_t>(in.size(), 0xFFFFFFFFU));
    size_t in_offset = zs.avail_in;

    uint8_t chunk[32768];
    int ret = Z_OK;
    while (ret != Z_STREAM_END) {
        if (zs.avail_in == 0 && in_offset < in.size()) {
            size_t rem = in.size() - in_offset;
            zs.next_in = const_cast<Bytef*>(in.data() + in_offset);
            zs.avail_in = static_cast<uInt>(std::min<size_t>(rem, 0xFFFFFFFFU));
            in_offset += zs.avail_in;
        }
        zs.next_out = chunk;
        zs.avail_out = sizeof(chunk);
        ret = inflate(&zs, Z_NO_FLUSH);
        if (ret != Z_OK && ret != Z_STREAM_END && ret != Z_BUF_ERROR) {
            inflateEnd(&zs);
            return !out.empty() && ret == Z_DATA_ERROR; // Accept partial streams occasionally truncated in old PDFs
        }
        size_t have = sizeof(chunk) - zs.avail_out;
        if (have > 0) {
            if (out.size() + have > MAX_DECOMP_BYTES) {
                inflateEnd(&zs);
                return false;
            }
            out.insert(out.end(), chunk, chunk + have);
        }
        if (ret == Z_BUF_ERROR) break;
    }
    inflateEnd(&zs);
    return true;
}

bool decode_flate(const std::vector<uint8_t>& in, std::vector<uint8_t>& out) {
    if (decode_flate_raw(in, out, MAX_WBITS)) return true;
    return decode_flate_raw(in, out, -MAX_WBITS);
}

bool decode_lzw(const std::vector<uint8_t>& in, std::vector<uint8_t>& out, int early_change) {
    out.clear();
    size_t bit_pos = 0;
    const size_t total_bits = in.size() * 8;

    auto read_bits = [&](int nbits) -> int {
        if (bit_pos + static_cast<size_t>(nbits) > total_bits) return -1;
        int val = 0;
        for (int i = 0; i < nbits; ++i) {
            size_t byte_idx = (bit_pos + static_cast<size_t>(i)) >> 3;
            int bit_idx = 7 - static_cast<int>((bit_pos + static_cast<size_t>(i)) & 7);
            val = (val << 1) | ((in[byte_idx] >> bit_idx) & 1);
        }
        bit_pos += static_cast<size_t>(nbits);
        return val;
    };

    std::vector<std::vector<uint8_t>> table;
    auto reset_table = [&]() {
        table.clear();
        table.reserve(4096);
        for (int i = 0; i < 256; ++i) table.push_back({static_cast<uint8_t>(i)});
        table.push_back({}); // 256 = Clear
        table.push_back({}); // 257 = EOD
    };

    reset_table();
    int code_bits = 9;
    int prev_code = -1;

    while (true) {
        int code = read_bits(code_bits);
        if (code < 0 || code == 257) break;
        if (code == 256) {
            reset_table();
            code_bits = 9;
            prev_code = -1;
            continue;
        }
        std::vector<uint8_t> entry;
        if (code < static_cast<int>(table.size())) {
            entry = table[static_cast<size_t>(code)];
        } else if (code == static_cast<int>(table.size()) && prev_code >= 0 &&
                   prev_code < static_cast<int>(table.size()) && !table[static_cast<size_t>(prev_code)].empty()) {
            entry = table[static_cast<size_t>(prev_code)];
            entry.push_back(entry[0]);
        } else {
            return false;
        }

        if (out.size() + entry.size() > MAX_DECOMP_BYTES) return false;
        out.insert(out.end(), entry.begin(), entry.end());

        if (prev_code >= 0 && table.size() < 4096) {
            std::vector<uint8_t> next_ent = table[static_cast<size_t>(prev_code)];
            if (!entry.empty()) next_ent.push_back(entry[0]);
            table.push_back(std::move(next_ent));

            const size_t threshold = (1ULL << code_bits) - static_cast<size_t>(early_change ? 1 : 0);
            if (table.size() >= threshold && code_bits < 12) {
                ++code_bits;
            }
        }
        prev_code = code;
    }
    return true;
}

inline uint8_t paeth_predictor(int a, int b, int c) {
    int p = a + b - c;
    int pa = std::abs(p - a);
    int pb = std::abs(p - b);
    int pc = std::abs(p - c);
    if (pa <= pb && pa <= pc) return static_cast<uint8_t>(a);
    if (pb <= pc) return static_cast<uint8_t>(b);
    return static_cast<uint8_t>(c);
}

bool apply_pdf_predictor(std::vector<uint8_t>& buf, int predictor, int colors, int bpc, int columns) {
    if (predictor <= 1) return true;
    colors = std::clamp(colors, 1, 16);
    bpc = (bpc == 1 || bpc == 2 || bpc == 4 || bpc == 8 || bpc == 16) ? bpc : 8;
    columns = std::max(1, columns);

    const size_t row_bytes = (static_cast<size_t>(columns) * colors * bpc + 7) / 8;
    const size_t bpp = std::max<size_t>(1, (static_cast<size_t>(colors) * bpc + 7) / 8);

    if (predictor == 2) {
        // TIFF Predictor 2 (horizontal differencing)
        const size_t rows = buf.size() / row_bytes;
        for (size_t r = 0; r < rows; ++r) {
            uint8_t* row = buf.data() + r * row_bytes;
            if (bpc == 8) {
                for (size_t x = bpp; x < row_bytes; ++x) {
                    row[x] = static_cast<uint8_t>(row[x] + row[x - bpp]);
                }
            } else if (bpc == 16) {
                for (size_t x = static_cast<size_t>(colors); x < static_cast<size_t>(columns) * colors; ++x) {
                    size_t o = x * 2;
                    size_t p = (x - colors) * 2;
                    uint16_t cur = static_cast<uint16_t>((row[o] << 8) | row[o + 1]);
                    uint16_t prv = static_cast<uint16_t>((row[p] << 8) | row[p + 1]);
                    uint16_t sum = static_cast<uint16_t>(cur + prv);
                    row[o] = static_cast<uint8_t>(sum >> 8);
                    row[o + 1] = static_cast<uint8_t>(sum & 0xFF);
                }
            }
        }
        return true;
    }

    if (predictor >= 10 && predictor <= 15) {
        // PNG predictors: 1 filter-type byte per row
        const size_t stride = row_bytes + 1;
        if (stride == 0) return false;
        const size_t rows = buf.size() / stride;
        std::vector<uint8_t> out(rows * row_bytes, 0);
        std::vector<uint8_t> prev(row_bytes, 0);

        for (size_t r = 0; r < rows; ++r) {
            const uint8_t* src = buf.data() + r * stride;
            const uint8_t ftype = src[0];
            const uint8_t* raw = src + 1;
            uint8_t* dst = out.data() + r * row_bytes;

            for (size_t x = 0; x < row_bytes; ++x) {
                uint8_t left = (x >= bpp) ? dst[x - bpp] : 0;
                uint8_t up = prev[x];
                uint8_t up_left = (x >= bpp) ? prev[x - bpp] : 0;
                switch (ftype) {
                    case 0: dst[x] = raw[x]; break;
                    case 1: dst[x] = static_cast<uint8_t>(raw[x] + left); break;
                    case 2: dst[x] = static_cast<uint8_t>(raw[x] + up); break;
                    case 3: dst[x] = static_cast<uint8_t>(raw[x] + ((int(left) + int(up)) >> 1)); break;
                    case 4: dst[x] = static_cast<uint8_t>(raw[x] + paeth_predictor(left, up, up_left)); break;
                    default: dst[x] = raw[x]; break;
                }
            }
            std::memcpy(prev.data(), dst, row_bytes);
        }
        buf = std::move(out);
        return true;
    }
    return true;
}

// -----------------------------------------------------------------------------
// Image Codec Decoders (JPEG via libjpeg-turbo, CCITT via libtiff, JP2 via OpenJPEG)
// -----------------------------------------------------------------------------

struct JpegMemErr {
    jpeg_error_mgr pub;
    jmp_buf env;
};

void jpeg_mem_error_exit(j_common_ptr cinfo) {
    auto* err = reinterpret_cast<JpegMemErr*>(cinfo->err);
    longjmp(err->env, 1);
}

void jpeg_mem_output_message(j_common_ptr) {}

bool decode_pdf_jpeg(const uint8_t* data, size_t size,
                     int target_w, int target_h,
                     bool invert_cmyk_default,
                     const std::vector<double>& decode_arr,
                     std::vector<uint8_t>& rgb_out,
                     int& out_w, int& out_h,
                     const std::atomic<bool>* cancelled) {
    if (!data || size < 4) return false;
    jpeg_decompress_struct cinfo{};
    JpegMemErr jerr{};
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = jpeg_mem_error_exit;
    jerr.pub.output_message = jpeg_mem_output_message;

    if (setjmp(jerr.env)) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, data, static_cast<unsigned long>(size));
    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    unsigned int scale = 1;
    if (target_w > 0 && target_h > 0) {
        while (scale < 8 &&
               (cinfo.image_width / (scale * 2)) >= static_cast<unsigned int>(target_w) &&
               (cinfo.image_height / (scale * 2)) >= static_cast<unsigned int>(target_h)) {
            scale *= 2;
        }
    }
    cinfo.scale_num = 1;
    cinfo.scale_denom = scale;

    const bool is_cmyk = (cinfo.jpeg_color_space == JCS_CMYK || cinfo.jpeg_color_space == JCS_YCCK);
    cinfo.out_color_space = is_cmyk ? JCS_CMYK : JCS_RGB;

    jpeg_start_decompress(&cinfo);
    out_w = static_cast<int>(cinfo.output_width);
    out_h = static_cast<int>(cinfo.output_height);
    if (out_w <= 0 || out_h <= 0 || static_cast<uint64_t>(out_w) * out_h > MAX_DECODE_PIXELS) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    const bool invert_cmyk = (decode_arr.size() >= 8)
        ? (decode_arr[0] > decode_arr[1])
        : invert_cmyk_default;

    rgb_out.resize(static_cast<size_t>(out_w) * out_h * 3);
    if (is_cmyk) {
        std::vector<uint8_t> row_buf(static_cast<size_t>(out_w) * 4);
        while (cinfo.output_scanline < cinfo.output_height) {
            if (cancelled && cancelled->load(std::memory_order_relaxed)) {
                jpeg_destroy_decompress(&cinfo);
                return false;
            }
            JSAMPROW rptr = row_buf.data();
            const uint32_t y = cinfo.output_scanline;
            jpeg_read_scanlines(&cinfo, &rptr, 1);
            uint8_t* dst = rgb_out.data() + static_cast<size_t>(y) * out_w * 3;
            for (int x = 0; x < out_w; ++x) {
                int c = row_buf[static_cast<size_t>(x) * 4 + 0];
                int m = row_buf[static_cast<size_t>(x) * 4 + 1];
                int yv = row_buf[static_cast<size_t>(x) * 4 + 2];
                int k = row_buf[static_cast<size_t>(x) * 4 + 3];
                if (invert_cmyk) {
                    // Adobe/Photoshop inverted CMYK (255 = 0% ink)
                    dst[x * 3 + 0] = static_cast<uint8_t>((c * k) / 255);
                    dst[x * 3 + 1] = static_cast<uint8_t>((m * k) / 255);
                    dst[x * 3 + 2] = static_cast<uint8_t>((yv * k) / 255);
                } else {
                    dst[x * 3 + 0] = static_cast<uint8_t>(((255 - c) * (255 - k)) / 255);
                    dst[x * 3 + 1] = static_cast<uint8_t>(((255 - m) * (255 - k)) / 255);
                    dst[x * 3 + 2] = static_cast<uint8_t>(((255 - yv) * (255 - k)) / 255);
                }
            }
        }
    } else {
        while (cinfo.output_scanline < cinfo.output_height) {
            if (cancelled && cancelled->load(std::memory_order_relaxed)) {
                jpeg_destroy_decompress(&cinfo);
                return false;
            }
            JSAMPROW rptr = rgb_out.data() + static_cast<size_t>(cinfo.output_scanline) * out_w * 3;
            jpeg_read_scanlines(&cinfo, &rptr, 1);
        }
        if (decode_arr.size() >= 2 && decode_arr[0] > decode_arr[1]) {
            for (auto& b : rgb_out) b = static_cast<uint8_t>(255 - b);
        }
    }

    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    return true;
}

bool stream_pdf_jpeg_rows(const uint8_t* data, size_t size,
                          bool invert_cmyk_default,
                          const std::vector<double>& decode_arr,
                          int& out_w, int& out_h,
                          const std::function<bool(int y, const uint8_t* rgb_row)>& row_cb,
                          const std::atomic<bool>* cancelled) {
    if (!data || size < 4) return false;
    jpeg_decompress_struct cinfo{};
    JpegMemErr jerr{};
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = jpeg_mem_error_exit;
    jerr.pub.output_message = jpeg_mem_output_message;

    std::vector<uint8_t> rgb_row;
    std::vector<uint8_t> cmyk_row;

    if (setjmp(jerr.env)) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, data, static_cast<unsigned long>(size));
    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    const bool is_cmyk = (cinfo.jpeg_color_space == JCS_CMYK || cinfo.jpeg_color_space == JCS_YCCK);
    cinfo.out_color_space = is_cmyk ? JCS_CMYK : JCS_RGB;

    jpeg_start_decompress(&cinfo);
    out_w = static_cast<int>(cinfo.output_width);
    out_h = static_cast<int>(cinfo.output_height);
    if (out_w <= 0 || out_h <= 0 || out_w > MAX_IMAGE_DIM || out_h > MAX_IMAGE_DIM) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    const bool invert_cmyk = (decode_arr.size() >= 8)
        ? (decode_arr[0] > decode_arr[1])
        : invert_cmyk_default;
    const bool invert_rgb = (!is_cmyk && decode_arr.size() >= 2 && decode_arr[0] > decode_arr[1]);

    rgb_row.resize(static_cast<size_t>(out_w) * 3);
    if (is_cmyk) cmyk_row.resize(static_cast<size_t>(out_w) * 4);

    bool ok = true;
    while (cinfo.output_scanline < cinfo.output_height) {
        if (cancelled && cancelled->load(std::memory_order_relaxed)) {
            ok = false;
            break;
        }
        const int y = static_cast<int>(cinfo.output_scanline);
        if (is_cmyk) {
            JSAMPROW rptr = cmyk_row.data();
            jpeg_read_scanlines(&cinfo, &rptr, 1);
            for (int x = 0; x < out_w; ++x) {
                int c = cmyk_row[static_cast<size_t>(x) * 4 + 0];
                int m = cmyk_row[static_cast<size_t>(x) * 4 + 1];
                int yv = cmyk_row[static_cast<size_t>(x) * 4 + 2];
                int k = cmyk_row[static_cast<size_t>(x) * 4 + 3];
                if (invert_cmyk) {
                    rgb_row[x * 3 + 0] = static_cast<uint8_t>((c * k) / 255);
                    rgb_row[x * 3 + 1] = static_cast<uint8_t>((m * k) / 255);
                    rgb_row[x * 3 + 2] = static_cast<uint8_t>((yv * k) / 255);
                } else {
                    rgb_row[x * 3 + 0] = static_cast<uint8_t>(((255 - c) * (255 - k)) / 255);
                    rgb_row[x * 3 + 1] = static_cast<uint8_t>(((255 - m) * (255 - k)) / 255);
                    rgb_row[x * 3 + 2] = static_cast<uint8_t>(((255 - yv) * (255 - k)) / 255);
                }
            }
        } else {
            JSAMPROW rptr = rgb_row.data();
            jpeg_read_scanlines(&cinfo, &rptr, 1);
            if (invert_rgb) {
                for (auto& b : rgb_row) b = static_cast<uint8_t>(255 - b);
            }
        }
        if (!row_cb(y, rgb_row.data())) {
            ok = false;
            break;
        }
    }

    if (ok) jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    return ok;
}

// Wrap a raw PDF CCITTFaxDecode stream in an in-memory TIFF container and decode via libtiff.
struct MemTiff {
    const uint8_t* data = nullptr;
    size_t size = 0;
    size_t pos = 0;
};

tsize_t mem_tiff_read(thandle_t h, tdata_t buf, tsize_t size) {
    auto* m = reinterpret_cast<MemTiff*>(h);
    if (m->pos >= m->size) return 0;
    size_t n = std::min<size_t>(static_cast<size_t>(size), m->size - m->pos);
    std::memcpy(buf, m->data + m->pos, n);
    m->pos += n;
    return static_cast<tsize_t>(n);
}
tsize_t mem_tiff_write(thandle_t, tdata_t, tsize_t) { return -1; }
toff_t mem_tiff_seek(thandle_t h, toff_t off, int whence) {
    auto* m = reinterpret_cast<MemTiff*>(h);
    int64_t next = 0;
    if (whence == SEEK_SET) next = static_cast<int64_t>(off);
    else if (whence == SEEK_CUR) next = static_cast<int64_t>(m->pos) + static_cast<int64_t>(off);
    else if (whence == SEEK_END) next = static_cast<int64_t>(m->size) + static_cast<int64_t>(off);
    if (next < 0) return static_cast<toff_t>(-1);
    m->pos = std::min<size_t>(static_cast<size_t>(next), m->size);
    return static_cast<toff_t>(m->pos);
}
int mem_tiff_close(thandle_t) { return 0; }
toff_t mem_tiff_size(thandle_t h) { return static_cast<toff_t>(reinterpret_cast<MemTiff*>(h)->size); }
int mem_tiff_map(thandle_t, tdata_t*, toff_t*) { return 0; }
void mem_tiff_unmap(thandle_t, tdata_t, toff_t) {}

bool stream_pdf_ccitt_rows(const std::vector<uint8_t>& raw_ccitt,
                           int width, int height,
                           int k_param, bool black_is_1, bool end_of_line, bool encoded_byte_align,
                           bool invert_decode,
                           const std::function<bool(int y, const uint8_t* rgb_row)>& row_cb,
                           const std::atomic<bool>* cancelled) {
    if (raw_ccitt.empty() || width <= 0 || height <= 0 || width > MAX_IMAGE_DIM || height > MAX_IMAGE_DIM) {
        return false;
    }

    // Build a minimal little-endian TIFF file wrapping the raw CCITT strip.
    std::vector<uint8_t> tif_bytes;
    auto push16 = [&](uint16_t v) {
        tif_bytes.push_back(static_cast<uint8_t>(v & 0xFF));
        tif_bytes.push_back(static_cast<uint8_t>(v >> 8));
    };
    auto push32 = [&](uint32_t v) {
        tif_bytes.push_back(static_cast<uint8_t>(v & 0xFF));
        tif_bytes.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
        tif_bytes.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
        tif_bytes.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
    };
    auto push_tag = [&](uint16_t tag, uint16_t type, uint32_t count, uint32_t val) {
        push16(tag);
        push16(type);
        push32(count);
        push32(val);
    };

    const uint16_t compression = (k_param < 0) ? COMPRESSION_CCITTFAX4 : COMPRESSION_CCITTFAX3;
    const uint16_t photometric = PHOTOMETRIC_MINISWHITE;
    const bool has_t4_opts = (compression == COMPRESSION_CCITTFAX3);
    const uint16_t num_tags = has_t4_opts ? 10 : 9;
    const uint32_t ifd_offset = 8;
    const uint32_t strip_offset = ifd_offset + 2 + static_cast<uint32_t>(num_tags) * 12 + 4;

    tif_bytes.reserve(strip_offset + raw_ccitt.size());
    tif_bytes.push_back('I');
    tif_bytes.push_back('I');
    push16(42);
    push32(ifd_offset);

    push16(num_tags);
    push_tag(256, 4, 1, static_cast<uint32_t>(width));
    push_tag(257, 4, 1, static_cast<uint32_t>(height));
    push_tag(258, 3, 1, 1);
    push_tag(259, 3, 1, compression);
    push_tag(262, 3, 1, photometric);
    push_tag(266, 3, 1, 1);
    push_tag(273, 4, 1, strip_offset);
    push_tag(278, 4, 1, static_cast<uint32_t>(height));
    push_tag(279, 4, 1, static_cast<uint32_t>(raw_ccitt.size()));
    if (has_t4_opts) {
        uint32_t t4 = 0;
        if (k_param > 0) t4 |= GROUP3OPT_2DENCODING;
        if (encoded_byte_align) t4 |= GROUP3OPT_FILLBITS;
        (void)end_of_line;
        push_tag(292, 4, 1, t4);
    }
    push32(0);
    tif_bytes.insert(tif_bytes.end(), raw_ccitt.begin(), raw_ccitt.end());

    TIFFSetWarningHandler(nullptr);
    TIFFSetErrorHandler(nullptr);

    MemTiff mem{tif_bytes.data(), tif_bytes.size(), 0};
    TIFF* tif = TIFFClientOpen("pdf-ccitt", "r", reinterpret_cast<thandle_t>(&mem),
                               mem_tiff_read, mem_tiff_write, mem_tiff_seek,
                               mem_tiff_close, mem_tiff_size, mem_tiff_map, mem_tiff_unmap);
    if (!tif) return false;

    const tsize_t scanline_sz = TIFFScanlineSize(tif);
    if (scanline_sz <= 0) {
        TIFFClose(tif);
        return false;
    }

    std::vector<uint8_t> row_buf(static_cast<size_t>(scanline_sz));
    std::vector<uint8_t> rgb_row(static_cast<size_t>(width) * 3, 255);
    bool truncated = false;
    bool ok = true;

    for (int y = 0; y < height; ++y) {
        if ((y & 31) == 0 && cancelled && cancelled->load(std::memory_order_relaxed)) {
            ok = false;
            break;
        }
        if (!truncated) {
            if (TIFFReadScanline(tif, row_buf.data(), static_cast<uint32_t>(y), 0) < 0) {
                truncated = true;
                std::fill(rgb_row.begin(), rgb_row.end(), 255);
            } else {
                for (int x = 0; x < width; ++x) {
                    const bool ccitt_black = ((row_buf[static_cast<size_t>(x) >> 3] >> (7 - (x & 7))) & 1) != 0;
                    const bool sample_bit = black_is_1 ? ccitt_black : !ccitt_black;
                    const bool is_white = sample_bit ^ invert_decode;
                    const uint8_t v = is_white ? 255 : 0;
                    rgb_row[static_cast<size_t>(x) * 3 + 0] = v;
                    rgb_row[static_cast<size_t>(x) * 3 + 1] = v;
                    rgb_row[static_cast<size_t>(x) * 3 + 2] = v;
                }
            }
        }
        if (!row_cb(y, rgb_row.data())) {
            ok = false;
            break;
        }
    }

    TIFFClose(tif);
    return ok;
}

bool decode_pdf_ccitt(const std::vector<uint8_t>& raw_ccitt,
                      int width, int height,
                      int k_param, bool black_is_1, bool end_of_line, bool encoded_byte_align,
                      bool invert_decode,
                      int target_w, int target_h,
                      std::vector<uint8_t>& rgb_out,
                      int& out_w, int& out_h,
                      const std::atomic<bool>* cancelled) {
    if (raw_ccitt.empty() || width <= 0 || height <= 0) return false;
    const bool downscale = (target_w > 0 && target_h > 0 && (width > target_w || height > target_h));
    if (downscale) {
        const double sc = std::min({1.0, static_cast<double>(target_w) / width, static_cast<double>(target_h) / height});
        out_w = std::max(1, static_cast<int>(std::round(width * sc)));
        out_h = std::max(1, static_cast<int>(std::round(height * sc)));
        if (static_cast<uint64_t>(out_w) * out_h > MAX_DECODE_PIXELS) return false;
        rgb_out.resize(static_cast<size_t>(out_w) * out_h * 3);

        // Box-average grayscale accumulator for O(width) streaming thumbnail decode.
        std::vector<uint64_t> sums(static_cast<size_t>(out_w) * 2, 0);
        int cur_ty = 0;
        auto flush_row = [&](int ty) {
            uint8_t* dst = rgb_out.data() + static_cast<size_t>(ty) * out_w * 3;
            for (int tx = 0; tx < out_w; ++tx) {
                const uint64_t cnt = sums[static_cast<size_t>(tx) * 2 + 1];
                const uint8_t v = cnt ? static_cast<uint8_t>(sums[static_cast<size_t>(tx) * 2] / cnt) : 255;
                dst[tx * 3 + 0] = v;
                dst[tx * 3 + 1] = v;
                dst[tx * 3 + 2] = v;
            }
            std::fill(sums.begin(), sums.end(), 0);
        };

        bool ok = stream_pdf_ccitt_rows(raw_ccitt, width, height, k_param, black_is_1, end_of_line,
                                        encoded_byte_align, invert_decode,
            [&](int y, const uint8_t* rgb_row) -> bool {
                const int ty = std::min(out_h - 1, static_cast<int>((static_cast<int64_t>(y) * out_h) / height));
                if (ty != cur_ty) {
                    flush_row(cur_ty);
                    cur_ty = ty;
                }
                for (int x = 0; x < width; ++x) {
                    const int tx = std::min(out_w - 1, static_cast<int>((static_cast<int64_t>(x) * out_w) / width));
                    sums[static_cast<size_t>(tx) * 2 + 0] += rgb_row[static_cast<size_t>(x) * 3];
                    sums[static_cast<size_t>(tx) * 2 + 1] += 1;
                }
                return true;
            }, cancelled);
        if (!ok) return false;
        flush_row(cur_ty);
        return true;
    }

    if (static_cast<uint64_t>(width) * height > MAX_DECODE_PIXELS) return false;
    out_w = width;
    out_h = height;
    rgb_out.resize(static_cast<size_t>(width) * height * 3);
    return stream_pdf_ccitt_rows(raw_ccitt, width, height, k_param, black_is_1, end_of_line,
                                 encoded_byte_align, invert_decode,
        [&](int y, const uint8_t* rgb_row) -> bool {
            std::memcpy(rgb_out.data() + static_cast<size_t>(y) * width * 3, rgb_row, static_cast<size_t>(width) * 3);
            return true;
        }, cancelled);
}

#ifdef PICEXPLORE_HAVE_JBIG2
bool decode_pdf_jbig2_bitmap(const uint8_t* data, size_t size,
                             const uint8_t* globals, size_t globals_size,
                             int width, int height,
                             std::vector<uint8_t>& bitmap_out, int& stride_out) {
    if (!data || size == 0 || width <= 0 || height <= 0 ||
        width > MAX_IMAGE_DIM || height > MAX_IMAGE_DIM) {
        return false;
    }
    const int stride = ((width + 31) >> 5) << 2;
    const uint64_t total_bytes = static_cast<uint64_t>(stride) * static_cast<uint64_t>(height);
    if (stride <= 0 || total_bytes == 0 || total_bytes > 104857600ULL) {
        return false;
    }
    bitmap_out.assign(static_cast<size_t>(total_bytes), 0);
    stride_out = stride;

    JBig2Module module;
    FX_BYTE* g_ptr = (globals && globals_size > 0) ? const_cast<FX_BYTE*>(globals) : nullptr;
    const FX_DWORD g_len = (globals && globals_size > 0) ? static_cast<FX_DWORD>(globals_size) : 0;
    CJBig2_Context* ctx = CJBig2_Context::CreateContext(
        &module, g_ptr, g_len,
        const_cast<FX_BYTE*>(data), static_cast<FX_DWORD>(size),
        JBIG2_EMBED_STREAM, nullptr);
    if (!ctx) return false;

    const FX_INT32 ret = ctx->getFirstPage(bitmap_out.data(), width, height, stride, nullptr);
    const FXCODEC_STATUS status = ctx->GetProcessiveStatus();
    CJBig2_Context::DestroyContext(ctx);
    return (ret == JBIG2_SUCCESS && status != FXCODEC_STATUS_ERROR);
}

bool decode_pdf_jbig2(const uint8_t* data, size_t size,
                      const uint8_t* globals, size_t globals_size,
                      int width, int height, bool invert_decode,
                      int target_w, int target_h,
                      std::vector<uint8_t>& rgb_out, int& out_w, int& out_h,
                      const std::atomic<bool>* cancelled) {
    if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;
    std::vector<uint8_t> bitmap;
    int stride = 0;
    if (!decode_pdf_jbig2_bitmap(data, size, globals, globals_size, width, height, bitmap, stride)) {
        return false;
    }
    if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;

    // JBIG2 native polarity: bit 1 = black (0x00), bit 0 = white (0xFF).
    // If PDF /Decode is [1 0] (invert_decode), flip polarity.
    const bool bit1_is_white = invert_decode;

    if (target_w > 0 && target_h > 0 && (width > target_w || height > target_h)) {
        const double scale = std::min(static_cast<double>(target_w) / width,
                                      static_cast<double>(target_h) / height);
        const int tw = std::max(1, static_cast<int>(std::round(width * scale)));
        const int th = std::max(1, static_cast<int>(std::round(height * scale)));
        rgb_out.assign(static_cast<size_t>(tw) * th * 3, 255);

        std::vector<int> x_to_tx(static_cast<size_t>(width));
        for (int x = 0; x < width; ++x) {
            x_to_tx[x] = std::min(tw - 1, static_cast<int>((static_cast<int64_t>(x) * tw) / width));
        }

        std::vector<uint32_t> accum(static_cast<size_t>(tw), 0);
        std::vector<uint32_t> counts(static_cast<size_t>(tw), 0);
        int cur_ty = 0;
        auto flush_row = [&](int ty) {
            uint8_t* dst = rgb_out.data() + static_cast<size_t>(ty) * tw * 3;
            for (int tx = 0; tx < tw; ++tx) {
                uint8_t g = counts[tx] ? static_cast<uint8_t>((accum[tx] * 255U + counts[tx] / 2U) / counts[tx]) : 255;
                dst[tx * 3 + 0] = g;
                dst[tx * 3 + 1] = g;
                dst[tx * 3 + 2] = g;
            }
            std::fill(accum.begin(), accum.end(), 0);
            std::fill(counts.begin(), counts.end(), 0);
        };

        for (int y = 0; y < height; ++y) {
            if ((y & 63) == 0 && cancelled && cancelled->load(std::memory_order_relaxed)) return false;
            const int ty = std::min(th - 1, static_cast<int>((static_cast<int64_t>(y) * th) / height));
            if (ty != cur_ty) {
                flush_row(cur_ty);
                cur_ty = ty;
            }
            const uint8_t* src_row = bitmap.data() + static_cast<size_t>(y) * stride;
            for (int x = 0; x < width; ++x) {
                const bool bit = ((src_row[x >> 3] >> (7 - (x & 7))) & 1) != 0;
                const bool is_white = bit1_is_white ? bit : !bit;
                const int tx = x_to_tx[x];
                accum[tx] += is_white ? 1U : 0U;
                counts[tx] += 1U;
            }
        }
        flush_row(cur_ty);
        out_w = tw;
        out_h = th;
        return true;
    }

    if (static_cast<uint64_t>(width) * height > MAX_DECODE_PIXELS) return false;
    rgb_out.resize(static_cast<size_t>(width) * height * 3);
    const uint8_t v_bit1 = bit1_is_white ? 255 : 0;
    const uint8_t v_bit0 = bit1_is_white ? 0 : 255;
    for (int y = 0; y < height; ++y) {
        if ((y & 63) == 0 && cancelled && cancelled->load(std::memory_order_relaxed)) return false;
        const uint8_t* src_row = bitmap.data() + static_cast<size_t>(y) * stride;
        uint8_t* dst = rgb_out.data() + static_cast<size_t>(y) * width * 3;
        for (int x = 0; x < width; ++x) {
            const uint8_t g = (((src_row[x >> 3] >> (7 - (x & 7))) & 1) != 0) ? v_bit1 : v_bit0;
            dst[x * 3 + 0] = g;
            dst[x * 3 + 1] = g;
            dst[x * 3 + 2] = g;
        }
    }
    out_w = width;
    out_h = height;
    return true;
}

bool stream_pdf_jbig2_rows(const uint8_t* data, size_t size,
                           const uint8_t* globals, size_t globals_size,
                           int width, int height, bool invert_decode,
                           const std::function<bool(int y, const uint8_t* rgb_row)>& row_cb,
                           const std::atomic<bool>* cancelled) {
    if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;
    std::vector<uint8_t> bitmap;
    int stride = 0;
    if (!decode_pdf_jbig2_bitmap(data, size, globals, globals_size, width, height, bitmap, stride)) {
        return false;
    }

    const uint8_t v_bit1 = invert_decode ? 255 : 0;
    const uint8_t v_bit0 = invert_decode ? 0 : 255;
    std::vector<uint8_t> rgb_row(static_cast<size_t>(width) * 3);
    for (int y = 0; y < height; ++y) {
        if ((y & 31) == 0 && cancelled && cancelled->load(std::memory_order_relaxed)) return false;
        const uint8_t* src_row = bitmap.data() + static_cast<size_t>(y) * stride;
        for (int x = 0; x < width; ++x) {
            const uint8_t g = (((src_row[x >> 3] >> (7 - (x & 7))) & 1) != 0) ? v_bit1 : v_bit0;
            rgb_row[x * 3 + 0] = g;
            rgb_row[x * 3 + 1] = g;
            rgb_row[x * 3 + 2] = g;
        }
        if (!row_cb(y, rgb_row.data())) return false;
    }
    return true;
}
#endif

#ifdef PICEXPLORE_HAVE_OPENJPEG
struct OpjMemStream {
    const uint8_t* data = nullptr;
    size_t size = 0;
    size_t pos = 0;
};

OPJ_SIZE_T opj_mem_read(void* buf, OPJ_SIZE_T nb_bytes, void* user_data) {
    auto* m = static_cast<OpjMemStream*>(user_data);
    if (m->pos >= m->size) return static_cast<OPJ_SIZE_T>(-1);
    size_t n = std::min<size_t>(static_cast<size_t>(nb_bytes), m->size - m->pos);
    std::memcpy(buf, m->data + m->pos, n);
    m->pos += n;
    return static_cast<OPJ_SIZE_T>(n);
}

OPJ_OFF_T opj_mem_skip(OPJ_OFF_T nb_bytes, void* user_data) {
    auto* m = static_cast<OpjMemStream*>(user_data);
    int64_t next = static_cast<int64_t>(m->pos) + static_cast<int64_t>(nb_bytes);
    if (next < 0 || static_cast<size_t>(next) > m->size) return -1;
    m->pos = static_cast<size_t>(next);
    return nb_bytes;
}

OPJ_BOOL opj_mem_seek(OPJ_OFF_T nb_bytes, void* user_data) {
    auto* m = static_cast<OpjMemStream*>(user_data);
    if (nb_bytes < 0 || static_cast<size_t>(nb_bytes) > m->size) return OPJ_FALSE;
    m->pos = static_cast<size_t>(nb_bytes);
    return OPJ_TRUE;
}

bool convert_opj_image_to_rgb(const opj_image_t* img, std::vector<uint8_t>& rgb_out, int& out_w, int& out_h) {
    if (!img || img->numcomps < 1) return false;
    const int w = static_cast<int>(img->comps[0].w);
    const int h = static_cast<int>(img->comps[0].h);
    if (w <= 0 || h <= 0 || static_cast<uint64_t>(w) * h > MAX_DECODE_PIXELS) return false;

    auto comp_to_u8 = [&](int comp_idx, int x, int y) -> uint8_t {
        const auto& c = img->comps[comp_idx];
        const int cx = (c.dx > 1) ? (x / static_cast<int>(c.dx)) : x;
        const int cy = (c.dy > 1) ? (y / static_cast<int>(c.dy)) : y;
        const int sx = std::clamp(cx, 0, static_cast<int>(c.w) - 1);
        const int sy = std::clamp(cy, 0, static_cast<int>(c.h) - 1);
        int32_t v = c.data[static_cast<size_t>(sy) * c.w + sx];
        if (c.sgnd) v += (1 << (c.prec - 1));
        if (c.prec > 8) v >>= (c.prec - 8);
        else if (c.prec < 8 && c.prec > 0) v = (v * 255) / ((1 << c.prec) - 1);
        return static_cast<uint8_t>(std::clamp(v, 0, 255));
    };

    out_w = w;
    out_h = h;
    rgb_out.resize(static_cast<size_t>(w) * h * 3);

    for (int y = 0; y < h; ++y) {
        uint8_t* dst = rgb_out.data() + static_cast<size_t>(y) * w * 3;
        if (img->numcomps == 1) {
            for (int x = 0; x < w; ++x) {
                uint8_t g = comp_to_u8(0, x, y);
                dst[x * 3 + 0] = g;
                dst[x * 3 + 1] = g;
                dst[x * 3 + 2] = g;
            }
        } else if (img->numcomps == 2) {
            for (int x = 0; x < w; ++x) {
                uint8_t g = comp_to_u8(0, x, y);
                uint8_t a = comp_to_u8(1, x, y);
                uint8_t blended = static_cast<uint8_t>((int(g) * a + 255 * (255 - a)) / 255);
                dst[x * 3 + 0] = blended;
                dst[x * 3 + 1] = blended;
                dst[x * 3 + 2] = blended;
            }
        } else if (img->numcomps == 4 && img->color_space == OPJ_CLRSPC_CMYK) {
            for (int x = 0; x < w; ++x) {
                int c = comp_to_u8(0, x, y);
                int m = comp_to_u8(1, x, y);
                int yv = comp_to_u8(2, x, y);
                int k = comp_to_u8(3, x, y);
                dst[x * 3 + 0] = static_cast<uint8_t>(((255 - c) * (255 - k)) / 255);
                dst[x * 3 + 1] = static_cast<uint8_t>(((255 - m) * (255 - k)) / 255);
                dst[x * 3 + 2] = static_cast<uint8_t>(((255 - yv) * (255 - k)) / 255);
            }
        } else {
            const bool has_alpha = (img->numcomps == 4);
            for (int x = 0; x < w; ++x) {
                uint8_t r = comp_to_u8(0, x, y);
                uint8_t g = comp_to_u8(1, x, y);
                uint8_t b = comp_to_u8(2, x, y);
                if (has_alpha) {
                    uint8_t a = comp_to_u8(3, x, y);
                    r = static_cast<uint8_t>((int(r) * a + 255 * (255 - a)) / 255);
                    g = static_cast<uint8_t>((int(g) * a + 255 * (255 - a)) / 255);
                    b = static_cast<uint8_t>((int(b) * a + 255 * (255 - a)) / 255);
                }
                dst[x * 3 + 0] = r;
                dst[x * 3 + 1] = g;
                dst[x * 3 + 2] = b;
            }
        }
    }
    return true;
}

bool stream_pdf_jpx_rows(const uint8_t* data, size_t size,
                         int& out_w, int& out_h,
                         const std::function<bool(int y, const uint8_t* rgb_row)>& row_cb,
                         const std::atomic<bool>* cancelled) {
    if (!data || size < 4) return false;
    if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;

    const OPJ_CODEC_FORMAT fmt =
        (data[0] == 0xFF && data[1] == 0x4F && data[2] == 0xFF && data[3] == 0x51)
            ? OPJ_CODEC_J2K : OPJ_CODEC_JP2;

    auto open_header = [&](OpjMemStream& mem, opj_stream_t*& stream, opj_codec_t*& codec, opj_image_t*& img) -> bool {
        mem = OpjMemStream{data, size, 0};
        stream = opj_stream_default_create(OPJ_TRUE);
        if (!stream) return false;
        opj_stream_set_user_data(stream, &mem, nullptr);
        opj_stream_set_user_data_length(stream, static_cast<OPJ_UINT64>(size));
        opj_stream_set_read_function(stream, opj_mem_read);
        opj_stream_set_skip_function(stream, opj_mem_skip);
        opj_stream_set_seek_function(stream, opj_mem_seek);
        codec = opj_create_decompress(fmt);
        if (!codec) { opj_stream_destroy(stream); stream = nullptr; return false; }
        opj_dparameters_t params;
        opj_set_default_decoder_parameters(&params);
        if (!opj_setup_decoder(codec, &params) || !opj_read_header(stream, codec, &img) || !img) {
            if (img) { opj_image_destroy(img); img = nullptr; }
            opj_destroy_codec(codec); codec = nullptr;
            opj_stream_destroy(stream); stream = nullptr;
            return false;
        }
        return true;
    };

    OpjMemStream mem{};
    opj_stream_t* stream = nullptr;
    opj_codec_t* codec = nullptr;
    opj_image_t* hdr = nullptr;
    if (!open_header(mem, stream, codec, hdr)) return false;
    const OPJ_INT32 x0 = static_cast<OPJ_INT32>(hdr->x0);
    const OPJ_INT32 y0 = static_cast<OPJ_INT32>(hdr->y0);
    const OPJ_INT32 x1 = static_cast<OPJ_INT32>(hdr->x1);
    const OPJ_INT32 y1 = static_cast<OPJ_INT32>(hdr->y1);
    const int full_w = static_cast<int>(x1 - x0);
    const int full_h = static_cast<int>(y1 - y0);
    opj_image_destroy(hdr);
    opj_destroy_codec(codec);
    opj_stream_destroy(stream);
    if (full_w <= 0 || full_h <= 0) return false;

    out_w = full_w;
    out_h = full_h;

    constexpr int BAND_H = 256;
    std::vector<uint8_t> band_rgb;
    for (int by = 0; by < full_h; by += BAND_H) {
        if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;
        const int bh = std::min(BAND_H, full_h - by);

        opj_stream_t* bstream = nullptr;
        opj_codec_t* bcodec = nullptr;
        opj_image_t* bimg = nullptr;
        if (!open_header(mem, bstream, bcodec, bimg)) return false;

        bool ok = opj_set_decode_area(bcodec, bimg, x0, y0 + by, x1, y0 + by + bh) &&
                  opj_decode(bcodec, bstream, bimg) &&
                  opj_end_decompress(bcodec, bstream);
        opj_destroy_codec(bcodec);
        opj_stream_destroy(bstream);

        int bw = 0, bdec_h = 0;
        if (ok) ok = convert_opj_image_to_rgb(bimg, band_rgb, bw, bdec_h) && bw == full_w && bdec_h == bh;
        opj_image_destroy(bimg);
        if (!ok) return false;

        for (int r = 0; r < bh; ++r) {
            if (!row_cb(by + r, band_rgb.data() + static_cast<size_t>(r) * full_w * 3)) return false;
        }
    }
    return true;
}

bool decode_pdf_jpx(const uint8_t* data, size_t size,
                    int target_w, int target_h,
                    std::vector<uint8_t>& rgb_out, int& out_w, int& out_h,
                    const std::atomic<bool>* cancelled = nullptr) {
    if (!data || size < 4) return false;
    if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;

    OPJ_CODEC_FORMAT fmt = OPJ_CODEC_JP2;
    if (data[0] == 0xFF && data[1] == 0x4F && data[2] == 0xFF && data[3] == 0x51) {
        fmt = OPJ_CODEC_J2K;
    }

    auto try_decode = [&](OPJ_UINT32 reduce, bool& need_stream_fallback) -> bool {
        need_stream_fallback = false;
        OpjMemStream mem{data, size, 0};
        opj_stream_t* stream = opj_stream_default_create(OPJ_TRUE);
        if (!stream) return false;
        opj_stream_set_user_data(stream, &mem, nullptr);
        opj_stream_set_user_data_length(stream, static_cast<OPJ_UINT64>(size));
        opj_stream_set_read_function(stream, opj_mem_read);
        opj_stream_set_skip_function(stream, opj_mem_skip);
        opj_stream_set_seek_function(stream, opj_mem_seek);

        opj_codec_t* codec = opj_create_decompress(fmt);
        if (!codec) { opj_stream_destroy(stream); return false; }

        opj_dparameters_t params;
        opj_set_default_decoder_parameters(&params);
        params.cp_reduce = reduce;
        if (!opj_setup_decoder(codec, &params)) {
            opj_destroy_codec(codec);
            opj_stream_destroy(stream);
            return false;
        }

        opj_image_t* img = nullptr;
        if (!opj_read_header(stream, codec, &img) || !img) {
            if (img) opj_image_destroy(img);
            opj_destroy_codec(codec);
            opj_stream_destroy(stream);
            return false;
        }

        // Compute optimal wavelet resolution reduction factor when thumbnailing large JP2s.
        OPJ_UINT32 used_reduce = reduce;
        if (reduce == 0 && target_w > 0 && target_h > 0 && img->numcomps >= 1) {
            const int fw = static_cast<int>(img->comps[0].w);
            const int fh = static_cast<int>(img->comps[0].h);
            OPJ_UINT32 want = 0;
            int rw = fw, rh = fh;
            while (want < 5 && (rw / 2) >= target_w && (rh / 2) >= target_h) {
                rw /= 2; rh /= 2; ++want;
            }
            if (want > 0 && opj_set_decoded_resolution_factor(codec, want)) {
                used_reduce = want;
            }
        }

        if (img->numcomps >= 1) {
            const uint64_t rw = (img->comps[0].w + ((1ULL << used_reduce) - 1)) >> used_reduce;
            const uint64_t rh = (img->comps[0].h + ((1ULL << used_reduce) - 1)) >> used_reduce;
            if (rw * rh > MAX_DECODE_PIXELS) {
                need_stream_fallback = (target_w > 0 && target_h > 0);
                opj_image_destroy(img);
                opj_destroy_codec(codec);
                opj_stream_destroy(stream);
                return false;
            }
        }

        bool ok = opj_decode(codec, stream, img) && opj_end_decompress(codec, stream);
        opj_destroy_codec(codec);
        opj_stream_destroy(stream);
        if (!ok) {
            need_stream_fallback = (target_w > 0 && target_h > 0);
            opj_image_destroy(img);
            return false;
        }
        ok = convert_opj_image_to_rgb(img, rgb_out, out_w, out_h);
        opj_image_destroy(img);
        return ok;
    };

    // Fast path: OpenJPEG native wavelet resolution reduction (cp_reduce / resolution factor).
    bool need_stream = false;
    if (try_decode(0, need_stream)) return true;

    // If a huge >64MP JP2 had insufficient wavelet decomposition levels for cp_reduce,
    // stream 256-row bands and box-average into target_w x target_h with bounded memory!
    if (need_stream && target_w > 0 && target_h > 0) {
        int fw = 0, fh = 0;
        int tw = 0, th = 0;
        std::vector<uint64_t> sums;
        int cur_ty = 0;
        std::vector<uint8_t> scaled_rgb;
        auto flush_row = [&](int ty) {
            if (ty < 0 || ty >= th) return;
            uint8_t* dst = scaled_rgb.data() + static_cast<size_t>(ty) * tw * 3;
            for (int x = 0; x < tw; ++x) {
                const uint64_t* s = sums.data() + static_cast<size_t>(x) * 4;
                const uint64_t c = s[3];
                if (c > 0) {
                    dst[x * 3 + 0] = static_cast<uint8_t>((s[0] + c / 2) / c);
                    dst[x * 3 + 1] = static_cast<uint8_t>((s[1] + c / 2) / c);
                    dst[x * 3 + 2] = static_cast<uint8_t>((s[2] + c / 2) / c);
                }
            }
            std::fill(sums.begin(), sums.end(), 0);
        };
        if (stream_pdf_jpx_rows(data, size, fw, fh, [&](int y, const uint8_t* rgb_row) -> bool {
            if (y == 0) {
                const double sc = std::min({1.0, static_cast<double>(target_w) / fw, static_cast<double>(target_h) / fh});
                tw = std::max(1, static_cast<int>(std::llround(fw * sc)));
                th = std::max(1, static_cast<int>(std::llround(fh * sc)));
                scaled_rgb.assign(static_cast<size_t>(tw) * th * 3, 0);
                sums.assign(static_cast<size_t>(tw) * 4, 0);
                cur_ty = 0;
            }
            const int ty = std::min(th - 1, static_cast<int>((static_cast<int64_t>(y) * th) / fh));
            if (ty != cur_ty) { flush_row(cur_ty); cur_ty = ty; }
            for (int x = 0; x < fw; ++x) {
                const int tx = std::min(tw - 1, static_cast<int>((static_cast<int64_t>(x) * tw) / fw));
                uint64_t* s = sums.data() + static_cast<size_t>(tx) * 4;
                s[0] += rgb_row[static_cast<size_t>(x) * 3 + 0];
                s[1] += rgb_row[static_cast<size_t>(x) * 3 + 1];
                s[2] += rgb_row[static_cast<size_t>(x) * 3 + 2];
                s[3] += 1;
            }
            return true;
        }, cancelled)) {
            flush_row(cur_ty);
            rgb_out = std::move(scaled_rgb);
            out_w = tw;
            out_h = th;
            return true;
        }
    }
    return false;
}
#endif

bool encode_rgb_to_png(const uint8_t* rgb, int w, int h, std::vector<uint8_t>& out) {
    out.clear();
    if (!rgb || w <= 0 || h <= 0) return false;
    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    if (!png) return false;
    png_infop info = png_create_info_struct(png);
    if (!info) {
        png_destroy_write_struct(&png, nullptr);
        return false;
    }
    if (setjmp(png_jmpbuf(png))) {
        png_destroy_write_struct(&png, &info);
        out.clear();
        return false;
    }
    auto write_fn = [](png_structp p, png_bytep data, png_size_t len) {
        auto* vec = static_cast<std::vector<uint8_t>*>(png_get_io_ptr(p));
        vec->insert(vec->end(), data, data + len);
    };
    auto flush_fn = [](png_structp) {};
    png_set_write_fn(png, &out, write_fn, flush_fn);
    png_set_IHDR(png, info, static_cast<png_uint_32>(w), static_cast<png_uint_32>(h),
                 8, PNG_COLOR_TYPE_RGB, PNG_INTERLACE_NONE,
                 PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png, info);
    std::vector<png_const_bytep> rows(static_cast<size_t>(h));
    for (int y = 0; y < h; ++y) {
        rows[static_cast<size_t>(y)] = rgb + static_cast<size_t>(y) * w * 3;
    }
    png_write_image(png, const_cast<png_bytepp>(rows.data()));
    png_write_end(png, nullptr);
    png_destroy_write_struct(&png, &info);
    return !out.empty();
}

std::string format_xxh128_hex(const XXH128_hash_t& h) {
    std::ostringstream oss;
    oss << std::hex << std::setfill('0')
        << std::setw(16) << h.high64
        << std::setw(16) << h.low64;
    return oss.str();
}

// -----------------------------------------------------------------------------
// Standard PDF Security Handler (Empty-Password Permissions-Only Decryption)
// Self-contained MIT MD5, SHA-256, RC4, and AES-128/256-CBC (ISO 32000-1 §7.6)
// -----------------------------------------------------------------------------

std::array<uint8_t, 16> md5_digest(const uint8_t* data, size_t len) {
    static constexpr uint32_t k[64] = {
        0xd76aa478u, 0xe8c7b756u, 0x242070dbu, 0xc1bdceeeu, 0xf57c0fafu, 0x4787c62au, 0xa8304613u, 0xfd469501u,
        0x698098d8u, 0x8b44f7afu, 0xffff5bb1u, 0x895cd7beu, 0x6b901122u, 0xfd987193u, 0xa679438eu, 0x49b40821u,
        0xf61e2562u, 0xc040b340u, 0x265e5a51u, 0xe9b6c7aau, 0xd62f105du, 0x02441453u, 0xd8a1e681u, 0xe7d3fbc8u,
        0x21e1cde6u, 0xc33707d6u, 0xf4d50d87u, 0x455a14edu, 0xa9e3e905u, 0xfcefa3f8u, 0x676f02d9u, 0x8d2a4c8au,
        0xfffa3942u, 0x8771f681u, 0x6d9d6122u, 0xfde5380cu, 0xa4beea44u, 0x4bdecfa9u, 0xf6bb4b60u, 0xbebfbc70u,
        0x289b7ec6u, 0xeaa127fau, 0xd4ef3085u, 0x04881d05u, 0xd9d4d039u, 0xe6db99e5u, 0x1fa27cf8u, 0xc4ac5665u,
        0xf4292244u, 0x432aff97u, 0xab9423a7u, 0xfc93a039u, 0x655b59c3u, 0x8f0ccc92u, 0xffeff47du, 0x85845dd1u,
        0x6fa87e4fu, 0xfe2ce6e0u, 0xa3014314u, 0x4e0811a1u, 0xf7537e82u, 0xbd3af235u, 0x2ad7d2bbu, 0xeb86d391u
    };
    static constexpr uint32_t s[64] = {
        7,12,17,22, 7,12,17,22, 7,12,17,22, 7,12,17,22,
        5, 9,14,20, 5, 9,14,20, 5, 9,14,20, 5, 9,14,20,
        4,11,16,23, 4,11,16,23, 4,11,16,23, 4,11,16,23,
        6,10,15,21, 6,10,15,21, 6,10,15,21, 6,10,15,21
    };

    uint32_t a0 = 0x67452301u;
    uint32_t b0 = 0xefcdab89u;
    uint32_t c0 = 0x98badcfeu;
    uint32_t d0 = 0x10325476u;

    const size_t new_len = ((len + 8) / 64 + 1) * 64;
    std::vector<uint8_t> msg(new_len, 0);
    if (len > 0) std::memcpy(msg.data(), data, len);
    msg[len] = 0x80;
    const uint64_t bit_len = static_cast<uint64_t>(len) * 8ULL;
    for (int i = 0; i < 8; ++i) {
        msg[new_len - 8 + i] = static_cast<uint8_t>((bit_len >> (i * 8)) & 0xFF);
    }

    auto rotl = [](uint32_t x, uint32_t r) { return (x << r) | (x >> (32 - r)); };
    for (size_t off = 0; off < new_len; off += 64) {
        uint32_t m[16];
        for (int i = 0; i < 16; ++i) {
            const uint8_t* p = msg.data() + off + i * 4;
            m[i] = static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
                   (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
        }
        uint32_t A = a0, B = b0, C = c0, D = d0;
        for (uint32_t i = 0; i < 64; ++i) {
            uint32_t F = 0, g = 0;
            if (i < 16) { F = (B & C) | ((~B) & D); g = i; }
            else if (i < 32) { F = (D & B) | ((~D) & C); g = (5 * i + 1) & 15; }
            else if (i < 48) { F = B ^ C ^ D; g = (3 * i + 5) & 15; }
            else { F = C ^ (B | (~D)); g = (7 * i) & 15; }
            uint32_t tmp = D;
            D = C;
            C = B;
            B = B + rotl(A + F + k[i] + m[g], s[i]);
            A = tmp;
        }
        a0 += A; b0 += B; c0 += C; d0 += D;
    }

    std::array<uint8_t, 16> out{};
    const uint32_t state[4] = {a0, b0, c0, d0};
    for (int i = 0; i < 4; ++i) {
        out[i * 4 + 0] = static_cast<uint8_t>(state[i] & 0xFF);
        out[i * 4 + 1] = static_cast<uint8_t>((state[i] >> 8) & 0xFF);
        out[i * 4 + 2] = static_cast<uint8_t>((state[i] >> 16) & 0xFF);
        out[i * 4 + 3] = static_cast<uint8_t>((state[i] >> 24) & 0xFF);
    }
    return out;
}

std::array<uint8_t, 32> sha256_digest(const uint8_t* data, size_t len) {
    static constexpr uint32_t k[64] = {
        0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
        0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
        0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
        0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
        0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
        0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
        0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
        0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u
    };
    uint32_t h[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
    };

    const size_t new_len = ((len + 8) / 64 + 1) * 64;
    std::vector<uint8_t> msg(new_len, 0);
    if (len > 0) std::memcpy(msg.data(), data, len);
    msg[len] = 0x80;
    const uint64_t bit_len = static_cast<uint64_t>(len) * 8ULL;
    for (int i = 0; i < 8; ++i) {
        msg[new_len - 1 - i] = static_cast<uint8_t>((bit_len >> (i * 8)) & 0xFF);
    }

    auto rotr = [](uint32_t x, uint32_t r) { return (x >> r) | (x << (32 - r)); };
    for (size_t off = 0; off < new_len; off += 64) {
        uint32_t w[64];
        for (int i = 0; i < 16; ++i) {
            const uint8_t* p = msg.data() + off + i * 4;
            w[i] = (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
                   (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
        }
        for (int i = 16; i < 64; ++i) {
            uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; ++i) {
            uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            uint32_t ch = (e & f) ^ ((~e) & g);
            uint32_t t1 = hh + S1 + ch + k[i] + w[i];
            uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t t2 = S0 + maj;
            hh = g; g = f; f = e; e = d + t1;
            d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }

    std::array<uint8_t, 32> out{};
    for (int i = 0; i < 8; ++i) {
        out[i * 4 + 0] = static_cast<uint8_t>((h[i] >> 24) & 0xFF);
        out[i * 4 + 1] = static_cast<uint8_t>((h[i] >> 16) & 0xFF);
        out[i * 4 + 2] = static_cast<uint8_t>((h[i] >> 8) & 0xFF);
        out[i * 4 + 3] = static_cast<uint8_t>(h[i] & 0xFF);
    }
    return out;
}

void rc4_crypt(const uint8_t* key, size_t key_len, uint8_t* data, size_t data_len) {
    if (!key || key_len == 0 || !data || data_len == 0) return;
    uint8_t S[256];
    for (int i = 0; i < 256; ++i) S[i] = static_cast<uint8_t>(i);
    uint8_t j = 0;
    for (int i = 0; i < 256; ++i) {
        j = static_cast<uint8_t>(j + S[i] + key[i % key_len]);
        std::swap(S[i], S[j]);
    }
    uint8_t i = 0;
    j = 0;
    for (size_t k = 0; k < data_len; ++k) {
        i = static_cast<uint8_t>(i + 1);
        j = static_cast<uint8_t>(j + S[i]);
        std::swap(S[i], S[j]);
        data[k] ^= S[static_cast<uint8_t>(S[i] + S[j])];
    }
}

bool aes_cbc_decrypt(const uint8_t* key, size_t key_len,
                     const uint8_t iv[16],
                     const uint8_t* in, size_t in_len,
                     std::vector<uint8_t>& out,
                     bool strip_pkcs7) {
    if ((key_len != 16 && key_len != 32) || (in_len % 16) != 0) return false;
    if (in_len == 0) { out.clear(); return !strip_pkcs7; }

    static constexpr uint8_t sbox[256] = {
        0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
        0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
        0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
        0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
        0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
        0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
        0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
        0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
        0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
        0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
        0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
        0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
        0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
        0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
        0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
        0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16
    };
    static constexpr uint8_t inv_sbox[256] = {
        0x52,0x09,0x6a,0xd5,0x30,0x36,0xa5,0x38,0xbf,0x40,0xa3,0x9e,0x81,0xf3,0xd7,0xfb,
        0x7c,0xe3,0x39,0x82,0x9b,0x2f,0xff,0x87,0x34,0x8e,0x43,0x44,0xc4,0xde,0xe9,0xcb,
        0x54,0x7b,0x94,0x32,0xa6,0xc2,0x23,0x3d,0xee,0x4c,0x95,0x0b,0x42,0xfa,0xc3,0x4e,
        0x08,0x2e,0xa1,0x66,0x28,0xd9,0x24,0xb2,0x76,0x5b,0xa2,0x49,0x6d,0x8b,0xd1,0x25,
        0x72,0xf8,0xf6,0x64,0x86,0x68,0x98,0x16,0xd4,0xa4,0x5c,0xcc,0x5d,0x65,0xb6,0x92,
        0x6c,0x70,0x48,0x50,0xfd,0xed,0xb9,0xda,0x5e,0x15,0x46,0x57,0xa7,0x8d,0x9d,0x84,
        0x90,0xd8,0xab,0x00,0x8c,0xbc,0xd3,0x0a,0xf7,0xe4,0x58,0x05,0xb8,0xb3,0x45,0x06,
        0xd0,0x2c,0x1e,0x8f,0xca,0x3f,0x0f,0x02,0xc1,0xaf,0xbd,0x03,0x01,0x13,0x8a,0x6b,
        0x3a,0x91,0x11,0x41,0x4f,0x67,0xdc,0xea,0x97,0xf2,0xcf,0xce,0xf0,0xb4,0xe6,0x73,
        0x96,0xac,0x74,0x22,0xe7,0xad,0x35,0x85,0xe2,0xf9,0x37,0xe8,0x1c,0x75,0xdf,0x6e,
        0x47,0xf1,0x1a,0x71,0x1d,0x29,0xc5,0x89,0x6f,0xb7,0x62,0x0e,0xaa,0x18,0xbe,0x1b,
        0xfc,0x56,0x3e,0x4b,0xc6,0xd2,0x79,0x20,0x9a,0xdb,0xc0,0xfe,0x78,0xcd,0x5a,0xf4,
        0x1f,0xdd,0xa8,0x33,0x88,0x07,0xc7,0x31,0xb1,0x12,0x10,0x59,0x27,0x80,0xec,0x5f,
        0x60,0x51,0x7f,0xa9,0x19,0xb5,0x4a,0x0d,0x2d,0xe5,0x7a,0x9f,0x93,0xc9,0x9c,0xef,
        0xa0,0xe0,0x3b,0x4d,0xae,0x2a,0xf5,0xb0,0xc8,0xeb,0xbb,0x3c,0x83,0x53,0x99,0x61,
        0x17,0x2b,0x04,0x7e,0xba,0x77,0xd6,0x26,0xe1,0x69,0x14,0x63,0x55,0x21,0x0c,0x7d
    };
    static constexpr uint8_t rcon[11] = {0x00,0x01,0x02,0x04,0x08,0x10,0x20,0x40,0x80,0x1b,0x36};

    const int nk = static_cast<int>(key_len / 4);
    const int nr = nk + 6;
    uint8_t rk[240]{};
    std::memcpy(rk, key, key_len);
    int bytes_gen = static_cast<int>(key_len);
    int rcon_i = 1;
    while (bytes_gen < (nr + 1) * 16) {
        uint8_t tmp[4];
        std::memcpy(tmp, rk + bytes_gen - 4, 4);
        if ((bytes_gen % static_cast<int>(key_len)) == 0) {
            uint8_t t = tmp[0];
            tmp[0] = sbox[tmp[1]] ^ rcon[rcon_i++];
            tmp[1] = sbox[tmp[2]];
            tmp[2] = sbox[tmp[3]];
            tmp[3] = sbox[t];
        } else if (nk == 8 && (bytes_gen % static_cast<int>(key_len)) == 16) {
            for (int c = 0; c < 4; ++c) tmp[c] = sbox[tmp[c]];
        }
        for (int c = 0; c < 4; ++c) {
            rk[bytes_gen + c] = rk[bytes_gen - static_cast<int>(key_len) + c] ^ tmp[c];
        }
        bytes_gen += 4;
    }

    auto gmul = [](uint8_t a, uint8_t b) -> uint8_t {
        uint8_t p = 0;
        for (int i = 0; i < 8; ++i) {
            if (b & 1) p ^= a;
            uint8_t hi = a & 0x80;
            a <<= 1;
            if (hi) a ^= 0x1b;
            b >>= 1;
        }
        return p;
    };

    out.resize(in_len);
    uint8_t prev[16];
    std::memcpy(prev, iv, 16);

    for (size_t off = 0; off < in_len; off += 16) {
        uint8_t st[16];
        std::memcpy(st, in + off, 16);
        for (int i = 0; i < 16; ++i) st[i] ^= rk[nr * 16 + i];

        for (int r = nr - 1; r >= 0; --r) {
            // InvShiftRows
            uint8_t t = st[13]; st[13] = st[9]; st[9] = st[5]; st[5] = st[1]; st[1] = t;
            std::swap(st[2], st[10]); std::swap(st[6], st[14]);
            t = st[3]; st[3] = st[7]; st[7] = st[11]; st[11] = st[15]; st[15] = t;
            // InvSubBytes
            for (int i = 0; i < 16; ++i) st[i] = inv_sbox[st[i]];
            // AddRoundKey
            for (int i = 0; i < 16; ++i) st[i] ^= rk[r * 16 + i];
            // InvMixColumns (all rounds except final r == 0)
            if (r > 0) {
                for (int c = 0; c < 4; ++c) {
                    uint8_t s0 = st[c * 4 + 0], s1 = st[c * 4 + 1], s2 = st[c * 4 + 2], s3 = st[c * 4 + 3];
                    st[c * 4 + 0] = gmul(s0, 0x0e) ^ gmul(s1, 0x0b) ^ gmul(s2, 0x0d) ^ gmul(s3, 0x09);
                    st[c * 4 + 1] = gmul(s0, 0x09) ^ gmul(s1, 0x0e) ^ gmul(s2, 0x0b) ^ gmul(s3, 0x0d);
                    st[c * 4 + 2] = gmul(s0, 0x0d) ^ gmul(s1, 0x09) ^ gmul(s2, 0x0e) ^ gmul(s3, 0x0b);
                    st[c * 4 + 3] = gmul(s0, 0x0b) ^ gmul(s1, 0x0d) ^ gmul(s2, 0x09) ^ gmul(s3, 0x0e);
                }
            }
        }
        for (int i = 0; i < 16; ++i) out[off + i] = st[i] ^ prev[i];
        std::memcpy(prev, in + off, 16);
    }

    if (strip_pkcs7) {
        const uint8_t pad = out.back();
        if (pad >= 1 && pad <= 16 && pad <= out.size()) {
            bool valid = true;
            for (size_t i = 0; i < pad; ++i) {
                if (out[out.size() - 1 - i] != pad) { valid = false; break; }
            }
            if (valid) out.resize(out.size() - pad);
        }
    }
    return true;
}

class PdfSecurityHandler {
public:
    enum class Cipher { None, RC4, AES128, AES256 };

    bool active = false;
    int encrypt_obj_num = 0;
    Cipher stream_cipher = Cipher::None;
    Cipher string_cipher = Cipher::None;
    std::vector<uint8_t> file_key;

    bool init_empty_password(const PdfValue& enc_dict, const std::string& file_id0,
                             int enc_obj_num, std::string* error_out) {
        active = false;
        encrypt_obj_num = enc_obj_num;
        file_key.clear();

        const PdfValue* filter = enc_dict.dict_get("Filter");
        if (!filter || !filter->is_name() || filter->str_val != "Standard") {
            if (error_out) *error_out = "Unsupported PDF encryption handler";
            return false;
        }

        const int V = enc_dict.dict_get("V") ? static_cast<int>(enc_dict.dict_get("V")->as_int(0)) : 0;
        const int R = enc_dict.dict_get("R") ? static_cast<int>(enc_dict.dict_get("R")->as_int(0)) : 0;
        const PdfValue* o_val = enc_dict.dict_get("O");
        const PdfValue* u_val = enc_dict.dict_get("U");
        const PdfValue* p_val = enc_dict.dict_get("P");
        if (!o_val || !o_val->is_string() || !u_val || !u_val->is_string() || !p_val || !p_val->is_num()) {
            if (error_out) *error_out = "Malformed PDF /Encrypt dictionary";
            return false;
        }

        const bool encrypt_metadata = !enc_dict.dict_get("EncryptMetadata") ||
                                      !enc_dict.dict_get("EncryptMetadata")->is_bool() ||
                                      enc_dict.dict_get("EncryptMetadata")->bool_val;

        // Standard PDF empty-password padding (ISO 32000-1 §7.6.3.3 Algorithm 2).
        static constexpr uint8_t kPad[32] = {
            0x28,0xBF,0x4E,0x5E,0x4E,0x75,0x8A,0x41,0x64,0x00,0x4E,0x56,0xFF,0xFA,0x01,0x08,
            0x2E,0x2E,0x00,0xB6,0xD0,0x68,0x3E,0x80,0x2F,0x0C,0xA9,0xFE,0x64,0x53,0x69,0x7A
        };

        auto resolve_cf_cipher = [&](const std::string& cf_name, int default_len_bits) -> std::pair<Cipher, int> {
            if (cf_name.empty() || cf_name == "Identity") return {Cipher::None, default_len_bits};
            const PdfValue* cf_dict = enc_dict.dict_get("CF");
            if (!cf_dict || !cf_dict->is_dict()) return {Cipher::RC4, default_len_bits};
            const PdfValue* entry = cf_dict->dict_get(cf_name);
            if (!entry || !entry->is_dict()) return {Cipher::RC4, default_len_bits};
            int len_bits = default_len_bits;
            if (const PdfValue* lv = entry->dict_get("Length"); lv && lv->is_int() && lv->int_val > 0) {
                // Spec allows Length in bytes (5..32) inside /CF, though some writers store bits (40..256).
                int raw_l = static_cast<int>(lv->int_val);
                len_bits = (raw_l <= 32) ? (raw_l * 8) : raw_l;
            }
            const PdfValue* cfm = entry->dict_get("CFM");
            if (!cfm || !cfm->is_name() || cfm->str_val == "None") return {Cipher::None, len_bits};
            if (cfm->str_val == "V2") return {Cipher::RC4, len_bits};
            if (cfm->str_val == "AESV2") return {Cipher::AES128, 128};
            if (cfm->str_val == "AESV3") return {Cipher::AES256, 256};
            return {Cipher::None, len_bits};
        };

        if ((V == 1 || V == 2 || V == 4) && (R == 2 || R == 3 || R == 4)) {
            if (o_val->str_val.size() < 32 || u_val->str_val.size() < 32) {
                if (error_out) *error_out = "Malformed PDF /O or /U entry";
                return false;
            }
            int key_bits = (R == 2) ? 40 : (enc_dict.dict_get("Length")
                ? static_cast<int>(enc_dict.dict_get("Length")->as_int(V == 4 ? 128 : 40))
                : (V == 4 ? 128 : 40));
            if (V == 4) {
                std::string stmf = (enc_dict.dict_get("StmF") && enc_dict.dict_get("StmF")->is_name())
                    ? enc_dict.dict_get("StmF")->str_val : "Identity";
                std::string strf = (enc_dict.dict_get("StrF") && enc_dict.dict_get("StrF")->is_name())
                    ? enc_dict.dict_get("StrF")->str_val : "Identity";
                auto [sc, sb] = resolve_cf_cipher(stmf, key_bits);
                auto [tc, tb] = resolve_cf_cipher(strf, key_bits);
                stream_cipher = sc;
                string_cipher = tc;
                if (sc != Cipher::None) key_bits = sb;
                else if (tc != Cipher::None) key_bits = tb;
            } else {
                stream_cipher = Cipher::RC4;
                string_cipher = Cipher::RC4;
            }

            const size_t key_len = static_cast<size_t>(std::clamp(key_bits / 8, 5, 16));
            std::vector<uint8_t> buf;
            buf.reserve(32 + 32 + 4 + file_id0.size() + 4);
            buf.insert(buf.end(), kPad, kPad + 32);
            buf.insert(buf.end(), reinterpret_cast<const uint8_t*>(o_val->str_val.data()),
                       reinterpret_cast<const uint8_t*>(o_val->str_val.data()) + 32);
            const uint32_t p32 = static_cast<uint32_t>(static_cast<int32_t>(p_val->as_int()));
            buf.push_back(static_cast<uint8_t>(p32 & 0xFF));
            buf.push_back(static_cast<uint8_t>((p32 >> 8) & 0xFF));
            buf.push_back(static_cast<uint8_t>((p32 >> 16) & 0xFF));
            buf.push_back(static_cast<uint8_t>((p32 >> 24) & 0xFF));
            buf.insert(buf.end(), reinterpret_cast<const uint8_t*>(file_id0.data()),
                       reinterpret_cast<const uint8_t*>(file_id0.data()) + file_id0.size());
            if (R >= 4 && !encrypt_metadata) {
                buf.insert(buf.end(), {0xFF, 0xFF, 0xFF, 0xFF});
            }

            auto digest = md5_digest(buf.data(), buf.size());
            if (R >= 3) {
                for (int i = 0; i < 50; ++i) {
                    digest = md5_digest(digest.data(), key_len);
                }
            }
            file_key.assign(digest.begin(), digest.begin() + key_len);

            // Verify empty user password against /U (Algorithms 4 and 5).
            bool verified = false;
            if (R == 2) {
                std::array<uint8_t, 32> test_u;
                std::memcpy(test_u.data(), kPad, 32);
                rc4_crypt(file_key.data(), file_key.size(), test_u.data(), 32);
                verified = (std::memcmp(test_u.data(), u_val->str_val.data(), 32) == 0);
            } else {
                std::vector<uint8_t> u_in(kPad, kPad + 32);
                u_in.insert(u_in.end(), reinterpret_cast<const uint8_t*>(file_id0.data()),
                            reinterpret_cast<const uint8_t*>(file_id0.data()) + file_id0.size());
                auto h = md5_digest(u_in.data(), u_in.size());
                std::vector<uint8_t> iter_key(key_len);
                for (int i = 0; i < 20; ++i) {
                    for (size_t j = 0; j < key_len; ++j) {
                        iter_key[j] = static_cast<uint8_t>(file_key[j] ^ static_cast<uint8_t>(i));
                    }
                    rc4_crypt(iter_key.data(), key_len, h.data(), 16);
                }
                verified = (std::memcmp(h.data(), u_val->str_val.data(), 16) == 0);
            }

            if (!verified) {
                file_key.clear();
                if (error_out) *error_out = "PDF requires a user password";
                return false;
            }
            active = true;
            return true;
        }

        if (V == 5 && R == 5) {
            const PdfValue* ue_val = enc_dict.dict_get("UE");
            if (u_val->str_val.size() < 48 || !ue_val || !ue_val->is_string() || ue_val->str_val.size() < 32) {
                if (error_out) *error_out = "Malformed PDF AES-256 /Encrypt dictionary";
                return false;
            }
            const auto* u_bytes = reinterpret_cast<const uint8_t*>(u_val->str_val.data());
            const auto hash_check = sha256_digest(u_bytes + 32, 8); // Empty password + U validation salt
            if (std::memcmp(hash_check.data(), u_bytes, 32) != 0) {
                if (error_out) *error_out = "PDF requires a user password";
                return false;
            }
            const auto wrap_key = sha256_digest(u_bytes + 40, 8); // Empty password + U key salt
            const uint8_t zero_iv[16] = {};
            std::vector<uint8_t> fk;
            if (!aes_cbc_decrypt(wrap_key.data(), 32, zero_iv,
                                 reinterpret_cast<const uint8_t*>(ue_val->str_val.data()), 32,
                                 fk, false) || fk.size() != 32) {
                if (error_out) *error_out = "Failed to unwrap PDF AES-256 key";
                return false;
            }
            file_key = std::move(fk);
            std::string stmf = (enc_dict.dict_get("StmF") && enc_dict.dict_get("StmF")->is_name())
                ? enc_dict.dict_get("StmF")->str_val : "Identity";
            std::string strf = (enc_dict.dict_get("StrF") && enc_dict.dict_get("StrF")->is_name())
                ? enc_dict.dict_get("StrF")->str_val : "Identity";
            stream_cipher = resolve_cf_cipher(stmf, 256).first;
            string_cipher = resolve_cf_cipher(strf, 256).first;
            active = true;
            return true;
        }

        if (error_out) *error_out = "Unsupported PDF encryption revision (V=" + std::to_string(V) + " R=" + std::to_string(R) + ")";
        return false;
    }

    bool decrypt_bytes(Cipher cipher, int obj_num, int obj_gen, std::vector<uint8_t>& data) const {
        if (!active || cipher == Cipher::None || data.empty()) return true;
        if (cipher == Cipher::AES256) {
            if (file_key.size() != 32 || data.size() < 16 || ((data.size() - 16) % 16) != 0) return false;
            if (data.size() == 16) { data.clear(); return true; }
            std::vector<uint8_t> plain;
            if (!aes_cbc_decrypt(file_key.data(), 32, data.data(), data.data() + 16, data.size() - 16, plain, true)) {
                return false;
            }
            data = std::move(plain);
            return true;
        }

        // Algorithm 1: per-object MD5 key derivation for RC4 / AES-128.
        std::vector<uint8_t> key_in = file_key;
        key_in.push_back(static_cast<uint8_t>(obj_num & 0xFF));
        key_in.push_back(static_cast<uint8_t>((obj_num >> 8) & 0xFF));
        key_in.push_back(static_cast<uint8_t>((obj_num >> 16) & 0xFF));
        key_in.push_back(static_cast<uint8_t>(obj_gen & 0xFF));
        key_in.push_back(static_cast<uint8_t>((obj_gen >> 8) & 0xFF));
        if (cipher == Cipher::AES128) {
            key_in.insert(key_in.end(), {'s', 'A', 'l', 'T'});
        }
        const auto obj_digest = md5_digest(key_in.data(), key_in.size());
        const size_t obj_key_len = std::min<size_t>(file_key.size() + 5, 16);

        if (cipher == Cipher::RC4) {
            rc4_crypt(obj_digest.data(), obj_key_len, data.data(), data.size());
            return true;
        }
        if (cipher == Cipher::AES128) {
            if (data.size() < 16 || ((data.size() - 16) % 16) != 0) return false;
            if (data.size() == 16) { data.clear(); return true; }
            std::vector<uint8_t> plain;
            if (!aes_cbc_decrypt(obj_digest.data(), 16, data.data(), data.data() + 16, data.size() - 16, plain, true)) {
                return false;
            }
            data = std::move(plain);
            return true;
        }
        return false;
    }

    void decrypt_strings_recursive(PdfValue& val, int obj_num, int obj_gen, int depth = 0) const {
        if (!active || string_cipher == Cipher::None || depth > MAX_PARSE_DEPTH) return;
        if (val.is_string() && !val.str_val.empty()) {
            std::vector<uint8_t> tmp(val.str_val.begin(), val.str_val.end());
            if (decrypt_bytes(string_cipher, obj_num, obj_gen, tmp)) {
                val.str_val.assign(reinterpret_cast<const char*>(tmp.data()), tmp.size());
            }
        } else if (val.is_array()) {
            for (auto& elem : val.array_val) {
                decrypt_strings_recursive(elem, obj_num, obj_gen, depth + 1);
            }
        } else if (val.is_dict()) {
            for (auto& [k, v] : val.dict_val) {
                decrypt_strings_recursive(v, obj_num, obj_gen, depth + 1);
            }
        }
    }
};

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
