#include "../../mac_mirror_viewer/include/frame_gen_mode.h"
#include "../../mac_mirror_viewer/include/rfb_session.h"
#include "../../mac_mirror_viewer/core_client/miniz.h"
#include "../../mac_mirror_viewer/core_client/rfb_adaptive.h"
#include "../../mac_mirror_viewer/core_client/rfb_crypto.h"
#include "../../mac_mirror_viewer/core_client/rfb_decoder.h"
#include "../../mac_mirror_viewer/core_client/rfb_key_queue.h"
#include "../../mac_mirror_viewer/core_client/rfb_transport.h"
#include "../../mac_mirror_viewer/core_client/text_helper_client.h"
#include "../../mac_mirror_viewer/core_client/plugin_protocol.h"
#include "../../mac_mirror_viewer/core_client/audio_protocol.h"
#include "../../mac_mirror_viewer/core_client/audio_client.h"
#include "../../mac_mirror_viewer/win_ui/cli_options.h"
#include "../../mac_mirror_viewer/win_ui/clipboard_text.h"
#include "../../mac_mirror_viewer/win_ui/keymap_win32.h"
#include "../../mac_mirror_viewer/win_ui/korean_ime_2bulsik.h"
#include "../../mac_mirror_viewer/win_ui/magic_text_overlay.h"
#include "../../mac_mirror_viewer/win_ui/predictive_scroll.h"
#include "../../mac_mirror_viewer/win_ui/app_switch.h"
#ifdef _WIN32
#include "../../mac_mirror_viewer/win_ui/plugin_overlay_renderer.h"
#endif

#if __has_include("../../mac_mirror_viewer/win_ui/d3d_frame_interpolator.h")
#include "../../mac_mirror_viewer/win_ui/d3d_frame_interpolator.h"
#define TEST_HAS_FRAME_INTERPOLATOR 1
#elif __has_include("d3d_frame_interpolator.h")
#include "d3d_frame_interpolator.h"
#define TEST_HAS_FRAME_INTERPOLATOR 1
#else
#define TEST_HAS_FRAME_INTERPOLATOR 0
#endif

#if __has_include("../../mac_mirror_viewer/win_ui/neural_flow_weights.h")
#include "../../mac_mirror_viewer/win_ui/neural_flow_weights.h"
#define TEST_HAS_NEURAL_FLOW_WEIGHTS 1
#elif __has_include("neural_flow_weights.h")
#include "neural_flow_weights.h"
#define TEST_HAS_NEURAL_FLOW_WEIGHTS 1
#else
#define TEST_HAS_NEURAL_FLOW_WEIGHTS 0
#endif

#if __has_include("../../mac_mirror_viewer/win_ui/periodic_anim_learner.h")
#include "../../mac_mirror_viewer/win_ui/periodic_anim_learner.h"
#define TEST_HAS_PERIODIC_ANIM_LEARNER 1
#elif __has_include("periodic_anim_learner.h")
#include "periodic_anim_learner.h"
#define TEST_HAS_PERIODIC_ANIM_LEARNER 1
#else
#define TEST_HAS_PERIODIC_ANIM_LEARNER 0
#endif

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <wrl/client.h>
#include "../../mac_mirror_viewer/win_ui/scroll_compositor.h"
#include "../../mac_mirror_viewer/win_ui/app_switch_compositor.h"
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace {

using namespace mac_mirror;

int g_failures = 0;
int g_checks = 0;

#define CHECK_TRUE(expr)                                                                  \
    do {                                                                                  \
        ++g_checks;                                                                       \
        if (!(expr)) {                                                                    \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << ": " #expr << "\n";  \
            ++g_failures;                                                                 \
            return;                                                                       \
        }                                                                                 \
    } while (0)

#define CHECK_EQ(a, b)                                                                    \
    do {                                                                                  \
        ++g_checks;                                                                       \
        auto _va = (a);                                                                   \
        auto _vb = (b);                                                                   \
        if (!(_va == _vb)) {                                                              \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << ": " #a " == " #b    \
                      << " (" << _va << " vs " << _vb << ")\n";                           \
            ++g_failures;                                                                 \
            return;                                                                       \
        }                                                                                 \
    } while (0)

std::vector<uint8_t> HexToBytes(const std::string& hex) {
    std::vector<uint8_t> out;
    out.reserve(hex.size() / 2);
    auto nibble = [](char c) -> uint8_t {
        if (c >= '0' && c <= '9') return static_cast<uint8_t>(c - '0');
        if (c >= 'a' && c <= 'f') return static_cast<uint8_t>(10 + (c - 'a'));
        if (c >= 'A' && c <= 'F') return static_cast<uint8_t>(10 + (c - 'A'));
        return 0;
    };
    for (size_t i = 0; i + 1 < hex.size(); i += 2) {
        out.push_back(static_cast<uint8_t>((nibble(hex[i]) << 4) | nibble(hex[i + 1])));
    }
    return out;
}

std::string BytesToHex(const uint8_t* data, size_t len) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string s;
    s.reserve(len * 2);
    for (size_t i = 0; i < len; ++i) {
        s.push_back(kHex[(data[i] >> 4) & 0x0F]);
        s.push_back(kHex[data[i] & 0x0F]);
    }
    return s;
}

// Exact 4096-bit (512-byte) RFC 3526 Group 16 MODP prime advertised by macOS screensharingd!
const std::vector<uint8_t>& GetMacRfc3526Prime4096() {
    static const std::vector<uint8_t> kPrime = HexToBytes(
        "ffffffffffffffffc90fdaa22168c234c4c6628b80dc1cd1"
        "29024e088a67cc74020bbea63b139b22514a08798e3404dd"
        "ef9519b3cd3a431b302b0a6df25f14374fe1356d6d51c245"
        "e485b576625e7ec6f44c42e9a637ed6b0bff5cb6f406b7ed"
        "ee386bfb5a899fa5ae9f24117c4b1fe649286651ece45b3d"
        "c2007cb8a163bf0598da48361c55d39a69163fa8fd24cf5f"
        "83655d23dca3ad961c62f356208552bb9ed529077096966d"
        "670c354e4abc9804f1746c08ca18217c32905e462e36ce3b"
        "e39e772c180e86039b2783a2ec07a28fb5c55df06f4c52c9"
        "de2bcbf6955817183995497cea956ae515d2261898fa0510"
        "15728e5a8AAAC42DAD33170D04507A33A85521ABDF1CBA64"
        "ECFB850458DBEF0A8AEA71575D060C7DB3970F85A6E1E4C7"
        "ABF5AE8CDB0933D71E8C94E04A25619DCEE3D2261AD2EE6B"
        "F12FFA06D98A0864D87602733EC86A64521F2B18177B200C"
        "BBE117577A615D6C770988C0BAD946E208E24FA074E5AB31"
        "43DB5BFCE0FD108E4B82D120A92108011A723C12A787E6D7"
        "88719A10BDBA5B2699C327186AF4E23C1A946834B6150BDA"
        "2583E9CA2AD44CE8DBBBC2DB04DE8EF92E8EFC141FBECAA6"
        "287C59474E6BC05D99B2964FA090C3A2233BA186515BE7ED"
        "1F612970CEE2D7AFB81BDD762170481CD0069127D5B05AA9"
        "93B4EA988D8FDDC186FFB7DC90A6C08F4DF435C934063199"
        "FFFFFFFFFFFFFFFF");
    return kPrime;
}

class MemoryByteReader {
public:
    explicit MemoryByteReader(std::vector<uint8_t> data) : data_(std::move(data)) {}

    RfbDecoder::ByteReadFn Fn() {
        return [this](void* dst, size_t len, std::string* err) -> bool {
            if (pos_ + len > data_.size()) {
                if (err) *err = "MemoryByteReader EOF";
                return false;
            }
            if (len > 0) {
                std::memcpy(dst, data_.data() + pos_, len);
                pos_ += len;
            }
            return true;
        };
    }

private:
    std::vector<uint8_t> data_;
    size_t pos_ = 0;
};

void AppendBE32(std::vector<uint8_t>* buf, uint32_t v) {
    buf->push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
    buf->push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    buf->push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    buf->push_back(static_cast<uint8_t>(v & 0xFFu));
}

void AppendBE16(std::vector<uint8_t>* buf, uint16_t v) {
    buf->push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    buf->push_back(static_cast<uint8_t>(v & 0xFFu));
}

std::vector<uint8_t> DeflateSyncFlush(mz_stream* zs, const std::vector<uint8_t>& plain) {
    std::vector<uint8_t> out;
    out.resize(plain.size() + 256u + (plain.size() / 16u));
    zs->next_in = plain.data();
    zs->avail_in = static_cast<unsigned int>(plain.size());
    size_t written = 0;
    while (true) {
        if (written == out.size()) {
            out.resize(out.size() * 2u);
        }
        unsigned int space = static_cast<unsigned int>(out.size() - written);
        zs->next_out = out.data() + written;
        zs->avail_out = space;
        int rc = mz_deflate(zs, MZ_SYNC_FLUSH);
        written += (space - zs->avail_out);
        if (rc != MZ_OK || (zs->avail_in == 0 && zs->avail_out > 0)) {
            break;
        }
    }
    out.resize(written);

    std::vector<uint8_t> framed;
    framed.reserve(4u + out.size());
    AppendBE32(&framed, static_cast<uint32_t>(out.size()));
    framed.insert(framed.end(), out.begin(), out.end());
    return framed;
}

// ============================================================================
// 1. SOCKS5 Framing & Endpoint Parsing Tests
// ============================================================================
void TestSocks5Framing() {
    Endpoint ep{};
    std::string err;

    CHECK_TRUE(ParseHostPortSpec("127.0.0.1:1055", 0, &ep, &err));
    CHECK_EQ(ep.host, std::string("127.0.0.1"));
    CHECK_EQ(ep.port, 1055);

    CHECK_TRUE(ParseHostPortSpec("  [fd7a:115c:a1e0::42]:1080  ", 0, &ep, &err));
    CHECK_EQ(ep.host, std::string("fd7a:115c:a1e0::42"));
    CHECK_EQ(ep.port, 1080);

    CHECK_TRUE(ParseHostPortSpec("100.64.0.10", 5900, &ep, &err));
    CHECK_EQ(ep.host, std::string("100.64.0.10"));
    CHECK_EQ(ep.port, 5900);

    CHECK_TRUE(!ParseHostPortSpec("127.0.0.1:0", 0, &ep, &err));
    CHECK_TRUE(!ParseHostPortSpec("127.0.0.1:65536", 0, &ep, &err));
    CHECK_TRUE(!ParseHostPortSpec("[::1:1055", 0, &ep, &err));

    // IPv4 ATYP=0x01
    std::vector<uint8_t> pkt;
    CHECK_TRUE(BuildSocks5ConnectRequest("100.64.0.10", 5900, &pkt, &err));
    std::vector<uint8_t> expected_v4 = {0x05, 0x01, 0x00, 0x01, 100, 64, 0, 10, 0x17, 0x0C};
    CHECK_TRUE(pkt == expected_v4);

    // IPv6 ATYP=0x04
    CHECK_TRUE(BuildSocks5ConnectRequest("[::1]", 5900, &pkt, &err));
    CHECK_EQ(pkt.size(), static_cast<size_t>(4 + 16 + 2));
    CHECK_EQ(pkt[0], 0x05);
    CHECK_EQ(pkt[3], 0x04);
    for (size_t i = 4; i < 19; ++i) CHECK_EQ(pkt[i], 0x00);
    CHECK_EQ(pkt[19], 0x01);
    CHECK_EQ(pkt[20], 0x17);
    CHECK_EQ(pkt[21], 0x0C);

    // Domain ATYP=0x03
    std::string domain = "my-macbook.tailnet.ts.net";
    CHECK_TRUE(BuildSocks5ConnectRequest(domain, 5900, &pkt, &err));
    CHECK_EQ(pkt.size(), 4u + 1u + domain.size() + 2u);
    CHECK_EQ(pkt[3], 0x03);
    CHECK_EQ(pkt[4], static_cast<uint8_t>(domain.size()));
    CHECK_EQ(std::string(pkt.begin() + 5, pkt.end() - 2), domain);
    CHECK_EQ(pkt[pkt.size() - 2], 0x17);
    CHECK_EQ(pkt[pkt.size() - 1], 0x0C);

    // Reject >255 byte domain
    std::string huge_domain(256, 'a');
    CHECK_TRUE(!BuildSocks5ConnectRequest(huge_domain, 5900, &pkt, &err));
}

// ============================================================================
// 2. Apple DH (SecurityType 30) & VncAuth (SecurityType 2) Crypto Tests
// ============================================================================
void TestCryptoAndAppleDh() {
    // RFC 1321 MD5 vectors
    uint8_t md5_out[16];
    const char* abc = "abc";
    CHECK_TRUE(Md5Hash(reinterpret_cast<const uint8_t*>(abc), 3, md5_out));
    CHECK_EQ(BytesToHex(md5_out, 16), std::string("900150983cd24fb0d6963f7d28e17f72"));

    // NIST FIPS-197 AES-128-ECB vector + 128-byte round-trip
    auto aes_key = HexToBytes("2b7e151628aed2a6abf7158809cf4f3c");
    auto aes_pt = HexToBytes("3243f6a8885a308d313198a2e0370734");
    uint8_t aes_ct[16] = {};
    uint8_t aes_dec[16] = {};
    CHECK_TRUE(Aes128EcbEncrypt(aes_key.data(), aes_pt.data(), 16, aes_ct));
    CHECK_EQ(BytesToHex(aes_ct, 16), std::string("3925841d02dc09fbdc118597196a0b32"));
    CHECK_TRUE(Aes128EcbDecrypt(aes_key.data(), aes_ct, 16, aes_dec));
    CHECK_EQ(BytesToHex(aes_dec, 16), std::string("3243f6a8885a308d313198a2e0370734"));

    // VncAuth bit-reversal + DES-ECB vectors
    CHECK_EQ(ReverseByteBits(0x01u), 0x80u);
    CHECK_EQ(ReverseByteBits(0x80u), 0x01u);
    CHECK_EQ(ReverseByteBits(0x42u), 0x42u);
    CHECK_EQ(ReverseByteBits(0x56u), 0x6Au);

    auto ch1 = HexToBytes("318e90d502a379a7b1583c35db772138");
    uint8_t vnc_resp1[16] = {};
    CHECK_TRUE(EncryptVncAuthChallenge(ch1.data(), "BBBBBBBB", vnc_resp1));
    CHECK_EQ(BytesToHex(vnc_resp1, 16), std::string("1d214ef554123712a0dc9bcf003c27f4"));

    auto ch2 = HexToBytes("0123456789abcdefdeadbeefcafebabe");
    uint8_t vnc_resp2[16] = {};
    CHECK_TRUE(EncryptVncAuthChallenge(ch2.data(), "VncPass!ExtraIgnoredChars", vnc_resp2));
    CHECK_EQ(BytesToHex(vnc_resp2, 16), std::string("3dc64e8efd741f85036d585bae43394e"));

    // Apple Diffie-Hellman (SecurityType 30) full 4096-bit Group 16 server<->client round-trip!
    const auto& prime = GetMacRfc3526Prime4096();
    CHECK_EQ(prime.size(), static_cast<size_t>(512));

    uint8_t gen_be[2] = {0x00, 0x05};  // g = 5 (exact generator used by macOS screensharingd!)
    std::vector<uint8_t> server_priv(64, 0xA5u);
    server_priv[0] = 0x93u;
    server_priv[63] = 0x37u;

    std::vector<uint8_t> server_pub;
    CHECK_TRUE(ModExpBigEndian(gen_be, 2, server_priv.data(), server_priv.size(),
                               prime.data(), 512, &server_pub));
    CHECK_EQ(server_pub.size(), static_cast<size_t>(512));

    std::vector<uint8_t> dh_packet;
    std::string err;
    CHECK_TRUE(BuildAppleDhResponse(5, 512, prime.data(), server_pub.data(),
                                    "macuser", "AppleScreenShare!2026",
                                    &dh_packet, &err));
    CHECK_EQ(dh_packet.size(), static_cast<size_t>(128 + 512));

    // Simulate macOS screensharingd decrypting client's response
    const uint8_t* enc_creds = dh_packet.data();
    const uint8_t* client_pub = dh_packet.data() + 128;

    std::vector<uint8_t> server_shared;
    CHECK_TRUE(ModExpBigEndian(client_pub, 512, server_priv.data(), server_priv.size(),
                               prime.data(), 512, &server_shared));
    CHECK_EQ(server_shared.size(), static_cast<size_t>(512));

    uint8_t derived_aes_key[16];
    CHECK_TRUE(Md5Hash(server_shared.data(), server_shared.size(), derived_aes_key));

    uint8_t decrypted_creds[128] = {};
    CHECK_TRUE(Aes128EcbDecrypt(derived_aes_key, enc_creds, 128, decrypted_creds));

    std::string got_user(reinterpret_cast<const char*>(decrypted_creds));
    std::string got_pass(reinterpret_cast<const char*>(decrypted_creds + 64));
    CHECK_EQ(got_user, std::string("macuser"));
    CHECK_EQ(got_pass, std::string("AppleScreenShare!2026"));

    // Verify random padding after NUL terminator is populated (not all zeros)
    bool user_pad_nonzero = false;
    for (size_t i = got_user.size() + 1; i < 64; ++i) {
        if (decrypted_creds[i] != 0) user_pad_nonzero = true;
    }
    bool pass_pad_nonzero = false;
    for (size_t i = 64 + got_pass.size() + 1; i < 128; ++i) {
        if (decrypted_creds[i] != 0) pass_pad_nonzero = true;
    }
    CHECK_TRUE(user_pad_nonzero);
    CHECK_TRUE(pass_pad_nonzero);

    // Reject degenerate server public keys (0, 1, or == prime)
    std::vector<uint8_t> bad_pub(512, 0u);
    CHECK_TRUE(!BuildAppleDhResponse(5, 512, prime.data(), bad_pub.data(), "u", "p", &dh_packet, &err));
    bad_pub.back() = 1u;
    CHECK_TRUE(!BuildAppleDhResponse(5, 512, prime.data(), bad_pub.data(), "u", "p", &dh_packet, &err));
    CHECK_TRUE(!BuildAppleDhResponse(5, 512, prime.data(), prime.data(), "u", "p", &dh_packet, &err));
}

// ============================================================================
// 3. ZRLE (Solid, Packed Palette, Plain RLE, Palette RLE, Raw), CopyRect & RichCursor
// ============================================================================
void TestDecodersAndCursor() {
    RfbDecoder dec;
    CHECK_TRUE(dec.ResetSession(140, 130, RfbPixelFormat::Bgrx8888()));

    mz_stream zs{};
    CHECK_EQ(mz_deflateInit(&zs, MZ_DEFAULT_COMPRESSION), MZ_OK);

    // Frame 1: 4 tiles across a 128x128 ZRLE rect (each tile 64x64) in 32-bit BGRX8888 (3-byte CPIXEL [B,G,R])
    //   Tile (0,0): subenc 1  -> Solid color (B=0x10, G=0x20, R=0x30)
    //   Tile (64,0): subenc 2 -> 2-color Packed Palette (checkerboard)
    //   Tile (0,64): subenc 128 -> Plain RLE (2000 pixels color A + 2096 pixels color B, testing >255 runs!)
    //   Tile (64,64): subenc 0 -> Raw CPIXEL tile (gradient)
    std::vector<uint8_t> zrle_uncomp1;

    // Tile (0,0): Solid
    zrle_uncomp1.push_back(1u);
    zrle_uncomp1.insert(zrle_uncomp1.end(), {0x10u, 0x20u, 0x30u});

    // Tile (64,0): Packed 2-color palette (1 bit per pixel -> 8 bytes per 64px row)
    zrle_uncomp1.push_back(2u);
    zrle_uncomp1.insert(zrle_uncomp1.end(), {0xAAu, 0xBBu, 0xCCu});  // idx 0
    zrle_uncomp1.insert(zrle_uncomp1.end(), {0x11u, 0x22u, 0x33u});  // idx 1
    for (int r = 0; r < 64; ++r) {
        uint8_t pattern = (r % 2 == 0) ? 0xAAu : 0x55u;  // alternating 1,0,1,0...
        for (int b = 0; b < 8; ++b) zrle_uncomp1.push_back(pattern);
    }

    // Tile (0,64): Plain RLE (total 64*64 = 4096 pixels: 2000 + 2096)
    zrle_uncomp1.push_back(128u);
    auto append_rle_len = [](std::vector<uint8_t>* out, size_t len) {
        size_t rem = len - 1u;
        while (rem >= 255u) {
            out->push_back(255u);
            rem -= 255u;
        }
        out->push_back(static_cast<uint8_t>(rem));
    };
    zrle_uncomp1.insert(zrle_uncomp1.end(), {0x01u, 0x02u, 0x03u});
    append_rle_len(&zrle_uncomp1, 2000u);
    zrle_uncomp1.insert(zrle_uncomp1.end(), {0xFDu, 0xFEu, 0xFFu});
    append_rle_len(&zrle_uncomp1, 2096u);

    // Tile (64,64): Raw 64x64 CPIXEL
    zrle_uncomp1.push_back(0u);
    for (int r = 0; r < 64; ++r) {
        for (int c = 0; c < 64; ++c) {
            zrle_uncomp1.push_back(static_cast<uint8_t>(c));
            zrle_uncomp1.push_back(static_cast<uint8_t>(r));
            zrle_uncomp1.push_back(0x7Fu);
        }
    }

    auto pkt1 = DeflateSyncFlush(&zs, zrle_uncomp1);
    MemoryByteReader rdr1(pkt1);
    DecodeOutcome out1{};
    std::string err;
    CHECK_TRUE(dec.DecodeRectangle(0, 0, 128, 128, rfb_encoding::kZRLE, rdr1.Fn(), &out1, nullptr, &err));
    CHECK_EQ(static_cast<int>(out1), static_cast<int>(DecodeOutcome::PixelRectUpdated));

    auto check_px = [&](uint32_t x, uint32_t y, uint8_t b, uint8_t g, uint8_t r) {
        const uint8_t* p = dec.PixelsBgra() + (y * dec.StrideBytes()) + x * 4u;
        CHECK_EQ(p[0], b);
        CHECK_EQ(p[1], g);
        CHECK_EQ(p[2], r);
        CHECK_EQ(p[3], 0xFFu);
    };

    check_px(0, 0, 0x10u, 0x20u, 0x30u);
    check_px(63, 63, 0x10u, 0x20u, 0x30u);
    check_px(64, 0, 0x11u, 0x22u, 0x33u);   // MSB of 0xAA is 1 -> palette[1]
    check_px(65, 0, 0xAAu, 0xBBu, 0xCCu);   // next bit of 0xAA is 0 -> palette[0]
    check_px(0, 64, 0x01u, 0x02u, 0x03u);   // Plain RLE run 1
    check_px(63, 127, 0xFDu, 0xFEu, 0xFFu); // Plain RLE run 2
    check_px(74, 84, 10u, 20u, 0x7Fu);      // Raw tile (c=10, r=20)

    // Frame 2 on SAME continuous zlib stream: odd-width 13x5 tile testing 4-bit packed palette + Palette RLE!
    std::vector<uint8_t> zrle_uncomp2;
    zrle_uncomp2.push_back(131u);  // Palette RLE with 3 colors (131 - 128 = 3)
    zrle_uncomp2.insert(zrle_uncomp2.end(), {0x40u, 0x50u, 0x60u});  // pal 0
    zrle_uncomp2.insert(zrle_uncomp2.end(), {0x70u, 0x80u, 0x90u});  // pal 1
    zrle_uncomp2.insert(zrle_uncomp2.end(), {0xA0u, 0xB0u, 0xC0u});  // pal 2
    zrle_uncomp2.push_back(0x00u);        // 1 pixel of pal 0
    zrle_uncomp2.push_back(0x80u | 0x01u); // RLE run of pal 1, length = 60
    zrle_uncomp2.push_back(59u);
    zrle_uncomp2.push_back(0x80u | 0x02u); // RLE run of pal 2, length = 4 (total 1 + 60 + 4 = 65 = 13*5)
    zrle_uncomp2.push_back(3u);

    auto pkt2 = DeflateSyncFlush(&zs, zrle_uncomp2);
    mz_deflateEnd(&zs);

    MemoryByteReader rdr2(pkt2);
    CHECK_TRUE(dec.DecodeRectangle(127, 120, 13, 5, rfb_encoding::kZRLE, rdr2.Fn(), &out1, nullptr, &err));
    check_px(127, 120, 0x40u, 0x50u, 0x60u);
    check_px(128, 120, 0x70u, 0x80u, 0x90u);
    check_px(139, 124, 0xA0u, 0xB0u, 0xC0u);

    // CopyRect overlapping downward & rightward scroll test:
    // Copy 32x32 from (50, 50) -> (58, 58) (overlaps both horizontally and vertically!)
    uint8_t expected_overlap[32][32][4];
    for (uint32_t ry = 0; ry < 32; ++ry) {
        for (uint32_t rx = 0; rx < 32; ++rx) {
            const uint8_t* sp = dec.PixelsBgra() + (50 + ry) * dec.StrideBytes() + (50 + rx) * 4u;
            std::memcpy(expected_overlap[ry][rx], sp, 4);
        }
    }
    std::vector<uint8_t> copy_payload;
    AppendBE16(&copy_payload, 50);
    AppendBE16(&copy_payload, 50);
    MemoryByteReader copy_rdr(copy_payload);
    CHECK_TRUE(dec.DecodeRectangle(58, 58, 32, 32, rfb_encoding::kCopyRect, copy_rdr.Fn(), &out1, nullptr, &err));
    for (uint32_t ry = 0; ry < 32; ++ry) {
        for (uint32_t rx = 0; rx < 32; ++rx) {
            check_px(58 + rx, 58 + ry,
                     expected_overlap[ry][rx][0],
                     expected_overlap[ry][rx][1],
                     expected_overlap[ry][rx][2]);
        }
    }

    // 16-bit RGB565 Raw decode test: pure Red (31 << 11 = 0xF800) -> B=0, G=0, R=255
    dec.SetPixelFormat(RfbPixelFormat::Rgb565());
    std::vector<uint8_t> raw565 = {0x00u, 0xF8u, 0xE0u, 0x07u, 0x1Fu, 0x00u};  // Red, Green, Blue
    MemoryByteReader raw565_rdr(raw565);
    CHECK_TRUE(dec.DecodeRectangle(0, 129, 3, 1, rfb_encoding::kRaw, raw565_rdr.Fn(), &out1, nullptr, &err));
    check_px(0, 129, 0u, 0u, 255u);
    check_px(1, 129, 0u, 255u, 0u);
    check_px(2, 129, 255u, 0u, 0u);

    // RichCursor (-239): blank 0x0 cursor, all-transparent 8x8 cursor, and visible 9x2 cursor
    dec.SetPixelFormat(RfbPixelFormat::Bgrx8888());
    CursorState cur{};
    MemoryByteReader empty_rdr({});
    CHECK_TRUE(dec.DecodeRectangle(0, 0, 0, 0, rfb_encoding::kCursor, empty_rdr.Fn(), &out1, &cur, &err));
    CHECK_EQ(static_cast<int>(out1), static_cast<int>(DecodeOutcome::CursorUpdated));
    CHECK_TRUE(cur.has_server_cursor);
    CHECK_TRUE(cur.cursor_is_blank);

    std::vector<uint8_t> trans_cur(8 * 8 * 4 + 8, 0u);  // 8x8 pixels + 8 zero mask bytes
    MemoryByteReader trans_rdr(trans_cur);
    CHECK_TRUE(dec.DecodeRectangle(2, 3, 8, 8, rfb_encoding::kCursor, trans_rdr.Fn(), &out1, &cur, &err));
    CHECK_TRUE(cur.cursor_is_blank);

    // 9x2 cursor (mask stride = 2 bytes/row): pixel (0,0) and pixel (8,1) opaque!
    std::vector<uint8_t> vis_cur(9 * 2 * 4 + 2 * 2, 0u);
    vis_cur[0] = 0x12u; vis_cur[1] = 0x34u; vis_cur[2] = 0x56u; vis_cur[3] = 0xFFu;
    size_t idx_8_1 = (1 * 9 + 8) * 4;
    vis_cur[idx_8_1 + 0] = 0x9Au; vis_cur[idx_8_1 + 1] = 0xBCu; vis_cur[idx_8_1 + 2] = 0xDEu;
    size_t mask_off = 9 * 2 * 4;
    vis_cur[mask_off + 0] = 0x80u;  // row 0 col 0
    vis_cur[mask_off + 3] = 0x80u;  // row 1 col 8 (MSB of 2nd byte in row 1)
    MemoryByteReader vis_rdr(vis_cur);
    CHECK_TRUE(dec.DecodeRectangle(1, 1, 9, 2, rfb_encoding::kCursor, vis_rdr.Fn(), &out1, &cur, &err));
    CHECK_TRUE(!cur.cursor_is_blank);
    CHECK_EQ(cur.width, 9);
    CHECK_EQ(cur.height, 2);
    CHECK_EQ(cur.pixels_bgra[0], 0x12u);
    CHECK_EQ(cur.pixels_bgra[3], 0xFFu);
    CHECK_EQ(cur.pixels_bgra[4 + 3], 0x00u);  // pixel (1,0) transparent
    CHECK_EQ(cur.pixels_bgra[idx_8_1 + 2], 0xDEu);
    CHECK_EQ(cur.pixels_bgra[idx_8_1 + 3], 0xFFu);

    // Regression: stale 16bpp RGB565 ZRLE raw tile arriving right after SetPixelFormat(32bpp)
    // must NOT fail with "Truncated ZRLE raw tile" — decoder falls back to prev_format_ gracefully.
    {
        RfbDecoder tdec;
        CHECK_TRUE(tdec.ResetSession(4, 4, RfbPixelFormat::Rgb565()));
        tdec.SetPixelFormat(RfbPixelFormat::Bgrx8888());

        mz_stream zt{};
        CHECK_EQ(mz_deflateInit(&zt, MZ_DEFAULT_COMPRESSION), MZ_OK);

        // 4x4 raw tile in 16bpp RGB565 (1 + 16*2 = 33 bytes, whereas 32bpp CPIXEL expects 1 + 16*3 = 49 bytes)
        std::vector<uint8_t> stale_tile;
        stale_tile.push_back(0u);  // raw subencoding
        for (int i = 0; i < 16; ++i) {
            stale_tile.push_back(0x00u);
            stale_tile.push_back(0xF8u);  // pure red in RGB565 LE (0xF800)
        }
        auto pkt_stale = DeflateSyncFlush(&zt, stale_tile);
        MemoryByteReader r_stale(pkt_stale);
        CHECK_TRUE(tdec.DecodeRectangle(0, 0, 4, 4, rfb_encoding::kZRLE, r_stale.Fn(), &out1, nullptr, &err));
        CHECK_EQ(tdec.PixelsBgra()[2], 0xFFu);  // Red channel decoded accurately from 16bpp stale frame

        // Subsequent 32bpp CPIXEL raw tile decodes in the new 32bpp format and clears grace window
        std::vector<uint8_t> fresh_tile;
        fresh_tile.push_back(0u);
        for (int i = 0; i < 16; ++i) {
            fresh_tile.push_back(0xCCu);  // B
            fresh_tile.push_back(0xBBu);  // G
            fresh_tile.push_back(0xAAu);  // R
        }
        auto pkt_fresh = DeflateSyncFlush(&zt, fresh_tile);
        mz_deflateEnd(&zt);
        MemoryByteReader r_fresh(pkt_fresh);
        CHECK_TRUE(tdec.DecodeRectangle(0, 0, 4, 4, rfb_encoding::kZRLE, r_fresh.Fn(), &out1, nullptr, &err));
        CHECK_EQ(tdec.PixelsBgra()[0], 0xCCu);
        CHECK_EQ(tdec.PixelsBgra()[1], 0xBBu);
        CHECK_EQ(tdec.PixelsBgra()[2], 0xAAu);
    }
}

