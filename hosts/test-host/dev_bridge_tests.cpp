#include <vise/core_config.hpp>
#include <vise/dev_bridge.hpp>
#include <vise/log_history.hpp>
#include <vise/perf_budget.hpp>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  include <windows.h>
#  include <objbase.h>
#  include <wincodec.h>
#  include <wrl/client.h>
#else
#  include <arpa/inet.h>
#  include <netinet/in.h>
#  include <sys/socket.h>
#  include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace {

#define CHECK(...)                                                                \
    do {                                                                          \
        if (!(__VA_ARGS__)) {                                                     \
            std::fprintf(stderr, "%s:%d: %s\n", __func__, __LINE__, #__VA_ARGS__); \
            return false;                                                         \
        }                                                                         \
    } while (false)

uint32_t read_be32(const uint8_t* p) noexcept
{
    return (static_cast<uint32_t>(p[0]) << 24u) |
           (static_cast<uint32_t>(p[1]) << 16u) |
           (static_cast<uint32_t>(p[2]) << 8u) |
           static_cast<uint32_t>(p[3]);
}

bool verify_png_structure_and_checksums(const std::vector<uint8_t>& png,
                                        uint32_t expected_w,
                                        uint32_t expected_h)
{
    static constexpr uint8_t kSig[8] = {0x89u, 0x50u, 0x4Eu, 0x47u, 0x0Du, 0x0Au, 0x1Au, 0x0Au};
    CHECK(png.size() >= 8u + 25u + 12u + 12u);
    CHECK(std::memcmp(png.data(), kSig, 8u) == 0);

    std::size_t pos = 8u;
    bool saw_ihdr = false;
    bool saw_idat = false;
    bool saw_iend = false;
    std::vector<uint8_t> zlib_data;

    while (pos < png.size()) {
        CHECK(pos + 12u <= png.size());
        const uint32_t len = read_be32(png.data() + pos);
        const char type[4] = {
            static_cast<char>(png[pos + 4u]),
            static_cast<char>(png[pos + 5u]),
            static_cast<char>(png[pos + 6u]),
            static_cast<char>(png[pos + 7u]),
        };
        CHECK(pos + 12u + static_cast<std::size_t>(len) <= png.size());

        const uint32_t stored_crc = read_be32(png.data() + pos + 8u + len);
        const uint32_t calc_crc =
            vise::core::png_crc32(png.data() + pos + 4u, static_cast<std::size_t>(len) + 4u);
        CHECK(stored_crc == calc_crc);

        const uint8_t* payload = png.data() + pos + 8u;
        if (std::memcmp(type, "IHDR", 4u) == 0) {
            CHECK(!saw_ihdr);
            CHECK(len == 13u);
            CHECK(read_be32(payload + 0u) == expected_w);
            CHECK(read_be32(payload + 4u) == expected_h);
            CHECK(payload[8] == 8u);  // 8-bit depth
            CHECK(payload[9] == 2u);  // RGB truecolor
            CHECK(payload[10] == 0u); // deflate
            CHECK(payload[11] == 0u); // adaptive filter
            CHECK(payload[12] == 0u); // non-interlaced
            saw_ihdr = true;
        } else if (std::memcmp(type, "IDAT", 4u) == 0) {
            CHECK(saw_ihdr);
            zlib_data.insert(zlib_data.end(), payload, payload + len);
            saw_idat = true;
        } else if (std::memcmp(type, "IEND", 4u) == 0) {
            CHECK(len == 0u);
            saw_iend = true;
        }
        pos += 12u + static_cast<std::size_t>(len);
    }

    CHECK(pos == png.size());
    CHECK(saw_ihdr && saw_idat && saw_iend);
    CHECK(zlib_data.size() >= 6u);
    const uint32_t cmf = zlib_data[0];
    const uint32_t flg = zlib_data[1];
    CHECK((cmf & 0x0Fu) == 8u);
    CHECK(((cmf * 256u + flg) % 31u) == 0u);
    return true;
}

#ifdef _WIN32
bool verify_png_pixels_with_wic(const std::vector<uint8_t>& png,
                                uint32_t expected_w,
                                uint32_t expected_h,
                                const std::vector<uint8_t>& expected_rgba)
{
    using Microsoft::WRL::ComPtr;
    (void)CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    ComPtr<IWICImagingFactory> factory;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                                  CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    CHECK(SUCCEEDED(hr) && factory);

    ComPtr<IWICStream> stream;
    hr = factory->CreateStream(&stream);
    CHECK(SUCCEEDED(hr) && stream);
    hr = stream->InitializeFromMemory(const_cast<BYTE*>(png.data()),
                                      static_cast<DWORD>(png.size()));
    CHECK(SUCCEEDED(hr));

    ComPtr<IWICBitmapDecoder> decoder;
    hr = factory->CreateDecoderFromStream(stream.Get(), nullptr,
                                          WICDecodeMetadataCacheOnDemand, &decoder);
    CHECK(SUCCEEDED(hr) && decoder);

    ComPtr<IWICBitmapFrameDecode> frame;
    hr = decoder->GetFrame(0u, &frame);
    CHECK(SUCCEEDED(hr) && frame);

    UINT w = 0u;
    UINT h = 0u;
    hr = frame->GetSize(&w, &h);
    CHECK(SUCCEEDED(hr));
    CHECK(w == expected_w && h == expected_h);

    ComPtr<IWICFormatConverter> conv;
    hr = factory->CreateFormatConverter(&conv);
    CHECK(SUCCEEDED(hr) && conv);
    hr = conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppRGBA,
                          WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom);
    CHECK(SUCCEEDED(hr));

    const UINT stride = w * 4u;
    std::vector<uint8_t> decoded(static_cast<std::size_t>(stride) * h);
    hr = conv->CopyPixels(nullptr, stride, static_cast<UINT>(decoded.size()), decoded.data());
    CHECK(SUCCEEDED(hr));

    for (std::size_t i = 0u; i < static_cast<std::size_t>(w) * h; ++i) {
        CHECK(decoded[i * 4u + 0u] == expected_rgba[i * 4u + 0u]);
        CHECK(decoded[i * 4u + 1u] == expected_rgba[i * 4u + 1u]);
        CHECK(decoded[i * 4u + 2u] == expected_rgba[i * 4u + 2u]);
        CHECK(decoded[i * 4u + 3u] == 255u);
    }
    return true;
}
#endif

