#include "../src/opus_audio.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <span>
#include <string_view>
#include <vector>

namespace {

int g_failures = 0;

void check_impl(bool condition, const char* expr, int line)
{
    if (!condition) {
        std::fprintf(stderr, "FAIL [opus_audio_tests.cpp:%d]: %s\n", line, expr);
        ++g_failures;
    }
}

#define CHECK(expr) check_impl(static_cast<bool>(expr), #expr, __LINE__)

constexpr std::uint32_t kSerial = 0x56495345u;
constexpr std::uint64_t kNoGranule = std::numeric_limits<std::uint64_t>::max();

void push_u32(std::vector<std::uint8_t>& out, std::uint32_t v)
{
    out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 24) & 0xFFu));
}

void push_u64(std::vector<std::uint8_t>& out, std::uint64_t v)
{
    push_u32(out, static_cast<std::uint32_t>(v & 0xFFFFFFFFu));
    push_u32(out, static_cast<std::uint32_t>(v >> 32));
}

std::vector<std::uint8_t> make_ogg_page(std::uint8_t flags, std::uint64_t granule, std::uint32_t serial,
                                        std::uint32_t sequence, const std::vector<std::uint8_t>& lacing,
                                        const std::vector<std::uint8_t>& body)
{
    std::vector<std::uint8_t> page;
    page.reserve(27u + lacing.size() + body.size());
    page.insert(page.end(), {'O', 'g', 'g', 'S', 0u, flags});
    push_u64(page, granule);
    push_u32(page, serial);
    push_u32(page, sequence);
    push_u32(page, 0u); // CRC placeholder
    page.push_back(static_cast<std::uint8_t>(lacing.size()));
    page.insert(page.end(), lacing.begin(), lacing.end());
    page.insert(page.end(), body.begin(), body.end());
    const std::uint32_t crc = vise::luau::ogg_page_crc(page);
    page[22] = static_cast<std::uint8_t>(crc & 0xFFu);
    page[23] = static_cast<std::uint8_t>((crc >> 8) & 0xFFu);
    page[24] = static_cast<std::uint8_t>((crc >> 16) & 0xFFu);
    page[25] = static_cast<std::uint8_t>((crc >> 24) & 0xFFu);
    return page;
}

std::vector<std::uint8_t> make_opus_head(std::uint8_t channels = 1u, std::uint16_t pre_skip = 312u,
                                         std::int16_t gain_q8 = 0, std::uint8_t family = 0u,
                                         std::uint8_t version = 1u)
{
    const auto gain = static_cast<std::uint16_t>(gain_q8);
    return {'O',
            'p',
            'u',
            's',
            'H',
            'e',
            'a',
            'd',
            version,
            channels,
            static_cast<std::uint8_t>(pre_skip & 0xFFu),
            static_cast<std::uint8_t>(pre_skip >> 8),
            0x80u,
            0xBBu,
            0x00u,
            0x00u,
            static_cast<std::uint8_t>(gain & 0xFFu),
            static_cast<std::uint8_t>(gain >> 8),
            family};
}

std::vector<std::uint8_t> make_opus_tags(std::string_view vendor = "",
                                         const std::vector<std::string_view>& comments = {},
                                         std::size_t trailing_padding = 0u)
{
    std::vector<std::uint8_t> out = {'O', 'p', 'u', 's', 'T', 'a', 'g', 's'};
    push_u32(out, static_cast<std::uint32_t>(vendor.size()));
    out.insert(out.end(), vendor.begin(), vendor.end());
    push_u32(out, static_cast<std::uint32_t>(comments.size()));
    for (const std::string_view c : comments) {
        push_u32(out, static_cast<std::uint32_t>(c.size()));
        out.insert(out.end(), c.begin(), c.end());
    }
    out.insert(out.end(), trailing_padding, std::uint8_t{0u});
    return out;
}

std::vector<std::uint8_t> concat(std::initializer_list<std::vector<std::uint8_t>> pages)
{
    std::vector<std::uint8_t> out;
    for (const auto& p : pages)
        out.insert(out.end(), p.begin(), p.end());
    return out;
}

