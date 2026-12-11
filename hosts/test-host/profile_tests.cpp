#include <vise/profile.hpp>

#include "profile_fixture_config.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#if !defined(_WIN32)
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

using vise::core::PeIdentity;
using vise::core::Profile;
using vise::core::ProfileError;
using vise::core::ProfileMatchStatus;
using vise::core::inspect_pe_header;
using vise::core::is_json_schema_document;
using vise::core::load_profile_file;
using vise::core::load_profiles_from_directory;
using vise::core::match_profile;
using vise::core::parse_profile_json;

#define CHECK(...)                                                                \
    do {                                                                          \
        if (!(__VA_ARGS__)) {                                                     \
            std::fprintf(stderr, "%s:%d: %s\n", __func__, __LINE__, #__VA_ARGS__); \
            return false;                                                         \
        }                                                                         \
    } while (false)

void write_le16(std::vector<std::byte>& buffer, std::size_t offset, uint16_t value)
{
    buffer[offset] = static_cast<std::byte>(value & 0xFFu);
    buffer[offset + 1u] = static_cast<std::byte>((value >> 8u) & 0xFFu);
}

void write_le32(std::vector<std::byte>& buffer, std::size_t offset, uint32_t value)
{
    buffer[offset] = static_cast<std::byte>(value & 0xFFu);
    buffer[offset + 1u] = static_cast<std::byte>((value >> 8u) & 0xFFu);
    buffer[offset + 2u] = static_cast<std::byte>((value >> 16u) & 0xFFu);
    buffer[offset + 3u] = static_cast<std::byte>((value >> 24u) & 0xFFu);
}

std::vector<std::byte> make_synthetic_pe(uint16_t machine, uint16_t optional_magic,
                                         uint32_t coff_timestamp, uint32_t size_of_image,
                                         uint32_t pe_offset = 0x80u,
                                         uint16_t optional_header_size = 240u)
{
    const std::size_t total_size =
        static_cast<std::size_t>(pe_offset) + 4u + 20u + static_cast<std::size_t>(optional_header_size);
    std::vector<std::byte> bytes(total_size, std::byte{0});

    // DOS header magic "MZ" and e_lfanew at 0x3C.
    bytes[0] = static_cast<std::byte>('M');
    bytes[1] = static_cast<std::byte>('Z');
    write_le32(bytes, 0x3Cu, pe_offset);

    // PE signature "PE\0\0".
    bytes[pe_offset] = static_cast<std::byte>('P');
    bytes[pe_offset + 1u] = static_cast<std::byte>('E');
    bytes[pe_offset + 2u] = std::byte{0};
    bytes[pe_offset + 3u] = std::byte{0};

    // COFF header.
    const std::size_t coff_offset = static_cast<std::size_t>(pe_offset) + 4u;
    write_le16(bytes, coff_offset + 0u, machine);
    write_le32(bytes, coff_offset + 4u, coff_timestamp);
    write_le16(bytes, coff_offset + 16u, optional_header_size);

    // Optional header.
    const std::size_t optional_offset = coff_offset + 20u;
    write_le16(bytes, optional_offset + 0u, optional_magic);
    if (optional_header_size >= 60u)
        write_le32(bytes, optional_offset + 56u, size_of_image);

    return bytes;
}

bool test_load_sample_profile()
{
    const auto path = std::filesystem::path(sample_profile_path);
    const auto loaded = load_profile_file(path);
    CHECK(loaded.error == ProfileError::none);
    CHECK(loaded.message.empty());

    const Profile& p = loaded.profile;
    CHECK(p.schema == "vise.profile.v1");
    CHECK(p.build == "1.0.2.1");
    CHECK(p.executable == "game_scarlett_master.exe");
    CHECK(p.sha256 == "e95020b2fa4a721db3df59fdecf75621730ac559d8835252f6c3b658d5a08993");
    CHECK(p.pe_image_size == 184995840u);
    CHECK(p.coff_timestamp == 0x6AF783D4u);
    CHECK(p.identity_verified);
    CHECK(!p.integration_verified);
    CHECK(!p.adapter.has_value());
    CHECK(p.approved_runner_builds.empty());
    CHECK(p.capabilities.empty());
    CHECK(p.notes.empty());
    CHECK(p.script_tick.has_value());
    CHECK(p.script_tick->rva == 0x03DE2550u);
    CHECK(p.script_tick->patch_len == 19u);
    const std::vector<uint8_t> expected_prologue = {
        0x41u, 0x57u, 0x41u, 0x56u, 0x41u, 0x55u, 0x41u, 0x54u, 0x56u, 0x57u,
        0x55u, 0x53u, 0x48u, 0x81u, 0xECu, 0xD8u, 0x04u, 0x00u, 0x00u,
    };
    CHECK(p.script_tick->prologue == expected_prologue);
    CHECK(p.script_context.has_value());
    CHECK(p.script_context->rva == 0u);
    CHECK(p.script_context->prologue.empty());
    CHECK(p.script_context->locate.size() == 1u);
    CHECK(p.script_context->locate[0].name == "function");
    CHECK(p.hud_hint.has_value());
    CHECK(p.hud_hint->native_lock == 0u);
    CHECK(p.hud_hint->code_checks.empty());
    CHECK(p.hud_hint->locate.size() == 18u);
    CHECK(p.hud_hint->locate.front().name == "builder");
    CHECK(p.hud_hint->locate.back().name == "set_string");
    CHECK(p.interaction_text.has_value());
    CHECK(p.interaction_text->set_text == 0u);
    CHECK(p.interaction_text->locate.size() == 6u);
    CHECK(p.interaction_text->locate.front().name == "set_text");
    CHECK(p.interaction_text->locate.back().name == "unlock");
    CHECK(p.text_labels.has_value());
    CHECK(p.text_labels->find_entry == 0u);
    CHECK(p.text_labels->locate.size() == 7u);
    CHECK(p.text_labels->locate.front().name == "exists");
    CHECK(p.text_labels->locate.back().name == "get_words");
    CHECK(p.text_messages.has_value());
    CHECK(p.text_messages->new_array == 0u);
    CHECK(p.text_messages->locate.size() == 16u);
    CHECK(p.text_messages->locate.front().name == "array_of");
    CHECK(p.text_messages->locate.back().name == "tables");
    CHECK(p.outfit_collections.has_value());
    CHECK(p.outfit_collections->request == 0u);
    CHECK(p.outfit_collections->locate.size() == 1u);
    CHECK(p.outfit_collections->locate.front().name == "request");
    CHECK(p.vehicle_create.has_value());
    CHECK(p.vehicle_create->submit == 0u);
    CHECK(p.vehicle_create->locate.size() == 1u);
    CHECK(p.vehicle_create->locate.front().name == "submit");
    CHECK(p.timecycle_vars.has_value());
    CHECK(p.timecycle_vars->update == 0u);
    CHECK(p.timecycle_vars->update_move_len == 6u);
    CHECK(p.timecycle_vars->locate.size() == 7u);
    CHECK(p.timecycle_vars->locate.front().name == "update");
    CHECK(p.timecycle_vars->locate.back().name == "name_count");
    CHECK(p.game_watchdog.has_value());
    CHECK(p.game_watchdog->quit_flag == 0u);
    CHECK(p.game_watchdog->locate.size() == 2u);
    CHECK(p.game_watchdog->locate.front().name == "quit_check");
    CHECK(p.game_watchdog->locate.back().name == "quit_flag");
    CHECK(p.game_watchdog->locate.back().from == "quit_check");
    CHECK(p.game_watchdog->locate.back().rel32 == 2u);
    CHECK(p.native_watch.empty());

    const auto missing = load_profile_file(path.parent_path() / "does-not-exist-profile.json");
    CHECK(missing.error == ProfileError::io_error);
    CHECK(!missing.message.empty());

    const auto directory = load_profile_file(path.parent_path());
    CHECK(directory.error == ProfileError::io_error);
    return true;
}

bool test_parse_full_optional_fields()
{
    constexpr std::string_view full_json = R"json({
        "schema": "vise.profile.v1",
        "build": "2.0.0.0",
        "executable": "game_test.exe",
        "sha256": "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
        "pe_image_size": 4096,
        "coff_timestamp": "0x0000123a",
        "validation": {
            "identity": "unverified",
            "integration": "verified"
        },
        "host": {
            "adapter": "offline-adapter",
            "approved_runner_builds": ["runner-1", "runner-2"]
        },
        "capabilities": ["script_tick", "overlay"],
        "notes": "line1\n\"quoted\" \u0041"
    })json";

    const auto parsed = parse_profile_json(full_json);
    CHECK(parsed.error == ProfileError::none);
    CHECK(parsed.profile.build == "2.0.0.0");
    CHECK(parsed.profile.executable == "game_test.exe");
    CHECK(parsed.profile.pe_image_size == 4096u);
    CHECK(parsed.profile.coff_timestamp == 0x123Au);
    CHECK(!parsed.profile.identity_verified);
    CHECK(parsed.profile.integration_verified);
    CHECK(parsed.profile.adapter.has_value());
    CHECK(*parsed.profile.adapter == "offline-adapter");
    CHECK(parsed.profile.approved_runner_builds.size() == 2u);
    CHECK(parsed.profile.approved_runner_builds[0] == "runner-1");
    CHECK(parsed.profile.approved_runner_builds[1] == "runner-2");
    CHECK(parsed.profile.capabilities.size() == 2u);
    CHECK(parsed.profile.capabilities[0] == "script_tick");
    CHECK(parsed.profile.capabilities[1] == "overlay");
    CHECK(parsed.profile.notes == "line1\n\"quoted\" A");
    CHECK(!parsed.profile.script_tick.has_value());

    // Empty hooks object is also valid and leaves script_tick unset.
    constexpr std::string_view empty_hooks_json = R"json({
        "schema": "vise.profile.v1",
        "build": "2.0.0.1",
        "executable": "game_test.exe",
        "sha256": "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
        "pe_image_size": 4096,
        "coff_timestamp": "0x0000123a",
        "validation": {"identity": "unverified", "integration": "not_verified"},
        "host": {"adapter": null, "approved_runner_builds": []},
        "capabilities": [],
        "hooks": {}
    })json";
    const auto empty_hooks = parse_profile_json(empty_hooks_json);
    CHECK(empty_hooks.error == ProfileError::none);
    CHECK(!empty_hooks.profile.script_tick.has_value());
    CHECK(!empty_hooks.profile.script_context.has_value());

    // hooks.script_context: rva plus 8 to 64 bytes of code to check.
    const auto with_context = [](std::string_view context_json) {
        std::string json = R"json({
            "schema": "vise.profile.v1",
            "build": "2.0.0.2",
            "executable": "game_test.exe",
            "sha256": "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
            "pe_image_size": 4096,
            "coff_timestamp": "0x0000123a",
            "validation": {"identity": "unverified", "integration": "not_verified"},
            "host": {"adapter": null, "approved_runner_builds": []},
            "capabilities": [],
            "hooks": {"script_context": )json";
        json += context_json;
        json += "}}";
        return parse_profile_json(json);
    };
    const auto context = with_context(R"({"rva": "0x00A54D90", "prologue": "56 48 83 EC 30 48 8D 74"})");
    CHECK(context.error == ProfileError::none);
    CHECK(context.profile.script_context.has_value());
    CHECK(context.profile.script_context->rva == 0x00A54D90u);
    CHECK(context.profile.script_context->prologue.size() == 8u);
    CHECK(context.profile.script_context->prologue[0] == 0x56u);
    CHECK(context.profile.script_context->prologue[7] == 0x74u);
    CHECK(!context.profile.script_tick.has_value());
    CHECK(with_context(R"({"rva": "0x10", "prologue": "56 48 83"})").error ==
          ProfileError::invalid_field);
    std::string max_prologue = "90";
    for (int i = 1; i < 64; ++i)
        max_prologue += " 90";
    CHECK(with_context(R"({"rva": "0x10", "prologue": ")" + max_prologue + R"("})").error ==
          ProfileError::none);
    CHECK(with_context(R"({"rva": "0x10", "prologue": ")" + max_prologue + R"( 90"})").error ==
          ProfileError::invalid_field);
    CHECK(with_context(R"({"rva": 0, "prologue": "56 48 83 EC 30 48 8D 74"})").error ==
          ProfileError::invalid_field);
    CHECK(with_context(R"({"prologue": "56 48 83 EC 30 48 8D 74"})").error ==
          ProfileError::missing_field);
    CHECK(with_context(R"({"rva": "0x10"})").error == ProfileError::missing_field);
    CHECK(with_context(R"({"rva": "0x10", "prologue": "56 48 83 EC 30 48 8D 74", "x": 1})").error ==
          ProfileError::unknown_field);
    CHECK(with_context(R"("0x10")").error == ProfileError::invalid_field);

    // hooks.hud_hint: all eleven addresses, and 1 to 16 code checks of 8 to
    // 256 bytes.
    CHECK(!empty_hooks.profile.hud_hint.has_value());
    const auto with_hint = [](std::string_view hint_json) {
        std::string json = R"json({
            "schema": "vise.profile.v1",
            "build": "2.0.0.4",
            "executable": "game_test.exe",
            "sha256": "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
            "pe_image_size": 4096,
            "coff_timestamp": "0x0000123a",
            "validation": {"identity": "unverified", "integration": "not_verified"},
            "host": {"adapter": null, "approved_runner_builds": []},
            "capabilities": [],
            "hooks": {"hud_hint": )json";
        json += hint_json;
        json += "}}";
        return parse_profile_json(json);
    };
    const std::string all_addresses =
        R"("native_lock": "0x10", "lock": "0x20", "unlock": "0x30", "message_manager": "0x40",
           "allocate": "0x50", "base_init": "0x60", "part_init": "0x70", "set_string": "0x80",
           "post": "0x90", "vtable": "0xA0", "vtable2": 176)";
    const std::string one_check = R"([{"rva": "0x20", "bytes": "41 57 41 56 56 57 55 53"}])";
    const auto hint_of = [&](const std::string& addresses, const std::string& checks) {
        return with_hint(R"({"addresses": {)" + addresses + R"(}, "code_checks": )" + checks + "}");
    };
    const auto good_hint = hint_of(all_addresses, one_check);
    CHECK(good_hint.error == ProfileError::none);
    CHECK(good_hint.profile.hud_hint.has_value());
    CHECK(good_hint.profile.hud_hint->native_lock == 0x10u);
    CHECK(good_hint.profile.hud_hint->message_manager == 0x40u);
    CHECK(good_hint.profile.hud_hint->post == 0x90u);
    CHECK(good_hint.profile.hud_hint->vtable2 == 176u);
    CHECK(good_hint.profile.hud_hint->code_checks.size() == 1u);
    CHECK(good_hint.profile.hud_hint->code_checks[0].rva == 0x20u);
    CHECK(good_hint.profile.hud_hint->code_checks[0].bytes.size() == 8u);
    CHECK(good_hint.profile.hud_hint->code_checks[0].bytes[7] == 0x53u);

    const std::string no_post =
        R"("native_lock": "0x10", "lock": "0x20", "unlock": "0x30", "message_manager": "0x40",
           "allocate": "0x50", "base_init": "0x60", "part_init": "0x70", "set_string": "0x80",
           "vtable": "0xA0", "vtable2": "0xB0")";
    CHECK(hint_of(no_post, one_check).error == ProfileError::missing_field);
    CHECK(hint_of(all_addresses + R"(, "extra": "0x10")", one_check).error ==
          ProfileError::unknown_field);
    CHECK(hint_of(no_post + R"(, "post": 0)", one_check).error == ProfileError::invalid_field);
    CHECK(hint_of(no_post + R"(, "post": "nine")", one_check).error ==
          ProfileError::invalid_field);
    CHECK(hint_of(all_addresses, "[]").error == ProfileError::invalid_field);
    CHECK(hint_of(all_addresses, R"([{"rva": "0x20", "bytes": "41 57 41 56 56 57 55"}])").error ==
          ProfileError::invalid_field);
    CHECK(hint_of(all_addresses, R"([{"rva": "0x20"}])").error == ProfileError::missing_field);
    CHECK(hint_of(all_addresses, R"([{"rva": 0, "bytes": "41 57 41 56 56 57 55 53"}])").error ==
          ProfileError::invalid_field);
    CHECK(hint_of(all_addresses,
                  R"([{"rva": "0x20", "bytes": "41 57 41 56 56 57 55 53", "x": 1}])")
              .error == ProfileError::unknown_field);
    CHECK(hint_of(all_addresses, R"(["41 57"])").error == ProfileError::invalid_field);
    {
        std::string seventeen = "[";
        for (int i = 0; i < 17; ++i) {
            if (i > 0)
                seventeen += ",";
            seventeen += R"({"rva": "0x20", "bytes": "41 57 41 56 56 57 55 53"})";
        }
        seventeen += "]";
        CHECK(hint_of(all_addresses, seventeen).error == ProfileError::invalid_field);
        std::string long_bytes = "00";
        for (int i = 1; i < 257; ++i)
            long_bytes += " 00";
        CHECK(hint_of(all_addresses, R"([{"rva": "0x20", "bytes": ")" + long_bytes + R"("}])").error ==
              ProfileError::invalid_field);
    }
    CHECK(with_hint(R"({"addresses": {}})").error == ProfileError::missing_field);
    CHECK(with_hint(R"({"code_checks": []})").error == ProfileError::missing_field);
    CHECK(with_hint(R"({"addresses": {}, "code_checks": [], "x": 1})").error ==
          ProfileError::unknown_field);
    CHECK(with_hint(R"([])").error == ProfileError::invalid_field);

    // `locate` code patterns (vise/code_locator.hpp) in place of fixed addresses.
    const auto located_context =
        with_context(R"({"locate": [{"name": "function", "scan": "56 48 83 EC ?? 48"}]})");
    CHECK(located_context.error == ProfileError::none);
    CHECK(located_context.profile.script_context.has_value());
    CHECK(located_context.profile.script_context->rva == 0u);
    CHECK(located_context.profile.script_context->locate.size() == 1u);
    CHECK(located_context.profile.script_context->locate[0].scan == "56 48 83 EC ?? 48");
    const auto chained = with_context(R"({"locate": [
        {"name": "a", "scan": "E8 ?? ?? ?? ?? C3"},
        {"name": "function", "scan": "E8 ?? ?? ?? ??", "refs": [{"rel32": 1, "to": "a"}]},
        {"name": "b", "from": "a", "rel32": "0x1", "expect": "C3"},
        {"name": "c", "from": "a", "offset": 5}]})");
    CHECK(chained.error == ProfileError::none);
    CHECK(chained.profile.script_context->locate.size() == 4u);
    CHECK(chained.profile.script_context->locate[1].refs[0].rel32 == 1u);
    CHECK(chained.profile.script_context->locate[1].refs[0].to == "a");
    CHECK(chained.profile.script_context->locate[1].refs[1].to.empty());
    CHECK(chained.profile.script_context->locate[2].from == "a");
    CHECK(chained.profile.script_context->locate[2].rel32 == 1u);
    CHECK(chained.profile.script_context->locate[2].expect == "C3");
    CHECK(chained.profile.script_context->locate[3].offset == 5u);
    CHECK(with_context(R"({"locate": [{"name": "other", "scan": "56 48"}]})").error ==
          ProfileError::missing_field);
    CHECK(with_context(R"({"locate": [{"name": "function", "scan": "56 48"}], "rva": "0x10"})")
              .error == ProfileError::unknown_field);
    CHECK(with_context(R"({"locate": []})").error == ProfileError::invalid_field);
    CHECK(with_context(R"({"locate": "56 48"})").error == ProfileError::invalid_field);
    CHECK(with_context(R"({"locate": ["56 48"]})").error == ProfileError::invalid_field);
    CHECK(with_context(R"({"locate": [{"name": "function", "scan": "5G"}]})").error ==
          ProfileError::invalid_field);
    CHECK(with_context(R"({"locate": [{"name": "function", "scan": "56", "x": 1}]})").error ==
          ProfileError::unknown_field);
    CHECK(with_context(R"({"locate": [{"name": "function", "from": "nowhere", "rel32": 1}]})")
              .error == ProfileError::invalid_field);
    CHECK(with_context(R"({"locate": [{"name": "function", "scan": "56", "refs": [{"rel32": 1}]}]})")
              .error == ProfileError::invalid_field);
    CHECK(with_context(R"({"locate": [{"name": "function", "scan": "56", "rel32": 0}]})").error ==
          ProfileError::invalid_field);
    CHECK(with_context(R"({"locate": [{"name": "function", "scan": ""}]})").error ==
          ProfileError::invalid_field);
    {
        std::string many = R"({"locate": [{"name": "function", "scan": "56"})";
        for (int i = 0; i < 32; ++i)
            many += R"(, {"name": "s)" + std::to_string(i) + R"(", "from": "function", "offset": 1})";
        many += "]}";
        CHECK(with_context(many).error == ProfileError::invalid_field);
    }

    const auto hint_steps = [](std::string_view skip) {
        std::string steps = R"({"name": "h", "scan": "56 48 83 EC"})";
        for (const char* field : {"native_lock", "lock", "unlock", "message_manager", "allocate",
                                  "base_init", "part_init", "set_string", "post", "vtable",
                                  "vtable2"}) {
            if (field != skip)
                steps += std::string(R"(, {"name": ")") + field + R"(", "from": "h", "rel32": 1})";
        }
        return steps;
    };
    const auto located_hint = with_hint(R"({"locate": [)" + hint_steps("") + "]}");
    CHECK(located_hint.error == ProfileError::none);
    CHECK(located_hint.profile.hud_hint.has_value());
    CHECK(located_hint.profile.hud_hint->locate.size() == 12u);
    CHECK(located_hint.profile.hud_hint->code_checks.empty());
    CHECK(located_hint.profile.hud_hint->post == 0u);
    CHECK(with_hint(R"({"locate": [)" + hint_steps("post") + "]}").error ==
          ProfileError::missing_field);
    CHECK(with_hint(R"({"locate": [)" + hint_steps("") + R"(], "code_checks": []})").error ==
          ProfileError::unknown_field);

    // hooks.interaction_text: code patterns only, a step for each of the four
    // address fields.
    CHECK(!empty_hooks.profile.interaction_text.has_value());
    const auto with_text = [](std::string_view text_json) {
        std::string json = R"json({
            "schema": "vise.profile.v1",
            "build": "2.0.0.4",
            "executable": "game_test.exe",
            "sha256": "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
            "pe_image_size": 4096,
            "coff_timestamp": "0x0000123a",
            "validation": {"identity": "unverified", "integration": "not_verified"},
            "host": {"adapter": null, "approved_runner_builds": []},
            "capabilities": [],
            "hooks": {"interaction_text": )json";
        json += text_json;
        json += "}}";
        return parse_profile_json(json);
    };
    const auto text_steps = [](std::string_view skip) {
        std::string steps = R"({"name": "h", "scan": "56 48 83 EC"})";
        for (const char* field : {"native_lock", "lock", "unlock", "set_text"}) {
            if (field != skip)
                steps += std::string(R"(, {"name": ")") + field + R"(", "from": "h", "rel32": 1})";
        }
        return steps;
    };
    const auto located_text = with_text(R"({"locate": [)" + text_steps("") + "]}");
    CHECK(located_text.error == ProfileError::none);
    CHECK(located_text.profile.interaction_text.has_value());
    CHECK(located_text.profile.interaction_text->locate.size() == 5u);
    CHECK(located_text.profile.interaction_text->set_text == 0u);
    CHECK(!located_text.profile.hud_hint.has_value());
    for (const char* field : {"native_lock", "lock", "unlock", "set_text"}) {
        CHECK(with_text(R"({"locate": [)" + text_steps(field) + "]}").error ==
              ProfileError::missing_field);
    }
    CHECK(with_text("{}").error == ProfileError::missing_field);
    CHECK(with_text(R"({"set_text": "0x10"})").error == ProfileError::unknown_field);
    CHECK(with_text(R"({"locate": [)" + text_steps("") + R"(], "code_checks": []})").error ==
          ProfileError::unknown_field);
    CHECK(with_text(R"({"locate": []})").error == ProfileError::invalid_field);
    CHECK(with_text(R"([1])").error == ProfileError::invalid_field);

    // hooks.text_labels: code patterns only, a step for each of the five
    // address fields.
    CHECK(!empty_hooks.profile.text_labels.has_value());
    const auto with_labels = [](std::string_view labels_json) {
        std::string json = R"json({
            "schema": "vise.profile.v1",
            "build": "2.0.0.4",
            "executable": "game_test.exe",
            "sha256": "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
            "pe_image_size": 4096,
            "coff_timestamp": "0x0000123a",
            "validation": {"identity": "unverified", "integration": "not_verified"},
            "host": {"adapter": null, "approved_runner_builds": []},
            "capabilities": [],
            "hooks": {"text_labels": )json";
        json += labels_json;
        json += "}}";
        return parse_profile_json(json);
    };
    const auto label_steps = [](std::string_view skip) {
        std::string steps = R"({"name": "h", "scan": "56 57 53 48"})";
        for (const char* field : {"text_lock", "lock", "unlock", "find_entry", "get_words"}) {
            if (field != skip)
                steps += std::string(R"(, {"name": ")") + field + R"(", "from": "h", "rel32": 1})";
        }
        return steps;
    };
    const auto located_labels = with_labels(R"({"locate": [)" + label_steps("") + "]}");
    CHECK(located_labels.error == ProfileError::none);
    CHECK(located_labels.profile.text_labels.has_value());
    CHECK(located_labels.profile.text_labels->locate.size() == 6u);
    CHECK(located_labels.profile.text_labels->find_entry == 0u);
    CHECK(!located_labels.profile.interaction_text.has_value());
    for (const char* field : {"text_lock", "lock", "unlock", "find_entry", "get_words"}) {
        CHECK(with_labels(R"({"locate": [)" + label_steps(field) + "]}").error ==
              ProfileError::missing_field);
    }
    CHECK(with_labels("{}").error == ProfileError::missing_field);
    CHECK(with_labels(R"({"find_entry": "0x10"})").error == ProfileError::unknown_field);
    CHECK(with_labels(R"({"locate": [)" + label_steps("") + R"(], "code_checks": []})").error ==
          ProfileError::unknown_field);
    CHECK(with_labels(R"({"locate": []})").error == ProfileError::invalid_field);
    CHECK(with_labels(R"([1])").error == ProfileError::invalid_field);

    // hooks.text_messages: code patterns only, a step for each of the twelve
    // address fields.
    CHECK(!empty_hooks.profile.text_messages.has_value());
    const auto with_messages = [](std::string_view messages_json) {
        std::string json = R"json({
            "schema": "vise.profile.v1",
            "build": "2.0.0.5",
            "executable": "game_test.exe",
            "sha256": "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
            "pe_image_size": 4096,
            "coff_timestamp": "0x0000123a",
            "validation": {"identity": "unverified", "integration": "not_verified"},
            "host": {"adapter": null, "approved_runner_builds": []},
            "capabilities": [],
            "hooks": {"text_messages": )json";
        json += messages_json;
        json += "}}";
        return parse_profile_json(json);
    };
    static constexpr const char* message_fields[] = {
        "tables",     "array_type", "heap_base", "young_base", "card_table", "heaps",
        "enter_heap", "leave_heap", "new_array", "lock_heap",  "unlock_heap", "new_object"};
    const auto message_steps = [](std::string_view skip) {
        std::string steps = R"({"name": "h", "scan": "56 57 53 48"})";
        for (const char* field : message_fields) {
            if (field != skip)
                steps += std::string(R"(, {"name": ")") + field + R"(", "from": "h", "rel32": 1})";
        }
        return steps;
    };
    const auto located_messages = with_messages(R"({"locate": [)" + message_steps("") + "]}");
    CHECK(located_messages.error == ProfileError::none);
    CHECK(located_messages.profile.text_messages.has_value());
    CHECK(located_messages.profile.text_messages->locate.size() == 13u);
    CHECK(located_messages.profile.text_messages->new_array == 0u);
    CHECK(!located_messages.profile.text_labels.has_value());
    for (const char* field : message_fields) {
        CHECK(with_messages(R"({"locate": [)" + message_steps(field) + "]}").error ==
              ProfileError::missing_field);
    }
    CHECK(with_messages("{}").error == ProfileError::missing_field);
    CHECK(with_messages(R"({"new_array": "0x10"})").error == ProfileError::unknown_field);
    CHECK(with_messages(R"({"locate": [)" + message_steps("") + R"(], "code_checks": []})").error ==
          ProfileError::unknown_field);
    CHECK(with_messages(R"({"locate": []})").error == ProfileError::invalid_field);
    CHECK(with_messages(R"([1])").error == ProfileError::invalid_field);

    // hooks.game_watchdog: code patterns only, with a step named quit_flag.
    CHECK(!empty_hooks.profile.game_watchdog.has_value());
    const auto with_watchdog = [](std::string_view watchdog_json) {
        std::string json = R"json({
            "schema": "vise.profile.v1",
            "build": "2.0.0.6",
            "executable": "game_test.exe",
            "sha256": "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
            "pe_image_size": 4096,
            "coff_timestamp": "0x0000123a",
            "validation": {"identity": "unverified", "integration": "not_verified"},
            "host": {"adapter": null, "approved_runner_builds": []},
            "capabilities": [],
            "hooks": {"game_watchdog": )json";
        json += watchdog_json;
        json += "}}";
        return parse_profile_json(json);
    };
    const std::string watchdog_steps =
        R"({"name": "check", "scan": "8A 05 ?? ?? ?? ?? A8 01"}, )"
        R"({"name": "quit_flag", "from": "check", "rel32": 2})";
    const auto located_watchdog = with_watchdog(R"({"locate": [)" + watchdog_steps + "]}");
    CHECK(located_watchdog.error == ProfileError::none);
    CHECK(located_watchdog.profile.game_watchdog.has_value());
    CHECK(located_watchdog.profile.game_watchdog->locate.size() == 2u);
    CHECK(located_watchdog.profile.game_watchdog->quit_flag == 0u);
    CHECK(!located_watchdog.profile.text_messages.has_value());
    CHECK(with_watchdog(R"({"locate": [{"name": "check", "scan": "8A 05 ?? ?? ?? ?? A8 01"}]})")
              .error == ProfileError::missing_field);
    CHECK(with_watchdog("{}").error == ProfileError::missing_field);
    CHECK(with_watchdog(R"({"quit_flag": "0x10"})").error == ProfileError::unknown_field);
    CHECK(with_watchdog(R"({"locate": [)" + watchdog_steps + R"(], "code_checks": []})").error ==
          ProfileError::unknown_field);
    CHECK(with_watchdog(R"({"locate": []})").error == ProfileError::invalid_field);
    CHECK(with_watchdog(R"([1])").error == ProfileError::invalid_field);

    // hooks.timecycle_vars: locate with update, frame, names and name_count,
    // and update_move_len 5-16.
    CHECK(!empty_hooks.profile.timecycle_vars.has_value());
    const auto with_timecycle = [](std::string_view timecycle_json) {
        std::string json = R"json({
            "schema": "vise.profile.v1",
            "build": "2.0.0.3",
            "executable": "game_test.exe",
            "sha256": "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
            "pe_image_size": 4096,
            "coff_timestamp": "0x0000123a",
            "validation": {"identity": "unverified", "integration": "not_verified"},
            "host": {"adapter": null, "approved_runner_builds": []},
            "capabilities": [],
            "hooks": {"timecycle_vars": )json";
        json += timecycle_json;
        json += "}}";
        return parse_profile_json(json);
    };
    const std::string timecycle_steps =
        R"({"name": "update", "scan": "41 57 41 56 41 54 56 57"},
           {"name": "frame", "scan": "4C 8D 0D ?? ?? ?? ?? 90"},
           {"name": "names", "from": "frame", "rel32": "0x3"},
           {"name": "name_count", "from": "frame", "offset": "0x8"})";
    const auto timecycle =
        with_timecycle(R"({"update_move_len": 6, "locate": [)" + timecycle_steps + "]}");
    CHECK(timecycle.error == ProfileError::none);
    CHECK(timecycle.profile.timecycle_vars.has_value());
    CHECK(timecycle.profile.timecycle_vars->update_move_len == 6u);
    CHECK(timecycle.profile.timecycle_vars->locate.size() == 4u);
    CHECK(with_timecycle(R"({"locate": [)" + timecycle_steps + "]}").error ==
          ProfileError::missing_field);
    CHECK(with_timecycle(R"({"update_move_len": 6})").error == ProfileError::missing_field);
    CHECK(with_timecycle(R"({"update_move_len": 4, "locate": [)" + timecycle_steps + "]}").error ==
          ProfileError::invalid_field);
    CHECK(with_timecycle(R"({"update_move_len": 17, "locate": [)" + timecycle_steps + "]}").error ==
          ProfileError::invalid_field);
    CHECK(with_timecycle(R"({"update_move_len": "6", "locate": [)" + timecycle_steps + "]}")
              .error == ProfileError::invalid_field);
    CHECK(with_timecycle(R"({"update_move_len": 6, "x": 1, "locate": [)" + timecycle_steps + "]}")
              .error == ProfileError::unknown_field);
    CHECK(with_timecycle(
              R"({"update_move_len": 6, "locate": [{"name": "update", "scan": "41 57 41 56 41 54"}]})")
              .error == ProfileError::missing_field);
    CHECK(with_timecycle(R"([1])").error == ProfileError::invalid_field);

    // hooks.native_watch: name, rva, 8-64 prologue bytes, move_len 5-16.
    CHECK(empty_hooks.profile.native_watch.empty());
    const auto with_watch = [](std::string_view watch_json) {
        std::string json = R"json({
            "schema": "vise.profile.v1",
            "build": "2.0.0.3",
            "executable": "game_test.exe",
            "sha256": "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
            "pe_image_size": 4096,
            "coff_timestamp": "0x0000123a",
            "validation": {"identity": "unverified", "integration": "not_verified"},
            "host": {"adapter": null, "approved_runner_builds": []},
            "capabilities": [],
            "hooks": {"native_watch": )json";
        json += watch_json;
        json += "}}";
        return parse_profile_json(json);
    };
    const auto watch = with_watch(
        R"([{"name": "HUD::A", "rva": "0x044C1670", "prologue": "56 48 83 EC 30 83 79 10 00", "move_len": 5},
            {"name": "HUD::B", "rva": 4096, "prologue": "56 48 83 EC 30 83 79 10", "move_len": 8}])");
    CHECK(watch.error == ProfileError::none);
    CHECK(watch.profile.native_watch.size() == 2u);
    CHECK(watch.profile.native_watch[0].name == "HUD::A");
    CHECK(watch.profile.native_watch[0].rva == 0x044C1670u);
    CHECK(watch.profile.native_watch[0].prologue.size() == 9u);
    CHECK(watch.profile.native_watch[0].prologue[8] == 0x00u);
    CHECK(watch.profile.native_watch[0].move_len == 5u);
    CHECK(watch.profile.native_watch[1].rva == 4096u);
    CHECK(watch.profile.native_watch[1].move_len == 8u);
    CHECK(!watch.profile.script_tick.has_value());
    CHECK(with_watch("[]").error == ProfileError::none);

    const std::string_view good_bytes = "56 48 83 EC 30 83 79 10";
    const auto one = [&](std::string_view fields) {
        return with_watch("[{" + std::string(fields) + "}]").error;
    };
    const std::string b = "\"prologue\": \"" + std::string(good_bytes) + "\"";
    CHECK(one(R"("name": "N", "rva": "0x10", "move_len": 4, )" + b) == ProfileError::invalid_field);
    CHECK(one(R"("name": "N", "rva": "0x10", "move_len": 17, )" + b) == ProfileError::invalid_field);
    CHECK(one(R"("name": "N", "rva": "0x10", "move_len": 9, )" + b) == ProfileError::invalid_field);
    CHECK(one(R"("name": "N", "rva": "0x10", "move_len": 5, "prologue": "56 48 83 EC 30")") ==
          ProfileError::invalid_field);
    CHECK(one(R"("name": "", "rva": "0x10", "move_len": 5, )" + b) == ProfileError::invalid_field);
    // Names are 1 to 128 bytes, and the error says so.
    const std::string name_128(128u, 'N');
    CHECK(one("\"name\": \"" + name_128 + "\", \"rva\": \"0x10\", \"move_len\": 5, " + b) ==
          ProfileError::none);
    const auto long_name =
        with_watch("[{\"name\": \"" + name_128 + "N\", \"rva\": \"0x10\", \"move_len\": 5, " + b + "}]");
    CHECK(long_name.error == ProfileError::invalid_field);
    CHECK(long_name.message.find("1 to 128 bytes") != std::string::npos);
    CHECK(one(R"("name": "N", "rva": 0, "move_len": 5, )" + b) == ProfileError::invalid_field);
    CHECK(one(R"("name": "N", "rva": "0x10", "move_len": "5", )" + b) == ProfileError::invalid_field);
    CHECK(one(R"("rva": "0x10", "move_len": 5, )" + b) == ProfileError::missing_field);
    CHECK(one(R"("name": "N", "rva": "0x10", )" + b) == ProfileError::missing_field);
    CHECK(one(R"("name": "N", "rva": "0x10", "move_len": 5, "x": 1, )" + b) ==
          ProfileError::unknown_field);
    CHECK(with_watch(R"({"name": "N"})").error == ProfileError::invalid_field);
    CHECK(with_watch(R"(["N"])").error == ProfileError::invalid_field);
    CHECK(with_watch(R"([{"name": "A", "rva": "0x10", "move_len": 5, "prologue": "56 48 83 EC 30 83 79 10"},
                         {"name": "B", "rva": 16, "move_len": 5, "prologue": "56 48 83 EC 30 83 79 10"}])")
              .error == ProfileError::invalid_field);
    return true;
}