struct HttpClientResult {
    bool connected = false;
    int status = 0;
    std::unordered_map<std::string, std::string> headers;
    std::vector<uint8_t> body;

    std::string body_str() const
    {
        return std::string(reinterpret_cast<const char*>(body.data()), body.size());
    }

    std::string header(const std::string& key) const
    {
        const auto it = headers.find(key);
        return (it != headers.end()) ? it->second : std::string{};
    }
};

std::string lower_ascii(std::string_view s)
{
    std::string out;
    out.reserve(s.size());
    for (char ch : s) {
        if (ch >= 'A' && ch <= 'Z')
            out.push_back(static_cast<char>(ch - 'A' + 'a'));
        else
            out.push_back(ch);
    }
    return out;
}

HttpClientResult http_request(uint16_t port,
                              std::string_view method,
                              std::string_view target,
                              std::string_view body = {},
                              std::string_view auth_header = {})
{
    HttpClientResult result{};
#ifdef _WIN32
    SOCKET sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock == INVALID_SOCKET)
        return result;
    const DWORD tv = 3000u;
    (void)setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
    (void)setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
#else
    int sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock < 0)
        return result;
#endif

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);

    if (connect(sock, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
#ifdef _WIN32
        closesocket(sock);
#else
        close(sock);
#endif
        return result;
    }
    result.connected = true;

    std::string req;
    req.reserve(256u + body.size());
    req += std::string(method) + " " + std::string(target) + " HTTP/1.1\r\n";
    req += "Host: 127.0.0.1:" + std::to_string(port) + "\r\n";
    if (!auth_header.empty())
        req += "Authorization: " + std::string(auth_header) + "\r\n";
    if (!body.empty()) {
        req += "Content-Type: application/json\r\n";
        req += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    }
    req += "Connection: close\r\n\r\n";
    req.append(body.data(), body.size());

    std::size_t sent = 0u;
    while (sent < req.size()) {
        const int n = static_cast<int>(
            send(sock, req.data() + sent, static_cast<int>(req.size() - sent), 0));
        if (n <= 0)
            break;
        sent += static_cast<std::size_t>(n);
    }

    std::vector<uint8_t> raw;
    char buf[4096];
    for (;;) {
        const int got = static_cast<int>(recv(sock, buf, sizeof(buf), 0));
        if (got <= 0)
            break;
        raw.insert(raw.end(), reinterpret_cast<const uint8_t*>(buf),
                   reinterpret_cast<const uint8_t*>(buf) + got);
    }

#ifdef _WIN32
    closesocket(sock);
#else
    close(sock);
#endif

    const std::string_view sv(reinterpret_cast<const char*>(raw.data()), raw.size());
    const std::size_t hdr_end = sv.find("\r\n\r\n");
    if (hdr_end == std::string_view::npos)
        return result;

    const std::string_view hdrs = sv.substr(0u, hdr_end);
    const std::size_t first_eol = hdrs.find("\r\n");
    const std::string_view status_line =
        (first_eol == std::string_view::npos) ? hdrs : hdrs.substr(0u, first_eol);
    const std::size_t sp1 = status_line.find(' ');
    if (sp1 != std::string_view::npos && sp1 + 4u <= status_line.size()) {
        result.status = std::atoi(std::string(status_line.substr(sp1 + 1u, 3u)).c_str());
    }

    if (first_eol != std::string_view::npos) {
        std::size_t pos = first_eol + 2u;
        while (pos < hdrs.size()) {
            std::size_t next = hdrs.find("\r\n", pos);
            if (next == std::string_view::npos)
                next = hdrs.size();
            const std::string_view line = hdrs.substr(pos, next - pos);
            const std::size_t colon = line.find(':');
            if (colon != std::string_view::npos) {
                std::string key = lower_ascii(line.substr(0u, colon));
                std::string_view val = line.substr(colon + 1u);
                while (!val.empty() && (val.front() == ' ' || val.front() == '\t'))
                    val.remove_prefix(1u);
                result.headers[std::move(key)] = std::string(val);
            }
            pos = next + 2u;
        }
    }

    result.body.assign(raw.begin() + static_cast<std::ptrdiff_t>(hdr_end + 4u), raw.end());
    return result;
}

