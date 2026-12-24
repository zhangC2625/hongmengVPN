#include "config.hpp"
#include "crypto_vmess.hpp"
#include "hysteria2_client.hpp"
#include "json_mini.hpp"
#include "traffic_probe.hpp"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>

int main() {
    // 1. CRC32 IEEE standard vector: "123456789" -> 0xCBF43926
    const char *digits = "123456789";
    assert(ncore::crc32Ieee(reinterpret_cast<const uint8_t *>(digits), 9) == 0xCBF43926U);

    // 2. FNV-1a 32 standard vector: "" -> 2166136261
    assert(ncore::fnv1a32(nullptr, 0) == 2166136261U);

    // 3. SHAKE128 FIPS 202 empty input first 8 bytes: 7f9c2ba4e88f827d
    {
        ncore::Shake128 s;
        uint8_t out[8]{};
        s.squeeze(out, sizeof(out));
        const uint8_t expected[8] = {0x7f, 0x9c, 0x2b, 0xa4, 0xe8, 0x8f, 0x82, 0x7d};
        assert(std::memcmp(out, expected, 8) == 0);
    }

    // 4. UUID + VMess cmdKey + AES-128-GCM + ChaCha20-Poly1305 round-trip
    {
        uint8_t uuid[16]{};
        assert(ncore::parseUuid("b831381d-6324-4d53-ad4f-8cda48b30811", uuid));
        uint8_t cmdKey[16]{};
        ncore::vmessCmdKey(uuid, cmdKey);
        uint8_t kdfOut[32]{};
        ncore::vmessKdfPath(cmdKey, 16, "AES Auth ID Encryption", nullptr, 0, nullptr, 0, kdfOut);

        uint8_t key16[16]{};
        std::memcpy(key16, kdfOut, 16);
        uint8_t nonce12[12] = {0,1,2,3,4,5,6,7,8,9,10,11};
        const uint8_t plain[] = "hello vmess aead";
        uint8_t ct[sizeof(plain) + 16]{};
        uint8_t pt[sizeof(plain)]{};
        assert(ncore::aes128GcmSeal(key16, nonce12, uuid, 16, plain, sizeof(plain), ct));
        assert(ncore::aes128GcmOpen(key16, nonce12, uuid, 16, ct, sizeof(ct), pt));
        assert(std::memcmp(plain, pt, sizeof(plain)) == 0);

        uint8_t ccKey[32]{};
        ncore::vmessChachaKey(key16, ccKey);
        assert(ncore::chacha20Poly1305Seal(ccKey, nonce12, nullptr, 0, plain, sizeof(plain), ct));
        std::memset(pt, 0, sizeof(pt));
        assert(ncore::chacha20Poly1305Open(ccKey, nonce12, nullptr, 0, ct, sizeof(ct), pt));
        assert(std::memcmp(plain, pt, sizeof(plain)) == 0);
    }

    // 5. Config parser: VMess WS / HTTP / TCP+TLS + selector
    {
        const std::string cfgJson = R"({
            "inbounds": [{"type":"tun","tag":"tun-in","mtu":1400,"udp_timeout":"2m","udp_nat_max":256}],
            "outbounds": [
                {"type":"selector","tag":"proxy","outbounds":["n1","n2","n3"],"default":"n1"},
                {"type":"vmess","tag":"n1","server":"1.2.3.4","server_port":80,"uuid":"b831381d-6324-4d53-ad4f-8cda48b30811","alter_id":0,"security":"auto",
                 "transport":{"type":"ws","path":"/ws","headers":{"Host":"cdn.dingding.example","User-Agent":"TestUA"}}},
                {"type":"vmess","tag":"n2","server":"1.2.3.5","server_port":80,"uuid":"b831381d-6324-4d53-ad4f-8cda48b30811","alter_id":0,"security":"auto",
                 "transport":{"type":"http","method":"POST","path":"/up","headers":{"Host":"plain.example"}}},
                {"type":"vmess","tag":"n3","server":"1.2.3.6","server_port":443,"uuid":"b831381d-6324-4d53-ad4f-8cda48b30811","alter_id":0,"security":"auto",
                 "tls":{"enabled":true,"server_name":"tls.example","insecure":true}},
                {"type":"direct","tag":"direct"}
            ],
            "obfs_probe_keyword": "dingding",
            "route": {"final":"proxy"}
        })";
        ncore::CoreConfig cfg;
        std::string err;
        assert(ncore::parseCoreConfigJson(cfgJson, cfg, err));
        assert(cfg.mtu == 1400);
        assert(cfg.udpTimeoutSec == 120);
        assert(cfg.udpNatMax == 256);
        assert(cfg.obfsProbeKeyword == "dingding");
        const auto *active = cfg.resolveActiveOutbound("proxy");
        assert(active && active->tag == "n1" && active->transport == ncore::TransportType::Ws);
        assert(active->effectiveHost() == "cdn.dingding.example");
        assert(active->effectiveUserAgent() == "TestUA");
        const auto *n2 = cfg.findOutbound("n2");
        assert(n2 && n2->transport == ncore::TransportType::Http && n2->httpMethod == "POST");
        const auto *n3 = cfg.findOutbound("n3");
        assert(n3 && n3->tls && n3->allowInsecure && n3->sni == "tls.example");

        // Reject legacy alter_id > 0
        const std::string legacy = R"({"outbounds":[{"type":"vmess","tag":"x","server":"1.2.3.4","server_port":80,"uuid":"b831381d-6324-4d53-ad4f-8cda48b30811","alter_id":4}]})";
        assert(!ncore::parseCoreConfigJson(legacy, cfg, err));
    }

    // 6. Traffic probe: matched ("dingding") vs unmatched vs direct
    {
        auto &probe = ncore::TrafficProbe::instance();
        probe.reset();
        probe.setKeyword("dingding");
        assert(probe.matches("cdn.DingDing.com", "/", "", ""));
        assert(probe.matches("other.com", "/dingding/ws", "", ""));
        assert(!probe.matches("other.com", "/plain", "NormalUA", "other.com"));
        probe.addUp(ncore::TrafficBucket::ObfsMatched, 1200);
        probe.addDown(ncore::TrafficBucket::ObfsMatched, 4800);
        probe.addUp(ncore::TrafficBucket::ObfsUnmatched, 300);
        probe.addDown(ncore::TrafficBucket::ObfsUnmatched, 900);
        probe.addUp(ncore::TrafficBucket::Direct, 100);
        probe.addDown(ncore::TrafficBucket::Direct, 200);
        auto snap = probe.snapshot();
        assert(snap.matchedUp == 1200 && snap.matchedDown == 4800);
        assert(snap.unmatchedUp == 300 && snap.unmatchedDown == 900);
        assert(snap.directUp == 100 && snap.directDown == 200);
        std::string j = probe.snapshotJson();
        assert(j.find("\"keyword\":\"dingding\"") != std::string::npos);
        assert(j.find("\"matchedDown\":4800") != std::string::npos);
        probe.reset();
        assert(probe.snapshot().matchedUp == 0);
    }

    // 7. Hysteria2 protocol primitives + config parser
    {
        // RFC 7693 / BLAKE2b-256("") official test vector:
        // 0e5751c026e543b2e8ab2eb06099daa1d1e5df47778f7787faab45cdf12fe3a8
        uint8_t digest[32]{};
        ncore::hy2Blake2b256(nullptr, 0, digest);
        const uint8_t expectedBlake[32] = {
            0x0e,0x57,0x51,0xc0,0x26,0xe5,0x43,0xb2,0xe8,0xab,0x2e,0xb0,0x60,0x99,0xda,0xa1,
            0xd1,0xe5,0xdf,0x47,0x77,0x8f,0x77,0x87,0xfa,0xab,0x45,0xcd,0xf1,0x2f,0xe3,0xa8
        };
        assert(std::memcmp(digest, expectedBlake, 32) == 0);

        // Salamander round-trip
        const uint8_t salt[8] = {1,2,3,4,5,6,7,8};
        const uint8_t pkt[] = "quic-packet-payload-0123456789abcdef-extra";
        std::vector<uint8_t> obf, plain;
        ncore::hy2SalamanderEncode("salamander-pass", salt, pkt, sizeof(pkt), obf);
        assert(obf.size() == 8 + sizeof(pkt));
        assert(std::memcmp(obf.data() + 8, pkt, sizeof(pkt)) != 0);
        assert(ncore::hy2SalamanderDecode("salamander-pass", obf.data(), obf.size(), plain));
        assert(plain.size() == sizeof(pkt) && std::memcmp(plain.data(), pkt, sizeof(pkt)) == 0);

        // QUIC varint round-trip (1, 2, 4, 8 byte)
        const uint64_t vals[] = {0, 63, 64, 0x401, 16383, 16384, 1073741823ULL, 1073741824ULL, 1234567890123ULL};
        for (uint64_t v : vals) {
            std::vector<uint8_t> b;
            ncore::hy2AppendVarint(b, v);
            size_t off = 0;
            uint64_t got = 0;
            assert(ncore::hy2ReadVarint(b.data(), b.size(), off, got) && got == v && off == b.size());
        }

        // HTTP/3 auth HEADERS frame encodes cleanly with type 0x01
        std::vector<uint8_t> h3req;
        ncore::hy2BuildAuthHeadersFrame("secret-pw", 12500000, "pad123", h3req);
        assert(!h3req.empty() && h3req[0] == 0x01);

        // HTTP/3 auth response HEADERS parsing (":status: 233", "hysteria-udp: true")
        std::vector<uint8_t> h3respQpack = {0x00, 0x00};
        // literal with literal name ":status" (len 7 => 0x27, 0x00) + "233"
        h3respQpack.push_back(0x27); h3respQpack.push_back(0x00);
        const char *stName = ":status"; h3respQpack.insert(h3respQpack.end(), stName, stName + 7);
        h3respQpack.push_back(0x03); h3respQpack.push_back('2'); h3respQpack.push_back('3'); h3respQpack.push_back('3');
        // literal with literal name "hysteria-udp" (len 12 => 0x27, 0x05) + "true"
        h3respQpack.push_back(0x27); h3respQpack.push_back(0x05);
        const char *uName = "hysteria-udp"; h3respQpack.insert(h3respQpack.end(), uName, uName + 12);
        h3respQpack.push_back(0x04);
        const char *uVal = "true"; h3respQpack.insert(h3respQpack.end(), uVal, uVal + 4);
        std::vector<uint8_t> h3resp;
        ncore::hy2AppendVarint(h3resp, 0x01);
        ncore::hy2AppendVarint(h3resp, h3respQpack.size());
        h3resp.insert(h3resp.end(), h3respQpack.begin(), h3respQpack.end());
        bool udpOk = false;
        assert(ncore::hy2ParseAuthResponseStatus(h3resp.data(), h3resp.size(), udpOk) == 233 && udpOk);

        // Huffman decode check: "www.example.com" -> RFC 7541 Appendix C.4.1 vector
        const uint8_t huffVec[] = {0xf1,0xe3,0xc2,0xe5,0xf2,0x3a,0x6b,0xa0,0xab,0x90,0xf4,0xff};
        std::string huffOut;
        assert(ncore::hy2DecodeHuffman(huffVec, sizeof(huffVec), huffOut) && huffOut == "www.example.com");

        // TCP Request / Response framing
        std::vector<uint8_t> tcpReq;
        ncore::hy2BuildTcpRequest("1.1.1.1:443", "xyz", tcpReq);
        assert(tcpReq[0] == 0x44 && tcpReq[1] == 0x01); // varint 0x401
        std::vector<uint8_t> tcpResp = {0x00, 0x02, 'O', 'K', 0x03, 'a', 'b', 'c', 0xDE, 0xAD};
        size_t consumed = 0; std::string msg;
        assert(ncore::hy2ParseTcpResponse(tcpResp.data(), tcpResp.size(), consumed, msg) == 1);
        assert(consumed == 8 && msg == "OK");
        std::vector<uint8_t> tcpErr = {0x01, 0x04, 'f', 'a', 'i', 'l', 0x00};
        assert(ncore::hy2ParseTcpResponse(tcpErr.data(), tcpErr.size(), consumed, msg) == -1 && msg == "fail");

        // UDP message round-trip
        ncore::Hy2UdpFrame uf, ufOut;
        uf.sessionId = 0x01020304U;
        uf.packetId = 0x0A0B;
        uf.fragId = 1;
        uf.fragCount = 2;
        uf.addr = "8.8.8.8:53";
        uf.payload = {0xAA, 0xBB, 0xCC, 0xDD};
        std::vector<uint8_t> ubuf;
        ncore::hy2EncodeUdpMessage(uf, ubuf);
        assert(ncore::hy2DecodeUdpMessage(ubuf.data(), ubuf.size(), ufOut));
        assert(ufOut.sessionId == uf.sessionId && ufOut.packetId == uf.packetId &&
               ufOut.fragId == 1 && ufOut.fragCount == 2 &&
               ufOut.addr == "8.8.8.8:53" && ufOut.payload == uf.payload);

        // Config parser: hysteria2 (school server YAML equivalent + salamander)
        const std::string hy2Json = R"({
            "outbounds": [
                {"type":"hysteria2","tag":"proxy","server":"192.0.2.10","server_port":8443,"password":"pw",
                 "tls":{"enabled":true,"server_name":"192.0.2.10","insecure":true}},
                {"type":"hysteria2","tag":"hy2s","server":"192.0.2.11","server_port":443,"password":"pw2",
                 "up_mbps":50,"down_mbps":100,"obfs":{"type":"salamander","password":"obf"},
                 "tls":{"enabled":true,"server_name":"example.com","insecure":false}},
                {"type":"direct","tag":"direct"}
            ],
            "route":{"final":"proxy"}
        })";
        ncore::CoreConfig cfg;
        std::string err;
        assert(ncore::parseCoreConfigJson(hy2Json, cfg, err));
        const auto *h1 = cfg.findOutbound("proxy");
        assert(h1 && h1->type == "hysteria2" && h1->serverPort == 8443 && h1->password == "pw" && h1->tls && h1->allowInsecure);
        const auto *h2 = cfg.findOutbound("hy2s");
        assert(h2 && h2->upMbps == 50 && h2->downMbps == 100 && h2->obfsType == "salamander" && h2->obfsPassword == "obf" && !h2->allowInsecure);

        // Strict TrafficProbe classification (no false positives on raw server address)
        auto &probe = ncore::TrafficProbe::instance();
        probe.setKeyword("dingding");

        ncore::OutboundConfig plainTcp;
        plainTcp.type = "vmess";
        plainTcp.server = "dingding.example.com";
        plainTcp.transport = ncore::TransportType::Tcp;
        plainTcp.tls = false;
        assert(probe.classifyOutbound(plainTcp) == ncore::TrafficBucket::ObfsUnmatched);

        ncore::OutboundConfig tlsTcpWithSni;
        tlsTcpWithSni.type = "vmess";
        tlsTcpWithSni.server = "192.0.2.20";
        tlsTcpWithSni.transport = ncore::TransportType::Tcp;
        tlsTcpWithSni.tls = true;
        tlsTcpWithSni.sni = "tms.dingding.com";
        assert(probe.classifyOutbound(tlsTcpWithSni) == ncore::TrafficBucket::ObfsMatched);

        ncore::OutboundConfig wsNoExplicitObfs;
        wsNoExplicitObfs.type = "vmess";
        wsNoExplicitObfs.server = "dingding.example.com";
        wsNoExplicitObfs.transport = ncore::TransportType::Ws;
        wsNoExplicitObfs.path = "/ws";
        assert(probe.classifyOutbound(wsNoExplicitObfs) == ncore::TrafficBucket::ObfsUnmatched);

        ncore::OutboundConfig httpWithHost;
        httpWithHost.type = "vmess";
        httpWithHost.server = "192.0.2.21";
        httpWithHost.transport = ncore::TransportType::Http;
        httpWithHost.host = "tms.dingding.com";
        assert(probe.classifyOutbound(httpWithHost) == ncore::TrafficBucket::ObfsMatched);

        ncore::OutboundConfig hy2NoObfs;
        hy2NoObfs.type = "hysteria2";
        hy2NoObfs.server = "dingding.example.com";
        hy2NoObfs.tls = true;
        assert(probe.classifyOutbound(hy2NoObfs) == ncore::TrafficBucket::ObfsUnmatched);

        ncore::OutboundConfig hy2Salamander;
        hy2Salamander.type = "hysteria2";
        hy2Salamander.server = "192.0.2.22";
        hy2Salamander.obfsType = "salamander";
        hy2Salamander.obfsPassword = "my-dingding-obfs";
        assert(probe.classifyOutbound(hy2Salamander) == ncore::TrafficBucket::ObfsMatched);
    }

    std::printf("PASS all core_cpp host unit tests (crypto, shake128, config, traffic probe, hysteria2)\n");
    return 0;
}