bool test_reject_invalid_profiles()
{
    // Bad JSON syntax.
    CHECK(parse_profile_json("").error == ProfileError::json_syntax);
    CHECK(parse_profile_json("   \n\t  ").error == ProfileError::json_syntax);
    CHECK(parse_profile_json("{").error == ProfileError::json_syntax);
    CHECK(parse_profile_json("{\"schema\": \"vise.profile.v1\",}").error ==
          ProfileError::json_syntax);
    CHECK(parse_profile_json("{} trailing").error == ProfileError::json_syntax);
    CHECK(parse_profile_json("{\"a\": 1, \"a\": 2}").error == ProfileError::json_syntax);

    {
        std::string deep;
        for (int i = 0; i < 40; ++i)
            deep.push_back('[');
        for (int i = 0; i < 40; ++i)
            deep.push_back(']');
        CHECK(parse_profile_json(deep).error == ProfileError::json_syntax);
    }

    // Wrong schema / non-object root.
    CHECK(parse_profile_json("[]").error == ProfileError::invalid_schema);
    CHECK(parse_profile_json(R"json({
        "schema": "vise.profile.v2",
        "build": "1.0.2.1",
        "executable": "game.exe",
        "sha256": "e95020b2fa4a721db3df59fdecf75621730ac559d8835252f6c3b658d5a08993",
        "pe_image_size": 100,
        "coff_timestamp": "0x1",
        "validation": {"identity": "unverified", "integration": "not_verified"},
        "host": {"adapter": null, "approved_runner_builds": []},
        "capabilities": []
    })json").error == ProfileError::invalid_schema);

    // Unknown top-level and nested fields.
    CHECK(parse_profile_json(R"json({
        "schema": "vise.profile.v1",
        "build": "1.0.2.1",
        "executable": "game.exe",
        "sha256": "e95020b2fa4a721db3df59fdecf75621730ac559d8835252f6c3b658d5a08993",
        "pe_image_size": 100,
        "coff_timestamp": "0x1",
        "validation": {"identity": "unverified", "integration": "not_verified"},
        "host": {"adapter": null, "approved_runner_builds": []},
        "capabilities": [],
        "extra_field": true
    })json").error == ProfileError::unknown_field);

    CHECK(parse_profile_json(R"json({
        "schema": "vise.profile.v1",
        "build": "1.0.2.1",
        "executable": "game.exe",
        "sha256": "e95020b2fa4a721db3df59fdecf75621730ac559d8835252f6c3b658d5a08993",
        "pe_image_size": 100,
        "coff_timestamp": "0x1",
        "validation": {"identity": "unverified", "integration": "not_verified", "extra": 1},
        "host": {"adapter": null, "approved_runner_builds": []},
        "capabilities": []
    })json").error == ProfileError::unknown_field);

    CHECK(parse_profile_json(R"json({
        "schema": "vise.profile.v1",
        "build": "1.0.2.1",
        "executable": "game.exe",
        "sha256": "e95020b2fa4a721db3df59fdecf75621730ac559d8835252f6c3b658d5a08993",
        "pe_image_size": 100,
        "coff_timestamp": "0x1",
        "validation": {"identity": "unverified", "integration": "not_verified"},
        "host": {"adapter": null, "approved_runner_builds": [], "extra": "x"},
        "capabilities": []
    })json").error == ProfileError::unknown_field);

    // Missing required fields.
    CHECK(parse_profile_json(R"json({
        "schema": "vise.profile.v1",
        "executable": "game.exe",
        "sha256": "e95020b2fa4a721db3df59fdecf75621730ac559d8835252f6c3b658d5a08993",
        "pe_image_size": 100,
        "coff_timestamp": "0x1",
        "validation": {"identity": "unverified", "integration": "not_verified"},
        "host": {"adapter": null, "approved_runner_builds": []},
        "capabilities": []
    })json").error == ProfileError::missing_field);

    CHECK(parse_profile_json(R"json({
        "schema": "vise.profile.v1",
        "build": "1.0.2.1",
        "executable": "game.exe",
        "sha256": "e95020b2fa4a721db3df59fdecf75621730ac559d8835252f6c3b658d5a08993",
        "pe_image_size": 100,
        "coff_timestamp": "0x1",
        "validation": {"identity": "unverified"},
        "host": {"adapter": null, "approved_runner_builds": []},
        "capabilities": []
    })json").error == ProfileError::missing_field);

    // Bad sha256 (wrong length and uppercase hex).
    CHECK(parse_profile_json(R"json({
        "schema": "vise.profile.v1",
        "build": "1.0.2.1",
        "executable": "game.exe",
        "sha256": "e95020b2",
        "pe_image_size": 100,
        "coff_timestamp": "0x1",
        "validation": {"identity": "unverified", "integration": "not_verified"},
        "host": {"adapter": null, "approved_runner_builds": []},
        "capabilities": []
    })json").error == ProfileError::invalid_field);

    CHECK(parse_profile_json(R"json({
        "schema": "vise.profile.v1",
        "build": "1.0.2.1",
        "executable": "game.exe",
        "sha256": "E95020B2FA4A721DB3DF59FDECF75621730AC559D8835252F6C3B658D5A08993",
        "pe_image_size": 100,
        "coff_timestamp": "0x1",
        "validation": {"identity": "unverified", "integration": "not_verified"},
        "host": {"adapter": null, "approved_runner_builds": []},
        "capabilities": []
    })json").error == ProfileError::invalid_field);

    // Bad pe_image_size (zero, negative, float, overflow).
    CHECK(parse_profile_json(R"json({
        "schema": "vise.profile.v1",
        "build": "1.0.2.1",
        "executable": "game.exe",
        "sha256": "e95020b2fa4a721db3df59fdecf75621730ac559d8835252f6c3b658d5a08993",
        "pe_image_size": 0,
        "coff_timestamp": "0x1",
        "validation": {"identity": "unverified", "integration": "not_verified"},
        "host": {"adapter": null, "approved_runner_builds": []},
        "capabilities": []
    })json").error == ProfileError::invalid_field);

    CHECK(parse_profile_json(R"json({
        "schema": "vise.profile.v1",
        "build": "1.0.2.1",
        "executable": "game.exe",
        "sha256": "e95020b2fa4a721db3df59fdecf75621730ac559d8835252f6c3b658d5a08993",
        "pe_image_size": 12.5,
        "coff_timestamp": "0x1",
        "validation": {"identity": "unverified", "integration": "not_verified"},
        "host": {"adapter": null, "approved_runner_builds": []},
        "capabilities": []
    })json").error == ProfileError::invalid_field);

    // Bad coff_timestamp (missing prefix, non-hex, uppercase prefix, 32-bit overflow, overlong zero-padded).
    for (std::string_view bad_ts : {"6AF783D4", "0X6AF783D4", "0x", "0xZZZZ", "0x100000000",
                                    "0x000000001", "0x0000000000000001"}) {
        const std::string doc =
            "{\"schema\":\"vise.profile.v1\",\"build\":\"1.0.2.1\",\"executable\":\"game.exe\","
            "\"sha256\":\"e95020b2fa4a721db3df59fdecf75621730ac559d8835252f6c3b658d5a08993\","
            "\"pe_image_size\":100,\"coff_timestamp\":\"" +
            std::string(bad_ts) +
            "\",\"validation\":{\"identity\":\"unverified\",\"integration\":\"not_verified\"},"
            "\"host\":{\"adapter\":null,\"approved_runner_builds\":[]},\"capabilities\":[]}";
        CHECK(parse_profile_json(doc).error == ProfileError::invalid_field);
    }

    // Duplicate capabilities and empty capability.
    CHECK(parse_profile_json(R"json({
        "schema": "vise.profile.v1",
        "build": "1.0.2.1",
        "executable": "game.exe",
        "sha256": "e95020b2fa4a721db3df59fdecf75621730ac559d8835252f6c3b658d5a08993",
        "pe_image_size": 100,
        "coff_timestamp": "0x6AF783D4",
        "validation": {"identity": "unverified", "integration": "not_verified"},
        "host": {"adapter": null, "approved_runner_builds": []},
        "capabilities": ["script_tick", "overlay", "script_tick"]
    })json").error == ProfileError::invalid_field);

    CHECK(parse_profile_json(R"json({
        "schema": "vise.profile.v1",
        "build": "1.0.2.1",
        "executable": "game.exe",
        "sha256": "e95020b2fa4a721db3df59fdecf75621730ac559d8835252f6c3b658d5a08993",
        "pe_image_size": 100,
        "coff_timestamp": "0x6AF783D4",
        "validation": {"identity": "unverified", "integration": "not_verified"},
        "host": {"adapter": null, "approved_runner_builds": []},
        "capabilities": [""]
    })json").error == ProfileError::invalid_field);

    // Invalid validation enums.
    CHECK(parse_profile_json(R"json({
        "schema": "vise.profile.v1",
        "build": "1.0.2.1",
        "executable": "game.exe",
        "sha256": "e95020b2fa4a721db3df59fdecf75621730ac559d8835252f6c3b658d5a08993",
        "pe_image_size": 100,
        "coff_timestamp": "0x6AF783D4",
        "validation": {"identity": "verified", "integration": "not_verified"},
        "host": {"adapter": null, "approved_runner_builds": []},
        "capabilities": []
    })json").error == ProfileError::invalid_field);

    CHECK(parse_profile_json(R"json({
        "schema": "vise.profile.v1",
        "build": "1.0.2.1",
        "executable": "game.exe",
        "sha256": "e95020b2fa4a721db3df59fdecf75621730ac559d8835252f6c3b658d5a08993",
        "pe_image_size": 100,
        "coff_timestamp": "0x6AF783D4",
        "validation": {"identity": "local_file_verified", "integration": "unknown"},
        "host": {"adapter": null, "approved_runner_builds": []},
        "capabilities": []
    })json").error == ProfileError::invalid_field);

    // Invalid hooks / script_tick configurations.
    const auto with_hooks = [](std::string_view hooks_json) {
        return std::string(
                   "{\"schema\":\"vise.profile.v1\",\"build\":\"1.0.2.1\",\"executable\":\"game.exe\","
                   "\"sha256\":\"e95020b2fa4a721db3df59fdecf75621730ac559d8835252f6c3b658d5a08993\","
                   "\"pe_image_size\":100,\"coff_timestamp\":\"0x6AF783D4\","
                   "\"validation\":{\"identity\":\"unverified\",\"integration\":\"not_verified\"},"
                   "\"host\":{\"adapter\":null,\"approved_runner_builds\":[]},\"capabilities\":[],"
                   "\"hooks\":") +
               std::string(hooks_json) + "}";
    };

    // hooks non-object / unknown hook key / unknown script_tick field.
    CHECK(parse_profile_json(with_hooks("[]")).error == ProfileError::invalid_field);
    CHECK(parse_profile_json(with_hooks("{\"other\":{}}")).error == ProfileError::unknown_field);
    CHECK(parse_profile_json(with_hooks("{\"script_tick\":123}")).error ==
          ProfileError::invalid_field);
    CHECK(parse_profile_json(with_hooks(
                                 "{\"script_tick\":{\"rva\":\"0x10\",\"prologue\":\"90 90 90 90 90 90 90 90 90 90 90 90 90 90\",\"patch_len\":14,\"extra\":1}}"))
              .error == ProfileError::unknown_field);

    // Missing required fields in script_tick.
    CHECK(parse_profile_json(with_hooks(
                                 "{\"script_tick\":{\"prologue\":\"90 90 90 90 90 90 90 90 90 90 90 90 90 90\",\"patch_len\":14}}"))
              .error == ProfileError::missing_field);
    CHECK(parse_profile_json(with_hooks(
                                 "{\"script_tick\":{\"rva\":\"0x10\",\"patch_len\":14}}"))
              .error == ProfileError::missing_field);
    CHECK(parse_profile_json(with_hooks(
                                 "{\"script_tick\":{\"rva\":\"0x10\",\"prologue\":\"90 90 90 90 90 90 90 90 90 90 90 90 90 90\"}}"))
              .error == ProfileError::missing_field);

    // patch_len too short (< 14) and too long (> 64).
    CHECK(parse_profile_json(with_hooks(
                                 "{\"script_tick\":{\"rva\":\"0x10\",\"prologue\":\"90 90 90 90 90 90 90 90 90 90 90 90 90\",\"patch_len\":13}}"))
              .error == ProfileError::invalid_field);
    CHECK(parse_profile_json(with_hooks(
                                 "{\"script_tick\":{\"rva\":\"0x10\",\"prologue\":\"90 90 90 90 90 90 90 90 90 90 90 90 90 90\",\"patch_len\":65}}"))
              .error == ProfileError::invalid_field);

    // Prologue size mismatch vs patch_len.
    CHECK(parse_profile_json(with_hooks(
                                 "{\"script_tick\":{\"rva\":\"0x10\",\"prologue\":\"90 90 90 90 90 90 90 90 90 90 90 90 90 90\",\"patch_len\":15}}"))
              .error == ProfileError::invalid_field);

    // Invalid prologue tokens (wildcards, bad hex, odd length).
    CHECK(parse_profile_json(with_hooks(
                                 "{\"script_tick\":{\"rva\":\"0x10\",\"prologue\":\"?? 90 90 90 90 90 90 90 90 90 90 90 90 90\",\"patch_len\":14}}"))
              .error == ProfileError::invalid_field);
    CHECK(parse_profile_json(with_hooks(
                                 "{\"script_tick\":{\"rva\":\"0x10\",\"prologue\":\"ZZ 90 90 90 90 90 90 90 90 90 90 90 90 90\",\"patch_len\":14}}"))
              .error == ProfileError::invalid_field);

    // Zero or invalid rva.
    CHECK(parse_profile_json(with_hooks(
                                 "{\"script_tick\":{\"rva\":\"0x0\",\"prologue\":\"90 90 90 90 90 90 90 90 90 90 90 90 90 90\",\"patch_len\":14}}"))
              .error == ProfileError::invalid_field);
    CHECK(parse_profile_json(with_hooks(
                                 "{\"script_tick\":{\"rva\":0,\"prologue\":\"90 90 90 90 90 90 90 90 90 90 90 90 90 90\",\"patch_len\":14}}"))
              .error == ProfileError::invalid_field);
    CHECK(parse_profile_json(with_hooks(
                                 "{\"script_tick\":{\"rva\":\"0x100000000\",\"prologue\":\"90 90 90 90 90 90 90 90 90 90 90 90 90 90\",\"patch_len\":14}}"))
              .error == ProfileError::invalid_field);

    return true;
}