// ---- Test cases ----

bool test_config_and_env_overrides()
{
    const auto defaults = vise::core::parse_core_config("");
    CHECK(defaults.ok);
    CHECK(!defaults.config.dev_bridge_enabled);
    CHECK(defaults.config.dev_bridge_port == 19660u);
    CHECK(defaults.config.dev_bridge_token.empty());

    const auto parsed = vise::core::parse_core_config(
        "[vise]\n"
        "tick_hz = 60\n"
        "[dev_bridge]\n"
        "enabled = true\n"
        "port = 19777\n"
        "token = \"my-secret-token\"\n");
    CHECK(parsed.ok);
    CHECK(parsed.config.dev_bridge_enabled);
    CHECK(parsed.config.dev_bridge_port == 19777u);
    CHECK(parsed.config.dev_bridge_token == "my-secret-token");

    const auto empty_quoted = vise::core::parse_core_config(
        "[dev_bridge]\n"
        "enabled = false\n"
        "port = 19660\n"
        "token = \"\"\n");
    CHECK(empty_quoted.ok);
    CHECK(!empty_quoted.config.dev_bridge_enabled);
    CHECK(empty_quoted.config.dev_bridge_token.empty());

    const auto bad_bind = vise::core::parse_core_config(
        "[dev_bridge]\n"
        "bind = 0.0.0.0\n");
    CHECK(!bad_bind.ok);

    const auto bad_port = vise::core::parse_core_config(
        "[dev_bridge]\n"
        "port = 0\n");
    CHECK(!bad_port.ok);
    CHECK(bad_port.config.dev_bridge_port == 19660u);

#ifdef _WIN32
    SetEnvironmentVariableA("VISE_DEV_BRIDGE", "1");
    SetEnvironmentVariableA("VISE_DEV_BRIDGE_PORT", "20456");
    SetEnvironmentVariableA("VISE_DEV_BRIDGE_TOKEN", "env-token-99");
    vise::core::CoreConfig env_cfg{};
    vise::core::apply_dev_bridge_env_overrides(env_cfg);
    SetEnvironmentVariableA("VISE_DEV_BRIDGE", nullptr);
    SetEnvironmentVariableA("VISE_DEV_BRIDGE_PORT", nullptr);
    SetEnvironmentVariableA("VISE_DEV_BRIDGE_TOKEN", nullptr);
    CHECK(env_cfg.dev_bridge_enabled);
    CHECK(env_cfg.dev_bridge_port == 20456u);
    CHECK(env_cfg.dev_bridge_token == "env-token-99");
#endif
    return true;
}