// ============================================================================
// 4. Adaptive Quality & 6ms Pointer Rate-Limiter Transitions
// ============================================================================
void TestAdaptiveQualityTransitions() {
    using Clock = AdaptiveQualityController::Clock;
    AdaptiveQualityController ctrl(QualityMode::Adaptive);
    auto t0 = Clock::now();

    // Idle start -> 32bpp BGRX8888
    auto d0 = ctrl.PeekDecision(t0, 32);
    CHECK_EQ(d0.target_bpp, 32);
    CHECK_TRUE(!d0.format_changed);

    // First pointer event sends immediately (0ms delay), sub-6ms pure moves coalesce
    auto p1 = ctrl.OnPointerInput(t0, 100, 100, 0);
    CHECK_TRUE(p1.has_value());
    auto p2 = ctrl.OnPointerInput(t0 + std::chrono::milliseconds(2), 120, 110, 0);
    CHECK_TRUE(!p2.has_value());
    auto p3 = ctrl.OnPointerInput(t0 + std::chrono::milliseconds(4), 140, 120, 0);
    CHECK_TRUE(!p3.has_value());
    CHECK_TRUE(ctrl.HasPendingPointer());

    // Pure hover moves (button_mask == 0) stay 32bpp so SetPixelFormat doesn't churn on cursor hover
    auto d_hover = ctrl.PeekDecision(t0 + std::chrono::milliseconds(4), 32);
    CHECK_EQ(d_hover.target_bpp, 32);
    CHECK_TRUE(!d_hover.format_changed);

    // At +6ms, FlushPendingPointer emits the latest coalesced coordinate (140, 120)
    auto flushed = ctrl.FlushPendingPointer(t0 + std::chrono::milliseconds(6));
    CHECK_TRUE(flushed.has_value());
    CHECK_EQ(flushed->x, 140);
    CHECK_EQ(flushed->y, 120);

    // Button press ALWAYS bypasses 6ms rate-limiting immediately!
    auto click = ctrl.OnPointerInput(t0 + std::chrono::milliseconds(7), 140, 120, rfb_button::kLeft);
    CHECK_TRUE(click.has_value());
    CHECK_EQ(click->button_mask, rfb_button::kLeft);

    // Active drag movement (button_mask != 0) switches to 16bpp RGB565!
    auto drag = ctrl.OnPointerInput(t0 + std::chrono::milliseconds(14), 180, 150, rfb_button::kLeft);
    CHECK_TRUE(drag.has_value());
    auto d_burst = ctrl.PeekDecision(t0 + std::chrono::milliseconds(14), 32);
    CHECK_EQ(d_burst.target_bpp, 16);
    CHECK_TRUE(d_burst.format_changed);
    ctrl.CommitAppliedFormat(16, false);

    // At +240ms after last burst activity (t0 + 14ms + 240ms = t0 + 254ms): still 16bpp
    auto d_hold = ctrl.PeekDecision(t0 + std::chrono::milliseconds(254), 16);
    CHECK_EQ(d_hold.target_bpp, 16);

    // At >= 250ms idle (t0 + 14ms + 251ms = t0 + 265ms): switches back to 32bpp + full refresh!
    auto d_sharp = ctrl.PeekDecision(t0 + std::chrono::milliseconds(265), 16);
    CHECK_EQ(d_sharp.target_bpp, 32);
    CHECK_TRUE(d_sharp.format_changed);
    CHECK_TRUE(d_sharp.request_full_refresh);
    ctrl.CommitAppliedFormat(32, true);

    // Wheel scroll must NOT churn SetPixelFormat (stays 32bpp so CopyRect+ZRLE streams smoothly)
    // and paces multi-step scroll smoothly at 6ms intervals with batching on deep backlogs
    // and instant direction reversal.
    auto tw = t0 + std::chrono::milliseconds(500);
    auto w1 = ctrl.OnWheelInput(tw, 300, 200, 3, 0, 0);
    CHECK_TRUE(w1.has_value());
    CHECK_EQ(w1->dv, 1);
    CHECK_EQ(w1->dh, 0);
    CHECK_TRUE(ctrl.HasPendingWheel());
    CHECK_EQ(ctrl.PeekDecision(tw + std::chrono::milliseconds(4), 32).target_bpp, 32);

    // Before 6ms elapses, FlushPendingWheel waits
    CHECK_TRUE(!ctrl.FlushPendingWheel(tw + std::chrono::milliseconds(3)).has_value());
    // At +6ms and +12ms, remaining 2 steps flush one at a time
    auto w2 = ctrl.FlushPendingWheel(tw + std::chrono::milliseconds(6));
    CHECK_TRUE(w2.has_value());
    CHECK_EQ(w2->dv, 1);
    auto w3 = ctrl.FlushPendingWheel(tw + std::chrono::milliseconds(12));
    CHECK_TRUE(w3.has_value());
    CHECK_EQ(w3->dv, 1);
    CHECK_TRUE(!ctrl.HasPendingWheel());

    // Deep backlog batches up to kMaxWheelBatchClicks (4) clicks in a single emission
    auto w_fast = ctrl.OnWheelInput(tw + std::chrono::milliseconds(30), 300, 200, 30, 0, 0);
    CHECK_TRUE(w_fast.has_value());
    CHECK_EQ(w_fast->dv, 4);
    CHECK_TRUE(ctrl.HasPendingWheel());

    // Direction reversal cancels queued opposite-direction backlog (+26) immediately
    auto w_rev = ctrl.OnWheelInput(tw + std::chrono::milliseconds(33), 300, 200, -1, 0, 0);
    CHECK_TRUE(!w_rev.has_value());  // paced inside 6ms window
    auto w_rev_flush = ctrl.FlushPendingWheel(tw + std::chrono::milliseconds(36));
    CHECK_TRUE(w_rev_flush.has_value());
    CHECK_EQ(w_rev_flush->dv, -1);
    CHECK_TRUE(!ctrl.HasPendingWheel());

    // ScrollWheelAccumulator: fine precision touchpad deltas, 6-step notched wheels,
    // reversal, idle reset, and native pixel scaling with rapid-spin acceleration.
    ScrollWheelAccumulator acc;
    CHECK_EQ(acc.Accumulate(10, 1000), 0);
    CHECK_EQ(acc.Accumulate(10, 1010), 1);    // 20 -> 1 fine step immediately
    CHECK_EQ(acc.Accumulate(120, 1020), 6);   // standard 120 detent -> 6 steps
    CHECK_EQ(acc.Accumulate(15, 1030), 0);
    CHECK_EQ(acc.remainder(), 15);
    // Direction reversal drops +15 remainder instead of eating -20
    CHECK_EQ(acc.Accumulate(-20, 1040), -1);
    CHECK_EQ(acc.remainder(), 0);
    // Idle gap >= 250ms clears stale remainder
    CHECK_EQ(acc.Accumulate(15, 1050), 0);
    CHECK_EQ(acc.Accumulate(10, 1310), 0);
    CHECK_EQ(acc.remainder(), 10);

    // Pixel scroll mode for mac-mirror-helper direct CGEvent injection
    acc.Reset();
    const int px_single = acc.AccumulatePixels(-120, 2000);
    CHECK_EQ(px_single, -84);
    const int px_fast1 = acc.AccumulatePixels(-120, 2040);
    const int px_fast2 = acc.AccumulatePixels(-120, 2080);
    CHECK_TRUE(px_fast1 < px_single);  // accelerates during rapid spin
    CHECK_TRUE(px_fast2 < px_fast1);
    // Direction reversal resets burst acceleration back to 1.0x
    CHECK_EQ(acc.AccumulatePixels(120, 2110), 84);
    // Precision touchpad fine delta maps cleanly without dropping
    acc.Reset();
    CHECK_EQ(acc.AccumulatePixels(12, 3000), 8);

    // User-configurable scroll_speed multiplier (0.5x .. 5.0x) scales both pixel & RFB paths
    acc.Reset();
    CHECK_EQ(acc.AccumulatePixels(-120, 4000, 2.0f), -168);
    acc.Reset();
    CHECK_EQ(acc.AccumulatePixels(-120, 4000, 0.5f), -42);
    acc.Reset();
    CHECK_EQ(acc.Accumulate(120, 4000, 2.0f), 12);
    acc.Reset();
    CHECK_EQ(acc.Accumulate(120, 4000, 0.5f), 3);

    // UiPrefs & CLI --scroll-speed persistence / clamping
    {
        AppOptions opts{};
        CHECK_TRUE(ParseCommandLineArgs({"--scroll-speed", "3.4"}, &opts));
        CHECK_TRUE(opts.scroll_speed_set);
        CHECK_TRUE(std::fabs(opts.prefs.scroll_speed - 3.4f) < 0.01f);
        const std::string json = SerializeUiPrefsJson(opts.prefs);
        UiPrefs reloaded{};
        CHECK_TRUE(ParseUiPrefsJson(json, &reloaded));
        CHECK_TRUE(std::fabs(reloaded.scroll_speed - 3.4f) < 0.01f);
        CHECK_TRUE(std::fabs(ClampScrollSpeed(0.1f) - 0.5f) < 0.001f);
        CHECK_TRUE(std::fabs(ClampScrollSpeed(9.9f) - 5.0f) < 0.001f);
    }

    // Explicit Sharp / Turbo overrides
    ctrl.SetQualityMode(QualityMode::Turbo, tw + std::chrono::milliseconds(300));
    CHECK_EQ(ctrl.PeekDecision(tw + std::chrono::milliseconds(1000), 32).target_bpp, 16);
    ctrl.SetQualityMode(QualityMode::Sharp, tw + std::chrono::milliseconds(1100));
    CHECK_EQ(ctrl.PeekDecision(tw + std::chrono::milliseconds(1100), 16).target_bpp, 32);

    // RTT & FPS telemetry check
    auto tf = tw + std::chrono::milliseconds(2000);
    ctrl.OnUpdateRequestSent(tf, false);
    ctrl.OnUpdateCompleted(tf + std::chrono::milliseconds(14));
    CHECK_TRUE(ctrl.GetRttMs() >= 13.5 && ctrl.GetRttMs() <= 14.5);
    CHECK_EQ(ctrl.GetFramesReceived(), static_cast<uint64_t>(1));
}

// ============================================================================
// 5. End-to-End Mock RFB 003.889 + SOCKS5 Proxy Session Integration Test
// ============================================================================
#ifndef _WIN32
bool RecvAllPosix(int fd, void* dst, size_t len) {
    auto* p = static_cast<uint8_t*>(dst);
    size_t got = 0;
    while (got < len) {
        ssize_t n = ::recv(fd, p + got, len - got, 0);
        if (n <= 0) return false;
        got += static_cast<size_t>(n);
    }
    return true;
}

bool SendAllPosix(int fd, const void* src, size_t len) {
    const auto* p = static_cast<const uint8_t*>(src);
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = ::send(fd, p + sent, len - sent, 0);
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

int CreateLoopbackListener(uint16_t* out_port) {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || ::listen(fd, 4) != 0) {
        ::close(fd);
        return -1;
    }
    socklen_t alen = sizeof(addr);
    ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &alen);
    *out_port = ntohs(addr.sin_port);
    return fd;
}

void TestEndToEndRfbSessionOverSocks5() {
    uint16_t rfb_port = 0;
    uint16_t socks_port = 0;
    int rfb_listen = CreateLoopbackListener(&rfb_port);
    int socks_listen = CreateLoopbackListener(&socks_port);
    CHECK_TRUE(rfb_listen >= 0 && socks_listen >= 0);

    std::atomic<bool> auth_verified_on_server{false};
    std::mutex srv_clip_mtx;
    std::string server_received_cut_text;
    std::atomic<bool> copyrect_first_on_wire{false};
    std::atomic<bool> pipelined_fbur_before_payload{false};

    // Mock Tailscale SOCKS5 server forwarding to mock screensharingd
    std::thread socks_thread([&]() {
        int client_fd = ::accept(socks_listen, nullptr, nullptr);
        if (client_fd < 0) return;
        uint8_t greet[3];
        if (!RecvAllPosix(client_fd, greet, 3)) { ::close(client_fd); return; }
        uint8_t greet_ok[2] = {0x05, 0x00};
        SendAllPosix(client_fd, greet_ok, 2);

        uint8_t req_hdr[4];
        if (!RecvAllPosix(client_fd, req_hdr, 4)) { ::close(client_fd); return; }
        if (req_hdr[3] == 0x01) {
            uint8_t rest[6];
            RecvAllPosix(client_fd, rest, 6);
        } else if (req_hdr[3] == 0x03) {
            uint8_t dlen = 0;
            RecvAllPosix(client_fd, &dlen, 1);
            std::vector<uint8_t> rest(dlen + 2);
            RecvAllPosix(client_fd, rest.data(), rest.size());
        }

        int upstream = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in dst{};
        dst.sin_family = AF_INET;
        dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        dst.sin_port = htons(rfb_port);
        if (::connect(upstream, reinterpret_cast<sockaddr*>(&dst), sizeof(dst)) != 0) {
            ::close(upstream);
            ::close(client_fd);
            return;
        }

        // Reply with ATYP=0x01 success
        uint8_t rep[10] = {0x05, 0x00, 0x00, 0x01, 127, 0, 0, 1, 0x17, 0x0C};
        SendAllPosix(client_fd, rep, 10);

        std::thread t_up([client_fd, upstream]() {
            uint8_t buf[4096];
            while (true) {
                ssize_t n = ::recv(client_fd, buf, sizeof(buf), 0);
                if (n <= 0) break;
                if (!SendAllPosix(upstream, buf, static_cast<size_t>(n))) break;
            }
            ::shutdown(upstream, SHUT_RDWR);
        });
        uint8_t buf[4096];
        while (true) {
            ssize_t n = ::recv(upstream, buf, sizeof(buf), 0);
            if (n <= 0) break;
            if (!SendAllPosix(client_fd, buf, static_cast<size_t>(n))) break;
        }
        ::shutdown(client_fd, SHUT_RDWR);
        t_up.join();
        ::close(upstream);
        ::close(client_fd);
    });

    // Mock macOS screensharingd (RFB 003.889 + SecurityType 30 + ZRLE frame)
    std::thread rfb_thread([&]() {
        int cfd = ::accept(rfb_listen, nullptr, nullptr);
        if (cfd < 0) return;

        SendAllPosix(cfd, "RFB 003.889\n", 12);
        char client_ver[12];
        if (!RecvAllPosix(cfd, client_ver, 12)) { ::close(cfd); return; }

        // Exact security list from this Mac: [5, 30, 33, 36, 2, 35]
        uint8_t sec_list[6] = {5, 30, 33, 36, 2, 35};
        SendAllPosix(cfd, sec_list, sizeof(sec_list));

        uint8_t chosen = 0;
        if (!RecvAllPosix(cfd, &chosen, 1) || chosen != 30) { ::close(cfd); return; }

        // Send 1024-bit (128-byte) fast DH group for integration test speed
        const auto& p4096 = GetMacRfc3526Prime4096();
        uint16_t key_sz = 512;
        std::vector<uint8_t> srv_priv(32, 0x42u);
        uint8_t gen_be[2] = {0x00, 0x05};
        std::vector<uint8_t> srv_pub;
        ModExpBigEndian(gen_be, 2, srv_priv.data(), srv_priv.size(), p4096.data(), key_sz, &srv_pub);

        std::vector<uint8_t> dh_challenge;
        AppendBE16(&dh_challenge, 5);
        AppendBE16(&dh_challenge, key_sz);
        dh_challenge.insert(dh_challenge.end(), p4096.begin(), p4096.end());
        dh_challenge.insert(dh_challenge.end(), srv_pub.begin(), srv_pub.end());
        SendAllPosix(cfd, dh_challenge.data(), dh_challenge.size());

        std::vector<uint8_t> dh_reply(128 + key_sz);
        if (!RecvAllPosix(cfd, dh_reply.data(), dh_reply.size())) { ::close(cfd); return; }

        std::vector<uint8_t> shared;
        ModExpBigEndian(dh_reply.data() + 128, key_sz, srv_priv.data(), srv_priv.size(),
                        p4096.data(), key_sz, &shared);
        uint8_t md5_key[16];
        Md5Hash(shared.data(), shared.size(), md5_key);
        uint8_t plain[128];
        Aes128EcbDecrypt(md5_key, dh_reply.data(), 128, plain);
        if (std::strcmp(reinterpret_cast<char*>(plain), "macuser") == 0 &&
            std::strcmp(reinterpret_cast<char*>(plain + 64), "macpass") == 0) {
            auth_verified_on_server.store(true);
        }

        uint8_t auth_ok[4] = {0, 0, 0, 0};
        SendAllPosix(cfd, auth_ok, 4);

        uint8_t client_init = 0;
        RecvAllPosix(cfd, &client_init, 1);

        // ServerInit: 64x40 desktop named "MacBook-Air"
        std::vector<uint8_t> sinit(24, 0u);
        sinit[0] = 0; sinit[1] = 64;
        sinit[2] = 0; sinit[3] = 40;
        RfbPixelFormat::Bgrx8888().Serialize(sinit.data() + 4);
        std::string name = "MacBook-Air";
        sinit[23] = static_cast<uint8_t>(name.size());
        sinit.insert(sinit.end(), name.begin(), name.end());
        SendAllPosix(cfd, sinit.data(), sinit.size());

        // Drain SetEncodings + SetPixelFormat + FramebufferUpdateRequest, then send 1 ZRLE solid frame!
        while (true) {
            uint8_t cmsg = 0;
            if (!RecvAllPosix(cfd, &cmsg, 1)) break;
            if (cmsg == 0) {
                uint8_t rest[19];
                if (!RecvAllPosix(cfd, rest, 19)) break;
            } else if (cmsg == 2) {
                uint8_t hdr[3];
                if (!RecvAllPosix(cfd, hdr, 3)) break;
                uint16_t nenc = static_cast<uint16_t>((hdr[1] << 8) | hdr[2]);
                std::vector<uint8_t> encs(nenc * 4u);
                if (!RecvAllPosix(cfd, encs.data(), encs.size())) break;
                if (nenc >= 2) {
                    auto read_be32 = [](const uint8_t* p) -> int32_t {
                        return static_cast<int32_t>(
                            (static_cast<uint32_t>(p[0]) << 24) |
                            (static_cast<uint32_t>(p[1]) << 16) |
                            (static_cast<uint32_t>(p[2]) << 8) |
                            static_cast<uint32_t>(p[3]));
                    };
                    if (read_be32(encs.data()) == rfb_encoding::kCopyRect &&
                        read_be32(encs.data() + 4) == rfb_encoding::kZRLE) {
                        copyrect_first_on_wire.store(true);
                    }
                }
            } else if (cmsg == 3) {
                uint8_t rest[9];
                if (!RecvAllPosix(cfd, rest, 9)) break;
                if (rest[0] == 0) {
                    // Non-incremental request -> send 4-byte FramebufferUpdate header FIRST
                    // and verify the client immediately pipelines the next incremental FBUR
                    // before the rectangle payload even finishes streaming!
                    uint8_t fbu_hdr[4] = {0u, 0u, 0u, 1u};  // FramebufferUpdate, 1 rect
                    if (!SendAllPosix(cfd, fbu_hdr, sizeof(fbu_hdr))) break;

                    uint8_t pipe_req[10];
                    if (!RecvAllPosix(cfd, pipe_req, sizeof(pipe_req))) break;
                    if (pipe_req[0] == 3u && pipe_req[1] == 1u) {
                        pipelined_fbur_before_payload.store(true);
                    }

                    mz_stream zs{};
                    mz_deflateInit(&zs, MZ_DEFAULT_COMPRESSION);
                    std::vector<uint8_t> tile = {1u, 0x33u, 0x66u, 0x99u};
                    auto comp = DeflateSyncFlush(&zs, tile);
                    mz_deflateEnd(&zs);

                    std::vector<uint8_t> rect_body;
                    AppendBE16(&rect_body, 0);
                    AppendBE16(&rect_body, 0);
                    AppendBE16(&rect_body, 64);
                    AppendBE16(&rect_body, 40);
                    AppendBE32(&rect_body, static_cast<uint32_t>(rfb_encoding::kZRLE));
                    rect_body.insert(rect_body.end(), comp.begin(), comp.end());
                    SendAllPosix(cfd, rect_body.data(), rect_body.size());
                }
            } else if (cmsg == 6) {
                // ClientCutText (3 padding bytes + BE32 length + text)
                uint8_t hdr[7];
                if (!RecvAllPosix(cfd, hdr, 7)) break;
                uint32_t clen = (static_cast<uint32_t>(hdr[3]) << 24) |
                                (static_cast<uint32_t>(hdr[4]) << 16) |
                                (static_cast<uint32_t>(hdr[5]) << 8) |
                                static_cast<uint32_t>(hdr[6]);
                std::string got_cut(clen, '\0');
                if (clen > 0 && !RecvAllPosix(cfd, &got_cut[0], clen)) break;
                {
                    std::lock_guard<std::mutex> lk(srv_clip_mtx);
                    server_received_cut_text = got_cut;
                }
                // Respond with ServerCutText (UTF-8 Korean text)
                const std::string reply_cut = "맥북 클립보드\n두번째 줄";
                std::vector<uint8_t> scut(8u + reply_cut.size(), 0u);
                scut[0] = 3u;
                scut[4] = static_cast<uint8_t>((reply_cut.size() >> 24) & 0xFFu);
                scut[5] = static_cast<uint8_t>((reply_cut.size() >> 16) & 0xFFu);
                scut[6] = static_cast<uint8_t>((reply_cut.size() >> 8) & 0xFFu);
                scut[7] = static_cast<uint8_t>(reply_cut.size() & 0xFFu);
                std::memcpy(scut.data() + 8, reply_cut.data(), reply_cut.size());
                SendAllPosix(cfd, scut.data(), scut.size());
            } else {
                break;
            }
        }
        ::close(cfd);
    });

    std::mutex cv_mtx;
    std::condition_variable cv;
    bool got_frame = false;
    bool got_server_clip = false;
    std::string client_received_cut_text;
    std::string connected_name;
    std::string seen_banner;

    auto session = RfbSession::Create();
    ConnectionConfig cfg{};
    cfg.host = "my-macbook.tailnet";
    cfg.port = rfb_port;
    cfg.socks5_proxy = "127.0.0.1:" + std::to_string(socks_port);
    cfg.initial_quality = QualityMode::Adaptive;

    SessionCallbacks cbs{};
    cbs.on_auth_required = [&](const AuthRequest& req) -> AuthCredentials {
        seen_banner = req.server_banner;
        AuthCredentials c{};
        c.username = "macuser";
        c.password = "macpass";
        return c;
    };
    cbs.on_connected = [&](uint32_t, uint32_t, const std::string& dname) {
        connected_name = dname;
    };
    cbs.on_frame_updated = [&](uint64_t gen) {
        if (gen >= 1) {
            std::lock_guard<std::mutex> lk(cv_mtx);
            got_frame = true;
            cv.notify_all();
        }
    };
    cbs.on_server_cut_text = [&](const std::string& text) {
        std::lock_guard<std::mutex> lk(cv_mtx);
        client_received_cut_text = text;
        got_server_clip = true;
        cv.notify_all();
    };

    CHECK_TRUE(session->Start(cfg, cbs));
    {
        std::unique_lock<std::mutex> lk(cv_mtx);
        cv.wait_for(lk, std::chrono::seconds(5), [&]() { return got_frame; });
    }
    CHECK_TRUE(got_frame);
    CHECK_TRUE(auth_verified_on_server.load());
    CHECK_TRUE(copyrect_first_on_wire.load());
    CHECK_TRUE(pipelined_fbur_before_payload.load());
    CHECK_EQ(seen_banner, std::string("RFB 003.889"));
    CHECK_EQ(connected_name, std::string("MacBook-Air"));

    {
        std::vector<Rect> dirty;
        bool resized = false;
        auto lock = session->LockFramebuffer(&dirty, &resized);
        CHECK_EQ(lock.width, 64u);
        CHECK_EQ(lock.height, 40u);
        CHECK_TRUE(resized);
        CHECK_TRUE(!dirty.empty());
        CHECK_EQ(lock.pixels_bgra[0], 0x33u);
        CHECK_EQ(lock.pixels_bgra[1], 0x66u);
        CHECK_EQ(lock.pixels_bgra[2], 0x99u);
        CHECK_EQ(lock.pixels_bgra[3], 0xFFu);
    }

    auto stats = session->GetStats();
    CHECK_EQ(stats.fb_width, 64u);
    CHECK_EQ(stats.fb_height, 40u);
    CHECK_TRUE(stats.frames_received >= 1u);

    // Bidirectional UTF-8 clipboard exchange (ClientCutText -> ServerCutText)
    session->SendClientCutText("안녕 Windows\nLine 2");
    {
        std::unique_lock<std::mutex> lk(cv_mtx);
        cv.wait_for(lk, std::chrono::seconds(5), [&]() { return got_server_clip; });
    }
    CHECK_TRUE(got_server_clip);
    {
        std::lock_guard<std::mutex> lk(srv_clip_mtx);
        CHECK_EQ(server_received_cut_text, std::string("안녕 Windows\nLine 2"));
    }
    CHECK_EQ(client_received_cut_text, std::string("맥북 클립보드\n두번째 줄"));

    session->Stop();
    ::close(rfb_listen);
    ::close(socks_listen);
    rfb_thread.join();
    socks_thread.join();
}
#endif