bool test_inspect_pe_header()
{
    // Valid synthetic PE32+ matching profiles/1.0.2.1.json.
    {
        const auto pe = make_synthetic_pe(0x8664u, 0x020Bu, 0x6AF783D4u, 184995840u);
        const auto id = inspect_pe_header(pe);
        CHECK(id.has_value());
        CHECK(id->machine == 0x8664u);
        CHECK(id->image_size == 184995840u);
        CHECK(id->coff_timestamp == 0x6AF783D4u);
        CHECK(id->sha256.empty());
    }

    // Valid synthetic PE32.
    {
        const auto pe32 = make_synthetic_pe(0x014Cu, 0x010Bu, 0x11223344u, 0x00100000u, 0x40u, 224u);
        const auto id = inspect_pe_header(pe32);
        CHECK(id.has_value());
        CHECK(id->machine == 0x014Cu);
        CHECK(id->image_size == 0x00100000u);
        CHECK(id->coff_timestamp == 0x11223344u);
    }

    // Reject empty and truncated buffers.
    CHECK(!inspect_pe_header(std::span<const std::byte>{}).has_value());
    {
        std::vector<std::byte> tiny(32u, std::byte{0});
        tiny[0] = static_cast<std::byte>('M');
        tiny[1] = static_cast<std::byte>('Z');
        CHECK(!inspect_pe_header(tiny).has_value());
    }

    // Reject bad DOS magic.
    {
        auto pe = make_synthetic_pe(0x8664u, 0x020Bu, 0x6AF783D4u, 184995840u);
        pe[0] = static_cast<std::byte>('Z');
        CHECK(!inspect_pe_header(pe).has_value());
    }

    // Reject bad e_lfanew (overlapping DOS header and out-of-bounds).
    {
        auto pe = make_synthetic_pe(0x8664u, 0x020Bu, 0x6AF783D4u, 184995840u);
        write_le32(pe, 0x3Cu, 0x20u);
        CHECK(!inspect_pe_header(pe).has_value());

        write_le32(pe, 0x3Cu, 0xFFFFFF00u);
        CHECK(!inspect_pe_header(pe).has_value());
    }

    // Reject bad PE signature.
    {
        auto pe = make_synthetic_pe(0x8664u, 0x020Bu, 0x6AF783D4u, 184995840u);
        pe[0x80u + 1u] = static_cast<std::byte>('X');
        CHECK(!inspect_pe_header(pe).has_value());
    }

    // Reject bad optional header magic.
    {
        auto pe = make_synthetic_pe(0x8664u, 0x0107u, 0x6AF783D4u, 184995840u);
        CHECK(!inspect_pe_header(pe).has_value());
    }

    // Reject optional header too small or truncated buffer.
    {
        const auto small_opt =
            make_synthetic_pe(0x8664u, 0x020Bu, 0x6AF783D4u, 184995840u, 0x80u, 40u);
        CHECK(!inspect_pe_header(small_opt).has_value());

        const auto full = make_synthetic_pe(0x8664u, 0x020Bu, 0x6AF783D4u, 184995840u);
        const std::span<const std::byte> truncated(full.data(), full.size() - 1u);
        CHECK(!inspect_pe_header(truncated).has_value());
    }

    return true;
}