bool test_checksums_and_png_encoder()
{
    const char* crc_vec = "123456789";
    CHECK(vise::core::png_crc32(reinterpret_cast<const uint8_t*>(crc_vec), 9u) == 0xCBF43926u);

    const char* adler_vec = "Wikipedia";
    CHECK(vise::core::zlib_adler32(reinterpret_cast<const uint8_t*>(adler_vec), 9u) == 0x11E60398u);

    // Test multiple image dimensions & content patterns (solid, gradient, checkerboard, pseudo-random > 65KB).
    struct Case {
        uint32_t w;
        uint32_t h;
        int mode;
    };
    const Case cases[] = {
        {1u, 1u, 0},
        {7u, 5u, 1},
        {64u, 48u, 2},
        {260u, 140u, 3}, // > 65535 bytes raw (tests multi-block / large LZ77 + fallback)
    };

    for (const auto& c : cases) {
        std::vector<uint8_t> rgba(static_cast<std::size_t>(c.w) * c.h * 4u);
        uint32_t rng = 0x12345678u;
        for (uint32_t y = 0u; y < c.h; ++y) {
            for (uint32_t x = 0u; x < c.w; ++x) {
                const std::size_t off = (static_cast<std::size_t>(y) * c.w + x) * 4u;
                if (c.mode == 0) {
                    rgba[off + 0u] = 42u;
                    rgba[off + 1u] = 128u;
                    rgba[off + 2u] = 240u;
                } else if (c.mode == 1) {
                    rgba[off + 0u] = static_cast<uint8_t>((x * 37u) & 0xFFu);
                    rgba[off + 1u] = static_cast<uint8_t>((y * 53u) & 0xFFu);
                    rgba[off + 2u] = static_cast<uint8_t>(((x + y) * 19u) & 0xFFu);
                } else if (c.mode == 2) {
                    const bool chk = (((x / 4u) + (y / 4u)) & 1u) != 0u;
                    rgba[off + 0u] = chk ? 220u : 25u;
                    rgba[off + 1u] = static_cast<uint8_t>((x * 4u) & 0xFFu);
                    rgba[off + 2u] = static_cast<uint8_t>((y * 5u) & 0xFFu);
                } else {
                    rng = rng * 1664525u + 1013904223u;
                    rgba[off + 0u] = static_cast<uint8_t>(rng >> 24u);
                    rng = rng * 1664525u + 1013904223u;
                    rgba[off + 1u] = static_cast<uint8_t>(rng >> 24u);
                    rng = rng * 1664525u + 1013904223u;
                    rgba[off + 2u] = static_cast<uint8_t>(rng >> 24u);
                }
                rgba[off + 3u] = 255u;
            }
        }

        std::vector<uint8_t> png;
        CHECK(vise::core::encode_png_rgba8(rgba.data(), c.w, c.h, png));
        CHECK(verify_png_structure_and_checksums(png, c.w, c.h));
#ifdef _WIN32
        CHECK(verify_png_pixels_with_wic(png, c.w, c.h, rgba));
#endif
    }

    // Base64 sanity check ("VISE" -> "VklTRQ==")
    const uint8_t sample[4] = {'V', 'I', 'S', 'E'};
    CHECK(vise::core::base64_encode(sample, 4u) == "VklTRQ==");
    return true;
}

bool test_pixel_conversion_and_downscale()
{
    // BGRA8 with 256-byte row pitch (2x2 image)
    std::vector<uint8_t> bgra(256u * 2u, 0u);
    // (0,0) -> B=10, G=20, R=30, A=0
    bgra[0] = 10u; bgra[1] = 20u; bgra[2] = 30u; bgra[3] = 0u;
    // (1,0) -> B=40, G=50, R=60, A=128
    bgra[4] = 40u; bgra[5] = 50u; bgra[6] = 60u; bgra[7] = 128u;
    // (0,1)
    bgra[256] = 70u; bgra[257] = 80u; bgra[258] = 90u; bgra[259] = 255u;
    // (1,1)
    bgra[260] = 100u; bgra[261] = 110u; bgra[262] = 120u; bgra[263] = 12u;

    std::vector<uint8_t> rgba;
    CHECK(vise::core::convert_dxgi_rows_to_rgba8(
        bgra.data(), bgra.size(), 2u, 2u, 256u,
        vise::core::DevBridgePixelFormat::bgra8_unorm, rgba));
    CHECK(rgba.size() == 16u);
    CHECK(rgba[0] == 30u && rgba[1] == 20u && rgba[2] == 10u && rgba[3] == 255u);
    CHECK(rgba[12] == 120u && rgba[13] == 110u && rgba[14] == 100u && rgba[15] == 255u);

    // R10G10B10A2_UNORM (1x1: R=1023, G=512, B=0, A=3)
    const uint32_t packed = 1023u | (512u << 10u) | (0u << 20u) | (3u << 30u);
    uint8_t r10_buf[4]{};
    std::memcpy(r10_buf, &packed, 4u);
    CHECK(vise::core::convert_dxgi_rows_to_rgba8(
        r10_buf, sizeof(r10_buf), 1u, 1u, 4u,
        vise::core::DevBridgePixelFormat::r10g10b10a2_unorm, rgba));
    CHECK(rgba.size() == 4u);
    CHECK(rgba[0] == 255u && rgba[1] == 128u && rgba[2] == 0u && rgba[3] == 255u);

    // Downscale 8x4 -> max_width=4 -> 4x2 solid color preservation
    std::vector<uint8_t> src(8u * 4u * 4u);
    for (std::size_t i = 0u; i < 8u * 4u; ++i) {
        src[i * 4u + 0u] = 100u;
        src[i * 4u + 1u] = 150u;
        src[i * 4u + 2u] = 200u;
        src[i * 4u + 3u] = 255u;
    }
    std::vector<uint8_t> dst;
    uint32_t out_w = 0u;
    uint32_t out_h = 0u;
    CHECK(vise::core::downscale_rgba8(src.data(), 8u, 4u, 4u, dst, out_w, out_h));
    CHECK(out_w == 4u && out_h == 2u && dst.size() == 4u * 2u * 4u);
    CHECK(dst[0] == 100u && dst[1] == 150u && dst[2] == 200u && dst[3] == 255u);
    return true;
}

// Mock Luau C ABI state for offline HTTP server tests.
struct MockLuauState {
    std::string last_code;
    uint32_t last_timeout_ms = 0u;
    int eval_calls = 0;
    int reload_calls = 0;
    bool force_large_response = false;
};