// ============================================================================
// 6. KeyMapEngine (Ctrl<->Cmd Swap, Hangul/Right-Alt Toggle, CapsLock) & Clipboard Text
// ============================================================================
void TestKeyMapClipboardAndCliOptions() {
    KeyMapEngine km;
    CHECK_TRUE(km.swap_ctrl_cmd());

    const KeyModifierState no_mods{};
    KeyModifierState ctrl_mods{};
    ctrl_mods.ctrl = true;
    KeyModifierState win_mods{};
    win_mods.win = true;
    KeyModifierState shift_mods{};
    shift_mods.shift = true;
    KeyModifierState alt_mods{};
    alt_mods.alt = true;

    // 1. Default Ctrl <-> Command swap ON (macOS screensharingd maps Super_L/R to Command)
    auto ctrl_down = km.ProcessKeyDown(win_vk::kControl, 0x1D, false, false, false, ctrl_mods, 0, 1000);
    CHECK_EQ(ctrl_down.size(), static_cast<size_t>(1));
    CHECK_EQ(ctrl_down[0].keysym, rfb_keysym::kSuperL);
    CHECK_TRUE(ctrl_down[0].down);
    CHECK_TRUE(km.IsRemotePasteShortcut('V', ctrl_mods));
    CHECK_TRUE(!km.IsRemotePasteShortcut('V', win_mods));

    KeyModifierState ctrl_shift_alt_mods{};
    ctrl_shift_alt_mods.ctrl = true;
    ctrl_shift_alt_mods.shift = true;
    ctrl_shift_alt_mods.alt = true;
    CHECK_TRUE(km.IsRemotePasteShortcut('V', ctrl_shift_alt_mods));

    // Toggling swap_ctrl_cmd mid-hold must still release the exact keysym pressed (kSuperL)
    km.SetSwapCtrlCmd(false);
    auto ctrl_up = km.ProcessKeyUp(win_vk::kControl, 0x1D, false, false, no_mods, 0, 1050);
    CHECK_EQ(ctrl_up.size(), static_cast<size_t>(1));
    CHECK_EQ(ctrl_up[0].keysym, rfb_keysym::kSuperL);
    CHECK_TRUE(!ctrl_up[0].down);

    // 2. Swap OFF: Ctrl -> ControlL, Win -> SuperL
    auto raw_ctrl = km.ProcessKeyDown(win_vk::kControl, 0x1D, false, false, false, ctrl_mods, 0, 1100);
    CHECK_EQ(raw_ctrl.size(), static_cast<size_t>(1));
    CHECK_EQ(raw_ctrl[0].keysym, rfb_keysym::kControlL);
    km.ProcessKeyUp(win_vk::kControl, 0x1D, false, false, no_mods, 0, 1120);

    auto raw_win = km.ProcessKeyDown(win_vk::kLWin, 0x5B, true, false, false, win_mods, 0, 1130);
    CHECK_EQ(raw_win.size(), static_cast<size_t>(1));
    CHECK_EQ(raw_win[0].keysym, rfb_keysym::kSuperL);
    CHECK_TRUE(km.IsRemotePasteShortcut('V', win_mods));
    CHECK_TRUE(!km.IsRemotePasteShortcut('V', ctrl_mods));
    km.ProcessKeyUp(win_vk::kLWin, 0x5B, true, false, no_mods, 0, 1150);

    km.SetSwapCtrlCmd(true);
    auto rctrl_down = km.ProcessKeyDown(win_vk::kControl, 0x1D, true, false, false, ctrl_mods, 0, 1155);
    CHECK_EQ(rctrl_down.size(), static_cast<size_t>(1));
    CHECK_EQ(rctrl_down[0].keysym, rfb_keysym::kSuperR);
    km.ProcessKeyUp(win_vk::kControl, 0x1D, true, false, no_mods, 0, 1158);

    auto swapped_win = km.ProcessKeyDown(win_vk::kLWin, 0x5B, true, false, false, win_mods, 0, 1160);
    CHECK_EQ(swapped_win.size(), static_cast<size_t>(1));
    CHECK_EQ(swapped_win[0].keysym, rfb_keysym::kControlL);
    km.ProcessKeyUp(win_vk::kLWin, 0x5B, true, false, no_mods, 0, 1170);

    // 2b. RfbKeyQueue::EnqueueBarrierDelay keeps paste keystrokes behind side-channel clipboard sync
    {
        RfbKeyQueue kq;
        const auto t0 = RfbKeyQueue::Clock::now();
        kq.EnqueueRaw(rfb_keysym::kSuperL, true, t0);
        std::vector<KeyWireEvent> ev;
        RfbKeyQueue::TimePoint wake{};
        CHECK_TRUE(kq.PopDue(t0, &ev, &wake));
        CHECK_EQ(ev.size(), static_cast<size_t>(1));
        CHECK_EQ(ev[0].keysym, rfb_keysym::kSuperL);

        kq.EnqueueBarrierDelay(40u, t0);
        kq.EnqueueRaw('v', true, t0 + std::chrono::milliseconds(1));
        kq.EnqueueRaw('v', false, t0 + std::chrono::milliseconds(10));
        kq.EnqueueRaw(rfb_keysym::kSuperL, false, t0 + std::chrono::milliseconds(12));

        // Must remain held before 40ms even after subsequent EnqueueRaw / FlushHoldTimers
        CHECK_TRUE(!kq.PopDue(t0 + std::chrono::milliseconds(20), &ev, &wake));
        CHECK_TRUE(kq.PopDue(t0 + std::chrono::milliseconds(40), &ev, &wake));
        CHECK_TRUE(ev.empty());  // barrier consumed
        CHECK_TRUE(kq.PopDue(t0 + std::chrono::milliseconds(40), &ev, &wake));
        CHECK_EQ(ev.size(), static_cast<size_t>(1));
        CHECK_EQ(ev[0].keysym, static_cast<uint32_t>('v'));
        CHECK_TRUE(ev[0].down);
    }

    // 3. VK_HANGUL (0x15) sends atomic Control_L + Space regardless of Ctrl<->Cmd swap
    auto han_down = km.ProcessKeyDown(win_vk::kHangul, 0xF2, false, false, false, no_mods, 0, 2000);
    CHECK_TRUE(km.last_key_down_toggled_lang());
    CHECK_EQ(han_down.size(), static_cast<size_t>(4));
    CHECK_EQ(han_down[0].keysym, rfb_keysym::kControlL);
    CHECK_TRUE(han_down[0].down);
    CHECK_EQ(han_down[1].keysym, 0x0020u);
    CHECK_TRUE(han_down[1].down);
    CHECK_EQ(han_down[2].keysym, 0x0020u);
    CHECK_TRUE(!han_down[2].down);
    CHECK_EQ(han_down[3].keysym, rfb_keysym::kControlL);
    CHECK_TRUE(!han_down[3].down);

    // Key-repeat and <160ms debounce are ignored
    CHECK_TRUE(km.ProcessKeyDown(win_vk::kHangul, 0xF2, false, true, false, no_mods, 0, 2050).empty());
    CHECK_TRUE(km.ProcessKeyDown(win_vk::kHangul, 0xF2, false, false, false, no_mods, 0, 2080).empty());
    CHECK_TRUE(km.ProcessKeyUp(win_vk::kHangul, 0xF2, false, false, no_mods, 0, 2090).empty());

    // After 160ms debounce, Hangul toggles again (including Shift/Alt rollover)
    auto han_again = km.ProcessKeyDown(win_vk::kHangul, 0xF2, false, false, false, no_mods, 0, 2200);
    CHECK_EQ(han_again.size(), static_cast<size_t>(4));
    auto han_shift = km.ProcessKeyDown(win_vk::kHangul, 0xF2, false, false, false, shift_mods, 0, 2400);
    CHECK_TRUE(km.last_key_down_toggled_lang());
    CHECK_EQ(han_shift.size(), static_cast<size_t>(4));
    auto han_alt = km.ProcessKeyDown(win_vk::kHangul, 0xF2, false, false, false, alt_mods, 0, 2600);
    CHECK_TRUE(km.last_key_down_toggled_lang());
    CHECK_EQ(han_alt.size(), static_cast<size_t>(4));
    // Ctrl/Win + VK_HANGUL must not toggle
    CHECK_TRUE(km.ProcessKeyDown(win_vk::kHangul, 0xF2, false, false, false, ctrl_mods, 0, 2800).empty());
    CHECK_TRUE(km.ProcessKeyDown(win_vk::kHangul, 0xF2, false, false, false, win_mods, 0, 3000).empty());
    // Once WM_KEYUP(kHangul) has been seen, held is_repeat=true is blocked even after debounce
    CHECK_TRUE(km.ProcessKeyDown(win_vk::kHangul, 0xF2, false, true, false, no_mods, 0, 3300).empty());

    // 3b. 103/106 keyboard omitting WM_KEYUP leaves lParam bit 30 (is_repeat=true) stuck:
    // consecutive repeats (<160ms) are blocked, while a fresh tap (>=160ms) still toggles!
    {
        KeyMapEngine km106;
        auto first = km106.ProcessKeyDown(win_vk::kHangul, 0xF2, false, false, false, no_mods, 0, 1000);
        CHECK_TRUE(km106.last_key_down_toggled_lang());
        CHECK_EQ(first.size(), static_cast<size_t>(4));
        CHECK_TRUE(km106.ProcessKeyDown(win_vk::kHangul, 0xF2, false, true, false, no_mods, 0, 1040).empty());
        CHECK_TRUE(km106.ProcessKeyDown(win_vk::kHangul, 0xF2, false, true, false, no_mods, 0, 1080).empty());
        auto second = km106.ProcessKeyDown(win_vk::kHangul, 0xF2, false, true, false, no_mods, 0, 1400);
        CHECK_TRUE(km106.last_key_down_toggled_lang());
        CHECK_EQ(second.size(), static_cast<size_t>(4));
    }

    // 4. VK_HANJA (0x19) sends atomic Option_L + Return
    auto hanja = km.ProcessKeyDown(win_vk::kHanja, 0xF1, false, false, false, no_mods, 0, 3400);
    CHECK_EQ(hanja.size(), static_cast<size_t>(4));
    CHECK_EQ(hanja[0].keysym, rfb_keysym::kAltL);
    CHECK_EQ(hanja[1].keysym, rfb_keysym::kReturn);

    // 5. Bare Right Alt tap triggers Option_R release + Control_L + Space toggle
    auto ralt_down = km.ProcessKeyDown(win_vk::kMenu, 0x38, true, false, false, alt_mods, 0, 3600);
    CHECK_EQ(ralt_down.size(), static_cast<size_t>(1));
    CHECK_EQ(ralt_down[0].keysym, rfb_keysym::kAltR);
    CHECK_TRUE(ralt_down[0].down);

    auto ralt_up = km.ProcessKeyUp(win_vk::kMenu, 0x38, true, false, no_mods, 0, 3720);
    CHECK_EQ(ralt_up.size(), static_cast<size_t>(5));
    CHECK_EQ(ralt_up[0].keysym, rfb_keysym::kAltR);
    CHECK_TRUE(!ralt_up[0].down);
    CHECK_EQ(ralt_up[1].keysym, rfb_keysym::kControlL);
    CHECK_EQ(ralt_up[2].keysym, 0x0020u);

    // 5b. Fast typing pre-rollover into Right Alt (previous letter/Shift still held on Right Alt down)
    // must still toggle on Right Alt release!
    km.ProcessKeyDown('A', 0x1E, false, false, false, no_mods, 'a', 3950);
    km.ProcessKeyDown(win_vk::kMenu, 0x38, true, false, false, alt_mods, 0, 3960);
    km.ProcessKeyUp('A', 0x1E, false, false, alt_mods, 'a', 3980);
    auto ralt_roll_up = km.ProcessKeyUp(win_vk::kMenu, 0x38, true, false, no_mods, 0, 4000);
    CHECK_TRUE(km.last_key_up_toggled_lang());
    CHECK_EQ(ralt_roll_up.size(), static_cast<size_t>(5));

    // Shift pre-rollover into Right Alt also toggles cleanly
    km.ProcessKeyDown(win_vk::kShift, 0x2A, false, false, false, shift_mods, 0, 4200);
    KeyModifierState shift_alt_mods{};
    shift_alt_mods.shift = true;
    shift_alt_mods.alt = true;
    km.ProcessKeyDown(win_vk::kMenu, 0x38, true, false, false, shift_alt_mods, 0, 4210);
    km.ProcessKeyUp(win_vk::kShift, 0x2A, false, false, alt_mods, 0, 4230);
    auto ralt_shift_up = km.ProcessKeyUp(win_vk::kMenu, 0x38, true, false, no_mods, 0, 4250);
    CHECK_TRUE(km.last_key_up_toggled_lang());
    CHECK_EQ(ralt_shift_up.size(), static_cast<size_t>(5));

    // Left Alt held + Right Alt must NOT toggle
    km.ProcessKeyDown(win_vk::kMenu, 0x38, false, false, false, alt_mods, 0, 4450);
    km.ProcessKeyDown(win_vk::kMenu, 0x38, true, false, false, alt_mods, 0, 4460);
    auto ralt_with_lalt_up = km.ProcessKeyUp(win_vk::kMenu, 0x38, true, false, alt_mods, 0, 4480);
    CHECK_TRUE(!km.last_key_up_toggled_lang());
    CHECK_EQ(ralt_with_lalt_up.size(), static_cast<size_t>(1));
    km.ProcessKeyUp(win_vk::kMenu, 0x38, false, false, no_mods, 0, 4500);

    // 6. Chorded Right Alt + Left Arrow must NOT trigger language toggle
    km.ProcessKeyDown(win_vk::kMenu, 0x38, true, false, false, alt_mods, 0, 4700);
    auto left_step = km.ProcessKeyDown(win_vk::kLeft, 0x4B, true, false, false, alt_mods, 0, 4750);
    CHECK_EQ(left_step.size(), static_cast<size_t>(1));
    CHECK_EQ(left_step[0].keysym, rfb_keysym::kLeft);
    km.ProcessKeyUp(win_vk::kLeft, 0x4B, true, false, alt_mods, 0, 4780);
    auto ralt_chord_up = km.ProcessKeyUp(win_vk::kMenu, 0x38, true, false, no_mods, 0, 4800);
    CHECK_EQ(ralt_chord_up.size(), static_cast<size_t>(1));
    CHECK_EQ(ralt_chord_up[0].keysym, rfb_keysym::kAltR);

    // 7. Right Alt cancelled by mouse click or held > 450ms must NOT toggle language
    km.ProcessKeyDown(win_vk::kMenu, 0x38, true, false, false, alt_mods, 0, 5000);
    km.CancelPendingTap();
    auto ralt_cancelled = km.ProcessKeyUp(win_vk::kMenu, 0x38, true, false, no_mods, 0, 5050);
    CHECK_EQ(ralt_cancelled.size(), static_cast<size_t>(1));

    km.ProcessKeyDown(win_vk::kMenu, 0x38, true, false, false, alt_mods, 0, 6000);
    auto ralt_long = km.ProcessKeyUp(win_vk::kMenu, 0x38, true, false, no_mods, 0, 6600);
    CHECK_EQ(ralt_long.size(), static_cast<size_t>(1));

    // 8. Letters follow physical Shift only (lowercase without Shift, uppercase with Shift)
    auto r_lower = km.ProcessKeyDown('R', 0x13, false, false, false, no_mods, 0, 7000);
    CHECK_EQ(r_lower[0].keysym, static_cast<uint32_t>('r'));
    km.ProcessKeyUp('R', 0x13, false, false, no_mods, 0, 7020);
    auto r_upper = km.ProcessKeyDown('R', 0x13, false, false, false, shift_mods, 0, 7050);
    CHECK_EQ(r_upper[0].keysym, static_cast<uint32_t>('R'));
    km.ProcessKeyUp('R', 0x13, false, false, shift_mods, 0, 7070);

    // 9. Clipboard line ending normalization + Base64 UTF-8 helper clipboard transport
    CHECK_EQ(NormalizeLineEndingsToLf("a\r\nb\rc\nd"), std::string("a\nb\nc\nd"));
    CHECK_EQ(NormalizeLineEndingsToCrlf("a\nb\r\nc\rd"), std::string("a\r\nb\r\nc\r\nd"));
    CHECK_EQ(NormalizeLineEndingsToLf("한글\r\n테스트"), std::string("한글\n테스트"));
    CHECK_EQ(NormalizeLineEndingsToCrlf("한글\n테스트"), std::string("한글\r\n테스트"));

    {
        const std::vector<std::string> samples = {
            "",
            "a",
            "ab",
            "abc",
            "안녕하세요 🚀\n줄바꿈 테스트! 123",
        };
        for (const auto& s : samples) {
            const std::string enc = Base64Encode(s);
            std::string dec;
            CHECK_TRUE(Base64Decode(enc, &dec));
            CHECK_EQ(dec, s);
        }
        std::string bad;
        CHECK_TRUE(!Base64Decode("abc", &bad));       // invalid length
        CHECK_TRUE(!Base64Decode("ab!=", &bad));      // invalid char
        CHECK_TRUE(!Base64Decode("AA==AA==", &bad));  // mid-stream padding

        const std::string utf8_msg = "한글 클립보드 복사 & 붙여넣기 ✅\nLine 2";
        const std::string clip_json =
            "{\"v\":1,\"type\":\"clipboard\",\"b64\":\"" + Base64Encode(utf8_msg) + "\"}";
        std::string parsed_clip;
        CHECK_TRUE(ParseHelperClipboardJson(clip_json, &parsed_clip));
        CHECK_EQ(parsed_clip, utf8_msg);
        CHECK_TRUE(!ParseHelperClipboardJson("{\"v\":1,\"editable\":true,\"lang\":\"ko\"}", &parsed_clip));
    }

    // 10. UiPrefs & CLI flags for swap_ctrl_cmd & built-in Turbo + Neural defaults
    ConnectionConfig default_conn{};
    CHECK_TRUE(default_conn.initial_quality == QualityMode::Turbo);

    UiPrefs prefs{};
    CHECK_TRUE(prefs.swap_ctrl_cmd);
    CHECK_TRUE(prefs.quality_mode == QualityMode::Turbo);
    CHECK_TRUE(prefs.frame_gen_mode == FrameGenMode::Neural);
    prefs.swap_ctrl_cmd = false;
    std::string serialized = SerializeUiPrefsJson(prefs);
    CHECK_TRUE(serialized.find("\"swap_ctrl_cmd\": false") != std::string::npos);
    UiPrefs parsed{};
    CHECK_TRUE(ParseUiPrefsJson(serialized, &parsed));
    CHECK_TRUE(!parsed.swap_ctrl_cmd);

    AppOptions opts{};
    CHECK_TRUE(ParseCommandLineArgs({"--no-swap-ctrl-cmd"}, &opts));
    CHECK_TRUE(opts.swap_ctrl_cmd_set);
    CHECK_TRUE(!opts.prefs.swap_ctrl_cmd);
    CHECK_TRUE(ParseCommandLineArgs({"--swap-ctrl-cmd"}, &opts));
    CHECK_TRUE(opts.prefs.swap_ctrl_cmd);
}

// ============================================================================
// 7. Wheel-Scroll Translation Interpolator (Code/Document Smooth Scroll)
// ============================================================================
void TestAppSwitch() {
    AppOptions options;
    CHECK_TRUE(options.predictive_switch);
    CHECK_TRUE(ParseCommandLineArgs({"--predictive-switch", "off"}, &options));
    CHECK_TRUE(!options.predictive_switch && options.predictive_scroll);
    CHECK_TRUE(ParseCommandLineArgs({"--predictive-switch=auto"}, &options));
    CHECK_TRUE(options.predictive_switch);
    CHECK_TRUE(!ParseCommandLineArgs({"--predictive-switch=invalid"}, &options));

    KeyMapEngine keys;
    KeyModifierState mods{};
    CHECK_TRUE(!keys.IsRemoteAppSwitch(win_vk::kTab, mods));
    mods.ctrl = true;
    CHECK_TRUE(keys.IsRemoteAppSwitch(win_vk::kTab, mods));
    CHECK_TRUE(keys.IsCommandKey(win_vk::kControl));
    mods.shift = true;
    CHECK_TRUE(keys.IsRemoteAppSwitch(win_vk::kTab, mods));
    mods.alt = true;
    CHECK_TRUE(!keys.IsRemoteAppSwitch(win_vk::kTab, mods));
    mods.alt = false;
    keys.SetSwapCtrlCmd(false);
    CHECK_TRUE(!keys.IsRemoteAppSwitch(win_vk::kTab, mods));
    mods.ctrl = false;
    mods.win = true;
    CHECK_TRUE(keys.IsRemoteAppSwitch(win_vk::kTab, mods) && keys.IsCommandKey(win_vk::kLWin));

    RemoteTextContext ctx{};
    const std::string fields = R"({"v":1,"scroll_context":4,"switch_window":7,"switch_x":4,"switch_y":6,"switch_w":300,"switch_h":120,"desktop_w":640,"desktop_h":400)";
    for (const auto* bad : {",\"secure\":false}", ",\"ax_trusted\":true}",
                            ",\"ax_trusted\":true,\"secure\":true}", ",\"ax_trusted\":false,\"secure\":false}"}) {
        CHECK_TRUE(ParseRemoteTextContextJson(fields+bad, &ctx));
        CHECK_EQ(ctx.switch_window, 0u);
    }
    CHECK_TRUE(ParseRemoteTextContextJson(fields+",\"ax_trusted\":true,\"secure\":false}", &ctx));
    CHECK_TRUE(!FocusedWindow(ctx,1280,800).app);
    ctx.connection_epoch = 5;
    auto window = FocusedWindow(ctx,1280,800);
    CHECK_TRUE(window.app == 4 && window.window == 7 && window.bounds.x == 8 &&
               window.bounds.y == 12 && window.bounds.w == 600 && window.bounds.h == 240);
    CHECK_TRUE(!FocusedWindow(ctx,1280,800,{100,0,900,800}).app);
    CHECK_TRUE(window.contains(8,12) && !window.contains(608,252));
    ctx.switch_x = -1;
    CHECK_TRUE(!FocusedWindow(ctx,1280,800).app);
    ctx.switch_x = 4;
    ctx.connected = false;
    CHECK_TRUE(!FocusedWindow(ctx,1280,800).app);

    const auto tap = SwitchIntent::CommandTab;
    const auto click = SwitchIntent::OutsideClick;
    AppTransitions model;
    model.Learn(2,1,3,click);
    CHECK_EQ(model.Predict(2,1,click),0u);
    model.Learn(2,1,3,click);
    model.Learn(3,1,2,click);
    model.Learn(3,1,2,click);
    CHECK_EQ(model.Predict(2,1,click),3u);
    CHECK_EQ(model.Predict(3,1,click),2u);
    CHECK_EQ(model.Predict(0,1,click),0u);
    CHECK_EQ(model.Predict(2,1,tap),0u);
    for (int i=0;i<32;i++) model.Learn(2,1,4,click);
    CHECK_EQ(model.Predict(2,1,click),4u);

    using Cache = AppSwitchCache<int>;
    Cache cache;
    const AppWindow a{1,11,1,{0,0,640,376}}, b{2,12,1,{0,0,640,376}};
    {
        RemoteTextContext ctx;
        CHECK_TRUE(ParseRemoteTextContextJson(R"({"v":1,"learning":true,"ax_trusted":true,"secure":false,"switch_window":12,"switch_x":0,"switch_y":0,"switch_w":640,"switch_h":376,"scroll_context":2,"switch_prior":1,"pixel_gain_milli":4000,"step_gain_milli":-1})",&ctx));
        CHECK_TRUE(ctx.learning && ctx.switch_prior == 1 && ctx.pixel_gain_milli == 4000 && !ctx.step_gain_milli);
        CHECK_TRUE(ParseRemoteTextContextJson(R"({"v":1,"learning":true,"ax_trusted":true,"secure":true,"switch_prior":1})",&ctx));
        CHECK_TRUE(!ctx.learning && !ctx.switch_prior);
        Cache warm;
        warm.Observe(a,100,1);
        warm.Begin(tap,250,1,[](Rect){return 11;});
        warm.Commit(251,1);
        auto hint = b; hint.prior = 1;
        warm.Observe(hint,260,1);
        warm.Observe(hint,280,2);
        warm.Begin(tap,430,2,[](Rect){return 12;});
        warm.Commit(431,2);
        CHECK_EQ(warm.predicted(),1u);
        CHECK_TRUE(!warm.visible());
        auto wrong = warm;
        wrong.Observe({1,99,1,a.bounds},460,2);
        CHECK_TRUE(!wrong.visible());
        CHECK_TRUE(warm.Observe(a,460,2) && warm.image()==11);
    }
    {
        Cache visible;
        auto side = b;
        side.bounds.x=650;
        side.prior = 1;
        visible.Observe(a,1000,1);
        visible.Begin(tap,1200,1,[](Rect){return 11;});
        visible.Commit(1201,1);
        visible.Observe(side,1230,1);
        visible.Observe(side,1350,2);
        CHECK_TRUE(!visible.Prefetch(4000).w); // hidden
        side.visible_prior = 11;
        visible.Observe(side,4010,2);
        Rect area = visible.Prefetch(4100);
        CHECK_TRUE(area.w==640 && area.h==376 && !visible.Prefetch(4200).w);
        CHECK_TRUE(!visible.Refresh({0,0,50,50},4250,[](Rect){return 23;}));
        CHECK_TRUE(visible.Refresh(area,4300,[](Rect){return 23;}));
        CHECK_TRUE(!visible.visible());
        visible.Begin(tap,4500,3,[](Rect){return 12;});
        CHECK_TRUE(!visible.waiting()); // frame still awaiting upload
        visible.Observe(side,4600,3);
        visible.Begin(tap,4750,3,[](Rect){return 12;});
        visible.Commit(4750,3);
        CHECK_TRUE(visible.Observe(a,4800,3) && visible.image()==23);
    }
    uint64_t now = 100, gen = 1;
    cache.Observe(a,now,gen);
    for (int i=0;i<4;++i) {
        const auto target = i%2 ? a : b;
        cache.Begin(tap,now+=150,gen,[&](Rect){return int(cache.current().window);});
        cache.Commit(now,gen);
        CHECK_EQ(cache.predicted(),0u);
        CHECK_TRUE(!cache.Observe(target,now+=30,gen));
        cache.Observe(target,now+=30,++gen);
    }
    cache.Begin(tap,now+=150,gen,[](Rect){return 11;});
    CHECK_EQ(cache.predicted(),2u);
    CHECK_TRUE(!cache.visible());
    // The chooser can arrive before Command is released.
    cache.Observe(a,now+=10,++gen);
    cache.Commit(now,gen);
    auto expect = cache;
    CHECK_TRUE(cache.Observe(b,now+20,gen) && cache.visible() && cache.image()==12);
    CHECK_TRUE(cache.blocks_interpolation());
    auto expired = cache;
    CHECK_TRUE(expired.Observe(b,now+20+Cache::kPreview,gen) && !expired.visible());
    CHECK_TRUE(cache.Cancel() && !cache.waiting());
    cache = expect;
    cache.Observe(b,now+20,gen);
    CHECK_TRUE(cache.Observe(b,now+30,gen+1) && !cache.visible() && cache.blocks_interpolation());
    cache.OnPixels(gen+2);
    CHECK_TRUE(!cache.blocks_interpolation());
    for (auto wrong : {AppWindow{3,13,1,b.bounds}, AppWindow{2,99,1,b.bounds},
                       AppWindow{2,12,1,{1,0,640,376}}, AppWindow{2,12,2,b.bounds}, AppWindow{}}) {
        cache = expect;
        cache.Observe(wrong,now+20,gen);
        CHECK_TRUE(!cache.visible() && !cache.waiting());
        if (wrong.epoch != 1) CHECK_EQ(cache.bytes(),0u);
    }
    cache = expect;
    cache.OnPixels(gen+1);
    CHECK_TRUE(!cache.Observe(b,now+20,gen+1) && !cache.visible());
    cache = expect;
    CHECK_TRUE(!cache.Observe(b,now+Cache::kWait,gen) && !cache.waiting());
    cache.Observe(b,now+Cache::kLifetime,gen);
    CHECK_EQ(cache.bytes(),0u);
    cache.SetEnabled(false);
    cache.Observe(a,now,gen);
    cache.Begin(click,now+150,gen,[](Rect){return 1;});
    CHECK_TRUE(!cache.waiting() && !cache.bytes());
    cache.SetEnabled(true);
    for (uint32_t i=1;i<=8;i++) {
        AppWindow next{i,i,1,a.bounds};
        cache.Observe(next,now+=200,++gen);
        cache.Begin(click,now+=150,gen,[](Rect){return 1;});
    }
    CHECK_EQ(cache.bytes(),Cache::kSlots*a.bytes());
    for (uint32_t i=9;i<=14;i++) {
        AppWindow next{i,i,1,{0,0,3840,2160}};
        cache.Observe(next,now+=200,++gen);
        cache.Begin(click,now+=150,gen,[](Rect){return 1;});
        CHECK_TRUE(cache.bytes() <= Cache::kBudget);
    }
    cache.Reset();
    CHECK_TRUE(!cache.waiting() && !cache.bytes() && !cache.current().app);
}