void test_opus_packet_padding_hardening()
{
    using vise::luau::opus_packet_samples;

    // Exact 254-byte padding via 0xFF, 0x00: 2 header + 2 padding-len + 254 padding = 258 bytes.
    std::vector<std::uint8_t> exact_pad(258u, std::uint8_t{0u});
    exact_pad[0] = 0x0Bu; // SILK 20 ms, code 3
    exact_pad[1] = 0x43u; // padding bit + 3 frames (CBR empty frames)
    exact_pad[2] = 0xFFu;
    exact_pad[3] = 0x00u;
    CHECK(opus_packet_samples(exact_pad) == 2880u);

    // One byte short of the 254-byte padding must fail.
    exact_pad.pop_back();
    CHECK(opus_packet_samples(exact_pad) == 0u);

    // Long crafted chain of 0xFF padding bytes must fail cleanly without overflow or long scan.
    std::vector<std::uint8_t> all_ff(4096u, std::uint8_t{0xFFu});
    all_ff[0] = 0x0Bu;
    all_ff[1] = 0x41u; // padding bit + 1 frame
    CHECK(opus_packet_samples(all_ff) == 0u);

    // VBR code 3 with padding and written frame lengths: exact fit vs 1 byte short.
    // 2 frames: 0x0B, 0xC2 (VBR + padding + 2 frames), pad=2, len0=1, frame0(1B), frame1(1B), pad(2B) = 8 bytes.
    const std::vector<std::uint8_t> vbr_pad_ok = {0x0Bu, 0xC2u, 0x02u, 0x01u, 0xAAu, 0xBBu, 0x00u, 0x00u};
    CHECK(opus_packet_samples(vbr_pad_ok) == 1920u);
    const std::vector<std::uint8_t> vbr_pad_short = {0x0Bu, 0xC2u, 0x02u, 0x01u, 0xAAu, 0x00u};
    CHECK(opus_packet_samples(vbr_pad_short) == 0u);

    // Code 3 with 48 frames at 2.5 ms (120 * 48 = 5760 = max_packet_samples) vs 49 frames (> 120 ms).
    const std::vector<std::uint8_t> max_48 = {0x83u, 0x30u}; // CELT 2.5 ms, code 3, 48 empty frames
    CHECK(opus_packet_samples(max_48) == 5760u);
    const std::vector<std::uint8_t> over_49 = {0x83u, 0x31u}; // 49 frames = 5880 > 5760
    CHECK(opus_packet_samples(over_49) == 0u);
}