MockLuauState* g_mock_luau = nullptr;
std::atomic<int> g_menu_action_status{VISE_OK};

vise_status_t VISE_CALL mock_menu_dev_action(const char* kind, const char* key)
{
    (void)kind;
    (void)key;
    return static_cast<vise_status_t>(g_menu_action_status.load());
}

vise_status_t VISE_CALL mock_luau_list_scripts(char* out_json, size_t out_cap, size_t* out_len)
{
    static constexpr std::string_view kResp =
        "{\"ok\":true,\"scripts\":[{\"name\":\"demo.luau\",\"path\":\"scripts/demo.luau\",\"active\":true,\"last_error\":\"\",\"memory_bytes\":4096}]}";
    if (out_len)
        *out_len = kResp.size() + 1u;
    if (!out_json || out_cap < kResp.size() + 1u)
        return VISE_ERR_OUT_OF_MEMORY;
    std::memcpy(out_json, kResp.data(), kResp.size());
    out_json[kResp.size()] = '\0';
    return VISE_OK;
}

vise_status_t VISE_CALL mock_luau_reload(char* out_json, size_t out_cap, size_t* out_len)
{
    if (g_mock_luau)
        ++g_mock_luau->reload_calls;
    static constexpr std::string_view kResp =
        "{\"ok\":true,\"reloaded\":2,\"message\":\"reloaded 2 scripts\"}";
    if (out_len)
        *out_len = kResp.size() + 1u;
    if (!out_json || out_cap < kResp.size() + 1u)
        return VISE_ERR_OUT_OF_MEMORY;
    std::memcpy(out_json, kResp.data(), kResp.size());
    out_json[kResp.size()] = '\0';
    return VISE_OK;
}

vise_status_t VISE_CALL mock_luau_eval(const char* code,
                                       size_t code_len,
                                       uint32_t timeout_ms,
                                       char* out_json,
                                       size_t out_cap,
                                       size_t* out_len)
{
    if (g_mock_luau) {
        ++g_mock_luau->eval_calls;
        g_mock_luau->last_code.assign(code ? code : "", code_len);
        g_mock_luau->last_timeout_ms = timeout_ms;
    }

    std::string resp;
    if (g_mock_luau && g_mock_luau->force_large_response) {
        // > 64 KiB payload to verify VISE_ERR_OUT_OF_MEMORY buffer growth + retry once.
        resp = "{\"ok\":true,\"result\":\"";
        resp.append(75000u, 'A');
        resp += "\",\"prints\":[],\"error\":\"\",\"elapsed_ms\":1}";
    } else {
        resp = "{\"ok\":true,\"result\":42,\"prints\":[\"hello\"],\"error\":\"\",\"elapsed_ms\":2}";
    }

    if (out_len)
        *out_len = resp.size() + 1u;
    if (!out_json || out_cap < resp.size() + 1u)
        return VISE_ERR_OUT_OF_MEMORY;
    std::memcpy(out_json, resp.data(), resp.size());
    out_json[resp.size()] = '\0';
    return VISE_OK;
}