void TestScrollMotionInterpolator() {
    constexpr uint32_t kW = 320;
    constexpr uint32_t kH = 240;
    constexpr uint32_t kStride = kW * 4u;
    const ScrollRegion full_region{0, 0, kW, kH};

    // Synthetic non-periodic code-editor-like texture (unique horizontal stripes per row)
    auto fill_doc_pattern = [&](std::vector<uint8_t>* buf, int y_shift) {
        buf->assign(static_cast<size_t>(kH) * kStride, 0xFFu);
        for (uint32_t y = 0; y < kH; ++y) {
            const int doc_y = static_cast<int>(y) + y_shift;
            const uint32_t line_idx = static_cast<uint32_t>((doc_y + 10000) / 14);
            const uint32_t in_line = static_cast<uint32_t>((doc_y + 10000) % 14);
            const uint32_t line_hash = line_idx * 2654435761u;
            for (uint32_t x = 0; x < kW; ++x) {
                uint8_t v = 24u;  // dark editor background
                if (in_line >= 3 && in_line <= 10) {
                    const uint32_t col_bit = (line_hash >> ((x / 8u) % 24u)) & 1u;
                    if (col_bit && ((x % 8u) < 6u)) {
                        v = static_cast<uint8_t>(160u + ((line_hash >> 24) & 0x3Fu));
                    }
                }
                const size_t off = static_cast<size_t>(y) * kStride + static_cast<size_t>(x) * 4u;
                (*buf)[off + 0] = v;
                (*buf)[off + 1] = v;
                (*buf)[off + 2] = v;
                (*buf)[off + 3] = 0xFFu;
            }
        }
    };

    std::vector<uint8_t> prev_fb;
    std::vector<uint8_t> curr_fb;
    fill_doc_pattern(&prev_fb, 0);
    fill_doc_pattern(&curr_fb, 48);  // Scrolled down 48px (curr[y] == prev[y + 48])

    // Compare a cold, trained and disabled controller with identical frames.
    {
        AppOptions opts;
        CHECK_TRUE(opts.predictive_scroll);
        CHECK_TRUE(ParseCommandLineArgs({"--predictive-scroll", "off"}, &opts));
        CHECK_TRUE(!opts.predictive_scroll);
        CHECK_TRUE(ParseCommandLineArgs({"--predictive-scroll=auto"}, &opts));
        CHECK_TRUE(opts.predictive_scroll);
        CHECK_TRUE(!ParseCommandLineArgs({"--predictive-scroll=maybe"}, &opts));
        RemoteTextContext ctx{};
        CHECK_TRUE(ParseRemoteTextContextJson(R"({"v":1,"scroll_context":42})", &ctx));
        CHECK_EQ(ctx.scroll_context, 42u);
        CHECK_TRUE(ParseRemoteTextContextJson(R"({"v":1,"secure":true,"scroll_context":42})", &ctx));
        CHECK_EQ(ctx.scroll_context, 0u);
        CHECK_TRUE(ParseRemoteTextContextJson(R"({"v":1,"scroll_context":-1})", &ctx));
        CHECK_EQ(ctx.scroll_context, 0u);
        CHECK_TRUE(ParseRemoteTextContextJson(R"({"v":1})", &ctx));
        CHECK_EQ(ctx.scroll_context, 0u);

        const auto wheel = [&](ScrollController& c, uint64_t t, int amount = -1,
                               WheelSource source = WheelSource::RfbSteps) {
            c.NotifyVerticalWheel(t, amount, source, 160, 120, prev_fb.data(), kW, kH, kStride);
        };
        const auto reply = [&](ScrollController& c, uint64_t t, const std::vector<uint8_t>& next) {
            return c.OnFrameUpdated(t, prev_fb.data(), next.data(), kW, kH, kStride, full_region);
        };
        const auto settle = [](ScrollController& c, uint64_t t) {
            for (uint64_t tick = 10; tick <= 400; tick += 10) c.Advance(t + tick);
        };
        ScrollController learned, baseline(false);
        {
            DocumentTiles map;
            CHECK_TRUE(ScrollMotionInterpolator::VerifyVerticalHint(
                prev_fb.data(),curr_fb.data(),kW,kH,kStride,full_region,48));
            CHECK_TRUE(!ScrollMotionInterpolator::VerifyVerticalHint(
                prev_fb.data(),curr_fb.data(),kW,kH,kStride,full_region,47));
            CHECK_TRUE(!ScrollMotionInterpolator::VerifyVerticalHint(
                prev_fb.data(),prev_fb.data(),kW,kH,kStride,full_region,48));
            std::vector<uint8_t> repeat(kH*kStride,0xee);
            for (uint32_t y=0;y<kH;y+=4) repeat[kStride*y]=0;
            CHECK_TRUE(ScrollMotionInterpolator::ExactVerticalOverlap(
                repeat.data(),repeat.data(),kW,kH,kStride,full_region,48));
            CHECK_TRUE(!ScrollMotionInterpolator::VerifyVerticalHint(
                repeat.data(),repeat.data(),kW,kH,kStride,full_region,48));
            map.Observe(100,prev_fb.data(),curr_fb.data(),kW,kH,kStride,full_region,48);
            CHECK_EQ(map.position(),48);
            CHECK_EQ(map.bytes(),48u*kStride);
            auto edge = map.Lookup(120,full_region,-12);
            CHECK_TRUE(edge.top && edge.rows==12 && edge.width==kW);
            CHECK_TRUE(edge.bgra.size()==12u*kStride &&
                       std::equal(edge.bgra.begin(),edge.bgra.end(),prev_fb.begin()+36*kStride));
            CHECK_TRUE(!map.Lookup(120,full_region,12).rows);
            CHECK_TRUE(!map.Lookup(16000,full_region,-12).rows);
            auto altered=curr_fb;
            altered[50*kStride+9] ^= 17;
            CHECK_TRUE(!ScrollMotionInterpolator::VerifyVerticalHint(
                prev_fb.data(),altered.data(),kW,kH,kStride,full_region,48));
            map.Observe(200,prev_fb.data(),altered.data(),kW,kH,kStride,full_region,48);
            CHECK_TRUE(!map.bytes());
            ScrollController warm;
            warm.SetContext(1,false,48000,0,31,1);
            wheel(warm,1000);
            CHECK_TRUE(!warm.state().preview);
            CHECK_TRUE(reply(warm,1100,curr_fb));
            auto label=warm.TakeFeedback();
            CHECK_TRUE(label.app==1 && label.source==0 && label.units==-1 && label.dy==48 && label.latency==100);
            CHECK_TRUE(!warm.TakeFeedback().app);
            settle(warm,1100);
            wheel(warm,2000,1);
            CHECK_TRUE(warm.state().preview && warm.estimate_pixels()==-48);
            CHECK_TRUE(warm.edge().rows>0);
            auto new_window = warm;
            new_window.SetContext(1,false,48000,0,32,1);
            wheel(new_window,2500,1);
            CHECK_TRUE(!new_window.state().preview && !new_window.edge().rows);
            warm.SetContext(0,true);
            CHECK_TRUE(!warm.state().preview && !warm.edge().rows);
            warm.SetContext(1,false,24000,0,31,2);
            wheel(warm,3000);
            CHECK_TRUE(reply(warm,3100,curr_fb));
            settle(warm,3100);
            wheel(warm,4000);
            CHECK_TRUE(!warm.state().preview);
        }
        for (auto* c : {&learned, &baseline}) {
            c->SetContext(1, false);
            for (uint64_t t : {1000u, 2000u, 3000u}) {
                wheel(*c, t);
                c->Advance(t+60);
                CHECK_TRUE(!c->IsAnimating());
                CHECK_TRUE(reply(*c, t+100, curr_fb));
                CHECK_EQ(c->state().offset_y, 48.0f);
                settle(*c, t+100);
                CHECK_TRUE(!c->IsAnimating());
            }
        }
        wheel(baseline, 4000);
        CHECK_EQ(baseline.shown_pixels(), 0);
        CHECK_TRUE(reply(baseline, 4100, curr_fb));
        CHECK_EQ(baseline.state().offset_y, 48.0f);

        ScrollController c = learned;
        wheel(c, 4000);
        CHECK_TRUE(c.state().preview && !c.state().has_prev_composite);
        CHECK_EQ(c.estimate_pixels(), 48.0f);
        CHECK_TRUE(c.shown_pixels() > 0);
        int last = 0;
        for (unsigned i = 0; i < 100; ++i) {
            c.Advance(4000+i);
            CHECK_TRUE(c.shown_pixels() >= last && c.shown_pixels() <= 18);
            last = c.shown_pixels();
            c.OnPresented();
        }
        CHECK_TRUE(reply(c, 4100, curr_fb));
        CHECK_TRUE(!c.state().preview);
        CHECK_EQ(c.state().offset_y, float(48-last));
        CHECK_EQ(c.state().last_dy, 48);
        settle(c, 4100);
        CHECK_TRUE(!c.IsAnimating());
        CHECK_EQ(c.state().offset_y, 0.0f);
        CHECK_TRUE(c.BlocksFrameGen());
        CHECK_TRUE(!reply(c, 5000, prev_fb));
        CHECK_TRUE(!c.BlocksFrameGen());

        // A new RFB frame can win the race with the first preview present.
        c = learned;
        wheel(c, 4000);
        c.Advance(4020);
        CHECK_TRUE(reply(c, 4021, curr_fb));
        CHECK_EQ(c.state().offset_y, 48.0f);
        CHECK_TRUE(!c.BlocksFrameGen());
        c = learned;
        wheel(c, 4000);
        c.OnPresented();
        const int visible = c.shown_pixels();
        c.Advance(4030);
        CHECK_TRUE(c.shown_pixels() > visible);
        CHECK_TRUE(reply(c, 4031, curr_fb));
        CHECK_EQ(c.state().offset_y, float(48-visible));

        // A shorter real move must continue from the displayed lead, then
        // correct smoothly with no doubled text at the newly exposed edge.
        c = learned;
        wheel(c, 4000);
        c.Advance(4050);
        c.OnPresented();
        const int overshoot = c.shown_pixels() - 8;
        CHECK_TRUE(overshoot > 0);
        std::vector<uint8_t> short_scroll;
        fill_doc_pattern(&short_scroll, 8);
        CHECK_TRUE(reply(c, 4100, short_scroll));
        CHECK_TRUE(c.state().preview && !c.state().has_prev_composite);
        CHECK_EQ(c.state().offset_y, -float(overshoot));
        c.Advance(4116);
        CHECK_TRUE(c.state().offset_y > -float(overshoot) && c.state().offset_y < 0);
        settle(c, 4116);
        CHECK_TRUE(!c.IsAnimating() && !c.state().preview);

        // App, transport and security boundaries do not borrow predictions.
        c = learned;
        c.SetContext(2, false);
        std::vector<uint8_t> half;
        fill_doc_pattern(&half, 24);
        for (uint64_t t : {4000u, 5000u, 6000u}) {
            wheel(c, t);
            CHECK_TRUE(!c.state().preview);
            CHECK_TRUE(reply(c, t+80, half));
            settle(c, t+80);
        }
        wheel(c, 7000);
        CHECK_EQ(c.estimate_pixels(), 24.0f);
        CHECK_TRUE(c.SetContext(1, false));
        wheel(c, 7100);
        CHECK_EQ(c.estimate_pixels(), 48.0f);
        CHECK_TRUE(c.SetContext(0, true));
        wheel(c, 7200);
        CHECK_TRUE(!c.state().preview);
        c.SetContext(1, false);
        for (uint64_t t : {8000u, 9000u, 10000u}) {
            wheel(c, t, -12, WheelSource::HelperPixels);
            CHECK_TRUE(!c.state().preview);
            CHECK_TRUE(reply(c, t+100, half));
            settle(c, t+100);
        }
        wheel(c, 11000, -18, WheelSource::HelperPixels);
        CHECK_EQ(c.estimate_pixels(), 36.0f);
        CHECK_TRUE(c.CancelPrediction());
        wheel(c, 11100, 1);
        CHECK_EQ(c.estimate_pixels(), -48.0f);
        CHECK_TRUE(c.shown_pixels() < 0);
        c.NotifyHorizontalWheel(11104, 1);
        CHECK_TRUE(!c.state().preview);
        wheel(c, 11200);
        CHECK_TRUE(c.state().preview);
        c.NotifyScrollInput(11201);
        CHECK_TRUE(!c.state().preview);
        c.Reset();
        wheel(c, 11300);
        CHECK_TRUE(!c.state().preview);

        // Extra clicks cannot compound the lead or corrupt the estimate.
        c = learned;
        wheel(c, 4000);
        c.Advance(4040);
        const int lead = c.shown_pixels();
        for (uint64_t t = 4041; t <= 4060; ++t) wheel(c, t);
        CHECK_EQ(c.shown_pixels(), lead);
        CHECK_TRUE(reply(c, 4100, half));
        settle(c, 4100);
        wheel(c, 5000);
        CHECK_EQ(c.estimate_pixels(), 48.0f);
        wheel(c, 5002, 1);
        CHECK_TRUE(!c.state().preview);
        CHECK_TRUE(reply(c, 5100, curr_fb));
        CHECK_EQ(c.state().offset_y, 48.0f);

        // A missing update, contradictory movement or reflow disarms stale gains.
        c = learned;
        wheel(c, 4000);
        c.Advance(4250);
        CHECK_TRUE(c.shown_pixels() > 0);
        c.Advance(4350);
        CHECK_TRUE(c.shown_pixels() < lead);
        CHECK_TRUE(c.Advance(4400));
        CHECK_TRUE(!c.IsAnimating());
        wheel(c, 4500);
        CHECK_EQ(c.shown_pixels(), 0);
        c = learned;
        wheel(c, 4000);
        CHECK_TRUE(!c.OnFrameUpdated(4010, prev_fb.data(), curr_fb.data(), kW, kH, kStride, {12,12,4,4}));
        CHECK_TRUE(c.state().preview);
        const int sampled = c.shown_pixels();
        c.OnPresented();
        CHECK_TRUE(reply(c, 4020, half));
        CHECK_EQ(c.state().offset_y, float(24-sampled));
        settle(c, 4020);
        wheel(c, 5000);
        CHECK_TRUE(!c.state().preview);
        c = learned;
        wheel(c, 4000);
        CHECK_TRUE(!reply(c, 4100, prev_fb));
        CHECK_TRUE(!c.IsAnimating());
        wheel(c, 5000);
        CHECK_TRUE(!c.state().preview);
        c = learned;
        wheel(c, 4000);
        c.SetEnabled(false);
        CHECK_TRUE(!c.state().preview);
        c.SetEnabled(true);
        wheel(c, 5000);
        CHECK_TRUE(!c.state().preview);

        // Only exact overlap justifies overriding sparse-glyph ROI trimming.
        CHECK_TRUE(ScrollMotionInterpolator::ExactVerticalOverlap(
            prev_fb.data(), curr_fb.data(), kW, kH, kStride, full_region, 48));
        CHECK_TRUE(ScrollMotionInterpolator::ExactVerticalOverlap(
            curr_fb.data(), prev_fb.data(), kW, kH, kStride, full_region, -48));
        auto changed = curr_fb;
        changed[kStride + 12] ^= 1;
        CHECK_TRUE(!ScrollMotionInterpolator::ExactVerticalOverlap(
            prev_fb.data(), changed.data(), kW, kH, kStride, full_region, 48));
        CHECK_TRUE(!ScrollMotionInterpolator::ExactVerticalOverlap(
            prev_fb.data(), curr_fb.data(), kW, kH, kStride, {1,0,kW,kH}, 48));
        CHECK_TRUE(!ScrollMotionInterpolator::ExactVerticalOverlap(
            prev_fb.data(), curr_fb.data(), kW, kH, kStride, full_region, 240));

        // Don't predict on a fast source, a stale profile, a radically larger
        // impulse or a different background. Timeout recovery must also redraw.
        c = learned;
        for (uint64_t t = 4000; t < 4200; t += 16) {
            c.OnFrameUpdated(t, prev_fb.data(), prev_fb.data(), kW, kH, kStride, full_region);
        }
        wheel(c, 4200);
        CHECK_TRUE(!c.state().preview);
        c = learned;
        wheel(c, 4000, -3);
        CHECK_TRUE(!c.state().preview);
        c.CancelPrediction();
        std::vector<uint8_t> white(prev_fb.size(), 255);
        c.NotifyVerticalWheel(4500, -1, WheelSource::RfbSteps, 160, 120, white.data(), kW, kH, kStride);
        CHECK_TRUE(!c.state().preview);
        c.CancelPrediction();
        wheel(c, 125000);
        CHECK_TRUE(!c.state().preview);
        c = learned;
        wheel(c, 4000);
        c.OnPresented();
        CHECK_TRUE(c.Advance(5700));
        CHECK_TRUE(!c.IsAnimating() && !c.BlocksFrameGen());
        wheel(c, 6000);
        CHECK_TRUE(!c.state().preview);
        c = learned;
        wheel(c, 4000, 1);
        c.OnPresented();
        CHECK_TRUE(reply(c, 4100, curr_fb));
        CHECK_EQ(c.state().offset_y, 48.0f);
        settle(c, 4100);
        wheel(c, 5000);
        CHECK_TRUE(!c.state().preview);

        // Even when the framebuffer cadence is low, rapid replies need no lead.
        c = ScrollController{};
        for (uint64_t t : {1000u, 2000u, 3000u, 4000u}) {
            wheel(c, t);
            CHECK_TRUE(!c.state().preview);
            CHECK_TRUE(reply(c, t+18, curr_fb));
            settle(c, t+18);
        }
    }

    // 1. Exact positive and negative vertical scroll detection
    const int dy_down = ScrollMotionInterpolator::DetectVerticalTranslation(
        prev_fb.data(), curr_fb.data(), kW, kH, kStride, full_region);
    CHECK_EQ(dy_down, 48);

    std::vector<uint8_t> up_fb;
    fill_doc_pattern(&up_fb, -36);  // Scrolled up 36px (curr[y] == prev[y - 36])
    const int dy_up = ScrollMotionInterpolator::DetectVerticalTranslation(
        prev_fb.data(), up_fb.data(), kW, kH, kStride, full_region);
    CHECK_EQ(dy_up, -36);

    // 2. Stage Manager / scaling transform must be rejected (returns 0)
    std::vector<uint8_t> scaled_fb(static_cast<size_t>(kH) * kStride, 0xFFu);
    for (uint32_t y = 0; y < kH; ++y) {
        const uint32_t sy = std::min<uint32_t>(kH - 1u, static_cast<uint32_t>(y * 0.85f));
        for (uint32_t x = 0; x < kW; ++x) {
            const uint32_t sx = std::min<uint32_t>(kW - 1u, static_cast<uint32_t>(x * 0.85f));
            const size_t dst = static_cast<size_t>(y) * kStride + static_cast<size_t>(x) * 4u;
            const size_t src = static_cast<size_t>(sy) * kStride + static_cast<size_t>(sx) * 4u;
            std::memcpy(scaled_fb.data() + dst, prev_fb.data() + src, 4u);
        }
    }
    CHECK_EQ(ScrollMotionInterpolator::DetectVerticalTranslation(
                 prev_fb.data(), scaled_fb.data(), kW, kH, kStride, full_region),
             0);

    // 3. Wheel gating + smooth decay + continuous accumulation
    ScrollMotionInterpolator interp;
    // Without recent wheel input, must NOT activate
    CHECK_TRUE(!interp.OnFrameUpdated(1000, prev_fb.data(), curr_fb.data(), kW, kH, kStride, full_region));
    CHECK_TRUE(!interp.IsAnimating());

    // Notify vertical wheel -> activates glide at +48px
    interp.NotifyVerticalWheel(1050, -1);
    CHECK_TRUE(interp.OnFrameUpdated(1100, prev_fb.data(), curr_fb.data(), kW, kH, kStride, full_region));
    CHECK_TRUE(interp.IsAnimating());
    CHECK_TRUE(interp.state().offset_y > 47.0f && interp.state().offset_y < 49.0f);

    // Advance 32ms (~1 tau -> decays to ~1/e of 48 ≈ 17.6px)
    CHECK_TRUE(interp.Advance(1132));
    CHECK_TRUE(interp.state().offset_y > 15.0f && interp.state().offset_y < 21.0f);

    // Consecutive scroll frame accumulates remaining offset smoothly without snapping back
    std::vector<uint8_t> next_fb;
    fill_doc_pattern(&next_fb, 96);
    CHECK_TRUE(interp.OnFrameUpdated(1132, curr_fb.data(), next_fb.data(), kW, kH, kStride, full_region));
    CHECK_TRUE(interp.state().offset_y > 60.0f && interp.state().offset_y < 70.0f);

    // Eventually settles to 0 with zero overshoot
    for (uint64_t t = 1150; t <= 1800; t += 25) {
        interp.Advance(t);
        CHECK_TRUE(interp.state().offset_y >= 0.0f);
    }
    CHECK_TRUE(!interp.IsAnimating());
    CHECK_EQ(static_cast<int>(interp.state().offset_y), 0);

    // 4. Large Retina vertical scroll (+340px > old 280px cap)
    {
        constexpr uint32_t kRW = 400;
        constexpr uint32_t kRH = 900;
        constexpr uint32_t kRStride = kRW * 4u;
        auto make_tall = [&](int shift) {
            std::vector<uint8_t> b(static_cast<size_t>(kRH) * kRStride, 0xFFu);
            for (uint32_t y = 0; y < kRH; ++y) {
                const uint32_t line_idx = static_cast<uint32_t>((static_cast<int>(y) + shift + 20000) / 18);
                const uint32_t in_line = static_cast<uint32_t>((static_cast<int>(y) + shift + 20000) % 18);
                const uint32_t h = line_idx * 2654435761u;
                for (uint32_t x = 0; x < kRW; ++x) {
                    uint8_t v = 22u;
                    if (in_line >= 3 && in_line <= 13 && ((h >> ((x / 8u) % 24u)) & 1u)) {
                        v = static_cast<uint8_t>(170u + ((h >> 24) & 0x3Fu));
                    }
                    const size_t off = static_cast<size_t>(y) * kRStride + static_cast<size_t>(x) * 4u;
                    b[off + 0] = v;
                    b[off + 1] = v;
                    b[off + 2] = v;
                }
            }
            return b;
        };
        auto tall_prev = make_tall(0);
        auto tall_curr = make_tall(340);
        CHECK_EQ(ScrollMotionInterpolator::DetectVerticalTranslation(
                     tall_prev.data(), tall_curr.data(), kRW, kRH, kRStride, ScrollRegion{0, 0, kRW, kRH}),
                 340);
    }

    // 5. Horizontal scroll detection + NotifyHorizontalWheel + dual-frame metadata
    {
        auto fill_horiz = [&](int x_shift) {
            std::vector<uint8_t> b(static_cast<size_t>(kH) * kStride, 0xFFu);
            for (uint32_t y = 0; y < kH; ++y) {
                for (uint32_t x = 0; x < kW; ++x) {
                    const uint32_t col_idx = static_cast<uint32_t>((static_cast<int>(x) + x_shift + 10000) / 12);
                    const uint32_t in_col = static_cast<uint32_t>((static_cast<int>(x) + x_shift + 10000) % 12);
                    const uint32_t h = col_idx * 2246822519u;
                    uint8_t v = 28u;
                    if (in_col >= 2 && in_col <= 9 && ((h >> ((y / 8u) % 24u)) & 1u)) {
                        v = static_cast<uint8_t>(165u + ((h >> 24) & 0x3Fu));
                    }
                    const size_t off = static_cast<size_t>(y) * kStride + static_cast<size_t>(x) * 4u;
                    b[off + 0] = v;
                    b[off + 1] = v;
                    b[off + 2] = v;
                }
            }
            return b;
        };
        auto h_prev = fill_horiz(0);
        auto h_right = fill_horiz(52);
        auto h_left = fill_horiz(-44);
        CHECK_EQ(ScrollMotionInterpolator::DetectHorizontalTranslation(
                     h_prev.data(), h_right.data(), kW, kH, kStride, full_region),
                 52);
        CHECK_EQ(ScrollMotionInterpolator::DetectHorizontalTranslation(
                     h_prev.data(), h_left.data(), kW, kH, kStride, full_region),
                 -44);

        ScrollMotionInterpolator h_interp;
        h_interp.NotifyHorizontalWheel(2000, 1);
        CHECK_TRUE(h_interp.OnFrameUpdated(2040, h_prev.data(), h_right.data(), kW, kH, kStride, full_region));
        CHECK_TRUE(h_interp.state().has_prev_composite);
        CHECK_EQ(h_interp.state().last_dx, 52);
        CHECK_TRUE(h_interp.state().offset_x > 51.0f && h_interp.state().offset_x < 53.0f);
    }

    // 6. Stationary sticky header (40px) & left sidebar (48px) trimming
    {
        std::vector<uint8_t> chrome_prev = prev_fb;
        std::vector<uint8_t> chrome_curr = curr_fb;
        auto paint_fixed_chrome = [&](std::vector<uint8_t>* buf) {
            // Fixed top header bar (y in [0..39]) with distinct bright gradient
            for (uint32_t y = 0; y < 40u; ++y) {
                for (uint32_t x = 0; x < kW; ++x) {
                    const size_t off = static_cast<size_t>(y) * kStride + static_cast<size_t>(x) * 4u;
                    (*buf)[off + 0] = 220u;
                    (*buf)[off + 1] = 215u;
                    (*buf)[off + 2] = 210u;
                }
            }
            // Fixed left sidebar (x in [0..47])
            for (uint32_t y = 0; y < kH; ++y) {
                for (uint32_t x = 0; x < 48u; ++x) {
                    const size_t off = static_cast<size_t>(y) * kStride + static_cast<size_t>(x) * 4u;
                    (*buf)[off + 0] = 180u;
                    (*buf)[off + 1] = 180u;
                    (*buf)[off + 2] = 185u;
                }
            }
        };
        paint_fixed_chrome(&chrome_prev);
        paint_fixed_chrome(&chrome_curr);

        ScrollRegion refined = ScrollMotionInterpolator::RefineScrollRegion(
            chrome_prev.data(), chrome_curr.data(), kW, kH, kStride, full_region, 0, 48);
        CHECK_TRUE(refined.y >= 34u && refined.y <= 44u);
        CHECK_TRUE(refined.x >= 42u && refined.x <= 52u);
    }

    // 7. Wide left sidebar (>40% width), menubar clock change, title bar, bottom input box, and scrollbar isolation
    {
        constexpr uint32_t kSW = 640;
        constexpr uint32_t kSH = 480;
        constexpr uint32_t kSStride = kSW * 4u;
        auto make_layout_fb = [&](int shift, bool alt_clock, bool alt_thumb) {
            std::vector<uint8_t> fb(static_cast<size_t>(kSH) * kSStride, 248u);
            // Center scrolling document pane: x in [260..596), y in [64..400)
            for (uint32_t y = 64u; y < 400u; ++y) {
                const uint32_t line_idx = static_cast<uint32_t>((static_cast<int>(y) + shift + 10000) / 16);
                const uint32_t in_line = static_cast<uint32_t>((static_cast<int>(y) + shift + 10000) % 16);
                const uint32_t h = line_idx * 2654435761u;
                for (uint32_t x = 260u; x < 596u; ++x) {
                    uint8_t v = 248u;
                    if (in_line >= 3u && in_line <= 12u && ((h >> ((x / 6u) % 24u)) & 1u)) {
                        v = static_cast<uint8_t>(25u + ((h >> 22) & 0x3Fu));
                    }
                    const size_t off = static_cast<size_t>(y) * kSStride + static_cast<size_t>(x) * 4u;
                    fb[off + 0] = v;
                    fb[off + 1] = v;
                    fb[off + 2] = v;
                    fb[off + 3] = 255u;
                }
            }
            // Stationary textured left sidebar + split window: x in [0..260) (> 40% width)
            for (uint32_t y = 24u; y < kSH; ++y) {
                for (uint32_t x = 0u; x < 260u; ++x) {
                    const uint8_t v = ((x + y * 3u) % 11u < 4u) ? 45u : 225u;
                    const size_t off = static_cast<size_t>(y) * kSStride + static_cast<size_t>(x) * 4u;
                    fb[off + 0] = v;
                    fb[off + 1] = v;
                    fb[off + 2] = static_cast<uint8_t>(v + 10u);
                    fb[off + 3] = 255u;
                }
            }
            // Stationary textured top macOS menubar y in [0..24) + title bar y in [24..64)
            for (uint32_t y = 0u; y < 64u; ++y) {
                for (uint32_t x = 0u; x < kSW; ++x) {
                    const uint8_t v = ((x * 5u + y * 7u) % 13u < 5u) ? 55u : 235u;
                    const size_t off = static_cast<size_t>(y) * kSStride + static_cast<size_t>(x) * 4u;
                    fb[off + 0] = v;
                    fb[off + 1] = v;
                    fb[off + 2] = v;
                    fb[off + 3] = 255u;
                }
            }
            // Menubar clock patch changing in-place at x in [580..625), y in [6..18)
            for (uint32_t y = 6u; y < 18u; ++y) {
                for (uint32_t x = 580u; x < 625u; ++x) {
                    const uint8_t v = alt_clock ? 20u : 245u;
                    const size_t off = static_cast<size_t>(y) * kSStride + static_cast<size_t>(x) * 4u;
                    fb[off + 0] = v;
                    fb[off + 1] = v;
                    fb[off + 2] = v;
                    fb[off + 3] = 255u;
                }
            }
            // Stationary textured bottom input box y in [400..480)
            for (uint32_t y = 400u; y < kSH; ++y) {
                for (uint32_t x = 260u; x < kSW; ++x) {
                    const uint8_t v = ((x * 3u + y * 5u) % 9u < 3u) ? 60u : 230u;
                    const size_t off = static_cast<size_t>(y) * kSStride + static_cast<size_t>(x) * 4u;
                    fb[off + 0] = v;
                    fb[off + 1] = v;
                    fb[off + 2] = v;
                    fb[off + 3] = 255u;
                }
            }
            // Right scrollbar thumb moving opposite direction in x in [600..612)
            for (uint32_t y = 64u; y < 400u; ++y) {
                const bool in_thumb = alt_thumb ? (y >= 180u && y < 250u) : (y >= 150u && y < 220u);
                const uint8_t v = in_thumb ? 90u : 238u;
                for (uint32_t x = 600u; x < 612u; ++x) {
                    const size_t off = static_cast<size_t>(y) * kSStride + static_cast<size_t>(x) * 4u;
                    fb[off + 0] = v;
                    fb[off + 1] = v;
                    fb[off + 2] = v;
                    fb[off + 3] = 255u;
                }
            }
            return fb;
        };

        auto lprev = make_layout_fb(0, false, false);
        auto lcurr = make_layout_fb(48, true, true);
        const ScrollRegion full640{0u, 0u, kSW, kSH};
        const ScrollRegion refined = ScrollMotionInterpolator::RefineScrollRegion(
            lprev.data(), lcurr.data(), kSW, kSH, kSStride, full640, 0, 48);
        CHECK_TRUE(refined.w >= ScrollMotionInterpolator::kMinRegionWidth);
        CHECK_TRUE(refined.h >= ScrollMotionInterpolator::kMinRegionHeight);
        CHECK_TRUE(refined.x >= 256u && refined.x <= 268u);
        CHECK_TRUE(refined.x + refined.w <= 600u);
        CHECK_TRUE(refined.y >= 60u && refined.y <= 70u);
        CHECK_TRUE(refined.y + refined.h <= 404u);
    }

    // 8. High-FPS auto-bypass hysteresis (~50 FPS bypasses synthetic glide; ~16 FPS re-enables)
    {
        ScrollMotionInterpolator fps_interp;
        fps_interp.NotifyVerticalWheel(1000u, -1);
        uint64_t t = 1000u;
        for (int i = 0; i < 8; ++i) {
            t += 20u;
            fps_interp.OnFrameUpdated(t, prev_fb.data(), curr_fb.data(), kW, kH, kStride, full_region);
        }
        CHECK_TRUE(fps_interp.high_fps_bypass());
        CHECK_TRUE(!fps_interp.OnFrameUpdated(t + 20u, prev_fb.data(), curr_fb.data(), kW, kH, kStride, full_region));
        CHECK_TRUE(!fps_interp.IsAnimating());

        t += 20u;
        for (int i = 0; i < 6; ++i) {
            t += 60u;
            fps_interp.NotifyVerticalWheel(t - 10u, -1);
            fps_interp.OnFrameUpdated(t, prev_fb.data(), curr_fb.data(), kW, kH, kStride, full_region);
        }
        CHECK_TRUE(!fps_interp.high_fps_bypass());
        CHECK_TRUE(fps_interp.IsAnimating());
    }
}

