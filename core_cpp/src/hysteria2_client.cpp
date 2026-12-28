#include "hysteria2_client.hpp"
#include "traffic_probe.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <random>
#include <sstream>
#include <thread>

#if defined(__linux__) || defined(__OHOS__)
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <net/if.h>
#include <netdb.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

extern "C" {
#include "picoquic.h"
#include "picoquic_bbr.h"
#include "picoquic_utils.h"
#include "ptls_mbedtls.h"
}
#endif

namespace ncore {

namespace {

/* ---------------- RFC 7693 BLAKE2b-256 (for Salamander obfs) ---------------- */

constexpr uint64_t kBlake2bIV[8] = {
    0x6a09e667f3bcc908ULL, 0xbb67ae8584caa73bULL,
    0x3c6ef372fe94f82bULL, 0xa54ff53a5f1d36f1ULL,
    0x510e527fade682d1ULL, 0x9b05688c2b3e6c1fULL,
    0x1f83d9abfb41bd6bULL, 0x5be0cd19137e2179ULL,
};

constexpr uint8_t kBlake2bSigma[12][16] = {
    { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 },
    { 14, 10, 4, 8, 9, 15, 13, 6, 1, 12, 0, 2, 11, 7, 5, 3 },
    { 11, 8, 12, 0, 5, 2, 15, 13, 10, 14, 3, 6, 7, 1, 9, 4 },
    { 7, 9, 3, 1, 13, 12, 11, 14, 2, 6, 5, 10, 4, 0, 15, 8 },
    { 9, 0, 5, 7, 2, 4, 10, 15, 14, 1, 11, 12, 6, 8, 3, 13 },
    { 2, 12, 6, 10, 0, 11, 8, 3, 4, 13, 7, 5, 15, 14, 1, 9 },
    { 12, 5, 1, 15, 14, 13, 4, 10, 0, 7, 6, 3, 9, 2, 8, 11 },
    { 13, 11, 7, 14, 12, 1, 3, 9, 5, 0, 15, 4, 8, 6, 2, 10 },
    { 6, 15, 14, 9, 11, 3, 0, 8, 12, 2, 13, 7, 1, 4, 10, 5 },
    { 10, 2, 8, 4, 7, 6, 1, 5, 15, 11, 9, 14, 3, 12, 13, 0 },
    { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 },
    { 14, 10, 4, 8, 9, 15, 13, 6, 1, 12, 0, 2, 11, 7, 5, 3 },
};

inline uint64_t rotr64(uint64_t x, unsigned n) { return (x >> n) | (x << (64 - n)); }

inline uint64_t loadLE64(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= static_cast<uint64_t>(p[i]) << (8 * i);
    return v;
}

inline void storeLE64(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; ++i) p[i] = static_cast<uint8_t>((v >> (8 * i)) & 0xFF);
}

void blake2bCompress(uint64_t h[8], const uint8_t block[128], uint64_t t0, uint64_t t1, bool last) {
    uint64_t v[16], m[16];
    for (int i = 0; i < 8; ++i) {
        v[i] = h[i];
        v[i + 8] = kBlake2bIV[i];
    }
    v[12] ^= t0;
    v[13] ^= t1;
    if (last) v[14] = ~v[14];
    for (int i = 0; i < 16; ++i) m[i] = loadLE64(block + i * 8);

    auto G = [&](int a, int b, int c, int d, uint64_t x, uint64_t y) {
        v[a] = v[a] + v[b] + x;
        v[d] = rotr64(v[d] ^ v[a], 32);
        v[c] = v[c] + v[d];
        v[b] = rotr64(v[b] ^ v[c], 24);
        v[a] = v[a] + v[b] + y;
        v[d] = rotr64(v[d] ^ v[a], 16);
        v[c] = v[c] + v[d];
        v[b] = rotr64(v[b] ^ v[c], 63);
    };
    for (int r = 0; r < 12; ++r) {
        const uint8_t *s = kBlake2bSigma[r];
        G(0, 4, 8, 12, m[s[0]], m[s[1]]);
        G(1, 5, 9, 13, m[s[2]], m[s[3]]);
        G(2, 6, 10, 14, m[s[4]], m[s[5]]);
        G(3, 7, 11, 15, m[s[6]], m[s[7]]);
        G(0, 5, 10, 15, m[s[8]], m[s[9]]);
        G(1, 6, 11, 12, m[s[10]], m[s[11]]);
        G(2, 7, 8, 13, m[s[12]], m[s[13]]);
        G(3, 4, 9, 14, m[s[14]], m[s[15]]);
    }
    for (int i = 0; i < 8; ++i) h[i] ^= v[i] ^ v[i + 8];
}

/* ---------------- Compact RFC 7541 Huffman decoder ---------------- */

struct HuffSym { uint32_t code; uint8_t bits; };
constexpr HuffSym kHuffTable[256] = {
    {0x1ff8,13},{0x7fffd8,23},{0xfffffe2,28},{0xfffffe3,28},{0xfffffe4,28},{0xfffffe5,28},{0xfffffe6,28},{0xfffffe7,28},
    {0xfffffe8,28},{0xffffea,24},{0x3ffffffc,30},{0xfffffe9,28},{0xfffffea,28},{0x3ffffffd,30},{0xfffffeb,28},{0xfffffec,28},
    {0xfffffed,28},{0xfffffee,28},{0xfffffef,28},{0xffffff0,28},{0xffffff1,28},{0xffffff2,28},{0x3ffffffe,30},{0xffffff3,28},
    {0xffffff4,28},{0xffffff5,28},{0xffffff6,28},{0xffffff7,28},{0xffffff8,28},{0xffffff9,28},{0xffffffa,28},{0xffffffb,28},
    {0x14,6},{0x3f8,10},{0x3f9,10},{0xffa,12},{0x1ff9,13},{0x15,6},{0xf8,8},{0x7fa,11},
    {0x3fa,10},{0x3fb,10},{0xf9,8},{0x7fb,11},{0xfa,8},{0x16,6},{0x17,6},{0x18,6},
    {0x0,5},{0x1,5},{0x2,5},{0x19,6},{0x1a,6},{0x1b,6},{0x1c,6},{0x1d,6},
    {0x1e,6},{0x1f,6},{0x5c,7},{0xfb,8},{0x7ffc,15},{0x20,6},{0xffb,12},{0x3fc,10},
    {0x1ffa,13},{0x21,6},{0x5d,7},{0x5e,7},{0x5f,7},{0x60,7},{0x61,7},{0x62,7},
    {0x63,7},{0x64,7},{0x65,7},{0x66,7},{0x67,7},{0x68,7},{0x69,7},{0x6a,7},
    {0x6b,7},{0x6c,7},{0x6d,7},{0x6e,7},{0x6f,7},{0x70,7},{0x71,7},{0x72,7},
    {0xfc,8},{0x73,7},{0xfd,8},{0x1ffb,13},{0x7fff0,19},{0x1ffc,13},{0x3ffc,14},{0x22,6},
    {0x7ffd,15},{0x3,5},{0x23,6},{0x4,5},{0x24,6},{0x5,5},{0x25,6},{0x26,6},
    {0x27,6},{0x6,5},{0x74,7},{0x75,7},{0x28,6},{0x29,6},{0x2a,6},{0x7,5},
    {0x2b,6},{0x76,7},{0x2c,6},{0x8,5},{0x9,5},{0x2d,6},{0x77,7},{0x78,7},
    {0x79,7},{0x7a,7},{0x7b,7},{0x7ffe,15},{0x7fc,11},{0x3ffd,14},{0x1ffd,13},{0xffffffc,28},
    {0xfffe6,20},{0x3fffd2,22},{0xfffe7,20},{0xfffe8,20},{0x3fffd3,22},{0x3fffd4,22},{0x3fffd5,22},{0x7fffd9,23},
    {0x3fffd6,22},{0x7fffda,23},{0x7fffdb,23},{0x7fffdc,23},{0x7fffdd,23},{0x7fffde,23},{0xffffeb,24},{0x7fffdf,23},
    {0xffffec,24},{0xffffed,24},{0x3fffd7,22},{0x7fffe0,23},{0xffffee,24},{0x7fffe1,23},{0x7fffe2,23},{0x7fffe3,23},
    {0x7fffe4,23},{0x1fffdc,21},{0x3fffd8,22},{0x7fffe5,23},{0x3fffd9,22},{0x7fffe6,23},{0x7fffe7,23},{0xffffef,24},
    {0x3fffda,22},{0x1fffdd,21},{0xfffe9,20},{0x3fffdb,22},{0x3fffdc,22},{0x7fffe8,23},{0x7fffe9,23},{0x1fffde,21},
    {0x7fffea,23},{0x3fffdd,22},{0x3fffde,22},{0xfffff0,24},{0x1fffdf,21},{0x3fffdf,22},{0x7fffeb,23},{0x7fffec,23},
    {0x1fffe0,21},{0x1fffe1,21},{0x3fffe0,22},{0x1fffe2,21},{0x7fffed,23},{0x3fffe1,22},{0x7fffee,23},{0x7fffef,23},
    {0xfffea,20},{0x3fffe2,22},{0x3fffe3,22},{0x3fffe4,22},{0x7ffff0,23},{0x3fffe5,22},{0x3fffe6,22},{0x7ffff1,23},
    {0x3ffffe0,26},{0x3ffffe1,26},{0xfffeb,20},{0x7fff1,19},{0x3fffe7,22},{0x7ffff2,23},{0x3fffe8,22},{0x1ffffec,25},
    {0x3ffffe2,26},{0x3ffffe3,26},{0x3ffffe4,26},{0x7ffffde,27},{0x7ffffdf,27},{0x3ffffe5,26},{0xfffff1,24},{0x1ffffed,25},
    {0x7fff2,19},{0x1fffe3,21},{0x3ffffe6,26},{0x7ffffe0,27},{0x7ffffe1,27},{0x3ffffe7,26},{0x7ffffe2,27},{0xfffff2,24},
    {0x1fffe4,21},{0x1fffe5,21},{0x3ffffe8,26},{0x3ffffe9,26},{0xffffffd,28},{0x7ffffe3,27},{0x7ffffe4,27},{0x7ffffe5,27},
    {0xfffec,20},{0xfffff3,24},{0xfffed,20},{0x1fffe6,21},{0x3fffe9,22},{0x1fffe7,21},{0x1fffe8,21},{0x7ffff3,23},
    {0x3fffea,22},{0x3fffeb,22},{0x1ffffee,25},{0x1ffffef,25},{0xfffff4,24},{0xfffff5,24},{0x3ffffea,26},{0x7ffff4,23},
    {0x3ffffeb,26},{0x7ffffe6,27},{0x3ffffec,26},{0x3ffffed,26},{0x7ffffe7,27},{0x7ffffe8,27},{0x7ffffe9,27},{0x7ffffea,27},
    {0x7ffffeb,27},{0xffffffe,28},{0x7ffffec,27},{0x7ffffed,27},{0x7ffffee,27},{0x7ffffef,27},{0x7fffff0,27},{0x3ffffee,26},
};

bool readQpackInt(const uint8_t *data, size_t len, size_t &off, unsigned prefixBits, uint64_t &val) {
    if (off >= len) return false;
    const uint64_t mask = (1ULL << prefixBits) - 1;
    val = data[off++] & mask;
    if (val < mask) return true;
    unsigned shift = 0;
    while (off < len) {
        uint8_t b = data[off++];
        val += static_cast<uint64_t>(b & 0x7F) << shift;
        if ((b & 0x80) == 0) return true;
        shift += 7;
        if (shift > 56) return false;
    }
    return false;
}

void appendQpackInt(std::vector<uint8_t> &out, uint8_t firstBits, unsigned prefixBits, uint64_t val) {
    const uint64_t mask = (1ULL << prefixBits) - 1;
    if (val < mask) {
        out.push_back(static_cast<uint8_t>(firstBits | val));
        return;
    }
    out.push_back(static_cast<uint8_t>(firstBits | mask));
    val -= mask;
    while (val >= 128) {
        out.push_back(static_cast<uint8_t>((val & 0x7F) | 0x80));
        val >>= 7;
    }
    out.push_back(static_cast<uint8_t>(val));
}

bool readQpackStr(const uint8_t *data, size_t len, size_t &off, std::string &out) {
    if (off >= len) return false;
    const bool huff = (data[off] & 0x80) != 0;
    uint64_t slen = 0;
    if (!readQpackInt(data, len, off, 7, slen) || off + slen > len) return false;
    if (huff) {
        if (!hy2DecodeHuffman(data + off, static_cast<size_t>(slen), out)) return false;
    } else {
        out.assign(reinterpret_cast<const char *>(data + off), static_cast<size_t>(slen));
    }
    off += static_cast<size_t>(slen);
    return true;
}

bool readQpackNameStr(const uint8_t *data, size_t len, size_t &off, std::string &out) {
    if (off >= len) return false;
    const bool huff = (data[off] & 0x08) != 0;
    uint64_t slen = 0;
    if (!readQpackInt(data, len, off, 3, slen) || off + slen > len) return false;
    if (huff) {
        if (!hy2DecodeHuffman(data + off, static_cast<size_t>(slen), out)) return false;
    } else {
        out.assign(reinterpret_cast<const char *>(data + off), static_cast<size_t>(slen));
    }
    off += static_cast<size_t>(slen);
    return true;
}

std::string randomAscii(size_t minLen, size_t maxLen) {
    static const char kChars[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    std::random_device rd;
    std::mt19937 gen(rd());
    std::uniform_int_distribution<size_t> lenDist(minLen, maxLen);
    std::uniform_int_distribution<size_t> chDist(0, sizeof(kChars) - 2);
    size_t n = lenDist(gen);
    std::string s;
    s.reserve(n);
    for (size_t i = 0; i < n; ++i) s.push_back(kChars[chDist(gen)]);
    return s;
}

std::string toLowerAscii(std::string s) {
    for (char &c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

/* Partial static QPACK table entries relevant to Hysteria2 auth response. */
const char *qpackStaticName(uint64_t idx) {
    switch (idx) {
        case 0: return ":authority";
        case 1: return ":path";
        case 24: case 25: case 26: case 27: case 28: case 29: case 63: case 64: case 65:
        case 66: case 67: case 68: case 69: case 70: case 71: return ":status";
        default: return "";
    }
}

int qpackStaticStatus(uint64_t idx) {
    switch (idx) {
        case 24: return 103;
        case 25: return 200;
        case 26: return 304;
        case 27: return 404;
        case 28: return 503;
        case 63: return 100;
        case 64: return 204;
        case 65: return 206;
        case 66: return 302;
        case 67: return 400;
        case 68: return 403;
        case 69: return 421;
        case 70: return 425;
        case 71: return 500;
        default: return -1;
    }
}

} // namespace

/* ---------------- Pure wire helpers implementation ---------------- */

void hy2Blake2b256(const uint8_t *data, size_t len, uint8_t out[32]) {
    uint64_t h[8];
    std::memcpy(h, kBlake2bIV, sizeof(h));
    // Parameter block: digest length = 32, fanout = 1, depth = 1
    h[0] ^= 0x01010020ULL;

    size_t off = 0;
    uint64_t t = 0;
    while (len - off > 128) {
        t += 128;
        blake2bCompress(h, data + off, t, 0, false);
        off += 128;
    }
    uint8_t lastBlock[128]{};
    const size_t rem = len - off;
    if (rem > 0) std::memcpy(lastBlock, data + off, rem);
    t += rem;
    blake2bCompress(h, lastBlock, t, 0, true);
    for (int i = 0; i < 4; ++i) storeLE64(out + i * 8, h[i]);
}

void hy2SalamanderEncode(const std::string &password,
                         const uint8_t salt[8],
                         const uint8_t *plain,
                         size_t len,
                         std::vector<uint8_t> &out) {
    std::vector<uint8_t> keyInput;
    keyInput.reserve(password.size() + 8);
    keyInput.insert(keyInput.end(), password.begin(), password.end());
    keyInput.insert(keyInput.end(), salt, salt + 8);
    uint8_t hash[32];
    hy2Blake2b256(keyInput.data(), keyInput.size(), hash);

    out.resize(8 + len);
    std::memcpy(out.data(), salt, 8);
    for (size_t i = 0; i < len; ++i) {
        out[8 + i] = static_cast<uint8_t>(plain[i] ^ hash[i & 31]);
    }
}

bool hy2SalamanderDecode(const std::string &password,
                         const uint8_t *obf,
                         size_t len,
                         std::vector<uint8_t> &plainOut) {
    if (len <= 8) return false;
    std::vector<uint8_t> keyInput;
    keyInput.reserve(password.size() + 8);
    keyInput.insert(keyInput.end(), password.begin(), password.end());
    keyInput.insert(keyInput.end(), obf, obf + 8);
    uint8_t hash[32];
    hy2Blake2b256(keyInput.data(), keyInput.size(), hash);

    const size_t plen = len - 8;
    plainOut.resize(plen);
    for (size_t i = 0; i < plen; ++i) {
        plainOut[i] = static_cast<uint8_t>(obf[8 + i] ^ hash[i & 31]);
    }
    return true;
}

void hy2AppendVarint(std::vector<uint8_t> &out, uint64_t val) {
    if (val <= 63) {
        out.push_back(static_cast<uint8_t>(val));
    } else if (val <= 16383) {
        out.push_back(static_cast<uint8_t>(0x40 | ((val >> 8) & 0x3F)));
        out.push_back(static_cast<uint8_t>(val & 0xFF));
    } else if (val <= 1073741823ULL) {
        out.push_back(static_cast<uint8_t>(0x80 | ((val >> 24) & 0x3F)));
        out.push_back(static_cast<uint8_t>((val >> 16) & 0xFF));
        out.push_back(static_cast<uint8_t>((val >> 8) & 0xFF));
        out.push_back(static_cast<uint8_t>(val & 0xFF));
    } else {
        out.push_back(static_cast<uint8_t>(0xC0 | ((val >> 56) & 0x3F)));
        for (int shift = 48; shift >= 0; shift -= 8) {
            out.push_back(static_cast<uint8_t>((val >> shift) & 0xFF));
        }
    }
}

bool hy2ReadVarint(const uint8_t *data, size_t len, size_t &off, uint64_t &val) {
    if (off >= len) return false;
    uint8_t first = data[off];
    size_t n = 1U << (first >> 6);
    if (off + n > len) return false;
    uint64_t v = first & 0x3F;
    for (size_t i = 1; i < n; ++i) {
        v = (v << 8) | data[off + i];
    }
    off += n;
    val = v;
    return true;
}

bool hy2DecodeHuffman(const uint8_t *src, size_t len, std::string &out) {
    out.clear();
    uint64_t acc = 0;
    unsigned bits = 0;
    for (size_t i = 0; i < len; ++i) {
        acc = (acc << 8) | src[i];
        bits += 8;
        while (bits >= 5) {
            bool matched = false;
            for (int sym = 0; sym < 256; ++sym) {
                const uint8_t b = kHuffTable[sym].bits;
                if (b <= bits) {
                    const uint32_t top = static_cast<uint32_t>((acc >> (bits - b)) & ((1ULL << b) - 1));
                    if (top == kHuffTable[sym].code) {
                        out.push_back(static_cast<char>(sym));
                        bits -= b;
                        acc &= (bits == 0) ? 0 : ((1ULL << bits) - 1);
                        matched = true;
                        break;
                    }
                }
            }
            if (!matched) {
                if (bits >= 30) return false;
                break;
            }
        }
    }
    // Remaining bits must be valid EOS prefix (all 1s) and <= 7 bits.
    if (bits > 7) return false;
    if (bits > 0 && acc != ((1ULL << bits) - 1)) return false;
    return true;
}

void hy2BuildAuthHeadersFrame(const std::string &password,
                              uint64_t ccRxBytesPerSec,
                              const std::string &padding,
                              std::vector<uint8_t> &out) {
    std::vector<uint8_t> qpack;
    // QPACK prefix: Required Insert Count = 0, Base = 0
    qpack.push_back(0x00);
    qpack.push_back(0x00);

    // :method: POST (static idx 20)
    qpack.push_back(static_cast<uint8_t>(0xC0 | 20));
    // :scheme: https (static idx 23)
    qpack.push_back(static_cast<uint8_t>(0xC0 | 23));
    // :authority: hysteria (static name ref idx 0)
    appendQpackInt(qpack, 0x50, 4, 0);
    const std::string auth = "hysteria";
    appendQpackInt(qpack, 0x00, 7, auth.size());
    qpack.insert(qpack.end(), auth.begin(), auth.end());
    // :path: /auth (static name ref idx 1)
    appendQpackInt(qpack, 0x50, 4, 1);
    const std::string path = "/auth";
    appendQpackInt(qpack, 0x00, 7, path.size());
    qpack.insert(qpack.end(), path.begin(), path.end());

    auto addLitHeader = [&](const std::string &name, const std::string &val) {
        // Literal Field Line with Literal Name: 001 N(0) H(0) NameLen(3+)
        appendQpackInt(qpack, 0x20, 3, name.size());
        qpack.insert(qpack.end(), name.begin(), name.end());
        appendQpackInt(qpack, 0x00, 7, val.size());
        qpack.insert(qpack.end(), val.begin(), val.end());
    };
    addLitHeader("hysteria-auth", password);
    addLitHeader("hysteria-cc-rx", std::to_string(ccRxBytesPerSec));
    if (!padding.empty()) {
        addLitHeader("hysteria-padding", padding);
    }

    out.clear();
    hy2AppendVarint(out, 0x01); // HTTP/3 HEADERS frame type
    hy2AppendVarint(out, qpack.size());
    out.insert(out.end(), qpack.begin(), qpack.end());
}

int hy2ParseAuthResponseStatus(const uint8_t *data, size_t len, bool &udpSupportedOut) {
    size_t off = 0;
    while (off < len) {
        uint64_t ftype = 0, flen = 0;
        if (!hy2ReadVarint(data, len, off, ftype)) return -1;
        if (!hy2ReadVarint(data, len, off, flen)) return -1;
        if (off + flen > len) return -1;
        if (ftype == 0x01) { // HEADERS
            const uint8_t *h = data + off;
            const size_t hlen = static_cast<size_t>(flen);
            size_t hoff = 0;
            uint64_t ric = 0, deltaBase = 0;
            if (!readQpackInt(h, hlen, hoff, 8, ric)) return -1;
            if (!readQpackInt(h, hlen, hoff, 7, deltaBase)) return -1;

            int status = -1;
            udpSupportedOut = true;
            while (hoff < hlen) {
                uint8_t b = h[hoff];
                if ((b & 0x80) != 0) {
                    // Indexed field line: 1 T idx(6+)
                    bool isStatic = (b & 0x40) != 0;
                    uint64_t idx = 0;
                    if (!readQpackInt(h, hlen, hoff, 6, idx)) break;
                    if (isStatic) {
                        int st = qpackStaticStatus(idx);
                        if (st >= 0) status = st;
                    }
                } else if ((b & 0x40) != 0) {
                    // Literal with name ref: 01 N T idx(4+)
                    bool isStatic = (b & 0x10) != 0;
                    uint64_t idx = 0;
                    if (!readQpackInt(h, hlen, hoff, 4, idx)) break;
                    std::string val;
                    if (!readQpackStr(h, hlen, hoff, val)) break;
                    if (isStatic && std::strcmp(qpackStaticName(idx), ":status") == 0) {
                        status = std::atoi(val.c_str());
                    }
                } else if ((b & 0x20) != 0) {
                    // Literal with literal name: 001 N H nameLen(3+)
                    std::string name, val;
                    if (!readQpackNameStr(h, hlen, hoff, name)) break;
                    if (!readQpackStr(h, hlen, hoff, val)) break;
                    name = toLowerAscii(std::move(name));
                    if (name == ":status") {
                        status = std::atoi(val.c_str());
                    } else if (name == "hysteria-udp") {
                        std::string lv = toLowerAscii(val);
                        udpSupportedOut = (lv == "true" || lv == "1");
                    }
                } else {
                    // Post-base indexed / literal — unused when dynamic table capacity = 0
                    break;
                }
            }
            return status;
        }
        off += static_cast<size_t>(flen);
    }
    return -1;
}

std::string hy2FormatTargetAddr(const TargetAddr &dst) {
    if (dst.type == TargetAddr::Type::Domain) {
        return dst.host + ":" + std::to_string(dst.port);
    }
    if (dst.type == TargetAddr::Type::IPv4) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%u.%u.%u.%u:%u",
                      dst.ip[0], dst.ip[1], dst.ip[2], dst.ip[3], dst.port);
        return buf;
    }
#if defined(__linux__) || defined(__OHOS__)
    char ip6[INET6_ADDRSTRLEN]{};
    ::inet_ntop(AF_INET6, dst.ip, ip6, sizeof(ip6));
    return std::string("[") + ip6 + "]:" + std::to_string(dst.port);
#else
    return "[::1]:" + std::to_string(dst.port);
#endif
}

void hy2BuildTcpRequest(const std::string &addr,
                        const std::string &padding,
                        std::vector<uint8_t> &out) {
    out.clear();
    hy2AppendVarint(out, 0x401);
    hy2AppendVarint(out, addr.size());
    out.insert(out.end(), addr.begin(), addr.end());
    hy2AppendVarint(out, padding.size());
    out.insert(out.end(), padding.begin(), padding.end());
}

int hy2ParseTcpResponse(const uint8_t *data, size_t len, size_t &consumedOut, std::string &msgOut) {
    consumedOut = 0;
    msgOut.clear();
    if (len < 1) return 0;
    const uint8_t status = data[0];
    size_t off = 1;
    uint64_t msgLen = 0;
    if (!hy2ReadVarint(data, len, off, msgLen)) return 0;
    if (off + msgLen > len) return 0;
    msgOut.assign(reinterpret_cast<const char *>(data + off), static_cast<size_t>(msgLen));
    off += static_cast<size_t>(msgLen);
    uint64_t padLen = 0;
    if (!hy2ReadVarint(data, len, off, padLen)) return 0;
    if (off + padLen > len) return 0;
    off += static_cast<size_t>(padLen);
    consumedOut = off;
    return (status == 0x00) ? 1 : -1;
}

void hy2EncodeUdpMessage(const Hy2UdpFrame &f, std::vector<uint8_t> &out) {
    out.clear();
    out.reserve(8 + 2 + f.addr.size() + f.payload.size());
    out.push_back(static_cast<uint8_t>((f.sessionId >> 24) & 0xFF));
    out.push_back(static_cast<uint8_t>((f.sessionId >> 16) & 0xFF));
    out.push_back(static_cast<uint8_t>((f.sessionId >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>(f.sessionId & 0xFF));
    out.push_back(static_cast<uint8_t>((f.packetId >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>(f.packetId & 0xFF));
    out.push_back(f.fragId);
    out.push_back(f.fragCount);
    hy2AppendVarint(out, f.addr.size());
    out.insert(out.end(), f.addr.begin(), f.addr.end());
    out.insert(out.end(), f.payload.begin(), f.payload.end());
}

bool hy2DecodeUdpMessage(const uint8_t *data, size_t len, Hy2UdpFrame &out) {
    if (len < 9) return false;
    out.sessionId = (static_cast<uint32_t>(data[0]) << 24) |
                    (static_cast<uint32_t>(data[1]) << 16) |
                    (static_cast<uint32_t>(data[2]) << 8) |
                    static_cast<uint32_t>(data[3]);
    out.packetId = static_cast<uint16_t>((static_cast<uint16_t>(data[4]) << 8) | data[5]);
    out.fragId = data[6];
    out.fragCount = data[7];
    size_t off = 8;
    uint64_t addrLen = 0;
    if (!hy2ReadVarint(data, len, off, addrLen)) return false;
    if (off + addrLen > len) return false;
    out.addr.assign(reinterpret_cast<const char *>(data + off), static_cast<size_t>(addrLen));
    off += static_cast<size_t>(addrLen);
    out.payload.assign(data + off, data + len);
    return true;
}

/* ---------------- Multiplexed picoquic Hysteria2 client ---------------- */

#if defined(__linux__) || defined(__OHOS__)

struct Hysteria2Client::Impl {
    struct StreamState {
        uint64_t streamId = UINT64_MAX;
        std::string targetAddr;
        std::atomic<bool> closed{false};
        std::atomic<bool> finSent{false};
        std::atomic<bool> respParsed{false};
        std::atomic<int> respResult{0}; // 0=pending, 1=ok, -1=err
        std::string respErr;
        std::vector<uint8_t> respBuf;

        std::mutex mu;
        std::condition_variable cv;
        std::deque<std::vector<uint8_t>> rxQueue;
        std::deque<std::vector<uint8_t>> txQueue;
        bool txFinPending = false;
        size_t txFrontOff = 0;
    };

    struct UdpReasm {
        uint8_t count = 0;
        uint8_t got = 0;
        std::chrono::steady_clock::time_point ts;
        std::vector<std::vector<uint8_t>> frags;
    };

    struct UdpState {
        uint32_t sessionId = 0;
        std::atomic<bool> closed{false};
        std::mutex mu;
        std::condition_variable cv;
        std::deque<std::vector<uint8_t>> rxQueue;
        std::map<uint16_t, UdpReasm> reasm;
    };

    struct TcpHandleImpl : public Hy2StreamHandle {
        Impl *impl = nullptr;
        std::shared_ptr<StreamState> st;

        bool write(const uint8_t *data, size_t len) override {
            if (!st || st->closed.load() || len == 0) return !st->closed.load();
            {
                std::lock_guard<std::mutex> lk(st->mu);
                if (st->closed.load()) return false;
                st->txQueue.emplace_back(data, data + len);
            }
            impl->enqueueWakeStream(st->streamId);
            return true;
        }
        bool read(std::vector<uint8_t> &out) override {
            out.clear();
            std::unique_lock<std::mutex> lk(st->mu);
            st->cv.wait(lk, [&]() { return !st->rxQueue.empty() || st->closed.load(); });
            if (!st->rxQueue.empty()) {
                out = std::move(st->rxQueue.front());
                st->rxQueue.pop_front();
                return true;
            }
            return false;
        }
        void shutdown() override {
            if (!st) return;
            st->closed.store(true);
            {
                std::lock_guard<std::mutex> lk(st->mu);
                st->cv.notify_all();
            }
            impl->enqueueCloseStream(st->streamId);
        }
        void close() override { shutdown(); }
    };

    struct UdpHandleImpl : public Hy2UdpHandle {
        Impl *impl = nullptr;
        std::shared_ptr<UdpState> st;
        std::atomic<uint16_t> nextPktId{1};

        bool send(const TargetAddr &dst, const uint8_t *data, size_t len) override {
            if (!st || st->closed.load()) return false;
            return impl->enqueueUdpSend(st->sessionId, nextPktId.fetch_add(1), hy2FormatTargetAddr(dst), data, len);
        }
        bool recv(std::vector<uint8_t> &out, int timeoutMs) override {
            out.clear();
            std::unique_lock<std::mutex> lk(st->mu);
            st->cv.wait_for(lk, std::chrono::milliseconds(timeoutMs), [&]() {
                return !st->rxQueue.empty() || st->closed.load();
            });
            if (!st->rxQueue.empty()) {
                out = std::move(st->rxQueue.front());
                st->rxQueue.pop_front();
                return true;
            }
            return false;
        }
        void close() override {
            if (!st) return;
            st->closed.store(true);
            {
                std::lock_guard<std::mutex> lk(st->mu);
                st->cv.notify_all();
            }
            impl->removeUdpSession(st->sessionId);
        }
    };

    enum class ConnState { Disconnected, Connecting, Authenticating, Ready, Failed };

    OutboundConfig ob;
    std::string bindIfname;
    bool useSalamander = false;

    TrafficBucket currentBucket() const {
        return TrafficProbe::instance().classifyOutbound(ob);
    }

    std::mutex mu;
    std::condition_variable stateCv;
    ConnState connState = ConnState::Disconnected;
    std::string lastError;
    bool udpSupported = true;
    uint32_t nextUdpSessionId = 1;

    std::atomic<bool> stopFlag{false};
    int wakeFd = -1;
    int udpFd = -1;
    std::thread loopThread;

    // Pending actions processed on the QUIC loop thread
    struct OpenStreamReq {
        std::shared_ptr<StreamState> st;
        std::atomic<bool> done{false};
        bool ok = false;
        std::string err;
    };
    std::mutex cmdMu;
    std::deque<std::shared_ptr<OpenStreamReq>> pendingOpens;
    std::deque<uint64_t> pendingWakeStreams;
    std::deque<uint64_t> pendingCloseStreams;
    std::deque<std::vector<uint8_t>> pendingDatagrams;

    // Owned exclusively by QUIC loop thread
    picoquic_quic_t *quic = nullptr;
    picoquic_cnx_t *cnx = nullptr;
    struct sockaddr_storage serverAddr{};
    socklen_t serverAddrLen = 0;
    std::vector<uint8_t> authRespBuf;
    bool authHeadersSent = false;
    std::map<uint64_t, std::shared_ptr<StreamState>> streams;
    std::map<uint32_t, std::shared_ptr<UdpState>> udpSessions;

    std::mutex udpMapMu;

    static void signalFd(int fd) {
        if (fd >= 0) {
            uint64_t one = 1;
            (void)::write(fd, &one, sizeof(one));
        }
    }
    static void drainFd(int fd) {
        uint64_t v = 0;
        while (::read(fd, &v, sizeof(v)) > 0) {}
    }

    void wake() { signalFd(wakeFd); }

    void configure(const OutboundConfig &o, const std::string &bind) {
        stop();
        std::lock_guard<std::mutex> lk(mu);
        ob = o;
        bindIfname = bind;
        useSalamander = (o.obfsType == "salamander" && !o.obfsPassword.empty());
        stopFlag.store(false);
    }

    void startLoopIfNeeded() {
        std::lock_guard<std::mutex> lk(mu);
        if (loopThread.joinable()) return;
        stopFlag.store(false);
        if (wakeFd < 0) wakeFd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        connState = ConnState::Disconnected;
        loopThread = std::thread(&Impl::runLoop, this);
    }

    void stop() {
        stopFlag.store(true);
        wake();
        if (loopThread.joinable()) loopThread.join();
        if (wakeFd >= 0) {
            ::close(wakeFd);
            wakeFd = -1;
        }
        std::lock_guard<std::mutex> lk(mu);
        connState = ConnState::Disconnected;
        stateCv.notify_all();
    }

    bool ensureReady(int timeoutMs, std::string &err) {
        startLoopIfNeeded();
        std::unique_lock<std::mutex> lk(mu);
        if (connState == ConnState::Disconnected || connState == ConnState::Failed) {
            connState = ConnState::Connecting;
            lastError.clear();
            wake();
        }
        bool ok = stateCv.wait_for(lk, std::chrono::milliseconds(timeoutMs), [&]() {
            return connState == ConnState::Ready || connState == ConnState::Failed || stopFlag.load();
        });
        if (!ok) {
            err = "hysteria2 connect/auth timeout";
            return false;
        }
        if (connState != ConnState::Ready) {
            err = lastError.empty() ? "hysteria2 connection failed" : lastError;
            return false;
        }
        return true;
    }

    void enqueueWakeStream(uint64_t sid) {
        {
            std::lock_guard<std::mutex> lk(cmdMu);
            pendingWakeStreams.push_back(sid);
        }
        wake();
    }

    void enqueueCloseStream(uint64_t sid) {
        {
            std::lock_guard<std::mutex> lk(cmdMu);
            pendingCloseStreams.push_back(sid);
        }
        wake();
    }

    bool enqueueUdpSend(uint32_t sessionId, uint16_t pktId, const std::string &addr, const uint8_t *data, size_t len) {
        constexpr size_t kMaxDgramPayload = 1150;
        const size_t overhead = 8 + 4 + addr.size();
        const size_t chunkMax = (overhead < kMaxDgramPayload) ? (kMaxDgramPayload - overhead) : 256;
        size_t fragCount = (len == 0) ? 1 : ((len + chunkMax - 1) / chunkMax);
        if (fragCount > 255) return false;

        std::vector<std::vector<uint8_t>> frames;
        frames.reserve(fragCount);
        for (size_t i = 0; i < fragCount; ++i) {
            size_t off = i * chunkMax;
            size_t clen = std::min(chunkMax, len - off);
            Hy2UdpFrame f;
            f.sessionId = sessionId;
            f.packetId = pktId;
            f.fragId = static_cast<uint8_t>(i);
            f.fragCount = static_cast<uint8_t>(fragCount);
            f.addr = addr;
            if (clen > 0) f.payload.assign(data + off, data + off + clen);
            std::vector<uint8_t> encoded;
            hy2EncodeUdpMessage(f, encoded);
            frames.push_back(std::move(encoded));
        }
        {
            std::lock_guard<std::mutex> lk(cmdMu);
            for (auto &fr : frames) {
                if (pendingDatagrams.size() < 256) {
                    pendingDatagrams.push_back(std::move(fr));
                }
            }
        }
        wake();
        return true;
    }

    void removeUdpSession(uint32_t sid) {
        std::lock_guard<std::mutex> lk(udpMapMu);
        udpSessions.erase(sid);
    }

    void setState(ConnState st, const std::string &err = "") {
        std::lock_guard<std::mutex> lk(mu);
        connState = st;
        if (!err.empty()) lastError = err;
        stateCv.notify_all();
    }

    void failAllStreams() {
        for (auto &kv : streams) {
            kv.second->closed.store(true);
            kv.second->respResult.store(-1);
            std::lock_guard<std::mutex> lk(kv.second->mu);
            kv.second->cv.notify_all();
        }
        streams.clear();
        {
            std::lock_guard<std::mutex> lk(cmdMu);
            while (!pendingOpens.empty()) {
                auto req = pendingOpens.front();
                pendingOpens.pop_front();
                req->ok = false;
                req->err = "hysteria2 connection lost";
                req->done.store(true);
                std::lock_guard<std::mutex> slk(req->st->mu);
                req->st->closed.store(true);
                req->st->cv.notify_all();
            }
        }
        setState(ConnState::Failed, lastError.empty() ? "hysteria2 connection closed" : lastError);
    }

    void handleIncomingDatagram(const uint8_t *bytes, size_t len) {
        Hy2UdpFrame f;
        if (!hy2DecodeUdpMessage(bytes, len, f)) return;

        std::shared_ptr<UdpState> u;
        {
            std::lock_guard<std::mutex> lk(udpMapMu);
            auto it = udpSessions.find(f.sessionId);
            if (it == udpSessions.end()) return;
            u = it->second;
        }
        if (f.fragCount <= 1) {
            std::lock_guard<std::mutex> lk(u->mu);
            if (u->rxQueue.size() < 128) {
                u->rxQueue.push_back(std::move(f.payload));
                u->cv.notify_one();
            }
            return;
        }
        std::lock_guard<std::mutex> lk(u->mu);
        if (f.fragId >= f.fragCount) return;
        auto &r = u->reasm[f.packetId];
        if (r.count == 0) {
            r.count = f.fragCount;
            r.frags.resize(f.fragCount);
            r.ts = std::chrono::steady_clock::now();
        }
        if (f.fragId < r.frags.size() && r.frags[f.fragId].empty()) {
            r.frags[f.fragId] = std::move(f.payload);
            r.got++;
        }
        if (r.got >= r.count) {
            std::vector<uint8_t> full;
            for (const auto &seg : r.frags) full.insert(full.end(), seg.begin(), seg.end());
            u->reasm.erase(f.packetId);
            if (u->rxQueue.size() < 128) {
                u->rxQueue.push_back(std::move(full));
                u->cv.notify_one();
            }
        }
        if (u->reasm.size() > 32) {
            u->reasm.erase(u->reasm.begin());
        }
    }

    static int quicCallback(picoquic_cnx_t *cnx,
                            uint64_t streamId,
                            uint8_t *bytes,
                            size_t length,
                            picoquic_call_back_event_t event,
                            void *callbackCtx,
                            void * /*streamCtx*/) {
        auto *self = static_cast<Impl *>(callbackCtx);
        if (!self) return 0;

        switch (event) {
            case picoquic_callback_ready: {
                if (!self->authHeadersSent) {
                    self->authHeadersSent = true;
                    // 1) HTTP/3 control stream (uni stream id 2) + SETTINGS frame
                    uint8_t ctrl[16];
                    ctrl[0] = 0x00; // control stream type
                    ctrl[1] = 0x04; // SETTINGS frame
                    std::vector<uint8_t> settings;
                    hy2AppendVarint(settings, 0x01); hy2AppendVarint(settings, 0);     // QPACK max table cap
                    hy2AppendVarint(settings, 0x06); hy2AppendVarint(settings, 65536); // MAX_FIELD_SECTION_SIZE
                    hy2AppendVarint(settings, 0x07); hy2AppendVarint(settings, 0);     // QPACK blocked streams
                    hy2AppendVarint(settings, 0x33); hy2AppendVarint(settings, 1);     // H3_DATAGRAM
                    std::vector<uint8_t> ctrlBuf;
                    ctrlBuf.push_back(0x00);
                    ctrlBuf.push_back(0x04);
                    hy2AppendVarint(ctrlBuf, settings.size());
                    ctrlBuf.insert(ctrlBuf.end(), settings.begin(), settings.end());
                    (void)ctrl;
                    picoquic_add_to_stream(cnx, 2, ctrlBuf.data(), ctrlBuf.size(), 0);

                    // 2) QPACK encoder (6) & decoder (10) uni streams
                    uint8_t encType = 0x02;
                    uint8_t decType = 0x03;
                    picoquic_add_to_stream(cnx, 6, &encType, 1, 0);
                    picoquic_add_to_stream(cnx, 10, &decType, 1, 0);

                    // 3) Auth request on bidi stream 0
                    std::vector<uint8_t> hdrFrame;
                    uint64_t ccRx = static_cast<uint64_t>(self->ob.downMbps) * 125000ULL;
                    hy2BuildAuthHeadersFrame(self->ob.password, ccRx, randomAscii(64, 180), hdrFrame);
                    picoquic_add_to_stream(cnx, 0, hdrFrame.data(), hdrFrame.size(), 1);
                    self->setState(ConnState::Authenticating);
                }
                break;
            }
            case picoquic_callback_stream_data:
            case picoquic_callback_stream_fin: {
                if (streamId == 0) {
                    if (length > 0) {
                        self->authRespBuf.insert(self->authRespBuf.end(), bytes, bytes + length);
                    }
                    bool udpOk = true;
                    int status = hy2ParseAuthResponseStatus(self->authRespBuf.data(), self->authRespBuf.size(), udpOk);
                    if (status == 233) {
                        self->udpSupported = udpOk;
                        self->setState(ConnState::Ready);
                    } else if (status > 0) {
                        self->setState(ConnState::Failed, "hysteria2 auth rejected HTTP " + std::to_string(status));
                    } else if (event == picoquic_callback_stream_fin) {
                        self->setState(ConnState::Failed, "hysteria2 auth stream ended without 233");
                    }
                    break;
                }
                // Ignore server uni streams (control / QPACK)
                if ((streamId & 0x02) != 0) break;

                auto it = self->streams.find(streamId);
                if (it == self->streams.end()) break;
                auto &st = it->second;
                if (!st->respParsed.load()) {
                    if (length > 0) st->respBuf.insert(st->respBuf.end(), bytes, bytes + length);
                    size_t consumed = 0;
                    std::string msg;
                    int r = hy2ParseTcpResponse(st->respBuf.data(), st->respBuf.size(), consumed, msg);
                    if (r == 1) {
                        st->respParsed.store(true);
                        st->respResult.store(1);
                        if (consumed < st->respBuf.size()) {
                            std::lock_guard<std::mutex> lk(st->mu);
                            st->rxQueue.emplace_back(st->respBuf.begin() + static_cast<ptrdiff_t>(consumed), st->respBuf.end());
                        }
                        st->respBuf.clear();
                        std::lock_guard<std::mutex> lk(st->mu);
                        st->cv.notify_all();
                    } else if (r == -1) {
                        st->respParsed.store(true);
                        st->respResult.store(-1);
                        st->respErr = msg.empty() ? "server rejected tcp request" : msg;
                        st->closed.store(true);
                        std::lock_guard<std::mutex> lk(st->mu);
                        st->cv.notify_all();
                    }
                } else if (length > 0) {
                    std::lock_guard<std::mutex> lk(st->mu);
                    st->rxQueue.emplace_back(bytes, bytes + length);
                    st->cv.notify_one();
                }
                if (event == picoquic_callback_stream_fin) {
                    st->closed.store(true);
                    if (!st->respParsed.load()) st->respResult.store(-1);
                    std::lock_guard<std::mutex> lk(st->mu);
                    st->cv.notify_all();
                }
                break;
            }
            case picoquic_callback_stream_reset:
            case picoquic_callback_stop_sending: {
                auto it = self->streams.find(streamId);
                if (it != self->streams.end()) {
                    auto &st = it->second;
                    st->closed.store(true);
                    if (!st->respParsed.load()) st->respResult.store(-1);
                    std::lock_guard<std::mutex> lk(st->mu);
                    st->cv.notify_all();
                }
                break;
            }
            case picoquic_callback_datagram: {
                if (length > 0) {
                    self->handleIncomingDatagram(bytes, length);
                }
                break;
            }
            case picoquic_callback_prepare_datagram: {
                std::vector<uint8_t> dgram;
                bool more = false;
                {
                    std::lock_guard<std::mutex> lk(self->cmdMu);
                    if (!self->pendingDatagrams.empty()) {
                        const auto &front = self->pendingDatagrams.front();
                        if (front.size() <= length) {
                            dgram = std::move(self->pendingDatagrams.front());
                            self->pendingDatagrams.pop_front();
                            more = !self->pendingDatagrams.empty();
                        } else {
                            // Drop oversized datagram to avoid stalling queue.
                            self->pendingDatagrams.pop_front();
                            more = !self->pendingDatagrams.empty();
                        }
                    }
                }
                if (!dgram.empty()) {
                    uint8_t *buf = picoquic_provide_datagram_buffer_ex(bytes, dgram.size(),
                        more ? picoquic_datagram_active_any_path : picoquic_datagram_not_active);
                    if (buf) std::memcpy(buf, dgram.data(), dgram.size());
                } else {
                    (void)picoquic_provide_datagram_buffer_ex(bytes, 0, picoquic_datagram_not_active);
                }
                break;
            }
            case picoquic_callback_close:
            case picoquic_callback_application_close:
            case picoquic_callback_stateless_reset: {
                self->cnx = nullptr;
                self->failAllStreams();
                break;
            }
            default:
                break;
        }
        return 0;
    }

    bool openQuicConnection(std::string &err) {
        closeQuicConnection();

        struct addrinfo hints{};
        hints.ai_socktype = SOCK_DGRAM;
        hints.ai_family = AF_UNSPEC;
        struct addrinfo *res = nullptr;
        const std::string serverHost = stripIpv6Brackets(ob.server);
        std::string portStr = std::to_string(ob.serverPort);
        if (::getaddrinfo(serverHost.c_str(), portStr.c_str(), &hints, &res) != 0 || !res) {
            err = "DNS resolve failed for hysteria2 server: " + serverHost;
            return false;
        }
        // Pick the first candidate with a reachable route when dual-stack returns multiple entries.
        struct addrinfo *chosen = res;
        if (res->ai_next != nullptr) {
            for (auto *ai = res; ai != nullptr; ai = ai->ai_next) {
                int probeFd = ::socket(ai->ai_family, SOCK_DGRAM | SOCK_CLOEXEC, 0);
                if (probeFd < 0) continue;
#ifdef SO_BINDTODEVICE
                if (!bindIfname.empty()) {
                    (void)::setsockopt(probeFd, SOL_SOCKET, SO_BINDTODEVICE, bindIfname.c_str(),
                                       static_cast<socklen_t>(bindIfname.size() + 1));
                }
#endif
                int rc = ::connect(probeFd, ai->ai_addr, ai->ai_addrlen);
                ::close(probeFd);
                if (rc == 0) {
                    chosen = ai;
                    break;
                }
            }
        }
        std::memcpy(&serverAddr, chosen->ai_addr, chosen->ai_addrlen);
        serverAddrLen = static_cast<socklen_t>(chosen->ai_addrlen);
        int family = chosen->ai_family;
        ::freeaddrinfo(res);

        udpFd = ::socket(family, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (udpFd < 0) {
            err = "UDP socket creation failed";
            return false;
        }
        if (!protectSocketFd(udpFd)) {
            ::close(udpFd);
            udpFd = -1;
            err = "UDP socket protect failed";
            return false;
        }
#ifdef SO_BINDTODEVICE
        if (!bindIfname.empty()) {
            ::setsockopt(udpFd, SOL_SOCKET, SO_BINDTODEVICE, bindIfname.c_str(),
                         static_cast<socklen_t>(bindIfname.size() + 1));
        }
#endif
        int bufSz = 1024 * 1024;
        (void)::setsockopt(udpFd, SOL_SOCKET, SO_RCVBUF, &bufSz, sizeof(bufSz));
        (void)::setsockopt(udpFd, SOL_SOCKET, SO_SNDBUF, &bufSz, sizeof(bufSz));

        uint64_t nowUs = picoquic_current_time();
        quic = picoquic_create(4, nullptr, nullptr, nullptr, "h3",
                               nullptr, nullptr, nullptr, nullptr, nullptr,
                               nowUs, nullptr, nullptr, nullptr, 0);
        if (!quic) {
            ::close(udpFd);
            udpFd = -1;
            err = "picoquic_create failed";
            return false;
        }

        // Enable RFC 9221 datagrams + generous flow control + BBR congestion control.
        picoquic_set_default_tp_value(quic, picoquic_tp_max_datagram_frame_size, 65535);
        picoquic_set_default_tp_value(quic, picoquic_tp_initial_max_streams_bidi, 256);
        picoquic_set_default_tp_value(quic, picoquic_tp_initial_max_streams_uni, 16);
        picoquic_set_default_tp_value(quic, picoquic_tp_initial_max_data, 16ULL * 1024 * 1024);
        picoquic_set_default_tp_value(quic, picoquic_tp_initial_max_stream_data_bidi_local, 2ULL * 1024 * 1024);
        picoquic_set_default_tp_value(quic, picoquic_tp_initial_max_stream_data_bidi_remote, 2ULL * 1024 * 1024);
        picoquic_set_default_congestion_algorithm(quic, picoquic_bbr_algorithm);

        if (ob.allowInsecure) {
            picoquic_set_null_verifier(quic);
        }

        const std::string cleanSni = stripIpv6Brackets(ob.sni);
        const std::string rawSni = cleanSni.empty() ? serverHost : cleanSni;
        const bool isIp = isIpLiteral(rawSni);
        const char *sniPtr = (cleanSni.empty() && isIp) ? nullptr : rawSni.c_str();
        authHeadersSent = false;
        authRespBuf.clear();
        // Note: picoquic_create_client_cnx() calls picoquic_start_client_cnx() internally.
        // Calling it a second time always returns -1 and aborts the connection.
        cnx = picoquic_create_client_cnx(quic, reinterpret_cast<struct sockaddr *>(&serverAddr),
                                         nowUs, 0, sniPtr, "h3", &Impl::quicCallback, this);
        if (!cnx) {
            picoquic_free(quic);
            quic = nullptr;
            ::close(udpFd);
            udpFd = -1;
            err = "picoquic_create_client_cnx failed";
            return false;
        }
        picoquic_enable_keep_alive(cnx, 15000000ULL); // 15s keepalive
        return true;
    }

    void closeQuicConnection() {
        if (cnx) {
            picoquic_close(cnx, 0);
            cnx = nullptr;
        }
        if (quic) {
            picoquic_free(quic);
            quic = nullptr;
        }
        if (udpFd >= 0) {
            ::close(udpFd);
            udpFd = -1;
        }
    }

    void processCommands() {
        if (!cnx) return;
        std::deque<std::shared_ptr<OpenStreamReq>> opens;
        std::deque<uint64_t> wakes;
        std::deque<uint64_t> closes;
        bool hasDgram = false;
        {
            std::lock_guard<std::mutex> lk(cmdMu);
            opens.swap(pendingOpens);
            wakes.swap(pendingWakeStreams);
            closes.swap(pendingCloseStreams);
            hasDgram = !pendingDatagrams.empty();
        }
        for (auto &req : opens) {
            uint64_t sid = picoquic_get_next_local_stream_id(cnx, 0);
            req->st->streamId = sid;
            std::vector<uint8_t> tcpReq;
            hy2BuildTcpRequest(req->st->targetAddr, randomAscii(16, 48), tcpReq);
            if (picoquic_add_to_stream(cnx, sid, tcpReq.data(), tcpReq.size(), 0) == 0) {
                streams[sid] = req->st;
                req->ok = true;
            } else {
                req->ok = false;
                req->err = "picoquic_add_to_stream failed";
            }
            req->done.store(true);
            std::lock_guard<std::mutex> slk(req->st->mu);
            req->st->cv.notify_all();
        }
        for (uint64_t sid : wakes) {
            auto it = streams.find(sid);
            if (it == streams.end()) continue;
            auto &st = it->second;
            std::deque<std::vector<uint8_t>> toSend;
            {
                std::lock_guard<std::mutex> lk(st->mu);
                toSend.swap(st->txQueue);
            }
            while (!toSend.empty()) {
                auto &buf = toSend.front();
                picoquic_add_to_stream(cnx, sid, buf.data(), buf.size(), 0);
                toSend.pop_front();
            }
        }
        for (uint64_t sid : closes) {
            auto it = streams.find(sid);
            if (it != streams.end()) {
                picoquic_add_to_stream(cnx, sid, nullptr, 0, 1);
                streams.erase(it);
            }
        }
        if (hasDgram) {
            picoquic_mark_datagram_ready(cnx, 1);
        }
    }

    void runLoop() {
        int epfd = ::epoll_create1(EPOLL_CLOEXEC);
        auto epAdd = [epfd](int fd) {
            struct epoll_event ev{};
            ev.events = EPOLLIN;
            ev.data.fd = fd;
            ::epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &ev);
        };
        epAdd(wakeFd);
        int trackedUdpFd = -1;

        std::vector<uint8_t> rxBuf(2048);
        std::vector<uint8_t> txBuf(2048);
        std::vector<uint8_t> plainBuf;
        std::vector<uint8_t> obfBuf;
        struct epoll_event events[8];

        while (!stopFlag.load()) {
            bool wantConnect = false;
            {
                std::lock_guard<std::mutex> lk(mu);
                wantConnect = (connState == ConnState::Connecting && !cnx);
            }
            if (wantConnect) {
                if (trackedUdpFd >= 0) {
                    ::epoll_ctl(epfd, EPOLL_CTL_DEL, trackedUdpFd, nullptr);
                    trackedUdpFd = -1;
                }
                std::string err;
                if (!openQuicConnection(err)) {
                    setState(ConnState::Failed, err);
                } else {
                    trackedUdpFd = udpFd;
                    epAdd(trackedUdpFd);
                }
            }
            if (!cnx && trackedUdpFd >= 0) {
                ::epoll_ctl(epfd, EPOLL_CTL_DEL, trackedUdpFd, nullptr);
                trackedUdpFd = -1;
                if (udpFd >= 0) {
                    ::close(udpFd);
                    udpFd = -1;
                }
                if (quic) {
                    picoquic_free(quic);
                    quic = nullptr;
                }
            }

            uint64_t nowUs = picoquic_current_time();
            int waitMs = 60000;
            if (quic && cnx) {
                processCommands();
                // Drain outgoing QUIC packets
                for (int budget = 0; budget < 64; ++budget) {
                    size_t sendLen = 0;
                    struct sockaddr_storage to{}, from{};
                    int ifIdx = 0;
                    picoquic_connection_id_t logCid{};
                    picoquic_cnx_t *lastCnx = nullptr;
                    int ret = picoquic_prepare_next_packet(quic, picoquic_current_time(),
                                                           txBuf.data(), txBuf.size(), &sendLen,
                                                           &to, &from, &ifIdx, &logCid, &lastCnx);
                    if (ret != 0 || sendLen == 0) break;
                    const uint8_t *pktData = txBuf.data();
                    size_t pktLen = sendLen;
                    if (useSalamander) {
                        uint8_t salt[8];
                        std::random_device rd;
                        for (int k = 0; k < 8; k += 4) {
                            uint32_t r = rd();
                            std::memcpy(salt + k, &r, 4);
                        }
                        hy2SalamanderEncode(ob.obfsPassword, salt, txBuf.data(), sendLen, obfBuf);
                        pktData = obfBuf.data();
                        pktLen = obfBuf.size();
                    }
                    ssize_t sn = ::sendto(udpFd, pktData, pktLen, 0,
                                          reinterpret_cast<struct sockaddr *>(&serverAddr), serverAddrLen);
                    if (sn > 0) {
                        TrafficProbe::instance().addUp(currentBucket(), static_cast<uint64_t>(sn));
                    }
                }
                int64_t delayUs = picoquic_get_next_wake_delay(quic, picoquic_current_time(), 60000000LL);
                waitMs = static_cast<int>(std::max<int64_t>(1, delayUs / 1000));
                if (waitMs > 5000) waitMs = 5000;
            }

            int n = ::epoll_wait(epfd, events, 8, waitMs);
            if (stopFlag.load()) break;

            for (int i = 0; i < n; ++i) {
                int fd = events[i].data.fd;
                if (fd == wakeFd) {
                    drainFd(wakeFd);
                    continue;
                }
                if (fd == udpFd && quic) {
                    for (int budget = 0; budget < 64; ++budget) {
                        struct sockaddr_storage from{};
                        socklen_t fromLen = sizeof(from);
                        ssize_t rn = ::recvfrom(udpFd, rxBuf.data(), rxBuf.size(), 0,
                                                reinterpret_cast<struct sockaddr *>(&from), &fromLen);
                        if (rn <= 0) break;
                        TrafficProbe::instance().addDown(currentBucket(), static_cast<uint64_t>(rn));
                        uint8_t *inPtr = rxBuf.data();
                        size_t inLen = static_cast<size_t>(rn);
                        if (useSalamander) {
                            if (!hy2SalamanderDecode(ob.obfsPassword, rxBuf.data(), inLen, plainBuf)) continue;
                            inPtr = plainBuf.data();
                            inLen = plainBuf.size();
                        }
                        struct sockaddr_storage localAddr{};
                        (void)picoquic_incoming_packet(quic, inPtr, inLen,
                                                       reinterpret_cast<struct sockaddr *>(&from),
                                                       reinterpret_cast<struct sockaddr *>(&localAddr),
                                                       0, 0, picoquic_current_time());
                    }
                }
            }
            (void)nowUs;
        }

        failAllStreams();
        closeQuicConnection();
        if (epfd >= 0) ::close(epfd);
    }
};

Hysteria2Client::Hysteria2Client() : impl_(std::make_unique<Impl>()) {}
Hysteria2Client::~Hysteria2Client() { stop(); }

void Hysteria2Client::configure(const OutboundConfig &ob, const std::string &bindIfname) {
    impl_->configure(ob, bindIfname);
}

void Hysteria2Client::stop() {
    impl_->stop();
}

std::shared_ptr<Hy2StreamHandle> Hysteria2Client::openTcp(const TargetAddr &dst, int timeoutMs, std::string &err) {
    if (!impl_->ensureReady(timeoutMs, err)) return nullptr;
    auto st = std::make_shared<Impl::StreamState>();
    st->targetAddr = hy2FormatTargetAddr(dst);
    auto req = std::make_shared<Impl::OpenStreamReq>();
    req->st = st;
    {
        std::lock_guard<std::mutex> lk(impl_->cmdMu);
        impl_->pendingOpens.push_back(req);
    }
    impl_->wake();

    // Wait for TCPResponse from server
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (!st->closed.load() && st->respResult.load() == 0) {
        auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            err = "hysteria2 tcp open timeout";
            if (st->streamId != UINT64_MAX) impl_->enqueueCloseStream(st->streamId);
            return nullptr;
        }
        std::unique_lock<std::mutex> lk(st->mu);
        st->cv.wait_for(lk, std::chrono::milliseconds(100));
    }
    if (st->respResult.load() != 1) {
        err = st->respErr.empty() ? "hysteria2 tcp open rejected" : st->respErr;
        if (st->streamId != UINT64_MAX) impl_->enqueueCloseStream(st->streamId);
        return nullptr;
    }
    auto handle = std::make_shared<Impl::TcpHandleImpl>();
    handle->impl = impl_.get();
    handle->st = st;
    return handle;
}

std::shared_ptr<Hy2UdpHandle> Hysteria2Client::openUdp(int timeoutMs, std::string &err) {
    if (!impl_->ensureReady(timeoutMs, err)) return nullptr;
    if (!impl_->udpSupported) {
        err = "hysteria2 server does not support UDP";
        return nullptr;
    }
    auto st = std::make_shared<Impl::UdpState>();
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        st->sessionId = impl_->nextUdpSessionId++;
    }
    {
        std::lock_guard<std::mutex> lk(impl_->udpMapMu);
        impl_->udpSessions[st->sessionId] = st;
    }
    auto handle = std::make_shared<Impl::UdpHandleImpl>();
    handle->impl = impl_.get();
    handle->st = st;
    return handle;
}

#else /* non-Linux host stub (unit tests only) */

struct Hysteria2Client::Impl {};
Hysteria2Client::Hysteria2Client() : impl_(std::make_unique<Impl>()) {}
Hysteria2Client::~Hysteria2Client() = default;
void Hysteria2Client::configure(const OutboundConfig &, const std::string &) {}
void Hysteria2Client::stop() {}
std::shared_ptr<Hy2StreamHandle> Hysteria2Client::openTcp(const TargetAddr &, int, std::string &err) {
    err = "Hysteria2Client requires Linux/OHOS";
    return nullptr;
}
std::shared_ptr<Hy2UdpHandle> Hysteria2Client::openUdp(int, std::string &err) {
    err = "Hysteria2Client requires Linux/OHOS";
    return nullptr;
}

#endif

} // namespace ncore
