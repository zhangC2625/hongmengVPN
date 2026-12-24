#include "vmess_client.hpp"

#include <arpa/inet.h>
#include <cstring>
#include <ctime>

namespace ncore {

namespace {

constexpr uint8_t kVmessVersion = 1;
constexpr uint8_t kCmdTcp = 1;
constexpr uint8_t kCmdUdp = 2;
constexpr uint8_t kSecAes128Gcm = 3;
constexpr uint8_t kSecChacha20Poly1305 = 4;
constexpr uint8_t kSecNone = 5;
constexpr uint8_t kOptChunkStream = 1;
constexpr uint8_t kOptChunkMasking = 4;
constexpr size_t kCipherOverhead = 16;
constexpr size_t kMaxWriteChunk = 15000;

void putBE16(uint8_t *p, uint16_t v) {
    p[0] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[1] = static_cast<uint8_t>(v & 0xFF);
}

uint16_t getBE16(const uint8_t *p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

void putBE32(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>((v >> 24) & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[3] = static_cast<uint8_t>(v & 0xFF);
}

void putBE64(uint8_t *p, uint64_t v) {
    for (int i = 7; i >= 0; --i) {
        p[7 - i] = static_cast<uint8_t>((v >> (i * 8)) & 0xFF);
    }
}

uint8_t resolveSecurity(const std::string &sec) {
    if (sec == "chacha20-poly1305") return kSecChacha20Poly1305;
    if (sec == "none" || sec == "zero") return kSecNone;
#if defined(__aarch64__) || defined(__x86_64__)
    if (sec == "auto" || sec == "aes-128-gcm") return kSecAes128Gcm;
#else
    if (sec == "auto") return kSecChacha20Poly1305;
    if (sec == "aes-128-gcm") return kSecAes128Gcm;
#endif
    return kSecAes128Gcm;
}

void buildChunkNonce(uint16_t count, const uint8_t base16[16], uint8_t out12[12]) {
    std::memcpy(out12, base16, 12);
    putBE16(out12, count);
}

} // namespace

bool VmessConn::openTcp(const OutboundConfig &ob,
                        const TargetAddr &dst,
                        const std::string &bindIfname,
                        int timeoutMs,
                        std::string &err) {
    return openInternal(ob, kCmdTcp, dst, bindIfname, timeoutMs, err);
}

bool VmessConn::openUdp(const OutboundConfig &ob,
                        const TargetAddr &dst,
                        const std::string &bindIfname,
                        int timeoutMs,
                        std::string &err) {
    return openInternal(ob, kCmdUdp, dst, bindIfname, timeoutMs, err);
}

bool VmessConn::openInternal(const OutboundConfig &ob,
                             uint8_t command,
                             const TargetAddr &dst,
                             const std::string &bindIfname,
                             int timeoutMs,
                             std::string &err) {
    uint8_t uuid[16];
    if (!parseUuid(ob.uuid, uuid)) {
        err = "invalid vmess uuid";
        return false;
    }
    uint8_t cmdKey[16];
    vmessCmdKey(uuid, cmdKey);

    if (!stream_.connect(ob, bindIfname, timeoutMs, err)) {
        return false;
    }

    if (!randomBytes(reqKey_, 16) || !randomBytes(reqNonce_, 16)) {
        err = "csprng failed";
        close();
        return false;
    }
    security_ = resolveSecurity(ob.security);
    option_ = (security_ == kSecNone)
        ? (command == kCmdUdp ? kOptChunkStream : 0)
        : (kOptChunkStream | kOptChunkMasking);

    // Response keys = SHA256(reqKey)[:16], SHA256(reqNonce)[:16]
    uint8_t rk32[32], rn32[32];
    sha256(reqKey_, 16, rk32);
    sha256(reqNonce_, 16, rn32);
    std::memcpy(respKey_, rk32, 16);
    std::memcpy(respNonce_, rn32, 16);

    if (security_ == kSecChacha20Poly1305) {
        vmessChachaKey(reqKey_, reqChaChaKey_);
        vmessChachaKey(respKey_, respChaChaKey_);
    }

    writeCount_ = 0;
    readCount_ = 0;
    respHeaderRead_ = false;
    writeMask_ = Shake128();
    writeMask_.absorb(reqNonce_, 16);
    readMask_ = Shake128();
    readMask_.absorb(respNonce_, 16);

    // ---- Build VMess AEAD request header ----
    uint8_t randPadByte = 0;
    if (!randomBytes(&randPadByte, 1) || !randomBytes(&expectedRespHeader_, 1)) {
        err = "csprng failed";
        close();
        return false;
    }
    uint8_t paddingLen = randPadByte & 0x0F;

    std::vector<uint8_t> header;
    header.reserve(96);
    header.push_back(kVmessVersion);
    header.insert(header.end(), reqNonce_, reqNonce_ + 16); // IV first (matches sing-vmess!)
    header.insert(header.end(), reqKey_, reqKey_ + 16);     // Key second
    header.push_back(expectedRespHeader_);
    header.push_back(option_);
    header.push_back(static_cast<uint8_t>((paddingLen << 4) | security_));
    header.push_back(0); // reserved
    header.push_back(command);

    // Port then Address (matches sing-vmess AddressSerializer)
    uint8_t portBytes[2];
    putBE16(portBytes, dst.port);
    header.insert(header.end(), portBytes, portBytes + 2);
    if (dst.type == TargetAddr::Type::IPv4) {
        header.push_back(0x01);
        header.insert(header.end(), dst.ip, dst.ip + 4);
    } else if (dst.type == TargetAddr::Type::IPv6) {
        header.push_back(0x03);
        header.insert(header.end(), dst.ip, dst.ip + 16);
    } else {
        if (dst.host.size() > 255) {
            err = "destination domain too long";
            close();
            return false;
        }
        header.push_back(0x02);
        header.push_back(static_cast<uint8_t>(dst.host.size()));
        header.insert(header.end(), dst.host.begin(), dst.host.end());
    }

    if (paddingLen > 0) {
        std::vector<uint8_t> pad(paddingLen, 0);
        header.insert(header.end(), pad.begin(), pad.end());
    }
    uint8_t fnvBytes[4];
    putBE32(fnvBytes, fnv1a32(header.data(), header.size()));
    header.insert(header.end(), fnvBytes, fnvBytes + 4);

    // ---- AuthID (16 bytes) ----
    uint8_t authPlain[16];
    putBE64(authPlain, static_cast<uint64_t>(std::time(nullptr)));
    if (!randomBytes(authPlain + 8, 4)) {
        err = "csprng failed";
        close();
        return false;
    }
    putBE32(authPlain + 12, crc32Ieee(authPlain, 12));

    uint8_t authKey32[32];
    vmessKdfPath(cmdKey, 16, "AES Auth ID Encryption", nullptr, 0, nullptr, 0, authKey32);
    uint8_t authId[16];
    if (!aes128EcbEncrypt(authKey32, authPlain, authId)) {
        err = "auth id encrypt failed";
        close();
        return false;
    }

    uint8_t connNonce[8];
    if (!randomBytes(connNonce, 8)) {
        err = "csprng failed";
        close();
        return false;
    }

    // ---- Encrypted header length (2 + 16 bytes) ----
    uint8_t lenPlain[2];
    putBE16(lenPlain, static_cast<uint16_t>(header.size()));
    uint8_t lenKey32[32], lenNonce32[32];
    vmessKdfPath(cmdKey, 16, "VMess Header AEAD Key_Length", authId, 16, connNonce, 8, lenKey32);
    vmessKdfPath(cmdKey, 16, "VMess Header AEAD Nonce_Length", authId, 16, connNonce, 8, lenNonce32);
    uint8_t encLen[2 + kCipherOverhead];
    if (!aes128GcmSeal(lenKey32, lenNonce32, authId, 16, lenPlain, 2, encLen)) {
        err = "vmess header len seal failed";
        close();
        return false;
    }

    // ---- Encrypted header payload (header.size() + 16 bytes) ----
    uint8_t hdrKey32[32], hdrNonce32[32];
    vmessKdfPath(cmdKey, 16, "VMess Header AEAD Key", authId, 16, connNonce, 8, hdrKey32);
    vmessKdfPath(cmdKey, 16, "VMess Header AEAD Nonce", authId, 16, connNonce, 8, hdrNonce32);
    std::vector<uint8_t> encHdr(header.size() + kCipherOverhead);
    if (!aes128GcmSeal(hdrKey32, hdrNonce32, authId, 16, header.data(), header.size(), encHdr.data())) {
        err = "vmess header seal failed";
        close();
        return false;
    }

    // Send single coalesced handshake buffer (fewer TCP packets / lower power!)
    std::vector<uint8_t> req;
    req.reserve(16 + sizeof(encLen) + 8 + encHdr.size());
    req.insert(req.end(), authId, authId + 16);
    req.insert(req.end(), encLen, encLen + sizeof(encLen));
    req.insert(req.end(), connNonce, connNonce + 8);
    req.insert(req.end(), encHdr.begin(), encHdr.end());
    if (!stream_.writeAll(req.data(), req.size())) {
        err = "vmess handshake send failed";
        close();
        return false;
    }
    return true;
}

bool VmessConn::ensureResponseHeader() {
    if (respHeaderRead_) return true;

    uint8_t lenKey32[32], lenNonce32[32];
    vmessKdfPath(respKey_, 16, "AEAD Resp Header Len Key", nullptr, 0, nullptr, 0, lenKey32);
    vmessKdfPath(respNonce_, 16, "AEAD Resp Header Len IV", nullptr, 0, nullptr, 0, lenNonce32);

    uint8_t encLen[2 + kCipherOverhead];
    if (!stream_.readExact(encLen, sizeof(encLen))) return false;
    uint8_t lenPlain[2];
    if (!aes128GcmOpen(lenKey32, lenNonce32, nullptr, 0, encLen, sizeof(encLen), lenPlain)) return false;
    uint16_t hdrLen = getBE16(lenPlain);
    if (hdrLen < 4 || hdrLen > 4096) return false;

    uint8_t hdrKey32[32], hdrNonce32[32];
    vmessKdfPath(respKey_, 16, "AEAD Resp Header Key", nullptr, 0, nullptr, 0, hdrKey32);
    vmessKdfPath(respNonce_, 16, "AEAD Resp Header IV", nullptr, 0, nullptr, 0, hdrNonce32);

    std::vector<uint8_t> encHdr(hdrLen + kCipherOverhead);
    if (!stream_.readExact(encHdr.data(), encHdr.size())) return false;
    std::vector<uint8_t> plainHdr(hdrLen);
    if (!aes128GcmOpen(hdrKey32, hdrNonce32, nullptr, 0, encHdr.data(), encHdr.size(), plainHdr.data())) {
        return false;
    }
    if (plainHdr[0] != expectedRespHeader_) return false;
    respHeaderRead_ = true;
    return true;
}

bool VmessConn::writePayload(const uint8_t *data, size_t len) {
    if (!stream_.isOpen()) return false;
    if (len == 0) return true;
    if (security_ == kSecNone && (option_ & kOptChunkStream) == 0) {
        return stream_.writeAll(data, len);
    }

    size_t off = 0;
    while (off < len) {
        size_t chunkLen = (len - off) > kMaxWriteChunk ? kMaxWriteChunk : (len - off);
        std::vector<uint8_t> frame;
        if (security_ == kSecNone) {
            frame.resize(2 + chunkLen);
            putBE16(frame.data(), static_cast<uint16_t>(chunkLen));
            std::memcpy(frame.data() + 2, data + off, chunkLen);
        } else {
            const uint16_t wireLen = static_cast<uint16_t>(chunkLen + kCipherOverhead);
            const uint16_t masked = (option_ & kOptChunkMasking)
                ? static_cast<uint16_t>(wireLen ^ writeMask_.nextMaskBE16())
                : wireLen;
            frame.resize(2 + wireLen);
            putBE16(frame.data(), masked);
            uint8_t nonce12[12];
            buildChunkNonce(writeCount_++, reqNonce_, nonce12);
            bool ok = (security_ == kSecAes128Gcm)
                ? aes128GcmSeal(reqKey_, nonce12, nullptr, 0, data + off, chunkLen, frame.data() + 2)
                : chacha20Poly1305Seal(reqChaChaKey_, nonce12, nullptr, 0, data + off, chunkLen, frame.data() + 2);
            if (!ok) return false;
        }
        if (!stream_.writeAll(frame.data(), frame.size())) return false;
        off += chunkLen;
    }
    return true;
}

bool VmessConn::readChunk(std::vector<uint8_t> &out) {
    out.clear();
    if (!ensureResponseHeader()) return false;

    if (security_ == kSecNone && (option_ & kOptChunkStream) == 0) {
        out.resize(8192);
        ssize_t n = stream_.readSome(out.data(), out.size());
        if (n <= 0) return false;
        out.resize(static_cast<size_t>(n));
        return true;
    }

    uint8_t lenBytes[2];
    if (!stream_.readExact(lenBytes, 2)) return false;
    uint16_t rawLen = getBE16(lenBytes);
    uint16_t chunkLen = (option_ & kOptChunkMasking)
        ? static_cast<uint16_t>(rawLen ^ readMask_.nextMaskBE16())
        : rawLen;

    if (chunkLen == 0) return false;
    if (security_ == kSecNone) {
        out.resize(chunkLen);
        return stream_.readExact(out.data(), chunkLen);
    }
    if (chunkLen <= kCipherOverhead || chunkLen > 32768) return false;

    std::vector<uint8_t> enc(chunkLen);
    if (!stream_.readExact(enc.data(), chunkLen)) return false;
    out.resize(chunkLen - kCipherOverhead);

    uint8_t nonce12[12];
    buildChunkNonce(readCount_++, respNonce_, nonce12);
    bool ok = (security_ == kSecAes128Gcm)
        ? aes128GcmOpen(respKey_, nonce12, nullptr, 0, enc.data(), enc.size(), out.data())
        : chacha20Poly1305Open(respChaChaKey_, nonce12, nullptr, 0, enc.data(), enc.size(), out.data());
    if (!ok) {
        out.clear();
        return false;
    }
    return true;
}

} // namespace ncore