// ============================================================================
// 8. Frame-Generation Mode CLI/Prefs, FrameGenPacer & Neural Flow Weights Tests
// ============================================================================
void TestFrameGenModeCliPrefsAndInterpolator() {
    // 1. FrameGenMode contract & cycle order
    CHECK_EQ(std::string(FrameGenModeToString(FrameGenMode::Off)), std::string("off"));
    CHECK_EQ(std::string(FrameGenModeToString(FrameGenMode::OpticalFlow)), std::string("flow"));
    CHECK_EQ(std::string(FrameGenModeToString(FrameGenMode::Neural)), std::string("neural"));

    CHECK_TRUE(std::wstring(FrameGenModeHudLabel(FrameGenMode::Off)) == L"FG:Off");
    CHECK_TRUE(std::wstring(FrameGenModeHudLabel(FrameGenMode::OpticalFlow)) == L"FG:Flow");
    CHECK_TRUE(std::wstring(FrameGenModeHudLabel(FrameGenMode::Neural)) == L"FG:Neural");

    CHECK_TRUE(NextFrameGenMode(FrameGenMode::Off) == FrameGenMode::OpticalFlow);
    CHECK_TRUE(NextFrameGenMode(FrameGenMode::OpticalFlow) == FrameGenMode::Neural);
    CHECK_TRUE(NextFrameGenMode(FrameGenMode::Neural) == FrameGenMode::Off);

    FrameGenMode m = FrameGenMode::Neural;
    CHECK_TRUE(!TryParseFrameGenMode("off", nullptr));
    CHECK_TRUE(TryParseFrameGenMode("off", &m) && m == FrameGenMode::Off);
    CHECK_TRUE(TryParseFrameGenMode("none", &m) && m == FrameGenMode::Off);
    CHECK_TRUE(TryParseFrameGenMode("0", &m) && m == FrameGenMode::Off);
    CHECK_TRUE(TryParseFrameGenMode("flow", &m) && m == FrameGenMode::OpticalFlow);
    CHECK_TRUE(TryParseFrameGenMode("optical-flow", &m) && m == FrameGenMode::OpticalFlow);
    CHECK_TRUE(TryParseFrameGenMode("opticalflow", &m) && m == FrameGenMode::OpticalFlow);
    CHECK_TRUE(TryParseFrameGenMode("neural", &m) && m == FrameGenMode::Neural);
    CHECK_TRUE(TryParseFrameGenMode("ai", &m) && m == FrameGenMode::Neural);
    CHECK_TRUE(TryParseFrameGenMode("hybrid", &m) && m == FrameGenMode::Neural);
    CHECK_TRUE(!TryParseFrameGenMode("invalid-mode", &m));

    // 2. ui-prefs.json serialization & round-trip (non-sensitive only!)
    {
        UiPrefs def_prefs{};
        CHECK_TRUE(def_prefs.quality_mode == QualityMode::Turbo);
        CHECK_TRUE(def_prefs.frame_gen_mode == FrameGenMode::Neural);
        std::string json_def = SerializeUiPrefsJson(def_prefs);
        CHECK_TRUE(json_def.find("\"quality_mode\": \"turbo\"") != std::string::npos);
        CHECK_TRUE(json_def.find("\"frame_gen\": \"neural\"") != std::string::npos);
        CHECK_TRUE(json_def.find("password") == std::string::npos);
        CHECK_TRUE(json_def.find("username") == std::string::npos);

        for (FrameGenMode target : {FrameGenMode::Off, FrameGenMode::OpticalFlow, FrameGenMode::Neural}) {
            UiPrefs src{};
            src.cursor_scale = 2.4f;
            src.quality_mode = QualityMode::Sharp;
            src.frame_gen_mode = target;
            src.fullscreen = false;
            src.swap_ctrl_cmd = true;

            const std::string text = SerializeUiPrefsJson(src);
            UiPrefs dst{};
            dst.frame_gen_mode = NextFrameGenMode(target);
            CHECK_TRUE(ParseUiPrefsJson(text, &dst));
            CHECK_TRUE(dst.frame_gen_mode == target);
            CHECK_TRUE(dst.quality_mode == QualityMode::Sharp);
            CHECK_TRUE(!dst.fullscreen);
            CHECK_TRUE(std::fabs(dst.cursor_scale - 2.4f) < 0.05f);
        }

        // Legacy ui-prefs.json without frame_gen preserves built-in Neural default
        UiPrefs legacy{};
        CHECK_TRUE(ParseUiPrefsJson("{\"cursor_scale\": 1.6, \"quality_mode\": \"adaptive\"}\n", &legacy));
        CHECK_TRUE(legacy.quality_mode == QualityMode::Adaptive);
        CHECK_TRUE(legacy.frame_gen_mode == FrameGenMode::Neural);

        // Case-insensitive alias parsing in ui-prefs.json
        UiPrefs alias_prefs{};
        CHECK_TRUE(ParseUiPrefsJson("{\"frame_gen\": \"Optical-Flow\"}", &alias_prefs));
        CHECK_TRUE(alias_prefs.frame_gen_mode == FrameGenMode::OpticalFlow);
        CHECK_TRUE(ParseUiPrefsJson("{\"frame_gen\": \"Neural\"}", &alias_prefs));
        CHECK_TRUE(alias_prefs.frame_gen_mode == FrameGenMode::Neural);
    }

    // 3. CLI --frame-gen & --quality defaults, parsing & help text
    {
        const std::string usage = FormatUsageText();
        CHECK_TRUE(usage.find("--frame-gen") != std::string::npos);
        CHECK_TRUE(usage.find("(default: turbo)") != std::string::npos);
        CHECK_TRUE(usage.find("(default: neural)") != std::string::npos);

        AppOptions opts{};
        CHECK_TRUE(!opts.quality_set);
        CHECK_TRUE(!opts.frame_gen_set);
        CHECK_TRUE(opts.prefs.quality_mode == QualityMode::Turbo);
        CHECK_TRUE(opts.prefs.frame_gen_mode == FrameGenMode::Neural);

        CHECK_TRUE(ParseCommandLineArgs({"--frame-gen", "flow"}, &opts));
        CHECK_TRUE(opts.frame_gen_set);
        CHECK_TRUE(opts.prefs.frame_gen_mode == FrameGenMode::OpticalFlow);

        CHECK_TRUE(ParseCommandLineArgs({"--frame-gen=NEURAL"}, &opts));
        CHECK_TRUE(opts.prefs.frame_gen_mode == FrameGenMode::Neural);

        CHECK_TRUE(ParseCommandLineArgs({"--frame-gen", "off"}, &opts));
        CHECK_TRUE(opts.prefs.frame_gen_mode == FrameGenMode::Off);

        CHECK_TRUE(ParseCommandLineArgs({"--frame-gen", "optical-flow"}, &opts));
        CHECK_TRUE(opts.prefs.frame_gen_mode == FrameGenMode::OpticalFlow);

        CHECK_TRUE(ParseCommandLineArgs({"--frame-gen=ai"}, &opts));
        CHECK_TRUE(opts.prefs.frame_gen_mode == FrameGenMode::Neural);

        AppOptions bad_val{};
        CHECK_TRUE(!ParseCommandLineArgs({"--frame-gen", "turbo"}, &bad_val));
        CHECK_TRUE(!bad_val.error_message.empty());

        AppOptions missing_val{};
        CHECK_TRUE(!ParseCommandLineArgs({"--frame-gen"}, &missing_val));
        CHECK_TRUE(!missing_val.error_message.empty());
    }

#if TEST_HAS_FRAME_INTERPOLATOR
    // 4. FrameGenPacer cross-platform timing & alpha sampling tests
    {
        FrameGenPacer pacer;
        float alpha = -1.0f;
        CHECK_TRUE(!pacer.IsAnimating(1000, FrameGenMode::OpticalFlow));
        CHECK_TRUE(!pacer.SampleAlpha(1000, FrameGenMode::OpticalFlow, &alpha));
        CHECK_EQ(static_cast<uint64_t>(pacer.interval_ms()), FrameGenPacer::kDefaultIntervalMs);

        // Feed two 20 FPS frames (50ms apart)
        pacer.OnNewFrame(1000);
        pacer.OnNewFrame(1050);
        CHECK_TRUE(pacer.interval_ms() >= static_cast<double>(FrameGenPacer::kMinIntervalMs));
        CHECK_TRUE(pacer.interval_ms() <= static_cast<double>(FrameGenPacer::kMaxIntervalMs));

        // Mode Off never animates or synthesizes
        CHECK_TRUE(!pacer.IsAnimating(1070, FrameGenMode::Off));
        CHECK_TRUE(!pacer.SampleAlpha(1070, FrameGenMode::Off, &alpha));

        // Mid-interval (~12ms and ~26ms after frame at 1050) animates monotonically in (0, 1)
        float alpha_early = 0.0f;
        float alpha_late = 0.0f;
        CHECK_TRUE(pacer.IsAnimating(1062, FrameGenMode::OpticalFlow));
        CHECK_TRUE(pacer.IsAnimating(1062, FrameGenMode::Neural));
        CHECK_TRUE(pacer.SampleAlpha(1062, FrameGenMode::OpticalFlow, &alpha_early));
        CHECK_TRUE(pacer.SampleAlpha(1076, FrameGenMode::Neural, &alpha_late));
        CHECK_TRUE(alpha_early > 0.0f && alpha_early < 1.0f);
        CHECK_TRUE(alpha_late > alpha_early && alpha_late < 1.0f);

        // Once elapsed exceeds interval, pacer settles to crisp native frame (returns false)
        CHECK_TRUE(!pacer.IsAnimating(1250, FrameGenMode::OpticalFlow));
        CHECK_TRUE(!pacer.SampleAlpha(1250, FrameGenMode::OpticalFlow, &alpha));

        // Extreme short/long deltas stay clamped within [kMinIntervalMs, kMaxIntervalMs]
        for (int i = 0; i < 6; ++i) {
            pacer.OnNewFrame(2000 + static_cast<uint64_t>(i) * 4u);
        }
        CHECK_TRUE(pacer.interval_ms() >= static_cast<double>(FrameGenPacer::kMinIntervalMs));
        pacer.OnNewFrame(5000);
        CHECK_TRUE(pacer.interval_ms() <= static_cast<double>(FrameGenPacer::kMaxIntervalMs));

        pacer.Reset();
        CHECK_TRUE(!pacer.IsAnimating(5015, FrameGenMode::Neural));
        CHECK_TRUE(!pacer.SampleAlpha(5015, FrameGenMode::Neural, &alpha));
        CHECK_TRUE(!pacer.high_fps_bypass());

        // 4a. High-FPS auto-bypass with hysteresis & idle-gap preservation
        {
            FrameGenPacer fast_pacer;
            uint64_t t = 10000;
            fast_pacer.OnNewFrame(t);
            // Stream 60 FPS frames (~16ms apart) -> auto-bypasses within a few frames
            for (int i = 0; i < 4; ++i) {
                t += 16u;
                fast_pacer.OnNewFrame(t);
            }
            CHECK_TRUE(fast_pacer.high_fps_bypass());
            CHECK_TRUE(!fast_pacer.IsAnimating(t + 8u, FrameGenMode::Neural));
            CHECK_TRUE(!fast_pacer.IsAnimating(t + 8u, FrameGenMode::OpticalFlow));
            float bypass_alpha = 0.0f;
            CHECK_TRUE(!fast_pacer.SampleAlpha(t + 8u, FrameGenMode::Neural, &bypass_alpha));
            CHECK_TRUE(bypass_alpha == 1.0f);

            // Long idle pause (> kIdleGapThresholdMs) must NOT break high-FPS bypass
            t += 2000u;
            fast_pacer.OnNewFrame(t);
            CHECK_TRUE(fast_pacer.high_fps_bypass());
            CHECK_TRUE(!fast_pacer.IsAnimating(t + 8u, FrameGenMode::Neural));

            // Real network slowdown (~65ms / 15 FPS) exits bypass and re-engages Neural FG
            for (int i = 0; i < 4; ++i) {
                t += 65u;
                fast_pacer.OnNewFrame(t);
            }
            CHECK_TRUE(!fast_pacer.high_fps_bypass());
            float slow_alpha = 0.0f;
            CHECK_TRUE(fast_pacer.IsAnimating(t + 16u, FrameGenMode::Neural));
            CHECK_TRUE(fast_pacer.SampleAlpha(t + 16u, FrameGenMode::Neural, &slow_alpha));
            CHECK_TRUE(slow_alpha > 0.0f && slow_alpha < 1.0f);
        }

        // 4b. Tiny dirty-region FrameGen skip filter (skips cursor blink/clock/typing; keeps scrolling/windows)
        CHECK_TRUE(FrameGenPacer::ShouldSkipFrameGenForDirtyRegion(0, 1600, 100, 100));
        CHECK_TRUE(FrameGenPacer::ShouldSkipFrameGenForDirtyRegion(2560, 0, 100, 100));
        CHECK_TRUE(FrameGenPacer::ShouldSkipFrameGenForDirtyRegion(2560, 1600, 0, 100));
        CHECK_TRUE(FrameGenPacer::ShouldSkipFrameGenForDirtyRegion(2560, 1600, 100, 0));
        CHECK_TRUE(FrameGenPacer::ShouldSkipFrameGenForDirtyRegion(2560, 1600, 16, 24));   // cursor blink
        CHECK_TRUE(FrameGenPacer::ShouldSkipFrameGenForDirtyRegion(2560, 1600, 120, 32));  // clock tick
        CHECK_TRUE(FrameGenPacer::ShouldSkipFrameGenForDirtyRegion(2560, 1600, 100, 40));  // single-line typing
        CHECK_TRUE(FrameGenPacer::ShouldSkipFrameGenForDirtyRegion(2560, 1600, 150, 50));  // small badge (<2% & <192px)
        CHECK_TRUE(FrameGenPacer::ShouldSkipFrameGenForDirtyRegion(1920, 1080, 300, 28));  // wide thin hover strip (<1%)
        CHECK_TRUE(!FrameGenPacer::ShouldSkipFrameGenForDirtyRegion(2560, 1600, 400, 300));  // scrolling editor
        CHECK_TRUE(!FrameGenPacer::ShouldSkipFrameGenForDirtyRegion(2560, 1600, 800, 600));  // Stage Manager window
        CHECK_TRUE(!FrameGenPacer::ShouldSkipFrameGenForDirtyRegion(2560, 1600, 2560, 1600));  // full frame

        // 4c. Cached synthesized frame reuse across WM_MOUSEMOVE redraws
        CHECK_TRUE(FrameGenPacer::ShouldReuseCachedSynthesis(
            true, 0.51f, 0.50f, FrameGenMode::Neural, FrameGenMode::Neural));
        CHECK_TRUE(FrameGenPacer::ShouldReuseCachedSynthesis(
            true, 0.48f, 0.50f, FrameGenMode::OpticalFlow, FrameGenMode::OpticalFlow));
        CHECK_TRUE(!FrameGenPacer::ShouldReuseCachedSynthesis(
            true, 0.531f, 0.50f, FrameGenMode::Neural, FrameGenMode::Neural));
        CHECK_TRUE(!FrameGenPacer::ShouldReuseCachedSynthesis(
            true, 0.469f, 0.50f, FrameGenMode::Neural, FrameGenMode::Neural));
        CHECK_TRUE(!FrameGenPacer::ShouldReuseCachedSynthesis(
            true, 0.50f, 0.50f, FrameGenMode::Neural, FrameGenMode::OpticalFlow));
        CHECK_TRUE(!FrameGenPacer::ShouldReuseCachedSynthesis(
            true, 0.50f, 0.50f, FrameGenMode::OpticalFlow, FrameGenMode::Neural));
        CHECK_TRUE(!FrameGenPacer::ShouldReuseCachedSynthesis(
            false, 0.50f, 0.50f, FrameGenMode::Neural, FrameGenMode::Neural));

        // 4d. Capped working grid resolution & hardware dirty-rect scissor calculation
        const uint32_t kTestSizes[][2] = {
            {1920u, 1080u},
            {2940u, 1912u},
            {6039u, 2556u},
            {3840u, 2160u},
            {1280u, 720u},
            {640u, 480u},
            {0u, 0u},
        };
        for (const auto& sz : kTestSizes) {
            uint32_t ww = 0, wh = 0;
            FrameGenPacer::ComputeWorkingGridSize(sz[0], sz[1], &ww, &wh);
            CHECK_TRUE(ww >= 4u && wh >= 4u);
            CHECK_TRUE((ww % 2u) == 0u && (wh % 2u) == 0u);
            CHECK_TRUE(ww <= FrameGenPacer::kMaxWorkingGridDim);
            CHECK_TRUE(wh <= FrameGenPacer::kMaxWorkingGridDim);
            CHECK_TRUE(static_cast<uint64_t>(ww) * static_cast<uint64_t>(wh) <=
                       static_cast<uint64_t>(FrameGenPacer::kMaxWorkingGridPixels) + 4096u);
        }
        {
            uint32_t ww = 0, wh = 0;
            FrameGenPacer::ComputeWorkingGridSize(1920u, 1080u, &ww, &wh);
            CHECK_EQ(ww, 640u);
            CHECK_EQ(wh, 360u);

            uint32_t sl = 0, st = 0, sr = 0, sb = 0;
            // Small partial dirty rect inside center of 1920x1080 -> scissored with halo
            CHECK_TRUE(FrameGenPacer::ComputeDirtyGridScissor(
                1920u, 1080u, ww, wh, 600u, 300u, 300u, 240u, 10u, &sl, &st, &sr, &sb));
            CHECK_EQ(sl, 190u);
            CHECK_EQ(st, 90u);
            CHECK_EQ(sr, 310u);
            CHECK_EQ(sb, 190u);

            // Corner/edge clamping at (0, 0) and bottom-right
            CHECK_TRUE(FrameGenPacer::ComputeDirtyGridScissor(
                1920u, 1080u, ww, wh, 0u, 0u, 150u, 120u, 12u, &sl, &st, &sr, &sb));
            CHECK_EQ(sl, 0u);
            CHECK_EQ(st, 0u);
            CHECK_EQ(sr, 62u);
            CHECK_EQ(sb, 52u);

            CHECK_TRUE(FrameGenPacer::ComputeDirtyGridScissor(
                1920u, 1080u, ww, wh, 1800u, 990u, 120u, 90u, 12u, &sl, &st, &sr, &sb));
            CHECK_EQ(sl, 588u);
            CHECK_EQ(st, 318u);
            CHECK_EQ(sr, 640u);
            CHECK_EQ(sb, 360u);

            // Large/full-screen dirty rect (>= 85% of grid) -> falls back to full grid (returns false)
            CHECK_TRUE(!FrameGenPacer::ComputeDirtyGridScissor(
                1920u, 1080u, ww, wh, 0u, 0u, 1920u, 1080u, 10u, &sl, &st, &sr, &sb));
            CHECK_EQ(sl, 0u);
            CHECK_EQ(st, 0u);
            CHECK_EQ(sr, 640u);
            CHECK_EQ(sb, 360u);
        }
    }
#endif

#if TEST_HAS_NEURAL_FLOW_WEIGHTS
    // 5. Neural v2 3-layer 8->16->16->7 Residual CNN weights & EvalNeuralFlowPatch verification
    {
        using namespace mac_mirror::neural_flow;
        CHECK_EQ(kVersion, 2);
        CHECK_EQ(kInChannels, 8);
        CHECK_EQ(kHiddenChannels, 16);
        CHECK_EQ(kOutChannels, 7);
        CHECK_EQ(sizeof(kConv1Weight) / sizeof(float), static_cast<size_t>(16 * 8 * 9));
        CHECK_EQ(sizeof(kConv1Bias) / sizeof(float), static_cast<size_t>(16));
        CHECK_EQ(sizeof(kConv2Weight) / sizeof(float), static_cast<size_t>(16 * 16 * 9));
        CHECK_EQ(sizeof(kConv2Bias) / sizeof(float), static_cast<size_t>(16));
        CHECK_EQ(sizeof(kConv3Weight) / sizeof(float), static_cast<size_t>(7 * 16 * 9));
        CHECK_EQ(sizeof(kConv3Bias) / sizeof(float), static_cast<size_t>(7));

        double weight_energy = 0.0;
        for (float w : kConv1Weight) {
            CHECK_TRUE(std::isfinite(w));
            weight_energy += static_cast<double>(w) * static_cast<double>(w);
        }
        for (float b : kConv1Bias) CHECK_TRUE(std::isfinite(b));
        for (float w : kConv2Weight) {
            CHECK_TRUE(std::isfinite(w));
            weight_energy += static_cast<double>(w) * static_cast<double>(w);
        }
        for (float b : kConv2Bias) CHECK_TRUE(std::isfinite(b));
        for (float w : kConv3Weight) {
            CHECK_TRUE(std::isfinite(w));
            weight_energy += static_cast<double>(w) * static_cast<double>(w);
        }
        for (float b : kConv3Bias) CHECK_TRUE(std::isfinite(b));
        CHECK_TRUE(weight_energy > 1e-4);

        // Static Retina glyph edge: I0 == I1, warped_diff=0, v_c=0, alpha=0.5, motion_prior=0
        float static_patch[8 * 9] = {};
        for (int ky = 0; ky < 3; ++ky) {
            for (int kx = 0; kx < 3; ++kx) {
                const int idx = ky * 3 + kx;
                const float luma = (kx == 1) ? 0.92f : 0.10f;  // crisp 1px glyph stroke
                static_patch[0 * 9 + idx] = luma;              // I0
                static_patch[1 * 9 + idx] = luma;              // I1 (identical static text)
                static_patch[2 * 9 + idx] = 0.0f;              // warped_diff
                static_patch[3 * 9 + idx] = 0.95f;             // high gradient magnitude
                static_patch[4 * 9 + idx] = 0.0f;              // vx_c / kFlowNormScale
                static_patch[5 * 9 + idx] = 0.0f;              // vy_c / kFlowNormScale
                static_patch[6 * 9 + idx] = 0.5f;              // alpha
                static_patch[7 * 9 + idx] = 0.0f;              // motion_prior
            }
        }
        float static_out[7] = {};
        EvalNeuralFlowPatch(static_patch, static_out);
        for (int c = 0; c < 7; ++c) CHECK_TRUE(std::isfinite(static_out[c]));
        CHECK_TRUE(static_out[0] >= -kResidualFlowScale && static_out[0] <= kResidualFlowScale);
        CHECK_TRUE(static_out[1] >= -kResidualFlowScale && static_out[1] <= kResidualFlowScale);
        CHECK_TRUE(static_out[2] >= 0.0f && static_out[2] <= 1.0f);
        CHECK_TRUE(static_out[3] >= 0.0f && static_out[3] < 0.08f);
        for (int c = 4; c < 7; ++c) {
            CHECK_TRUE(static_out[c] >= -kRgbResidualScale && static_out[c] <= kRgbResidualScale);
            CHECK_TRUE(std::fabs(static_out[c]) < 0.05f);
        }

        // Moving Stage Manager window border patch: verify bounded flow refinement, confidence & RGB residuals
        float motion_patch[8 * 9] = {};
        for (int ic = 0; ic < 8; ++ic) {
            for (int k = 0; k < 9; ++k) {
                motion_patch[ic * 9 + k] = 0.15f * static_cast<float>((ic + k) % 5);
            }
        }
        for (int k = 0; k < 9; ++k) {
            motion_patch[4 * 9 + k] = 0.35f;   // vx_c / kFlowNormScale
            motion_patch[5 * 9 + k] = -0.25f;  // vy_c / kFlowNormScale
            motion_patch[6 * 9 + k] = 0.5f;    // alpha
            motion_patch[7 * 9 + k] = 1.0f;    // strong motion_prior
        }
        float motion_out[7] = {};
        EvalNeuralFlowPatch(motion_patch, motion_out);
        for (int c = 0; c < 7; ++c) CHECK_TRUE(std::isfinite(motion_out[c]));
        CHECK_TRUE(motion_out[0] >= -kResidualFlowScale && motion_out[0] <= kResidualFlowScale);
        CHECK_TRUE(motion_out[1] >= -kResidualFlowScale && motion_out[1] <= kResidualFlowScale);
        CHECK_TRUE(motion_out[2] >= 0.0f && motion_out[2] <= 1.0f);
        CHECK_TRUE(motion_out[3] >= 0.0f && motion_out[3] <= 1.0f);
        for (int c = 4; c < 7; ++c) {
            CHECK_TRUE(motion_out[c] >= -kRgbResidualScale && motion_out[c] <= kRgbResidualScale);
        }
    }
#endif
}

#if TEST_HAS_PERIODIC_ANIM_LEARNER
// ============================================================================
// 9. ANC Phase-Locked Periodic Animation Learner (GIF / Spinner Cycle Predictor)
// ============================================================================
void TestPeriodicAnimLearner() {
    constexpr uint32_t kFbW = 320;
    constexpr uint32_t kFbH = 240;
    constexpr uint32_t kStride = kFbW * 4u;
    const AnimRoi roi{40, 36, 96, 96};

    auto render_gif_frame = [&](std::vector<uint8_t>* fb, size_t phase) {
        fb->assign(static_cast<size_t>(kFbH) * kStride, 18u);
        for (uint32_t y = 0; y < kFbH; ++y) {
            for (uint32_t x = 0; x < kFbW; ++x) {
                (*fb)[static_cast<size_t>(y) * kStride + static_cast<size_t>(x) * 4u + 3u] = 0xFFu;
            }
        }
        for (uint32_t ry = 0; ry < roi.h; ++ry) {
            for (uint32_t rx = 0; rx < roi.w; ++rx) {
                uint8_t b = 24u;
                uint8_t g = 26u;
                uint8_t r = 30u;
                switch (phase % 5u) {
                    case 0u:
                        if (rx < 48u && ry < 48u) { b = 225u; g = 232u; r = 240u; }
                        break;
                    case 1u:
                        if (rx >= 48u && ry < 48u) { b = 235u; g = 220u; r = 210u; }
                        break;
                    case 2u:
                        if (rx >= 48u && ry >= 48u) { b = 210u; g = 238u; r = 225u; }
                        break;
                    case 3u:
                        if (rx < 48u && ry >= 48u) { b = 240u; g = 215u; r = 235u; }
                        break;
                    default:
                        if (ry >= 30u && ry < 66u) {
                            const uint8_t stripe = ((rx / 12u) % 2u == 0u) ? 236u : 132u;
                            b = stripe;
                            g = static_cast<uint8_t>(stripe - 16u);
                            r = stripe;
                        }
                        break;
                }
                const size_t off =
                    static_cast<size_t>(roi.y + ry) * kStride + static_cast<size_t>(roi.x + rx) * 4u;
                (*fb)[off + 0u] = b;
                (*fb)[off + 1u] = g;
                (*fb)[off + 2u] = r;
                (*fb)[off + 3u] = 0xFFu;
            }
        }
    };

    PeriodicAnimLearner learner;
    std::vector<uint8_t> fb;

    // 1. Feed 2 full cycles (10 frames) of a 5-frame synthetic looping GIF with jittery timestamps (~80ms/frame -> 400ms period)
    const int64_t jitter_ms[10] = {0, -11, 13, -8, 10, -6, 9, -12, 7, 4};
    uint64_t last_t = 1000u;
    for (size_t step = 0; step < 10u; ++step) {
        render_gif_frame(&fb, step % 5u);
        const int64_t nominal = 1000 + static_cast<int64_t>(step) * 80 + jitter_ms[step];
        last_t = static_cast<uint64_t>(nominal);
        learner.ObserveFrame(last_t, fb.data(), kFbW, kFbH, kStride, roi);
    }

    CHECK_TRUE(learner.IsLocked(last_t));
    CHECK_EQ(learner.locked_period_frames(), static_cast<size_t>(5));
    CHECK_TRUE(learner.locked_period_ms() > 300.0 && learner.locked_period_ms() < 500.0);

    // 2. SynthesizeAt produces valid interpolated ROI pixels across network packet gaps
    AnimRoi synth_roi{};
    std::vector<uint8_t> synth_early;
    std::vector<uint8_t> synth_late;
    CHECK_TRUE(learner.IsLocked(last_t + 45u));
    CHECK_TRUE(learner.IsLocked(last_t + 185u));
    CHECK_TRUE(learner.SynthesizeAt(last_t + 45u, &synth_roi, &synth_early));
    CHECK_TRUE(learner.SynthesizeAt(last_t + 185u, &synth_roi, &synth_late));
    CHECK_EQ(synth_roi.x, roi.x);
    CHECK_EQ(synth_roi.y, roi.y);
    CHECK_EQ(synth_roi.w, roi.w);
    CHECK_EQ(synth_roi.h, roi.h);
    CHECK_EQ(synth_early.size(), static_cast<size_t>(roi.w) * roi.h * 4u);
    CHECK_EQ(synth_late.size(), static_cast<size_t>(roi.w) * roi.h * 4u);

    bool pixels_differ_across_gap = false;
    for (size_t px = 0; px < static_cast<size_t>(roi.w) * roi.h; ++px) {
        CHECK_EQ(synth_early[px * 4u + 3u], 0xFFu);
        CHECK_EQ(synth_late[px * 4u + 3u], 0xFFu);
        if (synth_early[px * 4u + 0u] != synth_late[px * 4u + 0u] ||
            synth_early[px * 4u + 1u] != synth_late[px * 4u + 1u] ||
            synth_early[px * 4u + 2u] != synth_late[px * 4u + 2u]) {
            pixels_differ_across_gap = true;
        }
    }
    CHECK_TRUE(pixels_differ_across_gap);

    // 3. Residual spike (content change inside ROI) immediately breaks lock in 0ms
    for (uint32_t ry = 0; ry < roi.h; ++ry) {
        for (uint32_t rx = 0; rx < roi.w; ++rx) {
            const size_t off =
                static_cast<size_t>(roi.y + ry) * kStride + static_cast<size_t>(roi.x + rx) * 4u;
            fb[off + 0u] = 250u;
            fb[off + 1u] = 245u;
            fb[off + 2u] = 252u;
            fb[off + 3u] = 0xFFu;
        }
    }
    const uint64_t spike_t = last_t + 80u;
    learner.ObserveFrame(spike_t, fb.data(), kFbW, kFbH, kStride, roi);
    CHECK_TRUE(!learner.IsLocked(spike_t));
    CHECK_TRUE(!learner.SynthesizeAt(spike_t + 16u, &synth_roi, &synth_early));

    // 4. Re-lock and verify NotifyUserInteraction() immediately cancels lock in 0ms
    learner.Reset();
    uint64_t relock_t = 5000u;
    for (size_t step = 0; step < 10u; ++step) {
        render_gif_frame(&fb, step % 5u);
        relock_t = static_cast<uint64_t>(5000 + static_cast<int64_t>(step) * 80 + jitter_ms[step]);
        learner.ObserveFrame(relock_t, fb.data(), kFbW, kFbH, kStride, roi);
    }
    CHECK_TRUE(learner.IsLocked(relock_t));
    learner.NotifyUserInteraction();
    CHECK_TRUE(!learner.IsLocked(relock_t));
    CHECK_TRUE(!learner.SynthesizeAt(relock_t + 16u, &synth_roi, &synth_early));

    // 5. 45-frame / 4.5s Long-GIF drop-resilient phase-bucket & progressive gap-fill test
    auto render_long_gif_frame = [&](std::vector<uint8_t>* out_fb, size_t frame_idx) {
        constexpr size_t kPeriod = 45u;
        constexpr double kTwoPi = 6.28318530717958647692;
        const size_t f = frame_idx % kPeriod;
        const double angle = kTwoPi * static_cast<double>(f) / static_cast<double>(kPeriod);
        const double cx = 48.0 + 26.0 * std::cos(angle);
        const double cy = 48.0 + 26.0 * std::sin(angle);
        const uint32_t bar_w = 12u + static_cast<uint32_t>((f * 72u) / (kPeriod - 1u));
        const uint8_t orb_r = static_cast<uint8_t>(160 + static_cast<int>(85.0 * std::sin(angle)));
        const uint8_t orb_g = static_cast<uint8_t>(160 + static_cast<int>(85.0 * std::cos(angle)));
        const uint8_t orb_b = static_cast<uint8_t>(220 - static_cast<int>(60.0 * std::sin(angle)));

        out_fb->assign(static_cast<size_t>(kFbH) * kStride, 18u);
        for (uint32_t y = 0; y < kFbH; ++y) {
            for (uint32_t x = 0; x < kFbW; ++x) {
                (*out_fb)[static_cast<size_t>(y) * kStride + static_cast<size_t>(x) * 4u + 3u] = 0xFFu;
            }
        }
        for (uint32_t ry = 0; ry < roi.h; ++ry) {
            for (uint32_t rx = 0; rx < roi.w; ++rx) {
                uint8_t b = 22u;
                uint8_t g = 24u;
                uint8_t r = 28u;
                const double dx = static_cast<double>(rx) - cx;
                const double dy = static_cast<double>(ry) - cy;
                if (dx * dx + dy * dy <= 14.0 * 14.0) {
                    b = orb_b;
                    g = orb_g;
                    r = orb_r;
                } else if (ry >= 84u && ry < 92u && rx >= 6u && rx < 6u + bar_w) {
                    b = 210u;
                    g = 230u;
                    r = 240u;
                }
                const size_t off =
                    static_cast<size_t>(roi.y + ry) * kStride + static_cast<size_t>(roi.x + rx) * 4u;
                (*out_fb)[off + 0u] = b;
                (*out_fb)[off + 1u] = g;
                (*out_fb)[off + 2u] = r;
                (*out_fb)[off + 3u] = 0xFFu;
            }
        }
    };

    auto is_dropped = [](const std::vector<size_t>& drops, size_t idx) -> bool {
        for (size_t d : drops) {
            if (d == idx) return true;
        }
        return false;
    };

    const std::vector<size_t> lap1_drops = {5u, 14u, 23u, 32u, 41u};                // 5 dropped -> 40 received
    const std::vector<size_t> lap2_drops = {2u, 8u, 17u, 21u, 29u, 35u, 39u, 44u};  // 8 different dropped -> 37 received

    PeriodicAnimLearner long_learner;
    uint64_t long_last_t = 10000u;
    size_t lap1_received = 0u;
    size_t lap2_received = 0u;
    bool observed_lock = false;
    size_t populated_at_lock = 0u;

    for (size_t lap = 0; lap < 2u; ++lap) {
        const auto& drops = (lap == 0u) ? lap1_drops : lap2_drops;
        for (size_t f = 0; f < 45u; ++f) {
            if (is_dropped(drops, f)) {
                continue;
            }
            const size_t global_idx = lap * 45u + f;
            const int64_t jitter = static_cast<int64_t>((global_idx * 17u + 5u) % 51u) - 25;
            long_last_t = static_cast<uint64_t>(10000 + static_cast<int64_t>(global_idx) * 100 + jitter);
            render_long_gif_frame(&fb, f);
            long_learner.ObserveFrame(long_last_t, fb.data(), kFbW, kFbH, kStride, roi);
            if (lap == 0u) {
                ++lap1_received;
            } else {
                ++lap2_received;
                if (!observed_lock && long_learner.IsLocked(long_last_t)) {
                    observed_lock = true;
                    populated_at_lock = long_learner.populated_buckets();
                }
            }
        }
    }

    CHECK_EQ(lap1_received, static_cast<size_t>(40));
    CHECK_EQ(lap2_received, static_cast<size_t>(37));
    CHECK_TRUE(observed_lock);
    CHECK_TRUE(long_learner.IsLocked(long_last_t));
    CHECK_TRUE(long_learner.locked_period_ms() >= 4500.0 * 0.95 &&
               long_learner.locked_period_ms() <= 4500.0 * 1.05);
    CHECK_TRUE(long_learner.populated_buckets() > populated_at_lock);
    CHECK_TRUE(long_learner.memory_bytes() > 0u);
    CHECK_TRUE(long_learner.memory_bytes() <= PeriodicAnimLearner::kMaxMemoryBytes);

    // Synthesize crisp BGRA frames across a 400ms packet stall
    std::vector<uint8_t> stall_a;
    std::vector<uint8_t> stall_b;
    std::vector<uint8_t> stall_c;
    CHECK_TRUE(long_learner.IsLocked(long_last_t + 400u));
    CHECK_TRUE(long_learner.SynthesizeAt(long_last_t + 80u, &synth_roi, &stall_a));
    CHECK_TRUE(long_learner.SynthesizeAt(long_last_t + 220u, &synth_roi, &stall_b));
    CHECK_TRUE(long_learner.SynthesizeAt(long_last_t + 400u, &synth_roi, &stall_c));
    CHECK_EQ(stall_a.size(), static_cast<size_t>(roi.w) * roi.h * 4u);
    CHECK_EQ(stall_c.size(), static_cast<size_t>(roi.w) * roi.h * 4u);

    bool long_stall_differs = false;
    bool long_has_bright_orb = false;
    for (size_t px = 0; px < static_cast<size_t>(roi.w) * roi.h; ++px) {
        CHECK_EQ(stall_a[px * 4u + 3u], 0xFFu);
        CHECK_EQ(stall_b[px * 4u + 3u], 0xFFu);
        CHECK_EQ(stall_c[px * 4u + 3u], 0xFFu);
        if (stall_c[px * 4u + 0u] > 140u || stall_c[px * 4u + 1u] > 140u ||
            stall_c[px * 4u + 2u] > 140u) {
            long_has_bright_orb = true;
        }
        if (stall_a[px * 4u + 0u] != stall_c[px * 4u + 0u] ||
            stall_a[px * 4u + 1u] != stall_c[px * 4u + 1u] ||
            stall_a[px * 4u + 2u] != stall_c[px * 4u + 2u]) {
            long_stall_differs = true;
        }
    }
    CHECK_TRUE(long_has_bright_orb);
    CHECK_TRUE(long_stall_differs);

    // Residual content change on long GIF breaks lock in 0ms
    for (uint32_t ry = 0; ry < roi.h; ++ry) {
        for (uint32_t rx = 0; rx < roi.w; ++rx) {
            const size_t off =
                static_cast<size_t>(roi.y + ry) * kStride + static_cast<size_t>(roi.x + rx) * 4u;
            fb[off + 0u] = 248u;
            fb[off + 1u] = 244u;
            fb[off + 2u] = 250u;
            fb[off + 3u] = 0xFFu;
        }
    }
    const uint64_t long_spike_t = long_last_t + 100u;
    long_learner.ObserveFrame(long_spike_t, fb.data(), kFbW, kFbH, kStride, roi);
    CHECK_TRUE(!long_learner.IsLocked(long_spike_t));
    CHECK_TRUE(!long_learner.SynthesizeAt(long_spike_t + 16u, &synth_roi, &stall_a));

    // Re-lock long GIF and confirm NotifyUserInteraction() breaks lock in 0ms
    long_learner.Reset();
    uint64_t long_relock_t = 30000u;
    for (size_t step = 0; step < 50u; ++step) {
        long_relock_t = 30000u + static_cast<uint64_t>(step) * 100u;
        render_long_gif_frame(&fb, step % 45u);
        long_learner.ObserveFrame(long_relock_t, fb.data(), kFbW, kFbH, kStride, roi);
    }
    CHECK_TRUE(long_learner.IsLocked(long_relock_t));
    long_learner.NotifyUserInteraction();
    CHECK_TRUE(!long_learner.IsLocked(long_relock_t));
    CHECK_TRUE(!long_learner.SynthesizeAt(long_relock_t + 16u, &synth_roi, &stall_a));

    // 6. Static unchanging ROI (including tiny low-amplitude noise) must NEVER lock
    PeriodicAnimLearner static_learner;
    uint64_t static_t = 50000u;
    for (size_t step = 0; step < 24u; ++step) {
        fb.assign(static_cast<size_t>(kFbH) * kStride, 40u);
        const uint8_t jitter_luma = static_cast<uint8_t>(40u + (step % 2u) * 2u);
        for (uint32_t ry = 0; ry < roi.h; ++ry) {
            for (uint32_t rx = 0; rx < roi.w; ++rx) {
                const size_t off =
                    static_cast<size_t>(roi.y + ry) * kStride + static_cast<size_t>(roi.x + rx) * 4u;
                fb[off + 0u] = jitter_luma;
                fb[off + 1u] = jitter_luma;
                fb[off + 2u] = jitter_luma;
                fb[off + 3u] = 0xFFu;
            }
        }
        static_t = 50000u + static_cast<uint64_t>(step) * 100u;
        static_learner.ObserveFrame(static_t, fb.data(), kFbW, kFbH, kStride, roi);
    }
    CHECK_TRUE(!static_learner.IsLocked(static_t));

    // 7. Strict 64 MB memory budget check even at maximum 512x512 ROI
    {
        constexpr uint32_t kBigFbW = 1024u;
        constexpr uint32_t kBigFbH = 1024u;
        constexpr uint32_t kBigStride = kBigFbW * 4u;
        const AnimRoi big_roi{64u, 64u, 512u, 512u};
        std::vector<uint8_t> big_fb(static_cast<size_t>(kBigFbH) * kBigStride, 16u);
        PeriodicAnimLearner big_learner;
        for (size_t step = 0; step < 80u; ++step) {
            const uint32_t band_y = static_cast<uint32_t>((step * 6u) % 480u);
            std::fill(big_fb.begin(), big_fb.end(), 16u);
            for (uint32_t ry = band_y; ry < band_y + 32u; ++ry) {
                uint8_t* row = big_fb.data() + static_cast<size_t>(big_roi.y + ry) * kBigStride +
                               static_cast<size_t>(big_roi.x) * 4u;
                std::memset(row, static_cast<int>(180u + (step % 40u)), 512u * 4u);
            }
            big_learner.ObserveFrame(
                1000u + static_cast<uint64_t>(step) * 100u,
                big_fb.data(),
                kBigFbW,
                kBigFbH,
                kBigStride,
                big_roi);
            CHECK_TRUE(big_learner.memory_bytes() <= PeriodicAnimLearner::kMaxMemoryBytes);
        }
        CHECK_TRUE(big_learner.memory_bytes() > 0u);
        CHECK_TRUE(big_learner.memory_bytes() <= PeriodicAnimLearner::kMaxMemoryBytes);
    }
}
#endif