bool test_loopback_rejection_and_http_endpoints()
{
    // 1. Reject non-loopback bind addresses unconditionally.
    CHECK(vise::core::is_loopback_bind_address("127.0.0.1"));
    CHECK(!vise::core::is_loopback_bind_address("0.0.0.0"));
    CHECK(!vise::core::is_loopback_bind_address("::"));
    CHECK(!vise::core::is_loopback_bind_address("localhost"));
    CHECK(!vise::core::is_loopback_bind_address(""));

    {
        vise::core::DevBridge rejected{};
        vise::core::DevBridgeConfig bad_cfg{};
        bad_cfg.enabled = true;
        bad_cfg.bind_address = "0.0.0.0";
        bad_cfg.port = 0u;
        std::string err;
        CHECK(!rejected.start(bad_cfg, {}, &err));
        CHECK(!err.empty());
        CHECK(!rejected.running());
    }

    // 2. Spin up full loopback server on ephemeral port with mock providers.
    vise::core::LogHistory logs{};
    logs.append(VISE_LOG_DEBUG, "debug line 1");
    logs.append(VISE_LOG_INFO, "boot ok");
    logs.append(VISE_LOG_WARN, "mild warning");
    logs.append(VISE_LOG_ERROR, "boom \"quoted\"");

    vise::PerfBudgetTracker perf{};
    perf.record("vise-luau", 1200u);
    perf.record("vise-menu", 5000u);
    perf.end_frame();

    MockLuauState mock_luau{};
    g_mock_luau = &mock_luau;
    std::atomic<bool> luau_available{false};
    std::atomic<bool> screenshot_available{false};
    std::atomic<bool> menu_action_available{false};

    vise::core::DevBridge bridge{};
    vise::core::DevBridgeConfig cfg{};
    cfg.enabled = true;
    cfg.bind_address = "127.0.0.1";
    cfg.port = 0u;

    vise::core::DevBridgeCallbacks cb{};
    cb.log_history = &logs;
    cb.lookup_log_timestamp_ms = [](uint64_t seq) { return 1700000000000ull + seq * 10ull; };
    cb.get_health = [&]() {
        vise::core::DevBridgeHealth h{};
        h.vise_version = "0.7.1";
        h.build = "1.0.2.1";
        h.uptime_ms = 5432u;
        h.tick_count = 321u;
        h.fps = 59.94;
        h.game_thread_ready = true;
        h.overlay_installed = screenshot_available.load();
        h.luau_eval_ready = luau_available.load();
        h.plugin_count = 2u;
        return h;
    };
    cb.get_perf = [&]() { return perf.snapshot(); };
    cb.get_plugins = []() {
        return std::vector<vise::core::DevBridgePluginInfo>{
            {"vise-luau.asi", "0.7.1", true},
            {"vise-menu.asi", "0.7.1", true},
        };
    };
    cb.get_luau_list_scripts = [&]() -> vise_luau_dev_list_scripts_fn {
        return luau_available.load() ? &mock_luau_list_scripts : nullptr;
    };
    cb.get_luau_reload = [&]() -> vise_luau_dev_reload_fn {
        return luau_available.load() ? &mock_luau_reload : nullptr;
    };
    cb.get_luau_eval = [&]() -> vise_luau_dev_eval_fn {
        return luau_available.load() ? &mock_luau_eval : nullptr;
    };
    cb.get_menu_action = [&]() -> vise_menu_dev_action_fn {
        return menu_action_available.load() ? &mock_menu_dev_action : nullptr;
    };
    cb.capture_screenshot = [&](uint32_t) {
        vise::core::DevBridgeScreenshot s{};
        if (!screenshot_available.load()) {
            s.ok = false;
            s.error = "overlay not active";
            return s;
        }
        s.ok = true;
        s.width = 16u;
        s.height = 12u;
        s.rgba.resize(16u * 12u * 4u);
        for (uint32_t y = 0u; y < 12u; ++y) {
            for (uint32_t x = 0u; x < 16u; ++x) {
                const std::size_t off = (static_cast<std::size_t>(y) * 16u + x) * 4u;
                s.rgba[off + 0u] = static_cast<uint8_t>(x * 16u);
                s.rgba[off + 1u] = static_cast<uint8_t>(y * 20u);
                s.rgba[off + 2u] = 180u;
                s.rgba[off + 3u] = 255u;
            }
        }
        return s;
    };

    std::string start_err;
    CHECK(bridge.start(cfg, std::move(cb), &start_err));
    CHECK(bridge.running());
    const uint16_t port = bridge.bound_port();
    CHECK(port != 0u);

    // GET /v1/health
    {
        const auto r = http_request(port, "GET", "/v1/health");
        CHECK(r.connected && r.status == 200);
        const std::string body = r.body_str();
        CHECK(body.find("\"ok\":true") != std::string::npos);
        CHECK(body.find("\"vise_version\":\"0.7.1\"") != std::string::npos);
        CHECK(body.find("\"build\":\"1.0.2.1\"") != std::string::npos);
        CHECK(body.find("\"tick_count\":321") != std::string::npos);
        CHECK(body.find("\"fps\":59.94") != std::string::npos);
        CHECK(body.find("\"game_thread_ready\":true") != std::string::npos);
        CHECK(body.find("\"plugin_count\":2") != std::string::npos);
    }

    // GET /v1/logs with level filter and since cursor
    {
        const auto r = http_request(port, "GET", "/v1/logs?since=0&level=warn&limit=200");
        CHECK(r.connected && r.status == 200);
        const std::string body = r.body_str();
        CHECK(body.find("\"next_seq\":4") != std::string::npos);
        CHECK(body.find("debug line 1") == std::string::npos);
        CHECK(body.find("boot ok") == std::string::npos);
        CHECK(body.find("\"level\":\"warn\"") != std::string::npos);
        CHECK(body.find("\"message\":\"mild warning\"") != std::string::npos);
        CHECK(body.find("\"message\":\"boom \\\"quoted\\\"\"") != std::string::npos);
        CHECK(body.find("\"timestamp_ms\":1700000000030") != std::string::npos);

        const auto empty_poll = http_request(port, "GET", "/v1/logs?since=4&level=trace&limit=50");
        CHECK(empty_poll.connected && empty_poll.status == 200);
        CHECK(empty_poll.body_str().find("\"entries\":[]") != std::string::npos);
    }

    // GET /v1/perf
    {
        const auto r = http_request(port, "GET", "/v1/perf");
        CHECK(r.connected && r.status == 200);
        const std::string body = r.body_str();
        CHECK(body.find("\"frames\":1") != std::string::npos);
        CHECK(body.find("\"last_frame_us\":6200") != std::string::npos);
        CHECK(body.find("\"frame_hitch_count\":1") != std::string::npos);
        CHECK(body.find("\"name\":\"vise-luau\"") != std::string::npos);
        CHECK(body.find("\"name\":\"vise-menu\"") != std::string::npos);
    }

    // GET /v1/plugins
    {
        const auto r = http_request(port, "GET", "/v1/plugins");
        CHECK(r.connected && r.status == 200);
        const std::string body = r.body_str();
        CHECK(body.find("\"name\":\"vise-luau.asi\"") != std::string::npos);
        CHECK(body.find("\"version\":\"0.7.1\"") != std::string::npos);
        CHECK(body.find("\"loaded\":true") != std::string::npos);
    }

    // 503 when Luau / screenshot unavailable
    {
        CHECK(http_request(port, "GET", "/v1/scripts").status == 503);
        CHECK(http_request(port, "POST", "/v1/reload").status == 503);
        CHECK(http_request(port, "POST", "/v1/eval", "{\"code\":\"1+1\"}").status == 503);
        CHECK(http_request(port, "GET", "/v1/screenshot").status == 503);
        CHECK(http_request(port, "POST", "/v1/menu/action", "{\"action\":\"toggle\"}").status == 503);
    }

    // Enable Luau + screenshot mocks
    luau_available.store(true);
    screenshot_available.store(true);

    // GET /v1/scripts & POST /v1/reload
    {
        const auto sc = http_request(port, "GET", "/v1/scripts");
        CHECK(sc.status == 200);
        CHECK(sc.body_str().find("\"demo.luau\"") != std::string::npos);

        const auto rl = http_request(port, "POST", "/v1/reload");
        CHECK(rl.status == 200);
        CHECK(rl.body_str().find("\"reloaded\":2") != std::string::npos);
        CHECK(mock_luau.reload_calls == 1);
    }

    // POST /v1/eval (normal + JSON unescaping + invalid JSON + >64KB buffer-too-small retry)
    {
        const auto ev = http_request(port, "POST", "/v1/eval",
                                     "{\"code\":\"print(\\\"hi\\\")\\nreturn 42\",\"timeout_ms\":1500}");
        CHECK(ev.status == 200);
        CHECK(ev.body_str().find("\"result\":42") != std::string::npos);
        CHECK(mock_luau.last_code == "print(\"hi\")\nreturn 42");
        CHECK(mock_luau.last_timeout_ms == 1500u);

        CHECK(http_request(port, "POST", "/v1/eval", "{\"timeout_ms\":500}").status == 400);
        CHECK(http_request(port, "POST", "/v1/eval", "not json").status == 400);

        mock_luau.force_large_response = true;
        const int before = mock_luau.eval_calls;
        const auto big = http_request(port, "POST", "/v1/eval", "{\"code\":\"big()\"}");
        mock_luau.force_large_response = false;
        CHECK(big.status == 200);
        CHECK(mock_luau.eval_calls == before + 2); // initial + 1 retry after growth
        CHECK(big.body.size() > 75000u);
    }

    // GET /v1/screenshot (PNG binary with X-Vise-Width/Height + downscale, and JSON base64)
    {
        const auto png_res = http_request(port, "GET", "/v1/screenshot?max_width=8&format=png");
        CHECK(png_res.status == 200);
        CHECK(png_res.header("content-type") == "image/png");
        CHECK(png_res.header("x-vise-width") == "8");
        CHECK(png_res.header("x-vise-height") == "6");
        CHECK(verify_png_structure_and_checksums(png_res.body, 8u, 6u));

        const auto json_res = http_request(port, "GET", "/v1/screenshot?max_width=8&format=json");
        CHECK(json_res.status == 200);
        const std::string jbody = json_res.body_str();
        CHECK(jbody.find("\"ok\":true") != std::string::npos);
        CHECK(jbody.find("\"width\":8") != std::string::npos);
        CHECK(jbody.find("\"height\":6") != std::string::npos);
        CHECK(jbody.find("\"format\":\"png\"") != std::string::npos);
        // Base64 of PNG signature \x89PNG\r\n\x1a\n always begins with "iVBORw0KGgo"
        CHECK(jbody.find("\"base64\":\"iVBORw0KGgo") != std::string::npos);
    }

    // POST /v1/menu/action
    {
        menu_action_available.store(true);
        g_menu_action_status.store(VISE_OK);
        const auto ok = http_request(port, "POST", "/v1/menu/action",
                                     "{\"action\":\"toggle\"}");
        CHECK(ok.status == 200);
        CHECK(ok.body_str().find("\"queued\":true") != std::string::npos);

        CHECK(http_request(port, "POST", "/v1/menu/action", "not json").status == 400);
        CHECK(http_request(port, "POST", "/v1/menu/action", "{}").status == 400);
        CHECK(http_request(port, "POST", "/v1/menu/action", "{\"action\":\"\"}").status == 400);
        CHECK(http_request(port, "POST", "/v1/menu/action",
                           "{\"action\":\"open\\u0000\"}").status == 400);

        g_menu_action_status.store(VISE_ERR_OUT_OF_MEMORY);
        CHECK(http_request(port, "POST", "/v1/menu/action", "{\"action\":\"open\"}").status == 429);
        g_menu_action_status.store(VISE_OK);

        CHECK(http_request(port, "GET", "/v1/menu/action").status == 405);
        menu_action_available.store(false);
    }

    // 405 & 404
    CHECK(http_request(port, "POST", "/v1/health").status == 405);
    CHECK(http_request(port, "GET", "/v1/does_not_exist").status == 404);

    // Clean shutdown + idempotence
    bridge.stop();
    CHECK(!bridge.running());
    CHECK(bridge.bound_port() == 0u);
    bridge.stop();
    CHECK(!http_request(port, "GET", "/v1/health").connected);

    g_mock_luau = nullptr;
    return true;
}