void test_ogg_header_and_flags_hardening()
{
    using vise::luau::parse_ogg_opus;

    const std::vector<std::uint8_t> head = make_opus_head();
    const std::vector<std::uint8_t> tags = make_opus_tags("vise-test", {"TITLE=tone"});
    const std::vector<std::uint8_t> pkt = {0x08u}; // 20 ms SILK silent packet

    const auto head_page = make_ogg_page(0x02u, 0u, kSerial, 0u, {static_cast<std::uint8_t>(head.size())}, head);
    const auto tags_page = make_ogg_page(0x00u, 0u, kSerial, 1u, {static_cast<std::uint8_t>(tags.size())}, tags);
    const auto audio_eos = make_ogg_page(0x04u, 960u, kSerial, 2u, {1u}, pkt);

    // Baseline valid stream passes.
    const auto baseline = parse_ogg_opus(concat({head_page, tags_page, audio_eos}));
    CHECK(baseline.has_value());
    CHECK(baseline && baseline->samples == 960u - 312u);

    // Reserved Ogg page header flag bits (0x08, 0x10, 0x80) must be rejected.
    for (const std::uint8_t bad_bit : {std::uint8_t{0x08u}, std::uint8_t{0x10u}, std::uint8_t{0x80u}}) {
        const auto bad_head =
            make_ogg_page(static_cast<std::uint8_t>(0x02u | bad_bit), 0u, kSerial, 0u, {19u}, head);
        CHECK(!parse_ogg_opus(concat({bad_head, tags_page, audio_eos})));
        const auto bad_audio =
            make_ogg_page(static_cast<std::uint8_t>(0x04u | bad_bit), 960u, kSerial, 2u, {1u}, pkt);
        CHECK(!parse_ogg_opus(concat({head_page, tags_page, bad_audio})));
    }

    // OpusHead version 0 must be rejected (RFC 7845, section 5.1).
    const auto head_v0 = make_opus_head(1u, 312u, 0, 0u, 0u);
    CHECK(!parse_ogg_opus(concat({make_ogg_page(0x02u, 0u, kSerial, 0u, {19u}, head_v0), tags_page, audio_eos})));

    // OpusHead version 1 with trailing bytes (20 bytes for mapping family 0) must be rejected.
    std::vector<std::uint8_t> head_v1_extra = head;
    head_v1_extra.push_back(0u);
    CHECK(!parse_ogg_opus(
        concat({make_ogg_page(0x02u, 0u, kSerial, 0u, {20u}, head_v1_extra), tags_page, audio_eos})));

    // OpusHead minor version 2 with bounded extension (24 bytes) is accepted; oversized (256 bytes) is rejected.
    std::vector<std::uint8_t> head_v2_ok = make_opus_head(1u, 312u, 0, 0u, 2u);
    head_v2_ok.insert(head_v2_ok.end(), 5u, std::uint8_t{0u});
    CHECK(parse_ogg_opus(concat({make_ogg_page(0x02u, 0u, kSerial, 0u, {24u}, head_v2_ok), tags_page, audio_eos}))
              .has_value());

    std::vector<std::uint8_t> head_v2_huge = make_opus_head(1u, 312u, 0, 0u, 2u);
    head_v2_huge.resize(256u, std::uint8_t{0u});
    CHECK(!parse_ogg_opus(
        concat({make_ogg_page(0x02u, 0u, kSerial, 0u, {255u, 1u}, head_v2_huge), tags_page, audio_eos})));

    // OpusHead page with non-zero granule position must be rejected.
    const auto head_bad_granule = make_ogg_page(0x02u, 1u, kSerial, 0u, {19u}, head);
    CHECK(!parse_ogg_opus(concat({head_bad_granule, tags_page, audio_eos})));

    // OpusHead and OpusTags packed onto the same BOS page must be rejected (RFC 7845, section 3).
    std::vector<std::uint8_t> combined_body = head;
    combined_body.insert(combined_body.end(), tags.begin(), tags.end());
    const auto combined_bos = make_ogg_page(
        0x02u, 0u, kSerial, 0u, {static_cast<std::uint8_t>(head.size()), static_cast<std::uint8_t>(tags.size())},
        combined_body);
    CHECK(!parse_ogg_opus(concat({combined_bos, make_ogg_page(0x04u, 960u, kSerial, 1u, {1u}, pkt)})));

    // OpusHead spanning two pages must be rejected.
    std::vector<std::uint8_t> head_long = make_opus_head(1u, 312u, 0, 0u, 2u);
    head_long.resize(260u, std::uint8_t{0u});
    const auto head_p0 = make_ogg_page(0x02u, kNoGranule, kSerial, 0u, {255u},
                                       std::vector<std::uint8_t>(head_long.begin(), head_long.begin() + 255));
    const auto head_p1 = make_ogg_page(0x01u, 0u, kSerial, 1u, {5u},
                                       std::vector<std::uint8_t>(head_long.begin() + 255, head_long.end()));
    CHECK(!parse_ogg_opus(concat(
        {head_p0, head_p1, make_ogg_page(0x00u, 0u, kSerial, 2u, {static_cast<std::uint8_t>(tags.size())}, tags),
         make_ogg_page(0x04u, 960u, kSerial, 3u, {1u}, pkt)})));

    // Empty page between OpusHead and OpusTags must be rejected.
    const auto empty_p1 = make_ogg_page(0x00u, 0u, kSerial, 1u, {}, {});
    const auto tags_p2 = make_ogg_page(0x00u, 0u, kSerial, 2u, {static_cast<std::uint8_t>(tags.size())}, tags);
    const auto audio_p3 = make_ogg_page(0x04u, 960u, kSerial, 3u, {1u}, pkt);
    CHECK(!parse_ogg_opus(concat({head_page, empty_p1, tags_p2, audio_p3})));
}