// ============================================================================
// 10. Korean 2-Bulsik Automaton, Ordered Key Queue, Helper & Magic Text Overlay
// ============================================================================
void TestMagicTypingOverlayAndKeyQueue() {
    // 1. Korean 2-bulsik automaton + English buffer
    {
        LocalTypingBuffer buf;
        CHECK_TRUE(buf.language() == InputLanguage::English);
        auto r1 = buf.ProcessAsciiChar('h');
        auto r2 = buf.ProcessAsciiChar('i');
        CHECK_TRUE(r1.handled && r1.cancellable);
        CHECK_TRUE(r2.handled && r2.cancellable);
        CHECK_TRUE(buf.FullTextUtf16() == u"hi");

        auto bs1 = buf.ProcessBackspace();
        CHECK_TRUE(bs1.kind == LocalEchoBackspaceResult::Kind::DeletedCommittedUnit);
        CHECK_TRUE(bs1.allow_local_cancel);
        CHECK_EQ(bs1.group_id, r2.group_id);
        CHECK_TRUE(buf.FullTextUtf16() == u"h");

        // Switch to Korean 2-bulsik: "한글" = g k s r m f
        buf.Clear();
        buf.SetLanguage(InputLanguage::Korean);
        auto g_res = buf.ProcessAsciiChar('g');  // ㅎ
        auto k_res = buf.ProcessAsciiChar('k');  // 하
        auto s_res = buf.ProcessAsciiChar('s');  // 한
        CHECK_TRUE(g_res.cancellable && k_res.cancellable && s_res.cancellable);
        CHECK_EQ(g_res.group_id, k_res.group_id);
        CHECK_EQ(k_res.group_id, s_res.group_id);
        CHECK_TRUE(buf.CommittedTextUtf16().empty());
        CHECK_TRUE(buf.ComposingTextUtf16() == std::u16string(1, static_cast<char16_t>(0xD55C)));  // 한

        // Jamo-level BackSpace inside composing syllable: 한 -> 하 -> ㅎ -> empty
        auto kbs1 = buf.ProcessBackspace();
        CHECK_TRUE(kbs1.kind == LocalEchoBackspaceResult::Kind::DeletedComposingJamo);
        CHECK_TRUE(kbs1.allow_local_cancel);
        CHECK_TRUE(buf.ComposingTextUtf16() == std::u16string(1, static_cast<char16_t>(0xD558)));  // 하
        auto kbs2 = buf.ProcessBackspace();
        CHECK_TRUE(kbs2.allow_local_cancel);
        CHECK_TRUE(buf.ComposingTextUtf16() == std::u16string(1, static_cast<char16_t>(0x314E)));  // ㅎ
        auto kbs3 = buf.ProcessBackspace();
        CHECK_TRUE(kbs3.allow_local_cancel);
        CHECK_TRUE(buf.Empty());

        // Type "한글": 'r' commits "한" so 'r' itself is non-cancellable to keep macOS IME in sync
        buf.ProcessAsciiChar('g');
        buf.ProcessAsciiChar('k');
        buf.ProcessAsciiChar('s');
        auto r_commit = buf.ProcessAsciiChar('r');
        CHECK_TRUE(!r_commit.cancellable);
        auto m_res = buf.ProcessAsciiChar('m');
        auto f_res = buf.ProcessAsciiChar('f');
        CHECK_TRUE(m_res.cancellable && f_res.cancellable);
        CHECK_TRUE(buf.CommittedTextUtf16() == std::u16string(1, static_cast<char16_t>(0xD55C)));  // 한
        CHECK_TRUE(buf.ComposingTextUtf16() == std::u16string(1, static_cast<char16_t>(0xAE00)));  // 글

        // Compound vowel (과 = r h k) + BackSpace -> 고
        buf.Clear();
        buf.ProcessAsciiChar('r');
        buf.ProcessAsciiChar('h');
        buf.ProcessAsciiChar('k');
        CHECK_TRUE(buf.ComposingTextUtf16() == std::u16string(1, static_cast<char16_t>(0xACFC)));  // 과
        buf.ProcessBackspace();
        CHECK_TRUE(buf.ComposingTextUtf16() == std::u16string(1, static_cast<char16_t>(0xACE0)));  // 고

        // Compound final (닭 = e k f r) + syllable split 연음 (+ k -> 달가) + BackSpace -> 달ㄱ
        buf.Clear();
        buf.ProcessAsciiChar('e');
        buf.ProcessAsciiChar('k');
        buf.ProcessAsciiChar('f');
        buf.ProcessAsciiChar('r');
        CHECK_TRUE(buf.ComposingTextUtf16() == std::u16string(1, static_cast<char16_t>(0xB2ED)));  // 닭
        auto split_res = buf.ProcessAsciiChar('k');
        CHECK_TRUE(!split_res.cancellable);
        CHECK_TRUE(buf.CommittedTextUtf16() == std::u16string(1, static_cast<char16_t>(0xB2EC)));  // 달
        CHECK_TRUE(buf.ComposingTextUtf16() == std::u16string(1, static_cast<char16_t>(0xAC00)));  // 가
        auto split_bs = buf.ProcessBackspace();
        CHECK_TRUE(!split_bs.allow_local_cancel);
        CHECK_TRUE(buf.ComposingTextUtf16() == std::u16string(1, static_cast<char16_t>(0x3131)));  // ㄱ

        // Shifted double consonant: Q n -> 뿌
        buf.Clear();
        buf.ProcessAsciiChar('Q');
        buf.ProcessAsciiChar('n');
        CHECK_TRUE(buf.ComposingTextUtf16() == std::u16string(1, static_cast<char16_t>(0xBFCC)));  // 뿌

        // Beyond local buffer BackSpace
        buf.Clear();
        auto beyond = buf.ProcessBackspace();
        CHECK_TRUE(beyond.kind == LocalEchoBackspaceResult::Kind::BeyondLocalBuffer);
    }

    // 2. Ordered FIFO key queue: pacing, BackSpace guard, local cancellation, barrier flush
    {
        RfbKeyQueue q;
        const auto t0 = RfbKeyQueue::Clock::now();

        // Enqueue 3 cancellable taps with 30ms hold; cancel the 3rd before it hits the wire!
        q.EnqueueTap('a', 1, true, 30, t0);
        q.EnqueueTap('b', 2, true, 30, t0);
        q.EnqueueTap('c', 3, true, 30, t0);
        CHECK_EQ(q.PendingCount(), 3u);
        CHECK_TRUE(q.TryCancelTailInGroup(3));
        CHECK_EQ(q.PendingCount(), 2u);
        CHECK_EQ(q.CancelledCount(), 1u);
        // Wrong group_id does not cancel
        CHECK_TRUE(!q.TryCancelTailInGroup(1));

        std::vector<KeyWireEvent> out;
        RfbKeyQueue::TimePoint wake{};
        // Not due yet at t0 + 10ms because of 30ms hold
        CHECK_TRUE(!q.PopDue(t0 + std::chrono::milliseconds(10), &out, &wake));
        // Due at t0 + 30ms -> pops 'a' (down + up)
        CHECK_TRUE(q.PopDue(t0 + std::chrono::milliseconds(30), &out, &wake));
        CHECK_EQ(out.size(), 2u);
        CHECK_EQ(out[0].keysym, static_cast<uint32_t>('a'));
        CHECK_TRUE(out[0].down && !out[1].down);

        // 'b' must respect 10ms inter-tap spacing (not due at +35ms, due at +40ms)
        CHECK_TRUE(!q.PopDue(t0 + std::chrono::milliseconds(35), &out, &wake));
        CHECK_TRUE(q.PopDue(t0 + std::chrono::milliseconds(40), &out, &wake));
        CHECK_EQ(out[0].keysym, static_cast<uint32_t>('b'));

        // BackSpace enforces kBackspaceGuardMs (14ms) spacing so macOS never reorders it
        q.EnqueueTap(rfb_keysym::kBackSpace, 0, false, 0, t0 + std::chrono::milliseconds(42));
        CHECK_TRUE(!q.PopDue(t0 + std::chrono::milliseconds(50), &out, &wake));
        CHECK_TRUE(q.PopDue(t0 + std::chrono::milliseconds(54), &out, &wake));
        CHECK_EQ(out[0].keysym, rfb_keysym::kBackSpace);

        // Raw barrier (Return) flushes prior held item and blocks cancelling past barrier
        q.EnqueueTap('x', 10, true, 50, t0 + std::chrono::milliseconds(100));
        q.EnqueueRaw(rfb_keysym::kReturn, true, t0 + std::chrono::milliseconds(102));
        CHECK_TRUE(!q.TryCancelTailInGroup(10));
        CHECK_TRUE(q.PopDue(t0 + std::chrono::milliseconds(102), &out, &wake));
        CHECK_EQ(out[0].keysym, static_cast<uint32_t>('x'));
        CHECK_TRUE(q.PopDue(t0 + std::chrono::milliseconds(112), &out, &wake));
        CHECK_EQ(out[0].keysym, rfb_keysym::kReturn);

        // Language toggle barrier flushes preceding held key, waits kLangPreSwitchGuardMs (24ms)
        // so port 5900 delivers preceding keys before helper port 5901 switches, and enforces
        // kLangSwitchGuardMs (55ms) after completion before the following keystroke.
        q.EnqueueTap('y', 11, true, 50, t0 + std::chrono::milliseconds(200));
        q.EnqueueLanguageToggle(t0 + std::chrono::milliseconds(202));
        q.EnqueueTap('z', 12, false, 0, t0 + std::chrono::milliseconds(204));
        CHECK_TRUE(!q.TryCancelTailInGroup(11));

        bool is_lang = false;
        CHECK_TRUE(q.PopDue(t0 + std::chrono::milliseconds(202), &out, &wake, &is_lang));
        CHECK_TRUE(!is_lang);
        CHECK_EQ(out[0].keysym, static_cast<uint32_t>('y'));

        // Language toggle waits kLangPreSwitchGuardMs (24ms) after preceding key
        CHECK_TRUE(!q.PopDue(t0 + std::chrono::milliseconds(220), &out, &wake, &is_lang));
        CHECK_TRUE(q.PopDue(t0 + std::chrono::milliseconds(226), &out, &wake, &is_lang));
        CHECK_TRUE(is_lang);
        CHECK_TRUE(out.empty());

        // Simulate toggle taking 10ms on the wire/helper, then finishing at t0 + 236ms
        q.MarkLangToggleFinished(t0 + std::chrono::milliseconds(236));

        // Following keystroke 'z' waits kLangSwitchGuardMs (55ms) after toggle completion
        CHECK_TRUE(!q.PopDue(t0 + std::chrono::milliseconds(285), &out, &wake, &is_lang));
        CHECK_TRUE(q.PopDue(t0 + std::chrono::milliseconds(291), &out, &wake, &is_lang));
        CHECK_TRUE(!is_lang);
        CHECK_EQ(out[0].keysym, static_cast<uint32_t>('z'));
    }

    // 3. Helper NDJSON parser & I-beam / Blinking Caret / Framebuffer Style Sampler
    {
        RemoteTextContext parsed{};
        const std::string line =
            "{\"v\":1,\"editable\":true,\"secure\":false,\"multiline\":true,\"has_selection\":false,"
            "\"role\":\"AXTextArea\",\"lang\":\"ko\",\"screen_w\":1512.0,\"screen_h\":982.0,\"scale\":2.00,"
            "\"caret\":{\"x\":320.0,\"y\":240.0,\"w\":2.0,\"h\":18.0,\"valid\":true},"
            "\"box\":{\"x\":100.0,\"y\":200.0,\"w\":600.0,\"h\":200.0,\"valid\":true},"
            "\"font_size\":14.0,\"font_family\":\"JetBrains Mono\"}";
        CHECK_TRUE(ParseRemoteTextContextJson(line, &parsed));
        CHECK_TRUE(parsed.editable && !parsed.secure && parsed.multiline && !parsed.has_selection);
        CHECK_TRUE(parsed.lang_known && parsed.is_korean);
        CHECK_TRUE(parsed.caret_valid && std::fabs(parsed.caret_x - 320.0f) < 0.2f);
        CHECK_TRUE(parsed.box_valid && std::fabs(parsed.box_w - 600.0f) < 0.2f);
        CHECK_TRUE(FontFamilyLooksMonospace(parsed.font_family));

        RemoteTextContext bad{};
        CHECK_TRUE(!ParseRemoteTextContextJson("{invalid}", &bad));

        // Synthetic I-beam cursor (9x19, centered hotspot (4,9), 2px stem, wider top/bottom serifs)
        CursorState ibeam{};
        ibeam.has_server_cursor = true;
        ibeam.width = 9;
        ibeam.height = 19;
        ibeam.hotspot_x = 4;
        ibeam.hotspot_y = 9;
        ibeam.pixels_bgra.assign(9u * 19u * 4u, 0u);
        auto set_cur_px = [&](int x, int y) {
            size_t off = (static_cast<size_t>(y) * 9u + static_cast<size_t>(x)) * 4u;
            ibeam.pixels_bgra[off + 3] = 255u;
        };
        for (int x = 1; x <= 7; ++x) {
            set_cur_px(x, 0);
            set_cur_px(x, 18);
        }
        for (int y = 1; y <= 17; ++y) {
            set_cur_px(4, y);
        }
        CHECK_TRUE(ClassifyIBeamCursor(ibeam));

        // Arrow cursor (top-left hotspot (0,0), wide body) -> NOT an I-beam
        CursorState arrow{};
        arrow.has_server_cursor = true;
        arrow.width = 16;
        arrow.height = 20;
        arrow.hotspot_x = 0;
        arrow.hotspot_y = 0;
        arrow.pixels_bgra.assign(16u * 20u * 4u, 0u);
        for (int y = 0; y < 14; ++y) {
            for (int x = 0; x <= std::min(12, y); ++x) {
                arrow.pixels_bgra[(static_cast<size_t>(y) * 16u + static_cast<size_t>(x)) * 4u + 3] = 255u;
            }
        }
        CHECK_TRUE(!ClassifyIBeamCursor(arrow));

        // Framebuffer style sampling & blinking caret detection on dark theme (#1E2028 bg, #E8EEF8 text)
        constexpr uint32_t kW = 320;
        constexpr uint32_t kH = 120;
        constexpr uint32_t kStride = kW * 4u;
        std::vector<uint8_t> fb_prev(kW * kH * 4u, 0u);
        for (size_t i = 0; i < kW * kH; ++i) {
            fb_prev[i * 4 + 0] = 0x28u;  // B
            fb_prev[i * 4 + 1] = 0x20u;  // G
            fb_prev[i * 4 + 2] = 0x1Eu;  // R
            fb_prev[i * 4 + 3] = 0xFFu;
        }
        // Draw crisp bright text glyphs to the right of x=112 (simulating mid-sentence right tail!)
        for (uint32_t y = 46; y < 58; ++y) {
            for (uint32_t x = 114; x < 126; x += 3) {
                size_t off = static_cast<size_t>(y) * kStride + static_cast<size_t>(x) * 4u;
                fb_prev[off + 0] = 0xF8u;
                fb_prev[off + 1] = 0xEEu;
                fb_prev[off + 2] = 0xE8u;
            }
        }
        // Container border at x=260
        for (uint32_t y = 30; y < 80; ++y) {
            for (uint32_t x = 260; x < 264; ++x) {
                size_t off = static_cast<size_t>(y) * kStride + static_cast<size_t>(x) * 4u;
                fb_prev[off + 0] = 0xAAu;
                fb_prev[off + 1] = 0xAAu;
                fb_prev[off + 2] = 0xAAu;
            }
        }
        std::vector<uint8_t> fb_curr = fb_prev;
        // Blinking 2x20 caret appears at x=100, y=42..61
        for (uint32_t y = 42; y < 62; ++y) {
            for (uint32_t x = 100; x <= 101; ++x) {
                size_t off = static_cast<size_t>(y) * kStride + static_cast<size_t>(x) * 4u;
                fb_curr[off + 0] = 0xFFu;
                fb_curr[off + 1] = 0xFFu;
                fb_curr[off + 2] = 0xFFu;
            }
        }

        DetectedCaretRect caret = DetectBlinkingCaretInRoi(
            fb_prev.data(), fb_curr.data(), kW, kH, kStride, 104.0f, 52.0f);
        CHECK_TRUE(caret.valid);
        CHECK_TRUE(caret.x >= 99.0f && caret.x <= 102.0f);
        CHECK_TRUE(caret.h >= 18.0f && caret.h <= 22.0f);

        SampledInputStyle style = SampleInputStyleFromFramebuffer(
            fb_prev.data(), kW, kH, kStride, 100.0f, 42.0f, 20.0f, 0.0f);
        CHECK_TRUE(std::abs(static_cast<int>(style.bg.r) - 0x1E) <= 8);
        CHECK_TRUE(std::abs(static_cast<int>(style.bg.g) - 0x20) <= 8);
        CHECK_TRUE(std::abs(static_cast<int>(style.bg.b) - 0x28) <= 8);
        CHECK_TRUE(style.fg.r > 200 && style.fg.g > 200 && style.fg.b > 200);
        CHECK_TRUE(style.box_right_fb >= 250.0f && style.box_right_fb <= 265.0f);
        CHECK_TRUE(style.has_right_tail && style.tail_w > 10 && style.tail_h == 20);

        // 4. MagicTextOverlayEngine security suppression + hybrid lifecycle + seamless handoff
        MagicTextOverlayEngine engine;
        RemoteTextContext sec_ctx = parsed;
        sec_ctx.secure = true;
        engine.UpdateHelperContext(sec_ctx, kW, kH, 1000u);
        auto sec_dec = engine.OnPrintableChar('p', 1010u, fb_prev.data(), kW, kH, kStride);
        CHECK_TRUE(!sec_dec.overlay_active && !engine.active());

        // Normal editable helper context (Korean mode synced from Mac!)
        RemoteTextContext edit_ctx = parsed;
        edit_ctx.screen_w = static_cast<float>(kW);
        edit_ctx.screen_h = static_cast<float>(kH);
        edit_ctx.caret_x = 100.0f;
        edit_ctx.caret_y = 42.0f;
        edit_ctx.caret_h = 20.0f;
        edit_ctx.box_x = 60.0f;
        edit_ctx.box_w = 200.0f;
        engine.UpdateHelperContext(edit_ctx, kW, kH, 1100u);
        CHECK_TRUE(engine.language() == InputLanguage::Korean);

        auto d1 = engine.OnPrintableChar('g', 1110u, fb_prev.data(), kW, kH, kStride);
        auto d2 = engine.OnPrintableChar('k', 1120u, fb_prev.data(), kW, kH, kStride);
        CHECK_TRUE(d1.overlay_active && d2.overlay_active && engine.active());
        auto rs = engine.BuildRenderState(1125u);
        CHECK_TRUE(rs.active && rs.composing_utf16 == std::u16string(1, static_cast<char16_t>(0xD558)));  // 하
        CHECK_TRUE(rs.prefer_monospace);

        // Stays solid while keys are pending and across short 300ms inter-word pauses
        CHECK_TRUE(!engine.Tick(1500u, /*pending_keys=*/1u, /*queue_idle_ms=*/0u, 60.0, 10u));
        CHECK_TRUE(engine.active());
        engine.ReportRenderedAdvance(44.0f);
        // Queue drains at fb_gen=10; stays active during a short 350ms pause between words
        engine.Tick(1510u, 0u, 10u, 60.0, 10u);
        CHECK_TRUE(!engine.Tick(1470u, 0u, 350u, 60.0, 11u));
        CHECK_TRUE(engine.active());
        // After natural settle pause (>= 540ms at 60ms RTT) + server frame -> starts fade & dissolves
        CHECK_TRUE(engine.Tick(1720u, 0u, 600u, 60.0, 11u));  // starts fade
        CHECK_TRUE(engine.Tick(1830u, 0u, 710u, 60.0, 11u));  // completes dissolve handoff
        CHECK_TRUE(!engine.active());

        // 4b. Untrusted / incomplete helper & disconnected I-beam NEVER activate blind fallback!
        {
            MagicTextOverlayEngine fallback_eng;
            RemoteTextContext untrusted_ctx{};
            CHECK_TRUE(ParseRemoteTextContextJson(
                "{\"v\":1,\"ax_trusted\":false,\"editable\":false,\"secure\":false,\"lang\":\"ko\"}",
                &untrusted_ctx));
            CHECK_TRUE(untrusted_ctx.connected && !untrusted_ctx.ax_trusted && !untrusted_ctx.editable);
            fallback_eng.UpdateHelperContext(untrusted_ctx, kW, kH, 2000u);
            CHECK_TRUE(fallback_eng.language() == InputLanguage::Korean);
            CHECK_TRUE(!fallback_eng.helper_ax_trusted());

            std::vector<uint8_t> fb_after_key1 = fb_prev;
            for (uint32_t y = 44; y < 58; ++y) {
                for (uint32_t x = 80; x < 92; ++x) {
                    size_t off = static_cast<size_t>(y) * kStride + static_cast<size_t>(x) * 4u;
                    fb_after_key1[off + 0] = 0xF0u;
                    fb_after_key1[off + 1] = 0xF0u;
                    fb_after_key1[off + 2] = 0xF0u;
                }
            }

            fallback_eng.OnRemoteLeftClick(90u, 50u, 2005u);
            auto d_untrusted = fallback_eng.OnPrintableChar('g', 2010u, fb_prev.data(), kW, kH, kStride);
            CHECK_TRUE(!d_untrusted.overlay_active && !fallback_eng.active());
            fallback_eng.ObserveFrameDiff(
                fb_prev.data(), fb_after_key1.data(), kW, kH, kStride, 2080u, 20u, 78u, 42u, 20u, 20u);
            auto d_untrusted2 = fallback_eng.OnPrintableChar('k', 2100u, fb_after_key1.data(), kW, kH, kStride);
            CHECK_TRUE(!d_untrusted2.overlay_active && !fallback_eng.active());

            // Trusted editable helper missing lang_known or caret_valid must not activate
            RemoteTextContext no_lang_ctx = edit_ctx;
            no_lang_ctx.lang_known = false;
            fallback_eng.UpdateHelperContext(no_lang_ctx, kW, kH, 2120u);
            auto d_no_lang = fallback_eng.OnPrintableChar('g', 2130u, fb_prev.data(), kW, kH, kStride);
            CHECK_TRUE(!d_no_lang.overlay_active && !fallback_eng.active());

            RemoteTextContext no_caret_ctx = edit_ctx;
            no_caret_ctx.caret_valid = false;
            fallback_eng.UpdateHelperContext(no_caret_ctx, kW, kH, 2140u);
            auto d_no_caret = fallback_eng.OnPrintableChar('g', 2150u, fb_prev.data(), kW, kH, kStride);
            CHECK_TRUE(!d_no_caret.overlay_active && !fallback_eng.active());

            // Disconnected helper with I-beam cursor click anchor must not activate
            MagicTextOverlayEngine disc_eng;
            CursorState ibeam{};
            ibeam.has_server_cursor = true;
            ibeam.width = 9;
            ibeam.height = 19;
            ibeam.hotspot_x = 4;
            ibeam.hotspot_y = 9;
            ibeam.pixels_bgra.assign(9u * 19u * 4u, 0u);
            for (uint32_t y = 0; y < 19u; ++y) {
                for (uint32_t x = 0; x < 9u; ++x) {
                    const bool stem = (x == 4);
                    const bool cap = (y == 0 || y == 18) && (x >= 2 && x <= 6);
                    if (stem || cap) {
                        size_t off = (static_cast<size_t>(y) * 9u + x) * 4u;
                        ibeam.pixels_bgra[off + 3] = 255u;
                    }
                }
            }
            disc_eng.OnCursorUpdated(ibeam);
            CHECK_TRUE(disc_eng.cursor_is_ibeam());
            disc_eng.OnRemoteLeftClick(100u, 50u, 2200u);
            auto d_disc = disc_eng.OnPrintableChar('a', 2210u, fb_prev.data(), kW, kH, kStride);
            CHECK_TRUE(!d_disc.overlay_active && !disc_eng.active());
        }

        // 4c. Low-RTT auto-bypass with hysteresis (<=45ms enters, >=60ms exits)
        {
            MagicTextOverlayEngine rtt_eng;
            rtt_eng.UpdateHelperContext(edit_ctx, kW, kH, 3000u);

            // 0.0ms (no RTT sample yet) must not toggle bypass
            rtt_eng.Tick(3010u, 0u, 0u, 0.0, 1u);
            CHECK_TRUE(!rtt_eng.low_rtt_bypass());

            // Low RTT (25ms, e.g. Seoul VM) enters bypass and skips overlay
            rtt_eng.Tick(3020u, 0u, 0u, 25.0, 1u);
            CHECK_TRUE(rtt_eng.low_rtt_bypass());
            auto d_low = rtt_eng.OnPrintableChar('g', 3030u, fb_prev.data(), kW, kH, kStride);
            CHECK_TRUE(!d_low.overlay_active && !rtt_eng.active());

            // Deadband (52ms) stays in bypass
            rtt_eng.Tick(3040u, 0u, 0u, 52.0, 2u);
            CHECK_TRUE(rtt_eng.low_rtt_bypass());
            auto d_mid = rtt_eng.OnPrintableChar('k', 3050u, fb_prev.data(), kW, kH, kStride);
            CHECK_TRUE(!d_mid.overlay_active && !rtt_eng.active());

            // High RTT (75ms) exits bypass and activates verified helper overlay
            rtt_eng.Tick(3060u, 0u, 0u, 75.0, 3u);
            CHECK_TRUE(!rtt_eng.low_rtt_bypass());
            auto d_high = rtt_eng.OnPrintableChar('g', 3070u, fb_prev.data(), kW, kH, kStride);
            CHECK_TRUE(d_high.overlay_active && rtt_eng.active());
        }
    }

    // 5. CLI & ui-prefs.json round-trip for magic_typing & helper flags
    {
        UiPrefs prefs{};
        CHECK_TRUE(prefs.magic_typing);
        prefs.magic_typing = false;
        const std::string json = SerializeUiPrefsJson(prefs);
        CHECK_TRUE(json.find("\"magic_typing\": false") != std::string::npos);
        UiPrefs parsed{};
        CHECK_TRUE(ParseUiPrefsJson(json, &parsed));
        CHECK_TRUE(!parsed.magic_typing);

        AppOptions opts{};
        CHECK_TRUE(ParseCommandLineArgs({"--no-magic-typing", "--helper-port", "5911"}, &opts));
        CHECK_TRUE(!opts.prefs.magic_typing && opts.magic_typing_set);
        CHECK_EQ(opts.helper_port, 5911);
        CHECK_TRUE(opts.helper_enabled);

        AppOptions opts2{};
        CHECK_TRUE(ParseCommandLineArgs({"--magic-typing", "--no-helper"}, &opts2));
        CHECK_TRUE(opts2.prefs.magic_typing && opts2.magic_typing_set && !opts2.helper_enabled);

        // match_display CLI & ui-prefs.json round-trip
        UiPrefs md_prefs{};
        CHECK_TRUE(md_prefs.match_display);
        md_prefs.match_display = false;
        const std::string md_json = SerializeUiPrefsJson(md_prefs);
        CHECK_TRUE(md_json.find("\"match_display\": false") != std::string::npos);
        UiPrefs md_parsed{};
        CHECK_TRUE(ParseUiPrefsJson(md_json, &md_parsed));
        CHECK_TRUE(!md_parsed.match_display);

        AppOptions md_opts{};
        CHECK_TRUE(ParseCommandLineArgs({"--no-match-display"}, &md_opts));
        CHECK_TRUE(!md_opts.prefs.match_display && md_opts.match_display_set);

        AppOptions md_opts2{};
        CHECK_TRUE(ParseCommandLineArgs({"--match-display"}, &md_opts2));
        CHECK_TRUE(md_opts2.prefs.match_display && md_opts2.match_display_set);
    }

#ifndef _WIN32
    // 6. Live POSIX loopback socket test for TextHelperClient
    {
        uint16_t helper_port = 0;
        int srv_fd = CreateLoopbackListener(&helper_port);
        CHECK_TRUE(srv_fd >= 0 && helper_port > 0);
        std::thread mock_helper([srv_fd]() {
            int cfd = ::accept(srv_fd, nullptr, nullptr);
            if (cfd >= 0) {
                const std::string msg =
                    "{\"v\":1,\"editable\":true,\"secure\":false,\"multiline\":false,\"has_selection\":false,"
                    "\"role\":\"AXTextField\",\"lang\":\"ko\",\"screen_w\":1440.0,\"screen_h\":900.0,\"scale\":2.0,"
                    "\"caret\":{\"x\":210.0,\"y\":120.0,\"w\":2.0,\"h\":16.0,\"valid\":true},"
                    "\"box\":{\"x\":100.0,\"y\":110.0,\"w\":400.0,\"h\":36.0,\"valid\":true},"
                    "\"font_size\":13.0,\"font_family\":\"SF Pro Text\"}\n";
                SendAllPosix(cfd, msg.data(), msg.size());
                std::this_thread::sleep_for(std::chrono::milliseconds(300));
                ::close(cfd);
            }
        });

        TextHelperClient client;
        client.Start("127.0.0.1", helper_port, "");
        RemoteTextContext snap{};
        for (int i = 0; i < 60; ++i) {
            snap = client.GetSnapshot();
            if (snap.connected && snap.seq > 0) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        CHECK_TRUE(snap.connected);
        CHECK_TRUE(snap.editable && !snap.secure);
        CHECK_TRUE(snap.lang_known && snap.is_korean);
        CHECK_TRUE(snap.caret_valid && std::fabs(snap.caret_x - 210.0f) < 0.2f);
        client.Stop();
        ::close(srv_fd);
        mock_helper.join();
    }
#endif
}

void TestMultiDisplayParsingAndCrop() {
    // Mixed-DPI 3-display layout matching macOS screensharingd backing-pixel packing:
    //   Left Retina Color LCD (-1470,0,1470x956 @ 2x -> 2940x1912 px)
    //   Main FHD TFG32F16V    (0,0,1920x1080 @ 1x    -> 1920x1080 px)
    //   Right Vertical iPad   (1920,0,1179x2556 @ 1x -> 1179x2556 px)
    //   Total composite framebuffer: (2940 + 1920 + 1179) x 2556 = 6039 x 2556
    const std::string json =
        "{\"v\":1,\"ax_trusted\":true,\"editable\":false,\"secure\":false,\"multiline\":false,\"has_selection\":false,"
        "\"role\":\"\",\"lang\":\"en\",\"screen_w\":1920.0,\"screen_h\":1080.0,"
        "\"desktop_x\":-1470.0,\"desktop_y\":0.0,\"desktop_w\":4569.0,\"desktop_h\":2556.0,\"scale\":1.0,"
        "\"displays\":["
        "{\"id\":2,\"x\":0.0,\"y\":0.0,\"w\":1920.0,\"h\":1080.0,\"scale\":1.00,\"main\":true},"
        "{\"id\":1,\"x\":-1470.0,\"y\":0.0,\"w\":1470.0,\"h\":956.0,\"scale\":2.00,\"main\":false},"
        "{\"id\":3,\"x\":1920.0,\"y\":0.0,\"w\":1179.0,\"h\":2556.0,\"scale\":1.00,\"main\":false}"
        "],"
        "\"caret\":{\"x\":0.0,\"y\":0.0,\"w\":0.0,\"h\":0.0,\"valid\":false},"
        "\"box\":{\"x\":0.0,\"y\":0.0,\"w\":0.0,\"h\":0.0,\"valid\":false},"
        "\"font_size\":0.0,\"font_family\":\"\"}";

    RemoteTextContext ctx{};
    CHECK_TRUE(ParseRemoteTextContextJson(json, &ctx));
    CHECK_EQ(ctx.displays.size(), static_cast<size_t>(3));
    CHECK_TRUE(ctx.displays[0].is_main);
    CHECK_TRUE(!ctx.displays[1].is_main);

    Rect r0{}, r1{}, r2{};
    CHECK_TRUE(ComputeDisplayFramebufferRect(ctx, 0, 6039, 2556, &r0));  // Main FHD in middle
    CHECK_EQ(r0.x, static_cast<uint16_t>(2940));
    CHECK_EQ(r0.y, static_cast<uint16_t>(0));
    CHECK_EQ(r0.w, static_cast<uint16_t>(1920));
    CHECK_EQ(r0.h, static_cast<uint16_t>(1080));

    CHECK_TRUE(ComputeDisplayFramebufferRect(ctx, 1, 6039, 2556, &r1));  // Left Retina
    CHECK_EQ(r1.x, static_cast<uint16_t>(0));
    CHECK_EQ(r1.y, static_cast<uint16_t>(0));
    CHECK_EQ(r1.w, static_cast<uint16_t>(2940));
    CHECK_EQ(r1.h, static_cast<uint16_t>(1912));

    CHECK_TRUE(ComputeDisplayFramebufferRect(ctx, 2, 6039, 2556, &r2));  // Right vertical
    CHECK_EQ(r2.x, static_cast<uint16_t>(4860));
    CHECK_EQ(r2.y, static_cast<uint16_t>(0));
    CHECK_EQ(r2.w, static_cast<uint16_t>(1179));
    CHECK_EQ(r2.h, static_cast<uint16_t>(2556));

    // Mixed-DPI 2-display layout: Left Retina (2940x1912) + Right FHD Main (1920x1080) -> fb 4860x1912
    const std::string mixed2_json =
        "{\"v\":1,\"screen_w\":1920.0,\"screen_h\":1080.0,"
        "\"displays\":["
        "{\"id\":2,\"x\":0.0,\"y\":0.0,\"w\":1920.0,\"h\":1080.0,\"scale\":1.00,\"main\":true},"
        "{\"id\":1,\"x\":-1470.0,\"y\":0.0,\"w\":1470.0,\"h\":956.0,\"scale\":2.00,\"main\":false}"
        "]}";
    RemoteTextContext mixed2_ctx{};
    CHECK_TRUE(ParseRemoteTextContextJson(mixed2_json, &mixed2_ctx));
    CHECK_EQ(mixed2_ctx.displays.size(), static_cast<size_t>(2));

    Rect main_fb{}, left_fb{};
    CHECK_TRUE(ComputeDisplayFramebufferRect(mixed2_ctx, 0, 4860, 1912, &main_fb));
    CHECK_EQ(main_fb.x, static_cast<uint16_t>(2940));
    CHECK_EQ(main_fb.y, static_cast<uint16_t>(0));
    CHECK_EQ(main_fb.w, static_cast<uint16_t>(1920));
    CHECK_EQ(main_fb.h, static_cast<uint16_t>(1080));

    CHECK_TRUE(ComputeDisplayFramebufferRect(mixed2_ctx, 1, 4860, 1912, &left_fb));
    CHECK_EQ(left_fb.x, static_cast<uint16_t>(0));
    CHECK_EQ(left_fb.y, static_cast<uint16_t>(0));
    CHECK_EQ(left_fb.w, static_cast<uint16_t>(2940));
    CHECK_EQ(left_fb.h, static_cast<uint16_t>(1912));

    // Out-of-bounds index returns false
    Rect bad{};
    CHECK_TRUE(!ComputeDisplayFramebufferRect(mixed2_ctx, 5, 4860, 1912, &bad));

    // Verify RfbSession SetUpdateRegion / GetUpdateRegion round-trip
    auto session = RfbSession::Create();
    CHECK_TRUE(session != nullptr);
    session->SetUpdateRegion(r0);
    Rect got = session->GetUpdateRegion();
    CHECK_EQ(got.x, r0.x);
    CHECK_EQ(got.y, r0.y);
    CHECK_EQ(got.w, r0.w);
    CHECK_EQ(got.h, r0.h);
    session->SetUpdateRegion(Rect{});
    Rect cleared = session->GetUpdateRegion();
    CHECK_EQ(cleared.w, static_cast<uint16_t>(0));
    CHECK_EQ(cleared.h, static_cast<uint16_t>(0));
}

#if defined(_WIN32) && TEST_HAS_FRAME_INTERPOLATOR
void TestWarpScrollEdges(ID3D11Device* device, ID3D11DeviceContext* context) {
    std::cout << "[test_rfb_core] Checking predictive scroll pixels and stationary chrome on WARP...\n";
    using Microsoft::WRL::ComPtr;
    constexpr unsigned w = 240, h = 160;
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = w;
    desc.Height = h;
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> output, readback;
    CHECK_TRUE(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &output)));
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.BindFlags = 0;
    CHECK_TRUE(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &readback)));
    ComPtr<IDXGISurface> surface;
    CHECK_TRUE(SUCCEEDED(output.As(&surface)));
    ComPtr<ID2D1Factory> factory;
    CHECK_TRUE(SUCCEEDED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, factory.GetAddressOf())));
    const auto format = D2D1::PixelFormat(desc.Format, D2D1_ALPHA_MODE_IGNORE);
    auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT, format, 96, 96);
    ComPtr<ID2D1RenderTarget> rt;
    CHECK_TRUE(SUCCEEDED(factory->CreateDxgiSurfaceRenderTarget(surface.Get(), props, &rt)));
    ComPtr<ID2D1SolidColorBrush> brush;
    CHECK_TRUE(SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(0u), &brush)));

    std::vector<uint32_t> data(w*h);
    for (unsigned y = 0; y < h; ++y)
        for (unsigned x = 0; x < w; ++x)
            data[y*w + x] = (y<<16) | (x<<8) | (y^x);
    ComPtr<ID2D1Bitmap> image;
    const auto bitmap_props = D2D1::BitmapProperties(format);
    CHECK_TRUE(SUCCEEDED(rt->CreateBitmap(D2D1::SizeU(w,h), data.data(), w*4, &bitmap_props, &image)));
    const D2D1_RECT_F rect = D2D1::RectF(0,0,w,h);
    auto draw = [&](ID2D1Bitmap* bmp, const D2D1_RECT_F& dst, const D2D1_RECT_F& src) {
        rt->DrawBitmap(bmp, dst, 1, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, src);
    };
    for (int offset : {-9, 9, -7, 7}) {
        ScrollVisualState s{};
        s.active = s.preview = true;
        s.region = {20, 16, 200, 128};
        s.offset_y = static_cast<float>(offset);
        s.edge_rgb = 0x3A74B3u;
        const bool with_tile = std::abs(offset)==7;
        DocumentTiles::Edge edge;
        if (with_tile) {
            edge.width=200;
            edge.rows=12;
            edge.top=offset>0;
            edge.bgra.resize(edge.width*edge.rows*4);
            for (unsigned y=0;y<edge.rows;++y)
                std::memcpy(edge.bgra.data()+y*edge.width*4, data.data()+(y+30)*w+20,edge.width*4);
        }
        const auto tile=UploadEdge(rt.Get(),edge);
        CHECK_TRUE(bool(tile)==with_tile);
        rt->BeginDraw();
        draw(image.Get(), rect, rect);
        DrawScrollLayers(rt.Get(), brush.Get(), image.Get(), nullptr, s, rect, rect, draw, tile.Get());
        CHECK_TRUE(SUCCEEDED(rt->EndDraw()));
        context->CopyResource(readback.Get(), output.Get());
        D3D11_MAPPED_SUBRESOURCE map{};
        CHECK_TRUE(SUCCEEDED(context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &map)));
        unsigned errors = 0;
        for (unsigned y = 0; y < h; ++y) {
            const auto* row = reinterpret_cast<const uint32_t*>(
                static_cast<const uint8_t*>(map.pData) + y*map.RowPitch);
            for (unsigned x = 0; x < w; ++x) {
                uint32_t expected = data[y*w + x];
                if (x >= 20 && x < 220 && y >= 16 && y < 144) {
                    const int src_y = static_cast<int>(y)-offset;
                    expected = src_y < 16 || src_y >= 144 ? s.edge_rgb : data[src_y*w + x];
                    if (with_tile && (src_y<16 || src_y>=144)) {
                        const int tile_y = src_y<16 ? 12+src_y-16 : src_y-144;
                        expected=data[(tile_y+30)*w+x];
                    }
                }
                if ((row[x] & 0xffffffu) != expected) ++errors;
            }
        }
        context->Unmap(readback.Get(), 0);
        CHECK_EQ(errors, 0u);
        CHECK_EQ(brush->GetColor().r, 0.0f);
    }

    std::cout << "[test_rfb_core] Checking cached window bounds and live handover on WARP...\n";
    ComPtr<IDWriteFactory> write_factory;
    CHECK_TRUE(SUCCEEDED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                             reinterpret_cast<IUnknown**>(write_factory.GetAddressOf()))));
    ComPtr<IDWriteTextFormat> font;
    CHECK_TRUE(SUCCEEDED(write_factory->CreateTextFormat(L"Segoe UI",nullptr,DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STYLE_NORMAL,DWRITE_FONT_STRETCH_NORMAL,12,L"ko-KR",&font)));
    GpuAppSwitch cache;
    constexpr Rect bounds{20,16,200,128};
    const AppWindow a{1,1,1,bounds}, b{2,2,1,bounds};
    CHECK_TRUE(!CopyAppWindow(rt.Get(),image.Get(),{50,16,200,128}));
    uint64_t t=100, gen=1;
    cache.Observe(a,t,gen);
    for (int i=0;i<5;i++) {
        cache.Begin(SwitchIntent::OutsideClick,t+=150,gen,[&](Rect region){
            return CopyAppWindow(rt.Get(),image.Get(),region);
        });
        cache.Observe(i%2 ? a : b,t+=5,gen);
        if (i!=4) cache.Observe(i%2 ? a : b,t+=5,++gen);
    }
    CHECK_TRUE(cache.visible() && cache.image()->GetPixelSize().width==bounds.w);
    const auto color = brush->GetColor();
    const auto align = font->GetTextAlignment();
    for (bool preview : {true,false}) {
        if (!preview) cache.OnPixels(++gen);
        rt->BeginDraw();
        rt->Clear(D2D1::ColorF(0x334455u));
        CHECK_EQ(DrawAppPreview(rt.Get(),brush.Get(),font.Get(),cache,rect,rect),preview);
        CHECK_TRUE(SUCCEEDED(rt->EndDraw()));
        context->CopyResource(readback.Get(),output.Get());
        D3D11_MAPPED_SUBRESOURCE map{};
        CHECK_TRUE(SUCCEEDED(context->Map(readback.Get(),0,D3D11_MAP_READ,0,&map)));
        unsigned errors = 0, marked = 0;
        for (unsigned y=0;y<h;y++) {
            const auto* row = reinterpret_cast<const uint32_t*>(
                static_cast<const uint8_t*>(map.pData)+y*map.RowPitch);
            for (unsigned x=0;x<w;x++) {
                const bool window = preview && b.contains(x,y);
                const uint32_t expected = window ? data[y*w+x] : 0x334455u;
                if ((row[x] & 0xffffffu) != expected) {
                    if (window && x>=128 && y<40) ++marked;
                    else ++errors;
                }
            }
        }
        context->Unmap(readback.Get(),0);
        CHECK_EQ(errors,0u);
        CHECK_EQ(marked>0,preview);
        CHECK_EQ(brush->GetColor().r,color.r);
        CHECK_EQ(font->GetTextAlignment(),align);
    }
}