bool test_bearer_auth_401()
{
    vise::core::DevBridge bridge{};
    vise::core::DevBridgeConfig cfg{};
    cfg.enabled = true;
    cfg.bind_address = "127.0.0.1";
    cfg.port = 0u;
    cfg.token = "super-secret-token-42";

    CHECK(bridge.start(cfg, {}));
    const uint16_t port = bridge.bound_port();
    CHECK(port != 0u);

    const auto no_auth = http_request(port, "GET", "/v1/health");
    CHECK(no_auth.connected && no_auth.status == 401);
    CHECK(no_auth.header("www-authenticate") == "Bearer");

    const auto wrong_auth = http_request(port, "GET", "/v1/health", {}, "Bearer wrong-token");
    CHECK(wrong_auth.connected && wrong_auth.status == 401);

    const auto ok_auth = http_request(port, "GET", "/v1/health", {}, "Bearer super-secret-token-42");
    CHECK(ok_auth.connected && ok_auth.status == 200);
    CHECK(ok_auth.body_str().find("\"ok\":true") != std::string::npos);

    bridge.stop();
    return true;
}

struct RawHttpResp { bool connected = false; int status = 0; };
RawHttpResp raw_http_send(uint16_t port, const std::string& raw)
{
    RawHttpResp resp{};
#ifdef _WIN32
    SOCKET sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock == INVALID_SOCKET)
        return resp;
