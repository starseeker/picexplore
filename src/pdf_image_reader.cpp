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
#include <map>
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

bool decode_pdf_ccitt(const std::vector<uint8_t>& raw_ccitt,
                      int width, int height,
                      int k_param, bool black_is_1, bool end_of_line, bool encoded_byte_align,
                      bool invert_decode,
                      std::vector<uint8_t>& rgb_out,
                      const std::atomic<bool>* cancelled) {
    if (raw_ccitt.empty() || width <= 0 || height <= 0) return false;
    if (static_cast<uint64_t>(width) * height > MAX_DECODE_PIXELS) return false;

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
    // Always use MINISWHITE in the wrapper TIFF so libtiff consistently decodes
    // CCITT black runs as bit 1 and CCITT white runs as bit 0.
    const uint16_t photometric = PHOTOMETRIC_MINISWHITE;
    const bool has_t4_opts = (compression == COMPRESSION_CCITTFAX3);
    const uint16_t num_tags = has_t4_opts ? 10 : 9;
    const uint32_t ifd_offset = 8;
    const uint32_t strip_offset = ifd_offset + 2 + static_cast<uint32_t>(num_tags) * 12 + 4;

    tif_bytes.reserve(strip_offset + raw_ccitt.size());
    // TIFF header: "II", 42, IFD offset 8
    tif_bytes.push_back('I');
    tif_bytes.push_back('I');
    push16(42);
    push32(ifd_offset);

    // IFD entries MUST be in ascending tag order!
    push16(num_tags);
    push_tag(256, 4, 1, static_cast<uint32_t>(width));                  // ImageWidth
    push_tag(257, 4, 1, static_cast<uint32_t>(height));                 // ImageLength
    push_tag(258, 3, 1, 1);                                             // BitsPerSample = 1
    push_tag(259, 3, 1, compression);                                   // Compression
    push_tag(262, 3, 1, photometric);                                   // PhotometricInterpretation
    push_tag(266, 3, 1, 1);                                             // FillOrder = MSB2LSB
    push_tag(273, 4, 1, strip_offset);                                  // StripOffsets
    push_tag(278, 4, 1, static_cast<uint32_t>(height));                 // RowsPerStrip
    push_tag(279, 4, 1, static_cast<uint32_t>(raw_ccitt.size()));       // StripByteCounts
    if (has_t4_opts) {
        uint32_t t4 = 0;
        if (k_param > 0) t4 |= GROUP3OPT_2DENCODING;
        if (encoded_byte_align) t4 |= GROUP3OPT_FILLBITS;
        (void)end_of_line;
        push_tag(292, 4, 1, t4);                                        // T4Options
    }
    push32(0); // Next IFD = 0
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
    rgb_out.resize(static_cast<size_t>(width) * height * 3);

    for (int y = 0; y < height; ++y) {
        if (cancelled && cancelled->load(std::memory_order_relaxed)) {
            TIFFClose(tif);
            return false;
        }
        if (TIFFReadScanline(tif, row_buf.data(), static_cast<uint32_t>(y), 0) < 0) {
            // Fill remaining rows white on minor trailing CCITT truncation
            std::memset(rgb_out.data() + static_cast<size_t>(y) * width * 3, 255,
                        static_cast<size_t>(height - y) * width * 3);
            break;
        }
        uint8_t* dst = rgb_out.data() + static_cast<size_t>(y) * width * 3;
        for (int x = 0; x < width; ++x) {
            // With MINISWHITE: bit==1 is a CCITT black run, bit==0 is a CCITT white run.
            // PDF /BlackIs1 maps CCITT black -> sample 1 (true) or sample 0 (false, default).
            // PDF DeviceGray default /Decode [0 1] maps sample 0 -> black, sample 1 -> white;
            // /Decode [1 0] (invert_decode) flips that mapping.
            const bool ccitt_black = ((row_buf[static_cast<size_t>(x) >> 3] >> (7 - (x & 7))) & 1) != 0;
            const bool sample_bit = black_is_1 ? ccitt_black : !ccitt_black;
            const bool is_white = sample_bit ^ invert_decode;
            const uint8_t v = is_white ? 255 : 0;
            dst[x * 3 + 0] = v;
            dst[x * 3 + 1] = v;
            dst[x * 3 + 2] = v;
        }
    }

    TIFFClose(tif);
    return true;
}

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