void TestWarpPluginOverlays(ID3D11Device* device, ID3D11DeviceContext* context) {
    using namespace mac_mirror;
    using Microsoft::WRL::ComPtr;
    std::cout << "[test_rfb_core] Checking generic D2D plugin overlays (card/badge/toast/action_bar) on WARP...\n";

    constexpr uint32_t w = 800, h = 600;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;

    ComPtr<ID3D11Texture2D> output, readback;
    CHECK_TRUE(SUCCEEDED(device->CreateTexture2D(&td, nullptr, &output)));
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    CHECK_TRUE(SUCCEEDED(device->CreateTexture2D(&td, nullptr, &readback)));

    ComPtr<IDXGISurface> surface;
    CHECK_TRUE(SUCCEEDED(output.As(&surface)));
    ComPtr<ID2D1Factory> factory;
    CHECK_TRUE(SUCCEEDED(D2D1CreateFactory(
        D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory), nullptr,
        reinterpret_cast<void**>(factory.GetAddressOf()))));
    ComPtr<ID2D1RenderTarget> rt;
    const auto props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    CHECK_TRUE(SUCCEEDED(factory->CreateDxgiSurfaceRenderTarget(surface.Get(), &props, &rt)));
    ComPtr<ID2D1SolidColorBrush> brush;
    CHECK_TRUE(SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(0xFFFFFFu), &brush)));
    ComPtr<ID2D1StrokeStyle> round_stroke;
    D2D1_STROKE_STYLE_PROPERTIES sp = D2D1::StrokeStyleProperties(
        D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
    CHECK_TRUE(SUCCEEDED(factory->CreateStrokeStyle(sp, nullptr, 0, &round_stroke)));

    ComPtr<IDWriteFactory> dwrite;
    CHECK_TRUE(SUCCEEDED(DWriteCreateFactory(
        DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
        reinterpret_cast<IUnknown**>(dwrite.GetAddressOf()))));
    ComPtr<IDWriteTextFormat> fmt_hud, fmt_bold, fmt_small;
    CHECK_TRUE(SUCCEEDED(dwrite->CreateTextFormat(
        L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL, 13.0f, L"ko-KR", &fmt_hud)));
    CHECK_TRUE(SUCCEEDED(dwrite->CreateTextFormat(
        L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL, 13.0f, L"ko-KR", &fmt_bold)));
    CHECK_TRUE(SUCCEEDED(dwrite->CreateTextFormat(
        L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL, 11.5f, L"ko-KR", &fmt_small)));

    PluginStateStore store;
    PluginMessage m_card{}, m_badge{}, m_toast{}, m_bar{};
    CHECK_TRUE(ParsePluginMessageJson(
        "{\"pv\":1,\"type\":\"plugin.ui.upsert\",\"plugin\":\"freefall\",\"id\":\"c1\","
        "\"surface\":\"card\",\"anchor\":\"top_center\",\"severity\":\"warn\","
        "\"title\":\"Freefall 확인 필요\",\"body\":\"press cmd+q (close app)\","
        "\"remaining_ms\":50000,\"total_ms\":60000,"
        "\"actions\":[{\"id\":\"approve\",\"label\":\"Do it now\",\"shortcut\":\"Enter\",\"style\":\"primary\"},"
        "{\"id\":\"cancel\",\"label\":\"Cancel\",\"shortcut\":\"Esc\",\"style\":\"danger\"}]}",
        1000u, &m_card));
    CHECK_TRUE(ParsePluginMessageJson(
        "{\"pv\":1,\"type\":\"plugin.ui.upsert\",\"plugin\":\"freefall\",\"id\":\"b1\","
        "\"surface\":\"badge\",\"anchor\":\"top_right\",\"title\":\"Freefall · Waiting for you\",\"dot_color\":\"#F59E0B\"}",
        1000u, &m_badge));
    CHECK_TRUE(ParsePluginMessageJson(
        "{\"pv\":1,\"type\":\"plugin.ui.upsert\",\"plugin\":\"freefall\",\"id\":\"t1\","
        "\"surface\":\"toast\",\"title\":\"Toast notice\",\"ttl_ms\":4000}",
        1000u, &m_toast));
    CHECK_TRUE(ParsePluginMessageJson(
        "{\"pv\":1,\"type\":\"plugin.ui.upsert\",\"plugin\":\"pocket\",\"id\":\"bar1\","
        "\"surface\":\"action_bar\",\"actions\":[{\"id\":\"z1\",\"label\":\"Zoom In\",\"shortcut\":\"1\",\"style\":\"primary\"},"
        "{\"id\":\"z2\",\"label\":\"Reset\",\"shortcut\":\"2\"}]}",
        1000u, &m_bar));
    CHECK_TRUE(store.ApplyMessage(m_card));
    CHECK_TRUE(store.ApplyMessage(m_badge));
    CHECK_TRUE(store.ApplyMessage(m_toast));
    CHECK_TRUE(store.ApplyMessage(m_bar));
    const auto surfaces = store.SnapshotSurfaces();

    auto render_and_read = [&](uint64_t now_ms, bool secure_suppressed,
                               std::vector<PluginHitTarget>* hits,
                               std::vector<uint32_t>* out_pixels) {
        hits->clear();
        PluginOverlayDrawInput in{};
        in.width = w;
        in.height = h;
        in.dpi_scale = 1.0f;
        in.now_ms = now_ms;
        in.secure_suppressed = secure_suppressed;
        in.remote_viewport = PluginRectF{0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h)};
        in.crop_w = static_cast<float>(w);
        in.crop_h = static_cast<float>(h);
        in.surfaces = &surfaces;

        rt->BeginDraw();
        rt->Clear(D2D1::ColorF(0x0B0D12u));
        DrawPluginOverlaysD2D(factory.Get(), rt.Get(), brush.Get(), round_stroke.Get(),
                              dwrite.Get(), fmt_hud.Get(), fmt_bold.Get(), fmt_small.Get(),
                              in, hits);
        CHECK_TRUE(SUCCEEDED(rt->EndDraw()));

        context->CopyResource(readback.Get(), output.Get());
        D3D11_MAPPED_SUBRESOURCE map{};
        CHECK_TRUE(SUCCEEDED(context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &map)));
        out_pixels->resize(static_cast<size_t>(w) * h);
        for (uint32_t y = 0; y < h; ++y) {
            const auto* row = reinterpret_cast<const uint32_t*>(
                static_cast<const uint8_t*>(map.pData) + y * map.RowPitch);
            for (uint32_t x = 0; x < w; ++x) {
                (*out_pixels)[static_cast<size_t>(y) * w + x] = row[x] & 0x00FFFFFFu;
            }
        }
        context->Unmap(readback.Get(), 0);
    };

    std::vector<PluginHitTarget> hits_t1, hits_t2, hits_sec;
    std::vector<uint32_t> px_t1, px_t2, px_sec;

    // 1. Render all 4 primitives at t=2000ms
    render_and_read(2000u, false, &hits_t1, &px_t1);
    // Expect card body + 2 card buttons + action_bar body + 2 bar buttons = 6 hit targets (passive badge = 0)
    CHECK_EQ(hits_t1.size(), static_cast<size_t>(6));
    bool found_approve = false, found_cancel = false, found_z1 = false;
    PluginRectF card_rect{};
    bool found_card_body = false;
    for (const auto& hit : hits_t1) {
        CHECK_TRUE(!hit.rect.empty());
        if (hit.plugin_id == "freefall" && hit.is_surface_body && hit.surface_id == "c1") {
            card_rect = hit.rect;
            found_card_body = true;
        }
        if (hit.plugin_id == "freefall" && hit.action_id == "approve") found_approve = true;
        if (hit.plugin_id == "freefall" && hit.action_id == "cancel") found_cancel = true;
        if (hit.plugin_id == "pocket" && hit.action_id == "z1") found_z1 = true;
        uint32_t drawn = 0;
        const uint32_t x0 = static_cast<uint32_t>(std::clamp(hit.rect.left, 0.0f, static_cast<float>(w - 1)));
        const uint32_t y0 = static_cast<uint32_t>(std::clamp(hit.rect.top, 0.0f, static_cast<float>(h - 1)));
        const uint32_t x1 = static_cast<uint32_t>(std::clamp(hit.rect.right, 0.0f, static_cast<float>(w)));
        const uint32_t y1 = static_cast<uint32_t>(std::clamp(hit.rect.bottom, 0.0f, static_cast<float>(h)));
        for (uint32_t y = y0; y < y1; ++y) {
            for (uint32_t x = x0; x < x1; ++x) {
                if (px_t1[static_cast<size_t>(y) * w + x] != 0x0B0D12u) ++drawn;
            }
        }
        CHECK_TRUE(drawn > 100u);
    }
    CHECK_TRUE(found_card_body && found_approve && found_cancel && found_z1);

    // Verify top-right badge rendered pixels too (x > 580, y < 55)
    uint32_t badge_drawn = 0;
    for (uint32_t y = 10; y < 55; ++y) {
        for (uint32_t x = 580; x < w - 10; ++x) {
            if (px_t1[static_cast<size_t>(y) * w + x] != 0x0B0D12u) ++badge_drawn;
        }
    }
    CHECK_TRUE(badge_drawn > 100u);

    // 2. Advance time by 20s -> countdown ring & seconds label strictly inside card_rect must visibly update!
    render_and_read(22000u, false, &hits_t2, &px_t2);
    uint32_t card_diff_px = 0;
    const uint32_t cx0 = static_cast<uint32_t>(std::clamp(card_rect.left, 0.0f, static_cast<float>(w - 1)));
    const uint32_t cy0 = static_cast<uint32_t>(std::clamp(card_rect.top, 0.0f, static_cast<float>(h - 1)));
    const uint32_t cx1 = static_cast<uint32_t>(std::clamp(card_rect.right, 0.0f, static_cast<float>(w)));
    const uint32_t cy1 = static_cast<uint32_t>(std::clamp(card_rect.bottom, 0.0f, static_cast<float>(h)));
    for (uint32_t y = cy0; y < cy1; ++y) {
        for (uint32_t x = cx0; x < cx1; ++x) {
            const size_t idx = static_cast<size_t>(y) * w + x;
            if (px_t1[idx] != px_t2[idx]) ++card_diff_px;
        }
    }
    CHECK_TRUE(card_diff_px > 50u);

    // 3. Secure suppression -> zero hit targets and pure #0B0D12 background across entire frame!
    render_and_read(2000u, true, &hits_sec, &px_sec);
    CHECK_EQ(hits_sec.size(), static_cast<size_t>(0));
    uint32_t leaked_px = 0;
    for (uint32_t c : px_sec) {
        if (c != 0x0B0D12u) ++leaked_px;
    }
    CHECK_EQ(leaked_px, 0u);
}

