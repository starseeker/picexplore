#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <functional>
#include <locale>
#include <map>
#include <sstream>
#include <string>
#include <vector>
#include <xxhash.h>

namespace pdf_internal {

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
// Stream Filters & Image Codecs (implemented in pdf_filters.cpp)
// -----------------------------------------------------------------------------

bool decode_ascii_hex(const std::vector<uint8_t>& in, std::vector<uint8_t>& out);
bool decode_ascii85(const std::vector<uint8_t>& in, std::vector<uint8_t>& out);
bool decode_run_length(const std::vector<uint8_t>& in, std::vector<uint8_t>& out);
bool decode_flate(const std::vector<uint8_t>& in, std::vector<uint8_t>& out);
bool decode_lzw(const std::vector<uint8_t>& in, std::vector<uint8_t>& out, int early_change);
uint8_t paeth_predictor(int a, int b, int c);
bool apply_pdf_predictor(std::vector<uint8_t>& buf, int predictor, int colors, int bpc, int columns);

bool decode_pdf_jpeg(const uint8_t* data, size_t size,
                     int target_w, int target_h,
                     bool invert_cmyk_default,
                     const std::vector<double>& decode_arr,
                     std::vector<uint8_t>& rgb_out,
                     int& out_w, int& out_h,
                     const std::atomic<bool>* cancelled);

bool stream_pdf_jpeg_rows(const uint8_t* data, size_t size,
                          bool invert_cmyk_default,
                          const std::vector<double>& decode_arr,
                          int& out_w, int& out_h,
                          const std::function<bool(int y, const uint8_t* rgb_row)>& row_cb,
                          const std::atomic<bool>* cancelled);

bool stream_pdf_ccitt_rows(const std::vector<uint8_t>& raw_ccitt,
                           int width, int height,
                           int k_param, bool black_is_1, bool end_of_line, bool encoded_byte_align,
                           bool invert_decode,
                           const std::function<bool(int y, const uint8_t* rgb_row)>& row_cb,
                           const std::atomic<bool>* cancelled);

bool decode_pdf_ccitt(const std::vector<uint8_t>& raw_ccitt,
                      int width, int height,
                      int k_param, bool black_is_1, bool end_of_line, bool encoded_byte_align,
                      bool invert_decode,
                      int target_w, int target_h,
                      std::vector<uint8_t>& rgb_out,
                      int& out_w, int& out_h,
                      const std::atomic<bool>* cancelled);

#ifdef PICEXPLORE_HAVE_JBIG2
bool decode_pdf_jbig2(const uint8_t* data, size_t size,
                      const uint8_t* globals, size_t globals_size,
                      int width, int height, bool invert_decode,
                      int target_w, int target_h,
                      std::vector<uint8_t>& rgb_out, int& out_w, int& out_h,
                      const std::atomic<bool>* cancelled);

bool stream_pdf_jbig2_rows(const uint8_t* data, size_t size,
                           const uint8_t* globals, size_t globals_size,
                           int width, int height, bool invert_decode,
                           const std::function<bool(int y, const uint8_t* rgb_row)>& row_cb,
                           const std::atomic<bool>* cancelled);
#endif

#ifdef PICEXPLORE_HAVE_OPENJPEG
bool stream_pdf_jpx_rows(const uint8_t* data, size_t size,
                         int& out_w, int& out_h,
                         const std::function<bool(int y, const uint8_t* rgb_row)>& row_cb,
                         const std::atomic<bool>* cancelled);

bool decode_pdf_jpx(const uint8_t* data, size_t size,
                    int target_w, int target_h,
                    std::vector<uint8_t>& rgb_out, int& out_w, int& out_h,
                    const std::atomic<bool>* cancelled = nullptr);
#endif

bool encode_rgb_to_png(const uint8_t* rgb, int w, int h, std::vector<uint8_t>& out);
std::string format_xxh128_hex(const XXH128_hash_t& h);

// -----------------------------------------------------------------------------
// Standard PDF Security Handler (implemented in pdf_security.cpp)
// -----------------------------------------------------------------------------

class PdfSecurityHandler {
public:
    enum class Cipher { None, RC4, AES128, AES256 };

    bool active = false;
    int encrypt_obj_num = 0;
    Cipher stream_cipher = Cipher::None;
    Cipher string_cipher = Cipher::None;
    std::vector<uint8_t> file_key;

    bool init_empty_password(const PdfValue& enc_dict, const std::string& file_id0,
                             int enc_obj_num, std::string* error_out);
    bool decrypt_bytes(Cipher cipher, int obj_num, int obj_gen, std::vector<uint8_t>& data) const;
    void decrypt_strings_recursive(PdfValue& val, int obj_num, int obj_gen, int depth = 0) const;
};

} // namespace pdf_internal