void test_opus_tags_hardening()
{
    using vise::luau::parse_ogg_opus;

    const std::vector<std::uint8_t> head = make_opus_head();
    const std::vector<std::uint8_t> pkt = {0x08u};
    const auto head_page = make_ogg_page(0x02u, 0u, kSerial, 0u, {19u}, head);
    const auto audio_eos = make_ogg_page(0x04u, 960u, kSerial, 2u, {1u}, pkt);

    // Valid OpusTags with vendor, multiple comments, and trailing padding (RFC 7845, section 5.2.1).
    const auto rich_tags = make_opus_tags("libopus 1.4", {"ARTIST=VISE", "TITLE=Test"}, 12u);
    const auto rich_tags_page =
        make_ogg_page(0x00u, 0u, kSerial, 1u, {static_cast<std::uint8_t>(rich_tags.size())}, rich_tags);
    CHECK(parse_ogg_opus(concat({head_page, rich_tags_page, audio_eos})).has_value());

    // Truncated 8-byte "OpusTags" (missing vendor_length and comment_count) must be rejected.
    const std::vector<std::uint8_t> tags_8 = {'O', 'p', 'u', 's', 'T', 'a', 'g', 's'};
    CHECK(!parse_ogg_opus(concat({head_page, make_ogg_page(0x00u, 0u, kSerial, 1u, {8u}, tags_8), audio_eos})));

    // Truncated 12-byte "OpusTags" (missing comment_count) must be rejected.
    const std::vector<std::uint8_t> tags_12 = {'O', 'p', 'u', 's', 'T', 'a', 'g', 's', 0u, 0u, 0u, 0u};
    CHECK(!parse_ogg_opus(concat({head_page, make_ogg_page(0x00u, 0u, kSerial, 1u, {12u}, tags_12), audio_eos})));

    // Overflowing vendor_length (0xFFFFFFFF) must be rejected.
    const std::vector<std::uint8_t> bad_vendor = {
        'O', 'p', 'u', 's', 'T', 'a', 'g', 's', 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0u, 0u, 0u, 0u};
    CHECK(!parse_ogg_opus(concat({head_page, make_ogg_page(0x00u, 0u, kSerial, 1u, {16u}, bad_vendor), audio_eos})));

    // Overflowing comment_count (0xFFFFFFFF) must be rejected immediately without hanging.
    const std::vector<std::uint8_t> bad_count = {
        'O', 'p', 'u', 's', 'T', 'a', 'g', 's', 0u, 0u, 0u, 0u, 0xFFu, 0xFFu, 0xFFu, 0xFFu};
    CHECK(!parse_ogg_opus(concat({head_page, make_ogg_page(0x00u, 0u, kSerial, 1u, {16u}, bad_count), audio_eos})));

    // Comment length exceeding remaining bytes must be rejected.
    const std::vector<std::uint8_t> bad_comment_len = {
        'O', 'p', 'u', 's', 'T', 'a', 'g', 's', 0u, 0u, 0u, 0u, 1u, 0u, 0u, 0u, 5u, 0u, 0u, 0u, 'a', 'b'};
    CHECK(!parse_ogg_opus(concat({head_page, make_ogg_page(0x00u, 0u, kSerial, 1u, {22u}, bad_comment_len), audio_eos})));

    // OpusTags page with non-zero granule must be rejected.
    const auto minimal_tags = make_opus_tags();
    CHECK(!parse_ogg_opus(concat({head_page, make_ogg_page(0x00u, 960u, kSerial, 1u, {16u}, minimal_tags), audio_eos})));

    // OpusTags sharing a page with an audio packet must be rejected (RFC 7845, section 3).
    std::vector<std::uint8_t> tags_and_audio = minimal_tags;
    tags_and_audio.push_back(pkt[0]);
    CHECK(!parse_ogg_opus(concat({head_page, make_ogg_page(0x04u, 960u, kSerial, 1u, {16u, 1u}, tags_and_audio)})));

    // Multi-page OpusTags: valid when intermediate page has granule -1 and final page has granule 0.
    const auto long_tags = make_opus_tags("vise", {}, 300u); // 320 bytes
    const auto tags_part1 = make_ogg_page(0x00u, kNoGranule, kSerial, 1u, {255u},
                                          std::vector<std::uint8_t>(long_tags.begin(), long_tags.begin() + 255));
    const auto tags_part2 = make_ogg_page(0x01u, 0u, kSerial, 2u, {static_cast<std::uint8_t>(long_tags.size() - 255u)},
                                          std::vector<std::uint8_t>(long_tags.begin() + 255, long_tags.end()));
    const auto audio_p3 = make_ogg_page(0x04u, 960u, kSerial, 3u, {1u}, pkt);
    CHECK(parse_ogg_opus(concat({head_page, tags_part1, tags_part2, audio_p3})).has_value());

    // Multi-page OpusTags with non-(-1) granule on intermediate page must be rejected.
    const auto tags_part1_bad = make_ogg_page(0x00u, 0u, kSerial, 1u, {255u},
                                              std::vector<std::uint8_t>(long_tags.begin(), long_tags.begin() + 255));
    CHECK(!parse_ogg_opus(concat({head_page, tags_part1_bad, tags_part2, audio_p3})));
}