bool test_match_profile()
{
    const auto loaded = load_profile_file(std::filesystem::path(sample_profile_path));
    CHECK(loaded.error == ProfileError::none);
    const Profile& profile = loaded.profile;

    const auto pe_bytes = make_synthetic_pe(0x8664u, 0x020Bu, 0x6AF783D4u, 184995840u);
    const auto inspected = inspect_pe_header(pe_bytes);
    CHECK(inspected.has_value());

    // Exact match without sha256.
    {
        const auto result = match_profile(profile, *inspected);
        CHECK(result.status == ProfileMatchStatus::matched);
        CHECK(!result.integration_verified);
        CHECK(!result.message.empty());
    }

    // Exact match with lowercase sha256.
    {
        PeIdentity with_hash = *inspected;
        with_hash.sha256 = "e95020b2fa4a721db3df59fdecf75621730ac559d8835252f6c3b658d5a08993";
        const auto result = match_profile(profile, with_hash);
        CHECK(result.status == ProfileMatchStatus::matched);
        CHECK(!result.integration_verified);
    }

    // Exact match with uppercase sha256 (case-insensitive).
    {
        PeIdentity upper_hash = *inspected;
        upper_hash.sha256 = "E95020B2FA4A721DB3DF59FDECF75621730AC559D8835252F6C3B658D5A08993";
        const auto result = match_profile(profile, upper_hash);
        CHECK(result.status == ProfileMatchStatus::matched);
        CHECK(!result.integration_verified);
    }

    // Propagates integration_verified == true when profile is verified.
    {
        Profile verified_profile = profile;
        verified_profile.integration_verified = true;
        const auto result = match_profile(verified_profile, *inspected);
        CHECK(result.status == ProfileMatchStatus::matched);
        CHECK(result.integration_verified);
    }

    // Image size mismatch.
    {
        PeIdentity bad_size = *inspected;
        bad_size.image_size = 184995841u;
        const auto result = match_profile(profile, bad_size);
        CHECK(result.status == ProfileMatchStatus::image_size_mismatch);
        CHECK(!result.integration_verified);
        CHECK(!result.message.empty());
    }

    // Timestamp mismatch.
    {
        PeIdentity bad_ts = *inspected;
        bad_ts.coff_timestamp = 0x6AF783D5u;
        const auto result = match_profile(profile, bad_ts);
        CHECK(result.status == ProfileMatchStatus::timestamp_mismatch);
        CHECK(!result.integration_verified);
        CHECK(!result.message.empty());
    }

    // SHA-256 mismatch.
    {
        PeIdentity bad_hash = *inspected;
        bad_hash.sha256 = "0000000000000000000000000000000000000000000000000000000000000000";
        const auto result = match_profile(profile, bad_hash);
        CHECK(result.status == ProfileMatchStatus::sha256_mismatch);
        CHECK(!result.integration_verified);
        CHECK(!result.message.empty());
    }

    return true;
}

