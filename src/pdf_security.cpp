#include "pdf_internal.h"

#include <algorithm>
#include <array>
#include <cstring>

namespace pdf_internal {

namespace {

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



} // namespace

bool PdfSecurityHandler::init_empty_password(const PdfValue& enc_dict, const std::string& file_id0,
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

bool PdfSecurityHandler::decrypt_bytes(Cipher cipher, int obj_num, int obj_gen, std::vector<uint8_t>& data) const {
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

void PdfSecurityHandler::decrypt_strings_recursive(PdfValue& val, int obj_num, int obj_gen, int depth) const {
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


} // namespace pdf_internal