#else
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0)
        return resp;
#endif
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (connect(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
#ifdef _WIN32
        closesocket(sock);
#else
        close(sock);
#endif
        return resp;
    }
    resp.connected = true;
    send(sock, raw.data(), static_cast<int>(raw.size()), 0);
    std::string buf;
    char chunk[1024];
    for (;;) {
        const int n = static_cast<int>(recv(sock, chunk, sizeof(chunk), 0));
        if (n <= 0)
            break;
        buf.append(chunk, static_cast<std::size_t>(n));
    }
#ifdef _WIN32
    closesocket(sock);
#else
    close(sock);
#endif
    const auto sp = buf.find(' ');
    if (sp != std::string::npos && sp + 4u <= buf.size()) {
        resp.status = std::atoi(buf.c_str() + sp + 1u);
    }
    return resp;
}

bool test_duplicate_content_length_and_early_auth()
{
    vise::core::DevBridge bridge{};
    vise::core::DevBridgeConfig cfg{};
    cfg.enabled = true;
    cfg.bind_address = "127.0.0.1";
    cfg.port = 0u;
    cfg.token = "early-auth-secret";

    CHECK(bridge.start(cfg, {}));
    const uint16_t port = bridge.bound_port();
    CHECK(port != 0u);

    // Duplicate Content-Length headers must be rejected with 400 Bad Request.
    const std::string dup_req =
        "POST /v1/health HTTP/1.1\r\n"
        "Host: 127.0.0.1\r\n"
        "Authorization: Bearer early-auth-secret\r\n"
        "Content-Length: 2\r\n"
        "Content-Length: 5\r\n"
        "\r\n{}";
    const auto dup_resp = raw_http_send(port, dup_req);
    CHECK(dup_resp.connected && dup_resp.status == 400);

    // Unauthenticated request claiming a huge body must return 401 before body read / 413.
    const std::string unauth_huge =
        "POST /v1/health HTTP/1.1\r\n"
        "Host: 127.0.0.1\r\n"
        "Content-Length: 9999999\r\n"
        "\r\n";
    const auto early_resp = raw_http_send(port, unauth_huge);
    CHECK(early_resp.connected && early_resp.status == 401);

    bridge.stop();
    return true;
}

} // namespace

int main()
{
#ifdef _WIN32
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
        return 1;
#endif

    const bool ok =
        test_config_and_env_overrides() &&
        test_checksums_and_png_encoder() &&
        test_pixel_conversion_and_downscale() &&
        test_loopback_rejection_and_http_endpoints() &&
        test_bearer_auth_401() &&
        test_duplicate_content_length_and_early_auth();

#ifdef _WIN32
    WSACleanup();
#endif

    if (!ok)
        return 1;
    std::puts("VISE DevBridge tests passed");
    return 0;
}