void test_granule_monotonicity_and_wraparound()
{
    using vise::luau::parse_ogg_opus;

    const std::vector<std::uint8_t> head = make_opus_head(1u, 312u);
    const std::vector<std::uint8_t> tags = make_opus_tags();
    const std::vector<std::uint8_t> pkt = {0x08u};
    const auto head_page = make_ogg_page(0x02u, 0u, kSerial, 0u, {19u}, head);
    const auto tags_page = make_ogg_page(0x00u, 0u, kSerial, 1u, {16u}, tags);

    // Decreasing granule on EOS page (1960 -> 1500) must be rejected.
    CHECK(!parse_ogg_opus(concat({
        head_page,
        tags_page,
        make_ogg_page(0x00u, 1960u, kSerial, 2u, {1u}, pkt),
        make_ogg_page(0x04u, 1500u, kSerial, 3u, {1u}, pkt),
    })));

    // Decreasing granule on intermediate page (1960 -> 1500 -> 3880) must be rejected.
    CHECK(!parse_ogg_opus(concat({
        head_page,
        tags_page,
        make_ogg_page(0x00u, 1960u, kSerial, 2u, {1u}, pkt),
        make_ogg_page(0x00u, 1500u, kSerial, 3u, {1u}, pkt),
        make_ogg_page(0x04u, 3880u, kSerial, 4u, {1u}, pkt),
    })));

    // Continuation page where no packet finishes must carry granule -1, not a concrete granule.
    std::vector<std::uint8_t> big_pkt(300u, std::uint8_t{0x00u});
    big_pkt[0] = 0x08u;
    const auto cont_bad = make_ogg_page(0x00u, 960u, kSerial, 2u, {255u},
                                        std::vector<std::uint8_t>(big_pkt.begin(), big_pkt.begin() + 255));
    const auto cont_end = make_ogg_page(0x05u, 960u, kSerial, 3u, {45u},
                                        std::vector<std::uint8_t>(big_pkt.begin() + 255, big_pkt.end()));
    CHECK(!parse_ogg_opus(concat({head_page, tags_page, cont_bad, cont_end})));

    // Cut stream with high granule positions near UINT64_MAX - 1 must not overflow.
    const std::uint64_t high_p1 = kNoGranule - 1000u;
    const std::uint64_t high_p2 = kNoGranule - 40u; // +960 samples
    const auto high_stream = parse_ogg_opus(concat({
        head_page,
        tags_page,
        make_ogg_page(0x00u, high_p1, kSerial, 2u, {1u}, pkt),
        make_ogg_page(0x04u, high_p2, kSerial, 3u, {1u}, pkt),
    }));
    CHECK(high_stream.has_value());
    CHECK(high_stream && high_stream->samples == 1920u - 312u);

    // 32-bit page sequence wraparound (0xFFFFFFFF -> 0 -> 1) is well-defined in Ogg.
    const auto wrapped = parse_ogg_opus(concat({
        make_ogg_page(0x02u, 0u, kSerial, 0xFFFFFFFFu, {19u}, head),
        make_ogg_page(0x00u, 0u, kSerial, 0u, {16u}, tags),
        make_ogg_page(0x04u, 960u, kSerial, 1u, {1u}, pkt),
    }));
    CHECK(wrapped.has_value());
    CHECK(wrapped && wrapped->samples == 960u - 312u);
}

void test_crc_edge_cases()
{
    using vise::luau::ogg_page_crc;

    CHECK(ogg_page_crc({}) == 0u);
    std::vector<std::uint8_t> page(30u, std::uint8_t{0x5Au});
    const std::uint32_t crc_zero = ogg_page_crc(page);
    // Changing bytes 22..25 (the checksum field itself) must not change ogg_page_crc().
    page[22] = 0x11u;
    page[23] = 0x22u;
    page[24] = 0x33u;
    page[25] = 0x44u;
    CHECK(ogg_page_crc(page) == crc_zero);
    // Changing any other byte must change the CRC.
    page[26] ^= 0x01u;
    CHECK(ogg_page_crc(page) != crc_zero);
}

} // namespace

int main()
{
    test_opus_packet_padding_hardening();
    test_ogg_header_and_flags_hardening();
    test_opus_tags_hardening();
    test_granule_monotonicity_and_wraparound();
    test_crc_edge_cases();
    if (g_failures != 0) {
        std::fprintf(stderr, "opus_audio_tests: %d check(s) failed\n", g_failures);
        return 1;
    }
    std::puts("opus_audio_tests: all hardening checks passed");
    return 0;
}