bool test_hardening_regressions()
{
    static constexpr std::string_view kValidProfileJson = R"json({
        "schema": "vise.profile.v1",
        "build": "1.0.2.1",
        "executable": "game.exe",
        "sha256": "e95020b2fa4a721db3df59fdecf75621730ac559d8835252f6c3b658d5a08993",
        "pe_image_size": 184995840,
        "coff_timestamp": "0x6AF783D4",
        "validation": {"identity": "local_file_verified", "integration": "not_verified"},
        "host": {"adapter": null, "approved_runner_builds": []},
        "capabilities": []
    })json";

    static constexpr std::string_view kSchemaJson = R"json({
        "$schema": "https://json-schema.org/draft/2020-12/schema",
        "title": "VISE Profile Schema",
        "type": "object"
    })json";

    // 1. UTF-8 BOM tolerance for both profile JSON and JSON schema detection.
    {
        const std::string bom_profile = std::string("\xEF\xBB\xBF") + std::string(kValidProfileJson);
        const auto parsed = parse_profile_json(bom_profile);
        CHECK(parsed.error == ProfileError::none);
        CHECK(parsed.profile.build == "1.0.2.1");
        CHECK(parsed.profile.pe_image_size == 184995840u);

        const std::string bom_schema = std::string("\xEF\xBB\xBF") + std::string(kSchemaJson);
        CHECK(is_json_schema_document(bom_schema));
    }

    // 2. JSON value count limit protects against dense node amplification under the 1 MiB byte cap.
    {
        std::string huge_array;
        huge_array.reserve(150000u);
        huge_array.push_back('[');
        for (std::size_t i = 0; i < 70000u; ++i) {
            if (i > 0u)
                huge_array.push_back(',');
            huge_array.push_back('0');
        }
        huge_array.push_back(']');
        const auto res = parse_profile_json(huge_array);
        CHECK(res.error == ProfileError::json_syntax);
        CHECK(res.message.find("limit") != std::string::npos);
    }

    // 3. Large object duplicate-key detection runs quickly via hash set.
    {
        std::string large_obj = "{";
        large_obj.reserve(32768u);
        for (std::size_t i = 0; i < 2000u; ++i) {
            if (i > 0u)
                large_obj.push_back(',');
            large_obj += "\"k" + std::to_string(i) + "\":1";
        }
        large_obj += ",\"k1000\":2}";
        const auto res = parse_profile_json(large_obj);
        CHECK(res.error == ProfileError::json_syntax);
        CHECK(res.message.find("duplicate") != std::string::npos);
    }

    // 4. Reject zero SizeOfImage in inspect_pe_header.
    {
        const auto zero_img = make_synthetic_pe(0x8664u, 0x020Bu, 0x6AF783D4u, 0u);
        CHECK(!inspect_pe_header(zero_img).has_value());
    }

    // 5. File & directory loader hardening: BOM files, oversized files, symlinks, and POSIX FIFOs.
    {
        struct ScopedTempDir {
            std::filesystem::path dir;
            ~ScopedTempDir() noexcept
            {
                if (!dir.empty()) {
                    std::error_code ec;
                    std::filesystem::remove_all(dir, ec);
                }
            }
        };

        std::error_code ec;
        const auto base = std::filesystem::temp_directory_path(ec);
        CHECK(!ec);
        const auto stamp =
            static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count());
        ScopedTempDir tmp{};
        for (unsigned attempt = 0; attempt < 16u; ++attempt) {
            const auto candidate =
                base / ("vise-profile-harden-" + std::to_string(stamp) + "-" + std::to_string(attempt));
            std::error_code mkdir_ec;
            if (std::filesystem::create_directory(candidate, mkdir_ec) && !mkdir_ec) {
                tmp.dir = candidate;
                break;
            }
        }
        CHECK(!tmp.dir.empty());

        const auto bom_profile_path = tmp.dir / "1.0.2.1.json";
        {
            std::ofstream out(bom_profile_path, std::ios::binary);
            CHECK(out.is_open());
            out << "\xEF\xBB\xBF" << kValidProfileJson;
        }

        const auto bom_schema_path = tmp.dir / "custom_schema.json";
        {
            std::ofstream out(bom_schema_path, std::ios::binary);
            CHECK(out.is_open());
            out << "\xEF\xBB\xBF" << kSchemaJson;
        }

        // Oversized file (> 1 MiB) fails cleanly with io_error.
        const auto oversized_path = tmp.dir / "oversized.txt";
        {
            std::ofstream out(oversized_path, std::ios::binary);
            CHECK(out.is_open());
            const std::string chunk(4096u, ' ');
            for (std::size_t i = 0; i < 257u; ++i)
                out.write(chunk.data(), static_cast<std::streamsize>(chunk.size()));
        }
        const auto oversized_res = load_profile_file(oversized_path);
        CHECK(oversized_res.error == ProfileError::io_error);

        // Symlink to a valid profile must be rejected by load_profile_file and skipped by directory loader.
        const auto symlink_path = tmp.dir / "alias.json";
        std::error_code sym_ec;
        std::filesystem::create_symlink(bom_profile_path, symlink_path, sym_ec);
        if (!sym_ec) {
            const auto sym_res = load_profile_file(symlink_path);
            CHECK(sym_res.error == ProfileError::io_error);
        }

#if !defined(_WIN32)
        // POSIX named pipe (FIFO) must fail immediately without blocking.
        const auto fifo_path = tmp.dir / "hang.json";
        CHECK(::mkfifo(fifo_path.c_str(), 0600) == 0);
        const auto fifo_res = load_profile_file(fifo_path);
        CHECK(fifo_res.error == ProfileError::io_error);
#endif

        const auto dir_res = load_profiles_from_directory(tmp.dir);
        CHECK(dir_res.directory_available);
        CHECK(dir_res.profiles.size() == 1u);
        CHECK(dir_res.profiles[0].profile.build == "1.0.2.1");
        CHECK(dir_res.skipped_schema_paths.size() == 1u);
        CHECK(dir_res.failures.empty());
    }

    return true;
}

} // namespace

int main()
{
    if (!test_load_sample_profile())
        return 1;
    if (!test_parse_full_optional_fields())
        return 1;
    if (!test_reject_invalid_profiles())
        return 1;
    if (!test_inspect_pe_header())
        return 1;
    if (!test_match_profile())
        return 1;
    if (!test_hardening_regressions())
        return 1;

    std::puts("VISE profile tests passed");
    return 0;
}