bool decode_pdf_jpx(const uint8_t* data, size_t size,
                    std::vector<uint8_t>& rgb_out, int& out_w, int& out_h) {
    if (!data || size < 4) return false;

    OPJ_CODEC_FORMAT fmt = OPJ_CODEC_JP2;
    if (data[0] == 0xFF && data[1] == 0x4F && data[2] == 0xFF && data[3] == 0x51) {
        fmt = OPJ_CODEC_J2K;
    }

    OpjMemStream mem{data, size, 0};
    opj_stream_t* stream = opj_stream_default_create(OPJ_TRUE);
    if (!stream) return false;
    opj_stream_set_user_data(stream, &mem, nullptr);
    opj_stream_set_user_data_length(stream, static_cast<OPJ_UINT64>(size));
    opj_stream_set_read_function(stream, opj_mem_read);
    opj_stream_set_skip_function(stream, opj_mem_skip);
    opj_stream_set_seek_function(stream, opj_mem_seek);

    opj_codec_t* codec = opj_create_decompress(fmt);
    if (!codec) {
        opj_stream_destroy(stream);
        return false;
    }

    opj_dparameters_t params;
    opj_set_default_decoder_parameters(&params);
    if (!opj_setup_decoder(codec, &params)) {
        opj_destroy_codec(codec);
        opj_stream_destroy(stream);
        return false;
    }

    opj_image_t* img = nullptr;
    bool ok = opj_read_header(stream, codec, &img) &&
              opj_decode(codec, stream, img) &&
              opj_end_decompress(codec, stream);
    opj_destroy_codec(codec);
    opj_stream_destroy(stream);

    if (!ok || !img || img->numcomps < 1) {
        if (img) opj_image_destroy(img);
        return false;
    }

    const int w = static_cast<int>(img->comps[0].w);
    const int h = static_cast<int>(img->comps[0].h);
    if (w <= 0 || h <= 0 || static_cast<uint64_t>(w) * h > MAX_DECODE_PIXELS) {
        opj_image_destroy(img);
        return false;
    }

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

    opj_image_destroy(img);
    return true;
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
// PDF Document Reader (xref tables, xref streams, /ObjStm, page tree, XObjects)
// -----------------------------------------------------------------------------

class PdfDocumentReader {
public:
    struct XRefEntry {
        uint8_t type = 0; // 1 = uncompressed offset, 2 = compressed in ObjStm
        uint64_t field2 = 0; // byte offset (type 1) or objstm obj_num (type 2)
        int field3 = 0;      // generation (type 1) or index in objstm (type 2)
    };

    bool open(const std::string& path, std::string* error_out = nullptr) {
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
        file_size_ = static_cast<uint64_t>(end_pos);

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
            startxref = std::stoull(off_tok);
        } catch (...) {
            if (error_out) *error_out = "Invalid startxref offset";
            return false;
        }

        if (!load_xref_chain(startxref)) {
            if (error_out) *error_out = "Failed to parse PDF xref table";
            return false;
        }

        if (encrypted_) {
            if (error_out) *error_out = "Encrypted PDFs are not supported yet";
            return false;
        }

        return !root_ref_.is_null();
    }

    bool list_images(std::vector<PdfImageDescriptor>& out, int min_dim) {
        out.clear();
        PdfValue catalog;
        if (!resolve(root_ref_, catalog) || !catalog.is_dict()) return false;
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

        // Remove any image that is referenced as an /SMask of another image.
        if (!smask_objs.empty()) {
            out.erase(std::remove_if(out.begin(), out.end(), [&](const PdfImageDescriptor& d) {
                return smask_objs.count(d.obj_num) > 0;
            }), out.end());
        }
        return true;
    }

    bool probe_image_obj(int obj_num, PdfImageDescriptor& desc) {
        PdfValue obj;
        if (!get_object(obj_num, obj) || !obj.is_stream()) return false;
        return fill_image_descriptor(obj, obj_num, 0, desc);
    }

    bool get_native_image_stream(int obj_num, std::vector<uint8_t>& out_bytes,
                                 std::string& out_ext, int& out_w, int& out_h) {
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

        if (static_cast<uint64_t>(desc.width) * desc.height > MAX_DECODE_PIXELS) {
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
        return !xref_.empty();
    }

    bool parse_classic_xref(uint64_t abs_off, std::vector<uint64_t>& next_offsets) {
        // Read enough bytes to cover classic xref + trailer (grow if needed).
        size_t chunk_sz = static_cast<size_t>(std::min<uint64_t>(file_size_ - abs_off, 2ULL * 1024 * 1024));
        std::vector<uint8_t> buf;
        if (!read_file_slice(abs_off, chunk_sz, buf)) return false;

        PdfBufferParser p(buf.data(), buf.size());
        if (p.read_token() != "xref") return false;

        while (!p.eof()) {
            size_t saved = p.pos();
            std::string tok = p.read_token();
            if (tok == "trailer") {
                PdfValue trailer;
                if (!p.parse_value(trailer) || !trailer.is_dict()) return false;
                if (trailer.dict_get("Encrypt")) encrypted_ = true;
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
                std::string off_s = p.read_token();
                std::string gen_s = p.read_token();
                std::string flag_s = p.read_token();
                if (flag_s.empty()) return false;
                if (flag_s == "n") {
                    int obj_id = static_cast<int>(first_obj + i);
                    if (xref_.find(obj_id) == xref_.end()) {
                        XRefEntry e;
                        e.type = 1;
                        e.field2 = std::stoull(off_s);
                        e.field3 = std::stoi(gen_s);
                        xref_[obj_id] = e;
                    }
                }
            }
        }
        return false;
    }

    bool parse_xref_stream(uint64_t abs_off, std::vector<uint64_t>& next_offsets) {
        PdfValue xobj;
        if (!parse_indirect_object_at(abs_off, xobj) || !xobj.is_stream()) return false;

        if (xobj.dict_get("Encrypt")) encrypted_ = true;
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
                if (pos + static_cast<size_t>(entry_sz) > raw.size()) break;
                const uint8_t* ep = raw.data() + pos;
                pos += static_cast<size_t>(entry_sz);
                uint64_t type = (w1 == 0) ? 1 : read_be_uint(ep, w1);
                uint64_t f2 = (w2 == 0) ? 0 : read_be_uint(ep + w1, w2);
                uint64_t f3 = (w3 == 0) ? 0 : read_be_uint(ep + w1 + w2, w3);
                if (type == 1 || type == 2) {
                    int obj_id = static_cast<int>(first_obj + i);
                    if (xref_.find(obj_id) == xref_.end()) {
                        xref_[obj_id] = XRefEntry{static_cast<uint8_t>(type), f2, static_cast<int>(f3)};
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

        if (!p.parse_value(out)) return false;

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
        auto cached = objstm_cache_.find(objstm_num);
        if (cached != objstm_cache_.end()) {
            out_objs = cached->second;
            return true;
        }
        auto xit = xref_.find(objstm_num);
        if (xit == xref_.end() || xit->second.type != 1) return false;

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
        for (const auto& [oid, rel_off] : index_pairs) {
            if (first + rel_off >= raw.size()) continue;
            PdfBufferParser op(raw.data(), raw.size(), first + rel_off);
            PdfValue v;
            if (op.parse_value(v)) {
                parsed[oid] = std::move(v);
            }
        }

        objstm_cache_[objstm_num] = parsed;
        out_objs = std::move(parsed);
        return true;
    }

    bool get_object(int obj_num, PdfValue& out) {
        if (obj_num <= 0) return false;
        auto xit = xref_.find(obj_num);
        if (xit == xref_.end()) return false;
        if (xit->second.type == 1) {
            return parse_indirect_object_at(pdf_base_offset_ + xit->second.field2, out);
        }
        if (xit->second.type == 2) {
            int stm_id = static_cast<int>(xit->second.field2);
            auto cached = objstm_cache_.find(stm_id);
            if (cached == objstm_cache_.end()) {
                std::unordered_map<int, PdfValue> dummy;
                if (!load_obj_stream(stm_id, dummy)) return false;
                cached = objstm_cache_.find(stm_id);
                if (cached == objstm_cache_.end()) return false;
            }
            auto oit = cached->second.find(obj_num);
            if (oit == cached->second.end()) return false;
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

    bool read_raw_stream(const PdfValue& stm, std::vector<uint8_t>& out) {
        if (!stm.is_stream() || stm.stream_length > MAX_STREAM_READ_BYTES) return false;
        return read_file_slice(stm.stream_offset, static_cast<size_t>(stm.stream_length), out);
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
        if (filter.empty() || filter == "None" ||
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
        if (depth > MAX_PAGE_TREE_DEPTH) return;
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
                walk_page_tree(kid, cur_res, page_counter, depth + 1,
                               visited_nodes, seen_images, smask_objs, min_dim, out);
            }
        } else if (tname == "Page") {
            ++page_counter;
            std::unordered_set<int> visited_forms;
            walk_xobject_dict(cur_res, page_counter, 0,
                              visited_forms, seen_images, smask_objs, min_dim, out);
        }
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

    bool decode_stream_to_rgb(const PdfValue& obj, const PdfImageDescriptor& desc,
                              int target_w, int target_h,
                              std::vector<uint8_t>& rgb_out, int& out_w, int& out_h,
                              const std::atomic<bool>* cancelled) {
        std::vector<uint8_t> data;
        if (!read_raw_stream(obj, data)) return false;

        std::vector<std::string> filters;
        std::vector<PdfValue> parms;
        extract_filters(obj, filters, parms);
        const auto decode_arr = parse_decode_array(obj);
        const ColorSpaceInfo cs = parse_colorspace(obj.dict_get("ColorSpace"));

        // Run filter pipeline up to any image-specific terminal filter.
        size_t i = 0;
        for (; i < filters.size(); ++i) {
            const std::string& f = filters[i];
            if (f == "DCTDecode" || f == "DCT") {
                bool invert_cmyk_default = false;
                if (parms[i].is_dict()) {
                    // ColorTransform is handled automatically by libjpeg APP14 marker.
                }
                return decode_pdf_jpeg(data.data(), data.size(), target_w, target_h,
                                       invert_cmyk_default, decode_arr, rgb_out, out_w, out_h, cancelled);
            }
            if (f == "CCITTFaxDecode" || f == "CCF") {
                int k = 0;
                int cols = desc.width;
                int rows = desc.height;
                bool black_is_1 = false;
                bool eol = false;
                bool byte_align = false;
                if (parms[i].is_dict()) {
                    if (auto* v = parms[i].dict_get("K")) k = static_cast<int>(v->as_int(0));
                    if (auto* v = parms[i].dict_get("Columns")) cols = static_cast<int>(v->as_int(desc.width));
                    if (auto* v = parms[i].dict_get("Rows")) {
                        int rv = static_cast<int>(v->as_int(desc.height));
                        if (rv > 0) rows = rv;
                    }
                    if (auto* v = parms[i].dict_get("BlackIs1")) black_is_1 = v->bool_val;
                    if (auto* v = parms[i].dict_get("EndOfLine")) eol = v->bool_val;
                    if (auto* v = parms[i].dict_get("EncodedByteAlign")) byte_align = v->bool_val;
                }
                const bool invert_decode = (decode_arr.size() >= 2 && decode_arr[0] > decode_arr[1]);
                out_w = cols;
                out_h = rows;
                return decode_pdf_ccitt(data, cols, rows, k, black_is_1, eol, byte_align,
                                        invert_decode, rgb_out, cancelled);
            }
            if (f == "JPXDecode") {
#ifdef PICEXPLORE_HAVE_OPENJPEG
                return decode_pdf_jpx(data.data(), data.size(), rgb_out, out_w, out_h);
#else
                return false;
#endif
            }
            if (!apply_non_image_filter(f, parms[i], data)) return false;
        }

        // Convert uncompressed sample buffer (1/2/4/8/16 bpc) to 8-bit RGB.
        const int w = desc.width;
        const int h = desc.height;
        const int bpc = desc.bits_per_component;
        const int nc = cs.num_components;
        if (bpc != 1 && bpc != 2 && bpc != 4 && bpc != 8 && bpc != 16) return false;

        const size_t row_bytes = (static_cast<size_t>(w) * nc * bpc + 7) / 8;
        if (row_bytes == 0 || data.size() < row_bytes) return false;

        out_w = w;
        out_h = h;
        rgb_out.assign(static_cast<size_t>(w) * h * 3, 255);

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

        auto read_row_sample = [&](const uint8_t* row, int sample_idx) -> int {
            if (bpc == 8) return row[sample_idx];
            if (bpc == 16) {
                return (static_cast<int>(row[sample_idx * 2]) << 8) | row[sample_idx * 2 + 1];
            }
            const int bit_off = sample_idx * bpc;
            const int byte_idx = bit_off >> 3;
            const int shift = 8 - bpc - (bit_off & 7);
            return (row[byte_idx] >> shift) & ((1 << bpc) - 1);
        };

        const int avail_rows = std::min(h, static_cast<int>(data.size() / row_bytes));
        for (int y = 0; y < avail_rows; ++y) {
            if ((y & 63) == 0 && cancelled && cancelled->load(std::memory_order_relaxed)) {
                return false;
            }
            const uint8_t* row = data.data() + static_cast<size_t>(y) * row_bytes;
            uint8_t* dst = rgb_out.data() + static_cast<size_t>(y) * w * 3;

            for (int x = 0; x < w; ++x) {
                if (cs.kind == ColorSpaceInfo::Kind::Gray) {
                    uint8_t g = sample_to_u8(read_row_sample(row, x), 0);
                    dst[x * 3 + 0] = g;
                    dst[x * 3 + 1] = g;
                    dst[x * 3 + 2] = g;
                } else if (cs.kind == ColorSpaceInfo::Kind::RGB) {
                    dst[x * 3 + 0] = sample_to_u8(read_row_sample(row, x * 3 + 0), 0);
                    dst[x * 3 + 1] = sample_to_u8(read_row_sample(row, x * 3 + 1), 1);
                    dst[x * 3 + 2] = sample_to_u8(read_row_sample(row, x * 3 + 2), 2);
                } else if (cs.kind == ColorSpaceInfo::Kind::CMYK) {
                    int c = sample_to_u8(read_row_sample(row, x * 4 + 0), 0);
                    int m = sample_to_u8(read_row_sample(row, x * 4 + 1), 1);
                    int yv = sample_to_u8(read_row_sample(row, x * 4 + 2), 2);
                    int k = sample_to_u8(read_row_sample(row, x * 4 + 3), 3);
                    dst[x * 3 + 0] = static_cast<uint8_t>(((255 - c) * (255 - k)) / 255);
                    dst[x * 3 + 1] = static_cast<uint8_t>(((255 - m) * (255 - k)) / 255);
                    dst[x * 3 + 2] = static_cast<uint8_t>(((255 - yv) * (255 - k)) / 255);
                } else if (cs.kind == ColorSpaceInfo::Kind::Indexed) {
                    int idx = read_row_sample(row, x);
                    idx = std::clamp(idx, 0, cs.hival);
                    size_t poff = static_cast<size_t>(idx) * cs.base_components;
                    if (poff + static_cast<size_t>(cs.base_components) <= cs.palette.size()) {
                        if (cs.base_kind == ColorSpaceInfo::Kind::Gray) {
                            uint8_t g = cs.palette[poff];
                            dst[x * 3 + 0] = g;
                            dst[x * 3 + 1] = g;
                            dst[x * 3 + 2] = g;
                        } else if (cs.base_kind == ColorSpaceInfo::Kind::CMYK) {
                            int c = cs.palette[poff + 0];
                            int m = cs.palette[poff + 1];
                            int yv = cs.palette[poff + 2];
                            int k = cs.palette[poff + 3];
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
                    // Approximate CIE Lab -> sRGB
                    double L = (read_row_sample(row, x * 3 + 0) / static_cast<double>(max_sample)) * 100.0;
                    double a = (read_row_sample(row, x * 3 + 1) / static_cast<double>(max_sample)) * 255.0 - 128.0;
                    double b = (read_row_sample(row, x * 3 + 2) / static_cast<double>(max_sample)) * 255.0 - 128.0;
                    double fy = (L + 16.0) / 116.0;
                    double fx = a / 500.0 + fy;
                    double fz = fy - b / 200.0;
                    auto finv = [](double t) { return (t > 6.0 / 29.0) ? (t * t * t) : (3.0 * (6.0 / 29.0) * (6.0 / 29.0) * (t - 4.0 / 29.0)); };
                    double X = 0.95047 * finv(fx);
                    double Y = 1.00000 * finv(fy);
                    double Z = 1.08883 * finv(fz);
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
        return true;
    }

    std::ifstream file_;
    uint64_t file_size_ = 0;
    uint64_t pdf_base_offset_ = 0;
    bool encrypted_ = false;
    PdfValue root_ref_;
    std::unordered_map<int, XRefEntry> xref_;
    std::unordered_map<int, std::unordered_map<int, PdfValue>> objstm_cache_;
};

// -----------------------------------------------------------------------------
// Built-in MIT PdfImageProvider Implementation
// -----------------------------------------------------------------------------

class BuiltinPdfImageProvider final : public PdfImageProvider {
public:
    bool list_images(const std::string& pdf_path,
                     std::vector<PdfImageDescriptor>& out_images,
                     int min_dim,
                     std::string* error_out) const override {
        PdfDocumentReader reader;
        if (!reader.open(pdf_path, error_out)) return false;
        return reader.list_images(out_images, min_dim);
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
        if (!reader.open(pdf_path, &result.error)) return result;
        return reader.decode_image_obj(obj_num, target_w, target_h, cancelled);
    }

    PdfExtractedImage extract_image(const std::string& pdf_path,
                                    int obj_num,
                                    const std::atomic<bool>* cancelled) const override {
        PdfExtractedImage out;
        PdfDocumentReader reader;
        if (!reader.open(pdf_path, &out.error)) return out;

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
        if (!reader.open(pdf_path)) return false;

        // Native JPEG / JP2 streams hash their exact embedded compressed bytes so
        // identical JPEGs match standalone files on disk byte-for-byte!
        std::vector<uint8_t> native_bytes;
        std::string ext;
        int w = 0, h = 0;
        if (reader.get_native_image_stream(obj_num, native_bytes, ext, w, h)) {
            XXH128_hash_t digest = XXH3_128bits(native_bytes.data(), native_bytes.size());
            hash_out = format_xxh128_hex(digest);
            return true;
        }

        // For non-JPEG/non-JP2 streams (Flate, CCITT, SMask), hash decoded canonical RGB + dims.
        auto decoded = reader.decode_image_obj(obj_num, 0, 0, cancelled);
        if (!decoded) return false;

        XXH3_state_t* state = XXH3_createState();
        if (!state) return false;
        XXH3_128bits_reset(state);
        const char tag[8] = {'P','D','F','R','G','B','1','\0'};
        XXH3_128bits_update(state, tag, 8);
        uint32_t dims[2] = {static_cast<uint32_t>(decoded.width), static_cast<uint32_t>(decoded.height)};
        XXH3_128bits_update(state, dims, sizeof(dims));
        XXH3_128bits_update(state, decoded.rgb.data(), decoded.rgb.size());
        XXH128_hash_t digest = XXH3_128bits_digest(state);
        XXH3_freeState(state);

        hash_out = format_xxh128_hex(digest);
        return true;
    }
};

} // namespace

const PdfImageProvider& default_pdf_image_provider() {
    static const BuiltinPdfImageProvider instance;
    return instance;
}