void TestWarpPipeline() {
    std::cout << "[test_rfb_core] Initializing D3D11 WARP and FrameGen shaders...\n";
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    const HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
        &device, nullptr, &context);
    CHECK_TRUE(SUCCEEDED(hr));
    TestWarpScrollEdges(device, context);
    TestWarpPluginOverlays(device, context);
    {
        mac_mirror::D3DFrameInterpolator pipeline;
        const bool ready = pipeline.Initialize(device, context, true);
        pipeline.Shutdown();
        context->Release();
        device->Release();
        CHECK_TRUE(ready);
    }
}
#endif

void TestAudioProtocolResamplerAndCli() {
    using namespace mac_mirror::audio_proto;

    // 1. Handshake & packet header framing
    Handshake hs_in{};
    hs_in.flags = kFlagSpeaker | kFlagMic | kFlagAdpcm;
    hs_in.mic_channels = 1;
    hs_in.spk_channels = 2;
    uint8_t raw_hs[kHandshakeSize] = {};
    EncodeHandshake(hs_in, raw_hs);
    Handshake hs_out{};
    CHECK_TRUE(DecodeHandshake(raw_hs, &hs_out));
    CHECK_EQ(hs_out.flags, hs_in.flags);
    CHECK_EQ(hs_out.mic_channels, 1);
    CHECK_EQ(hs_out.spk_channels, 2);
    raw_hs[0] = 'X';
    CHECK_TRUE(!DecodeHandshake(raw_hs, &hs_out));

    PacketHeader hdr_in{};
    hdr_in.type = PacketType::MicAdpcm;
    hdr_in.flags = 0;
    hdr_in.payload_len = 486;
    hdr_in.seq = 0x12345678u;
    uint8_t raw_hdr[kPacketHeaderSize] = {};
    EncodePacketHeader(hdr_in, raw_hdr);
    PacketHeader hdr_out{};
    CHECK_TRUE(DecodePacketHeader(raw_hdr, &hdr_out));
    CHECK_TRUE(hdr_out.type == PacketType::MicAdpcm);
    CHECK_EQ(hdr_out.payload_len, 486);
    CHECK_EQ(hdr_out.seq, 0x12345678u);
    raw_hdr[0] = 0x99;
    CHECK_TRUE(!DecodePacketHeader(raw_hdr, &hdr_out));

    // 2. IMA ADPCM 4:1 codec round-trip (mono & stereo + odd frame count)
    for (uint8_t ch : {uint8_t{1}, uint8_t{2}}) {
        for (size_t frames : {size_t{960}, size_t{959}}) {
            std::vector<int16_t> pcm(frames * ch);
            for (size_t i = 0; i < frames; ++i) {
                const double s0 = std::sin(static_cast<double>(i) * 2.0 * 3.14159265358979 * 440.0 / 48000.0) * 18000.0;
                pcm[i * ch] = static_cast<int16_t>(s0);
                if (ch == 2) {
                    const double s1 = std::sin(static_cast<double>(i) * 2.0 * 3.14159265358979 * 880.0 / 48000.0) * 12000.0;
                    pcm[i * ch + 1] = static_cast<int16_t>(s1);
                }
            }
            ImaAdpcmState enc_state;
            std::vector<uint8_t> encoded;
            CHECK_TRUE(EncodeImaAdpcm(pcm.data(), frames, ch, &enc_state, &encoded));
            // Verify ~4:1 compression ratio
            CHECK_TRUE(encoded.size() * 3 < pcm.size() * sizeof(int16_t));

            std::vector<int16_t> decoded;
            CHECK_TRUE(DecodeImaAdpcm(encoded.data(), encoded.size(), ch, &decoded));
            CHECK_EQ(decoded.size(), pcm.size());
            double sig_p = 0.0, err_p = 0.0;
            for (size_t i = 0; i < pcm.size(); ++i) {
                const double s = static_cast<double>(pcm[i]);
                const double e = static_cast<double>(pcm[i]) - static_cast<double>(decoded[i]);
                sig_p += s * s;
                err_p += e * e;
            }
            const double snr_db = 10.0 * std::log10(sig_p / std::max(1.0, err_p));
            CHECK_TRUE(snr_db > 28.0);
        }
    }

    // 3. Silence detector & resampler
    std::vector<int16_t> zeros(960, 0);
    CHECK_TRUE(IsSilentPcm16(zeros.data(), zeros.size(), 12));
    zeros[400] = 500;
    CHECK_TRUE(!IsSilentPcm16(zeros.data(), zeros.size(), 12));

    std::vector<float> src_44k(441 * 2, 0.5f);  // 10 ms at 44.1 kHz stereo
    std::vector<int16_t> out_48k;
    ConvertFloatToMono48kPcm16(src_44k.data(), 441, 44100, 2, &out_48k);
    CHECK_EQ(out_48k.size(), 480u);
    CHECK_TRUE(out_48k[240] > 15000 && out_48k[240] < 17000);

    std::vector<int16_t> stereo_48k(480 * 2, 16384);
    std::vector<float> out_44k_float;
    ConvertStereo48kPcm16ToFloat(stereo_48k.data(), 480, 44100, 2, &out_44k_float);
    CHECK_EQ(out_44k_float.size(), 441u * 2u);
    CHECK_TRUE(std::fabs(out_44k_float[100] - 0.5f) < 0.05f);

    // 4. Bounded AudioJitterBuffer: priming, drift catch-up, and smooth underrun fade-out
    AudioJitterBuffer jb(2, 14400, 5760, 1920);
    std::vector<int16_t> chunk_1000(1000 * 2, 12000);
    jb.Push(chunk_1000.data(), 1000);
    std::vector<int16_t> pop_buf(500 * 2, 999);
    // Below priming target (1920), returns silence cleanly
    CHECK_EQ(jb.Pop(pop_buf.data(), 500), 0u);
    CHECK_EQ(pop_buf[0], 0);
    // Push 7000 more frames (> 5760 max_latency) -> catches up to target (1920)
    std::vector<int16_t> chunk_7000(7000 * 2, 16000);
    jb.Push(chunk_7000.data(), 7000);
    CHECK_EQ(jb.QueuedFrames(), 1920u);
    // Pop more than queued -> gets 1920 real frames + smooth fade-out to zero
    std::vector<int16_t> pop_big(2000 * 2, 0);
    CHECK_EQ(jb.Pop(pop_big.data(), 2000), 1920u);
    CHECK_EQ(pop_big[0], 16000);
    CHECK_TRUE(pop_big[1920 * 2] > 0 && pop_big[1920 * 2] < 16000);  // smooth fade
    CHECK_EQ(pop_big[1999 * 2], 0);

    // 5. CLI & UiPrefs round-trip for audio options
    mac_mirror::AppOptions opts;
    CHECK_TRUE(mac_mirror::ParseCommandLineArgs(
        {"--audio-port", "5912", "--no-speaker", "--no-mic"}, &opts));
    CHECK_EQ(opts.audio_port, 5912);
    CHECK_TRUE(opts.audio_enabled);
    CHECK_TRUE(!opts.prefs.speaker_enabled);
    CHECK_TRUE(!opts.prefs.mic_enabled);

    const std::string prefs_json = mac_mirror::SerializeUiPrefsJson(opts.prefs);
    mac_mirror::UiPrefs parsed_prefs;
    CHECK_TRUE(mac_mirror::ParseUiPrefsJson(prefs_json, &parsed_prefs));
    CHECK_TRUE(!parsed_prefs.speaker_enabled);
    CHECK_TRUE(!parsed_prefs.mic_enabled);

    mac_mirror::AppOptions no_audio_opts;
    CHECK_TRUE(mac_mirror::ParseCommandLineArgs({"--no-audio"}, &no_audio_opts));
    CHECK_TRUE(!no_audio_opts.audio_enabled);
}

#ifndef _WIN32
void TestAudioClientLoopback() {
    using namespace mac_mirror::audio_proto;

    int lfd = ::socket(AF_INET, SOCK_STREAM, 0);
    CHECK_TRUE(lfd >= 0);
    int one = 1;
    ::setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    CHECK_EQ(::bind(lfd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
    socklen_t alen = sizeof(addr);
    CHECK_EQ(::getsockname(lfd, reinterpret_cast<sockaddr*>(&addr), &alen), 0);
    const uint16_t port = ntohs(addr.sin_port);
    CHECK_EQ(::listen(lfd, 2), 0);

    std::atomic<bool> got_mic_adpcm{false};
    std::atomic<bool> got_mute_ctrl{false};
    std::atomic<int> decoded_mic_peak{0};

    std::thread server_thread([&]() {
        int cfd = ::accept(lfd, nullptr, nullptr);
        if (cfd < 0) return;

        auto read_exact = [&](uint8_t* dst, size_t n) -> bool {
            size_t got = 0;
            while (got < n) {
                ssize_t r = ::recv(cfd, dst + got, n - got, 0);
                if (r <= 0) return false;
                got += static_cast<size_t>(r);
            }
            return true;
        };
        auto send_all = [&](const uint8_t* src, size_t n) -> bool {
            size_t sent = 0;
            while (sent < n) {
                ssize_t w = ::send(cfd, src + sent, n - sent, 0);
                if (w <= 0) return false;
                sent += static_cast<size_t>(w);
            }
            return true;
        };

        uint8_t hs_raw[kHandshakeSize] = {};
        Handshake cli_hs{};
        if (!read_exact(hs_raw, sizeof(hs_raw)) || !DecodeHandshake(hs_raw, &cli_hs)) {
            ::close(cfd);
            return;
        }
        Handshake ack{};
        ack.flags = kFlagSpeaker | kFlagMic | kFlagAdpcm;
        uint8_t ack_raw[kHandshakeSize] = {};
        EncodeHandshake(ack, ack_raw);
        if (!send_all(ack_raw, sizeof(ack_raw))) {
            ::close(cfd);
            return;
        }

        // Send control packet advertising mic_demand + drivers ready
        uint8_t ctrl_pkt[kPacketHeaderSize + 1] = {};
        PacketHeader chdr{PacketType::Control, 0, 1, 1};
        EncodePacketHeader(chdr, ctrl_pkt);
        ctrl_pkt[kPacketHeaderSize] = kServerFlagMicDemand | kServerFlagMicDrvReady | kServerFlagSpkDrvReady;
        send_all(ctrl_pkt, sizeof(ctrl_pkt));

        // Send 3 stereo 20ms speaker ADPCM packets (2880 frames > 1920 prime depth)
        ImaAdpcmState spk_state;
        std::vector<int16_t> spk_pcm(kFrameChunk20Ms * 2, 10000);
        for (uint32_t seq = 2; seq <= 4; ++seq) {
            std::vector<uint8_t> enc;
            EncodeImaAdpcm(spk_pcm.data(), kFrameChunk20Ms, 2, &spk_state, &enc);
            PacketHeader shdr{PacketType::SpeakerAdpcm, 0, static_cast<uint16_t>(enc.size()), seq};
            uint8_t shdr_raw[kPacketHeaderSize];
            EncodePacketHeader(shdr, shdr_raw);
            send_all(shdr_raw, sizeof(shdr_raw));
            send_all(enc.data(), enc.size());
        }

        // Read mic ADPCM & control packets from AudioClient
        for (int iter = 0; iter < 8; ++iter) {
            uint8_t rhdr_raw[kPacketHeaderSize] = {};
            if (!read_exact(rhdr_raw, sizeof(rhdr_raw))) break;
            PacketHeader rhdr{};
            if (!DecodePacketHeader(rhdr_raw, &rhdr)) break;
            std::vector<uint8_t> pay(rhdr.payload_len);
            if (rhdr.payload_len > 0 && !read_exact(pay.data(), pay.size())) break;

            if (rhdr.type == PacketType::MicAdpcm) {
                std::vector<int16_t> dec;
                if (DecodeImaAdpcm(pay.data(), pay.size(), 1, &dec) && dec.size() == kFrameChunk20Ms) {
                    int peak = 0;
                    for (int16_t s : dec) peak = std::max(peak, std::abs(static_cast<int>(s)));
                    decoded_mic_peak.store(peak);
                    got_mic_adpcm.store(true);
                }
            } else if (rhdr.type == PacketType::Control && !pay.empty()) {
                if ((pay[0] & kFlagMic) == 0) {
                    got_mute_ctrl.store(true);
                    break;
                }
            }
        }
        ::close(cfd);
    });

    mac_mirror::AudioClient client;
    client.Start("127.0.0.1", port, "");

    // Wait for handshake + mic_demand
    for (int i = 0; i < 60; ++i) {
        if (client.ShouldCaptureMic()) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK_TRUE(client.IsConnected());
    CHECK_TRUE(client.ShouldCaptureMic());

    // Push a 20ms mono sine wave into mic sender
    std::vector<int16_t> mic_pcm(kFrameChunk20Ms);
    for (size_t i = 0; i < kFrameChunk20Ms; ++i) {
        mic_pcm[i] = static_cast<int16_t>(
            std::sin(static_cast<double>(i) * 2.0 * 3.14159265 * 500.0 / 48000.0) * 14000.0);
    }
    CHECK_TRUE(client.SendMicPcm16(mic_pcm.data(), mic_pcm.size(), true));

    // Pop decoded speaker audio sent by server
    std::vector<int16_t> spk_out(960 * 2, 0);
    size_t popped = 0;
    for (int i = 0; i < 50; ++i) {
        popped = client.PopSpeakerPcm16(spk_out.data(), 960);
        if (popped > 0) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK_EQ(popped, 960u);
    CHECK_TRUE(spk_out[100] > 8000);

    // Toggle mic off -> sends Control packet to server & disables ShouldCaptureMic
    client.SetMicEnabled(false);
    CHECK_TRUE(!client.ShouldCaptureMic());

    for (int i = 0; i < 50; ++i) {
        if (got_mic_adpcm.load() && got_mute_ctrl.load()) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK_TRUE(got_mic_adpcm.load());
    CHECK_TRUE(decoded_mic_peak.load() > 10000);
    CHECK_TRUE(got_mute_ctrl.load());

    client.Stop();
    ::close(lfd);
    if (server_thread.joinable()) server_thread.join();
}
#endif

// ============================================================================
// 11. Generic pv:1 Plugin Protocol, State Store & TextHelperClient Loopback
// ============================================================================
void TestPluginProtocolAndStateStore() {
    using namespace mac_mirror;

    // 1. Strict JSON parser & escaping (incl. UTF-8 surrogate pair)
    JsonValue jv;
    CHECK_TRUE(ParseJsonStrict("{\"pv\":1,\"text\":\"a\\nb\\uD83D\\uDE00\"}", &jv));
    CHECK_EQ(jv.GetInt("pv"), static_cast<int64_t>(1));
    CHECK_TRUE(jv.GetString("text").find('\n') != std::string::npos);
    CHECK_TRUE(!ParseJsonStrict("{\"a\":1", &jv));
    CHECK_TRUE(!ParseJsonStrict("{\"a\":[[[[[[[[[[[[[[[[[[1]]]]]]]]]]]]]]]]]]}", &jv, 4096, 8));
    CHECK_EQ(JsonEscape("a\"b\\c\n"), std::string("a\\\"b\\\\c\\n"));

    // 2. Shortcut parsing & permanent Ctrl+Alt+* reservation
    PluginShortcut sc{};
    CHECK_TRUE(ParsePluginShortcut("Enter", &sc));
    CHECK_TRUE(sc.Matches(0x0D, false, false, false, false));
    CHECK_TRUE(ParsePluginShortcut("Ctrl+Shift+K", &sc));
    CHECK_TRUE(sc.Matches('K', true, false, true, false));
    CHECK_TRUE(!ParsePluginShortcut("Ctrl+Alt+G", &sc));
    CHECK_TRUE(!ParsePluginShortcut("Ctrl+Alt+Space", &sc));
    CHECK_TRUE(!ParsePluginShortcut("Ctrl+", &sc));

    // 3. pv:1 vs v:1 strict namespace isolation
    PluginMessage msg{};
    RemoteTextContext legacy_ctx{};
    const std::string card_line =
        "{\"pv\":1,\"type\":\"plugin.ui.upsert\",\"plugin\":\"freefall\",\"id\":\"c1\","
        "\"surface\":\"card\",\"anchor\":\"top_center\",\"severity\":\"warn\","
        "\"title\":\"Confirm\",\"body\":\"press cmd+q\","
        "\"remaining_ms\":10000,\"total_ms\":60000,"
        "\"actions\":[{\"id\":\"approve\",\"label\":\"Do it now\",\"shortcut\":\"Enter\",\"style\":\"primary\"},"
        "{\"id\":\"cancel\",\"label\":\"Cancel\",\"shortcut\":\"Esc\",\"style\":\"danger\"}]}";
    CHECK_TRUE(ParsePluginMessageJson(card_line, 1000u, &msg));
    CHECK_TRUE(!ParseRemoteTextContextJson(card_line, &legacy_ctx));
    // Reject mixed line containing both "v" and "pv"
    const std::string mixed_line = "{\"v\":1,\"pv\":1,\"type\":\"plugin.ui.clear\",\"plugin\":\"freefall\"}";
    CHECK_TRUE(!ParsePluginMessageJson(mixed_line, 1000u, &msg));

    // 4. PluginStateStore lifecycle, countdown, shortcuts & secure suppression
    PluginStateStore store;
    CHECK_TRUE(store.ApplyMessage(msg));
    CHECK_EQ(store.surface_count(), static_cast<size_t>(1));
    auto snaps = store.SnapshotSurfaces();
    CHECK_EQ(PluginStateStore::ComputeRemainingMs(snaps[0], 3500u), 7500u);
    CHECK_TRUE(store.HasActiveAnimations(3500u));

    PluginStateStore::ShortcutMatch sm{};
    CHECK_TRUE(store.MatchSurfaceShortcut(0x0D, false, false, false, false, false, &sm));
    CHECK_EQ(sm.plugin_id, std::string("freefall"));
    CHECK_EQ(sm.action_id, std::string("approve"));
    // Secure input suppresses shortcut matching
    CHECK_TRUE(!store.MatchSurfaceShortcut(0x0D, false, false, false, false, true, &sm));
    // Reserved Ctrl+Alt+Enter never matches
    CHECK_TRUE(!store.MatchSurfaceShortcut(0x0D, true, true, false, false, false, &sm));

    // Toast expiry
    PluginMessage toast_msg{};
    CHECK_TRUE(ParsePluginMessageJson(
        "{\"pv\":1,\"type\":\"plugin.ui.upsert\",\"plugin\":\"freefall\",\"id\":\"t1\","
        "\"surface\":\"toast\",\"title\":\"Hi\",\"ttl_ms\":2000}",
        1000u, &toast_msg));
    CHECK_TRUE(store.ApplyMessage(toast_msg));
    CHECK_TRUE(!store.Tick(2500u));
    CHECK_TRUE(store.Tick(3100u));
    // Card expires after remaining_ms (10000) + 3000 grace
    CHECK_TRUE(store.Tick(15000u));
    CHECK_EQ(store.surface_count(), static_cast<size_t>(0));

    // ActionBar Esc dismissal
    PluginMessage bar_msg{};
    CHECK_TRUE(ParsePluginMessageJson(
        "{\"pv\":1,\"type\":\"plugin.ui.upsert\",\"plugin\":\"pocket\",\"id\":\"b1\","
        "\"surface\":\"action_bar\",\"actions\":[{\"id\":\"a1\",\"label\":\"Zoom\",\"shortcut\":\"1\"}]}",
        500u, &bar_msg));
    CHECK_TRUE(store.ApplyMessage(bar_msg));
    CHECK_TRUE(store.MatchSurfaceShortcut(0x1B, false, false, false, false, false, &sm));
    CHECK_TRUE(sm.is_dismiss);
    std::vector<std::pair<std::string, std::string>> dismissed;
    CHECK_TRUE(store.DismissActionBars(&dismissed));
    CHECK_EQ(dismissed.size(), static_cast<size_t>(1));

    // 5. Global + foreground InputProfile merging & secure suppression
    PluginMessage g_prof{};
    CHECK_TRUE(ParsePluginMessageJson(
        "{\"pv\":1,\"type\":\"plugin.input.profile\",\"plugin\":\"globalp\",\"profile_id\":\"g\","
        "\"scope\":\"global\",\"key_rules\":[{\"from\":\"F9\",\"kind\":\"trigger_action\",\"action_id\":\"g_f9\"}]}",
        500u, &g_prof));
    PluginMessage f_prof{};
    CHECK_TRUE(ParsePluginMessageJson(
        "{\"pv\":1,\"type\":\"plugin.input.profile\",\"plugin\":\"canvas\",\"profile_id\":\"c\","
        "\"scope\":\"foreground\",\"target_contexts\":[7],"
        "\"magic_typing\":\"off\",\"predictive_scroll\":\"off\","
        "\"key_rules\":[{\"from\":\"K\",\"kind\":\"remap_keysym\",\"to_keysym\":\"space\"}],"
        "\"pointer_rules\":[{\"button\":\"x1\",\"kind\":\"remote_keysym_hold\",\"keysym\":\"space\"}],"
        "\"scroll_rule\":{\"scale_v\":2.0,\"swap_axes\":true,\"mode\":\"wheel_to_keysym\",\"keysym_up\":\"plus\",\"keysym_down\":\"minus\"}}",
        500u, &f_prof));
    CHECK_TRUE(store.ApplyMessage(g_prof));
    CHECK_TRUE(store.ApplyMessage(f_prof));

    auto eff_other = store.ResolveInputProfile(3u, false);
    CHECK_TRUE(eff_other.active);
    CHECK_TRUE(!eff_other.ShouldSuppressMagicTyping());
    CHECK_TRUE(eff_other.MatchKeyRule(0x78, false, false, false, false) != nullptr);  // F9
    CHECK_TRUE(eff_other.MatchKeyRule('K', false, false, false, false) == nullptr);

    auto eff_canvas = store.ResolveInputProfile(7u, false);
    CHECK_TRUE(eff_canvas.ShouldSuppressMagicTyping());
    CHECK_TRUE(eff_canvas.ShouldSuppressPredictiveScroll());
    const auto* kr = eff_canvas.MatchKeyRule('K', false, false, false, false);
    CHECK_TRUE(kr != nullptr && kr->kind == PluginKeyRuleKind::RemapKeysym && kr->to_keysym == 0x20u);
    CHECK_TRUE(eff_canvas.MatchPointerButton(PluginPointerButton::X1, false, false, false) != nullptr);
    CHECK_TRUE(eff_canvas.has_scroll_rule && eff_canvas.scroll_rule.swap_axes);
    CHECK_TRUE(eff_canvas.scroll_rule.mode == PluginScrollMode::WheelToKeysym);

    // Secure input disables ALL profiles
    auto eff_sec = store.ResolveInputProfile(7u, true);
    CHECK_TRUE(!eff_sec.active);
    CHECK_TRUE(!eff_sec.ShouldSuppressMagicTyping());
    CHECK_TRUE(eff_sec.MatchKeyRule(0x78, false, false, false, false) == nullptr);

    // 6. --no-plugins CLI parsing
    AppOptions opts;
    CHECK_TRUE(ParseCommandLineArgs({"--no-plugins"}, &opts));
    CHECK_TRUE(!opts.plugins_enabled);
}

#ifndef _WIN32
void TestTextHelperClientPluginLoopback() {
    using namespace mac_mirror;
    int lfd = ::socket(AF_INET, SOCK_STREAM, 0);
    CHECK_TRUE(lfd >= 0);
    int one = 1;
    ::setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    CHECK_EQ(::bind(lfd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
    socklen_t alen = sizeof(addr);
    CHECK_EQ(::getsockname(lfd, reinterpret_cast<sockaddr*>(&addr), &alen), 0);
    const uint16_t port = ntohs(addr.sin_port);
    CHECK_EQ(::listen(lfd, 1), 0);

    std::atomic<bool> got_hello{false};
    std::atomic<bool> got_event{false};
    std::thread server([&]() {
        int cfd = ::accept(lfd, nullptr, nullptr);
        if (cfd < 0) return;
        std::string acc;
        char buf[512];
        bool sent_burst = false;
        while (true) {
            ssize_t n = ::recv(cfd, buf, sizeof(buf), 0);
            if (n <= 0) break;
            acc.append(buf, static_cast<size_t>(n));
            if (!sent_burst && acc.find("\"plugin_hello\"") != std::string::npos) {
                got_hello.store(true);
                sent_burst = true;
                // Send fragmented pv:1 badge + legacy v:1 context in one burst to test ReadLine!
                const std::string burst =
                    "{\"v\":1,\"ax_trusted\":true,\"secure\":false,\"scroll_context\":5,\"lang\":\"en\"}\n"
                    "{\"pv\":1,\"type\":\"plugin.ui.upsert\",\"plugin\":\"demo\",\"id\":\"b1\","
                    "\"surface\":\"badge\",\"title\":\"Ready\"}\n";
                const size_t half = burst.size() / 2;
                (void)::send(cfd, burst.data(), half, 0);
                std::this_thread::sleep_for(std::chrono::milliseconds(15));
                (void)::send(cfd, burst.data() + half, burst.size() - half, 0);
            }
            if (acc.find("\"plugin_event\"") != std::string::npos &&
                acc.find("\"approve\"") != std::string::npos) {
                got_event.store(true);
                break;
            }
        }
        ::close(cfd);
    });

    std::atomic<bool> got_badge{false};
    std::atomic<bool> got_reset{false};
    TextHelperClient client;
    client.SetPluginMessageCallback([&](const PluginMessage& m) {
        if (m.kind == PluginMessage::Kind::UiUpsert && m.plugin_id == "demo" && m.surface_id == "b1") {
            got_badge.store(true);
        } else if (m.kind == PluginMessage::Kind::ResetAll) {
            got_reset.store(true);
        }
    });
    client.Start("127.0.0.1", port, "");

    for (int i = 0; i < 60; ++i) {
        if (got_hello.load() && got_badge.load()) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK_TRUE(got_hello.load());
    CHECK_TRUE(got_badge.load());
    CHECK_EQ(client.GetSnapshot().scroll_context, 5u);
    CHECK_TRUE(client.SendPluginEvent("demo", "action", "b1", "approve"));

    for (int i = 0; i < 60; ++i) {
        if (got_event.load() && got_reset.load()) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK_TRUE(got_event.load());
    CHECK_TRUE(got_reset.load());

    client.Stop();
    ::close(lfd);
    if (server.joinable()) server.join();
}
#endif

}  // namespace

int main() {
#if defined(_WIN32) && TEST_HAS_FRAME_INTERPOLATOR
    if (std::getenv("MAC_MIRROR_TEST_WARP")) {
        TestWarpPipeline();
    }
#endif
    std::cout << "[test_rfb_core] Running SOCKS5 framing tests...\n";
    TestSocks5Framing();

    std::cout << "[test_rfb_core] Running Apple DH 4096-bit & VncAuth DES crypto tests...\n";
    TestCryptoAndAppleDh();

    std::cout << "[test_rfb_core] Running ZRLE / CopyRect / Raw / RichCursor decoder tests...\n";
    TestDecodersAndCursor();

    std::cout << "[test_rfb_core] Running Adaptive Quality & 6ms rate-limiter tests...\n";
    TestAdaptiveQualityTransitions();

    std::cout << "[test_rfb_core] Running KeyMap, Hangul toggle, Clipboard & CLI options tests...\n";
    TestKeyMapClipboardAndCliOptions();

    std::cout << "[test_rfb_core] Running Wheel-Scroll Translation Interpolator tests...\n";
    TestAppSwitch();
    TestScrollMotionInterpolator();

    std::cout << "[test_rfb_core] Running Frame-Gen CLI/Prefs, Pacer & Neural Flow tests...\n";
    TestFrameGenModeCliPrefsAndInterpolator();

#if TEST_HAS_PERIODIC_ANIM_LEARNER
    std::cout << "[test_rfb_core] Running Periodic Animation Learner (ANC Loop) tests...\n";
    TestPeriodicAnimLearner();
#endif

    std::cout << "[test_rfb_core] Running Magic Text Overlay, 2-Bulsik & Ordered Key Queue tests...\n";
    TestMagicTypingOverlayAndKeyQueue();

    std::cout << "[test_rfb_core] Running Multi-Display JSON parsing & Framebuffer Crop tests...\n";
    TestMultiDisplayParsingAndCrop();

    std::cout << "[test_rfb_core] Running Bidirectional Audio protocol, ADPCM, Resampler & CLI tests...\n";
    TestAudioProtocolResamplerAndCli();

    std::cout << "[test_rfb_core] Running pv:1 Plugin Protocol & StateStore tests...\n";
    TestPluginProtocolAndStateStore();

#ifndef _WIN32
    std::cout << "[test_rfb_core] Running end-to-end RFB 003.889 + SOCKS5 session test...\n";
    TestEndToEndRfbSessionOverSocks5();

    std::cout << "[test_rfb_core] Running Bidirectional AudioClient loopback integration test...\n";
    TestAudioClientLoopback();

    std::cout << "[test_rfb_core] Running TextHelperClient pv:1 plugin loopback test...\n";
    TestTextHelperClientPluginLoopback();
#endif

    if (g_failures > 0) {
        std::cerr << "[test_rfb_core] FAILED (" << g_failures << " failure(s) out of "
                  << g_checks << " checks)\n";
        return 1;
    }
    std::cout << "[test_rfb_core] ALL " << g_checks << " CHECKS PASSED!\n";
    return 0;
}
