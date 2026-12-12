#include <vise/native_registry.hpp>

#include "native_map_fixture_config.hpp"

#include <bit>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <string_view>

namespace {

using vise::core::InterfaceMethodKey;
using vise::core::NativeCallContext;
using vise::core::NativeMapError;
using vise::core::NativeRegistry;
using vise::core::joaat;
using vise::core::parse_native_map_json;

#define CHECK(...)                                                                \
    do {                                                                          \
        if (!(__VA_ARGS__)) {                                                     \
            std::fprintf(stderr, "%s:%d: %s\n", __func__, __LINE__, #__VA_ARGS__); \
            return false;                                                         \
        }                                                                         \
    } while (false)

bool test_joaat()
{
    CHECK(joaat("") == 0x00000000u);
    CHECK(joaat("a") == 0xCA2E9442u);
    CHECK(joaat("chassis") == 0xD418625Eu);
    CHECK(joaat("player") == 0x6F0783F5u);
    CHECK(joaat("adder") == 0xB779A091u);
    CHECK(joaat("zentorno") == 0xAC5DF515u);

    // Case-insensitive ASCII folding.
    CHECK(joaat("PLAYER") == joaat("player"));
    CHECK(joaat("Chassis") == joaat("chassis"));
    CHECK(joaat("ZeNtOrNo") == joaat("zentorno"));
    CHECK(joaat("A") == joaat("a"));

    // Distinct identifiers do not trivially collide; high-bit bytes are unsigned.
    CHECK(joaat("player_0") != joaat("player_1"));
    const char high_bytes[] = {static_cast<char>(0x80), static_cast<char>(0xFF)};
    CHECK(joaat(std::string_view(high_bytes, 2u)) != 0u);
    return true;
}

bool test_native_call_context()
{
    NativeCallContext ctx{};
    CHECK(ctx.arg_count == 0u);
    CHECK(ctx.return_count == 0u);
    CHECK(ctx.arg_u64(0u) == 0u);
    CHECK(ctx.arg_i32(0u) == 0);
    CHECK(ctx.arg_f32(0u) == 0.0f);
    CHECK(ctx.arg_ptr(0u) == nullptr);
    CHECK(ctx.return_u64(0u) == 0u);
    CHECK(ctx.return_f32(0u) == 0.0f);

    int target = 77;
    const float sample_f = -12.375f;
    const float neg_zero = -0.0f;

    CHECK(ctx.push_u64(0x1122334455667788ull));
    CHECK(ctx.push_i64(-9876543210ll));
    CHECK(ctx.push_i32(-42));
    CHECK(ctx.push_f32(sample_f));
    CHECK(ctx.push_f32(neg_zero));
    CHECK(ctx.push_ptr(&target));
    CHECK(ctx.push_ptr(nullptr));
    CHECK(ctx.arg_count == 7u);

    CHECK(ctx.arg_u64(0u) == 0x1122334455667788ull);
    CHECK(ctx.arg_i64(1u) == -9876543210ll);
    CHECK(ctx.arg_i32(2u) == -42);
    CHECK(std::bit_cast<uint32_t>(ctx.arg_f32(3u)) == std::bit_cast<uint32_t>(sample_f));
    CHECK(std::bit_cast<uint32_t>(ctx.arg_f32(4u)) == std::bit_cast<uint32_t>(neg_zero));
    CHECK(ctx.arg_ptr(5u) == &target);
    CHECK(ctx.arg_ptr(6u) == nullptr);
    CHECK(ctx.arg_u64(7u) == 0u);

    // Return slots (single and multi-slot vector return).
    CHECK(ctx.set_return_f32(1.5f, 0u));
    CHECK(ctx.set_return_f32(-2.25f, 1u));
    CHECK(ctx.set_return_f32(3.75f, 2u));
    CHECK(ctx.set_return_u64(0xDEADBEEFCAFEBABEull, 3u));
    CHECK(ctx.return_count == 4u);
    CHECK(!ctx.set_return_u64(1u, NativeCallContext::max_native_returns));
    CHECK(!ctx.set_return_f32(1.0f, NativeCallContext::max_native_returns));

    CHECK(ctx.return_f32(0u) == 1.5f);
    CHECK(ctx.return_f32(1u) == -2.25f);
    CHECK(ctx.return_f32(2u) == 3.75f);
    CHECK(ctx.return_u64(3u) == 0xDEADBEEFCAFEBABEull);
    CHECK(ctx.return_u64(4u) == 0u);
    CHECK(ctx.return_f32(4u) == 0.0f);

    // Reset clears all slots and counts.
    ctx.reset();
    CHECK(ctx.arg_count == 0u);
    CHECK(ctx.return_count == 0u);
    CHECK(ctx.args[0] == 0u);
    CHECK(ctx.returns[0] == 0u);

    // Push up to exact capacity, then verify overflow rejection.
    for (std::size_t i = 0; i < NativeCallContext::max_native_args; ++i)
        CHECK(ctx.push_u64(static_cast<uint64_t>(i + 100u)));
    CHECK(ctx.arg_count == NativeCallContext::max_native_args);
    CHECK(!ctx.push_u64(999u));
    CHECK(!ctx.push_i32(1));
    CHECK(!ctx.push_f32(1.0f));
    CHECK(!ctx.push_ptr(nullptr));
    CHECK(ctx.arg_count == NativeCallContext::max_native_args);
    CHECK(ctx.arg_u64(0u) == 100u);
    CHECK(ctx.arg_u64(NativeCallContext::max_native_args - 1u) ==
          100u + NativeCallContext::max_native_args - 1u);

    // Default-index return helpers.
    CHECK(ctx.set_return_i32(-123));
    CHECK(ctx.return_count == 1u);
    CHECK(ctx.return_i32() == -123);
    return true;
}

struct HandlerState {
    int calls = 0;
    int bias = 0;
    vise_status_t status = VISE_OK;
};

vise_status_t add_i32_handler(void* user, NativeCallContext& ctx) noexcept
{
    auto* state = static_cast<HandlerState*>(user);
    if (state)
        ++state->calls;
    const int32_t sum = ctx.arg_i32(0u) + ctx.arg_i32(1u) + (state ? state->bias : 0);
    ctx.set_return_i32(sum);
    return state ? state->status : VISE_OK;
}

vise_status_t scale_f32_handler(void* user, NativeCallContext& ctx) noexcept
{
    auto* state = static_cast<HandlerState*>(user);
    if (state)
        ++state->calls;
    const float value = ctx.arg_f32(0u) * ctx.arg_f32(1u);
    ctx.set_return_f32(value);
    return state ? state->status : VISE_OK;
}

bool test_native_registry()
{
    NativeRegistry registry;
    CHECK(registry.count() == 0u);
    CHECK(!registry.contains(0u));
    CHECK(!registry.contains(0x1234ull));
    CHECK(!registry.find_hash_by_name("PLAYER_ID").has_value());
    CHECK(!registry.find_hash_by_name("").has_value());

    // Invalid registration arguments.
    CHECK(registry.register_native(0u, add_i32_handler) == VISE_ERR_INVALID_ARG);
    CHECK(registry.register_native(0x1234ull, nullptr) == VISE_ERR_INVALID_ARG);
    CHECK(registry.register_interface_method(InterfaceMethodKey{0u, 0u}, add_i32_handler) ==
          VISE_ERR_INVALID_ARG);
    CHECK(registry.register_interface_method(InterfaceMethodKey{10u, 0u}, nullptr) ==
          VISE_ERR_INVALID_ARG);
    CHECK(registry.count() == 0u);

    // Basic hash registration, duplicate rejection, name lookup, invocation.
    HandlerState add_state{0, 5, VISE_OK};
    constexpr uint64_t add_hash = 0x4F8644AF03D0E0D6ull;
    CHECK(registry.register_native(add_hash, add_i32_handler, &add_state, "MATH::ADD") == VISE_OK);
    CHECK(registry.count() == 1u);
    CHECK(registry.contains(add_hash));
    CHECK(registry.find_hash_by_name("MATH::ADD") == add_hash);
    CHECK(!registry.find_hash_by_name("MATH::SUB").has_value());

    CHECK(registry.register_native(add_hash, scale_f32_handler, nullptr, "DUP") ==
          VISE_ERR_ALREADY_REGISTERED);
    CHECK(registry.count() == 1u);
    CHECK(registry.find_hash_by_name("MATH::ADD") == add_hash);

    NativeCallContext ctx{};
    CHECK(ctx.push_i32(10));
    CHECK(ctx.push_i32(25));
    CHECK(registry.invoke(add_hash, ctx) == VISE_OK);
    CHECK(add_state.calls == 1);
    CHECK(ctx.return_i32() == 40);

    // Status propagation from handler.
    add_state.status = VISE_ERR_UNAVAILABLE;
    CHECK(registry.invoke(add_hash, ctx) == VISE_ERR_UNAVAILABLE);
    CHECK(add_state.calls == 2);
    add_state.status = VISE_OK;

    // Missing native returns VISE_ERR_NOT_FOUND.
    CHECK(registry.invoke(0u, ctx) == VISE_ERR_NOT_FOUND);
    CHECK(registry.invoke(0xDEADBEEFull, ctx) == VISE_ERR_NOT_FOUND);
    CHECK(registry.invoke_interface(InterfaceMethodKey{0u, 0u}, ctx) == VISE_ERR_NOT_FOUND);
    CHECK(registry.invoke_interface(InterfaceMethodKey{99u, 1u}, ctx) == VISE_ERR_NOT_FOUND);

    // Interface method with alias hash and slot 0.
    HandlerState scale_state{0, 0, VISE_OK};
    constexpr InterfaceMethodKey scale_key{0x1A2B3C4Du, 0u};
    constexpr uint64_t scale_alias = 0x00000000D418625Eull;

    // Alias hash colliding with existing hash fails atomically without registering the key.
    CHECK(registry.register_interface_method(scale_key, scale_f32_handler, &scale_state, add_hash,
                                             "Entity::Scale") == VISE_ERR_ALREADY_REGISTERED);
    CHECK(!registry.contains_interface(scale_key));
    CHECK(registry.count() == 1u);

    CHECK(registry.register_interface_method(scale_key, scale_f32_handler, &scale_state,
                                             scale_alias, "Entity::Scale") == VISE_OK);
    CHECK(registry.count() == 2u);
    CHECK(registry.contains(scale_alias));
    CHECK(registry.contains_interface(scale_key));
    CHECK(registry.find_hash_by_name("Entity::Scale") == scale_alias);

    // Duplicate interface key rejected.
    CHECK(registry.register_interface_method(scale_key, add_i32_handler) ==
          VISE_ERR_ALREADY_REGISTERED);
    CHECK(registry.count() == 2u);

    // Dispatch via interface key and via alias hash reach the same handler.
    ctx.reset();
    CHECK(ctx.push_f32(3.5f));
    CHECK(ctx.push_f32(2.0f));
    CHECK(registry.invoke_interface(scale_key, ctx) == VISE_OK);
    CHECK(scale_state.calls == 1);
    CHECK(ctx.return_f32() == 7.0f);

    ctx.reset();
    CHECK(ctx.push_f32(-4.0f));
    CHECK(ctx.push_f32(2.5f));
    CHECK(registry.invoke(scale_alias, ctx) == VISE_OK);
    CHECK(scale_state.calls == 2);
    CHECK(ctx.return_f32() == -10.0f);

    // Interface method without alias hash.
    HandlerState slot_only_state{0, 1, VISE_OK};
    constexpr InterfaceMethodKey slot_only_key{0x1A2B3C4Du, 7u};
    CHECK(registry.register_interface_method(slot_only_key, add_i32_handler, &slot_only_state, 0u,
                                             "Entity::SlotOnly") == VISE_OK);
    CHECK(registry.count() == 3u);
    CHECK(registry.contains_interface(slot_only_key));
    ctx.reset();
    CHECK(ctx.push_i32(4));
    CHECK(ctx.push_i32(5));
    CHECK(registry.invoke_interface(slot_only_key, ctx) == VISE_OK);
    CHECK(ctx.return_i32() == 10);

    // Unregistering alias hash removes both hash and interface dispatch cleanly.
    CHECK(registry.unregister_native(scale_alias) == VISE_OK);
    CHECK(registry.count() == 2u);
    CHECK(!registry.contains(scale_alias));
    CHECK(!registry.contains_interface(scale_key));
    CHECK(!registry.find_hash_by_name("Entity::Scale").has_value());
    CHECK(registry.invoke(scale_alias, ctx) == VISE_ERR_NOT_FOUND);
    CHECK(registry.invoke_interface(scale_key, ctx) == VISE_ERR_NOT_FOUND);
    CHECK(registry.unregister_native(scale_alias) == VISE_ERR_NOT_FOUND);
    CHECK(registry.unregister_native(0u) == VISE_ERR_NOT_FOUND);

    // Re-registering after unregister reuses slots cleanly.
    CHECK(registry.register_native(scale_alias, scale_f32_handler, &scale_state, "Rebound") ==
          VISE_OK);
    CHECK(registry.count() == 3u);
    CHECK(registry.find_hash_by_name("Rebound") == scale_alias);

    // Duplicate names across hash and interface entries rebind cleanly on unregister.
    constexpr uint64_t dup_name_hash_1 = 0x1111222233334444ull;
    constexpr uint64_t dup_name_hash_2 = 0x5555666677778888ull;
    constexpr InterfaceMethodKey dup_name_key{0x9999u, 2u};
    CHECK(registry.register_native(dup_name_hash_1, add_i32_handler, nullptr, "SHARED::NAME") ==
          VISE_OK);
    CHECK(registry.register_interface_method(dup_name_key, scale_f32_handler, nullptr,
                                             dup_name_hash_2, "SHARED::NAME") == VISE_OK);
    CHECK(registry.find_hash_by_name("SHARED::NAME") == dup_name_hash_1);
    CHECK(registry.unregister_native(dup_name_hash_1) == VISE_OK);
    CHECK(registry.find_hash_by_name("SHARED::NAME") == dup_name_hash_2);
    CHECK(registry.unregister_interface_method(dup_name_key) == VISE_OK);
    CHECK(!registry.find_hash_by_name("SHARED::NAME").has_value());
    CHECK(!registry.contains(dup_name_hash_2));
    CHECK(!registry.contains_interface(dup_name_key));

    // Clear removes all entries.
    registry.clear();
    CHECK(registry.count() == 0u);
    CHECK(!registry.contains(add_hash));
    CHECK(!registry.contains(scale_alias));
    CHECK(!registry.contains_interface(slot_only_key));
    CHECK(!registry.find_hash_by_name("MATH::ADD").has_value());
    return true;
}

bool test_parse_native_map_json()
{
    constexpr std::string_view valid_json = R"json({
        "schema": "vise.native_map.v1",
        "build": "1.0.2.1",
        "source": "community-research",
        "notes": "line1\n\u0041\"quoted\"",
        "natives": [
            {
                "hash": "0x4F8644AF03D0E0D6",
                "name": "PLAYER::PLAYER_ID",
                "verified_x64_sig": "->u64",
                "rva": "0x04504480"
            },
            {
                "hash": 3558367838,
                "name": "Vehicle::GetChassis",
                "rva": 63000000,
                "interface_type_id": "0x1A2B3C4D",
                "method_slot": 3
            },
            {
                "name": "Entity::GetCoords",
                "interface_type_id": 439041101,
                "method_slot": 0
            },
            {
                "hash": "0xFFFFFFFFFFFFFFFF"
            }
        ]
    })json";

    const auto parsed = parse_native_map_json(valid_json);
    CHECK(static_cast<bool>(parsed));
    CHECK(parsed.error == NativeMapError::none);
    CHECK(parsed.schema == "vise.native_map.v1");
    CHECK(parsed.build == "1.0.2.1");
    CHECK(parsed.source == "community-research");
    CHECK(parsed.notes == "line1\nA\"quoted\"");
    CHECK(parsed.entries.size() == 4u);

    CHECK(parsed.entries[0].hash == 0x4F8644AF03D0E0D6ull);
    CHECK(parsed.entries[0].name == "PLAYER::PLAYER_ID");
    CHECK(parsed.entries[0].rva.has_value());
    CHECK(*parsed.entries[0].rva == 0x04504480u);
    CHECK(!parsed.entries[0].interface_type_id.has_value());
    CHECK(!parsed.entries[0].method_slot.has_value());
    CHECK(!parsed.entries[0].interface_key().has_value());

    CHECK(parsed.entries[1].hash == 3558367838ull);
    CHECK(parsed.entries[1].hash == static_cast<uint64_t>(joaat("chassis")));
    CHECK(parsed.entries[1].name == "Vehicle::GetChassis");
    CHECK(parsed.entries[1].rva.has_value());
    CHECK(*parsed.entries[1].rva == 63000000u);
    CHECK(parsed.entries[1].interface_type_id == 0x1A2B3C4Du);
    CHECK(parsed.entries[1].method_slot == 3u);
    CHECK(parsed.entries[1].interface_key() == InterfaceMethodKey{0x1A2B3C4Du, 3u});

    CHECK(parsed.entries[2].hash == 0u);
    CHECK(parsed.entries[2].name == "Entity::GetCoords");
    CHECK(!parsed.entries[2].rva.has_value());
    CHECK(parsed.entries[2].interface_type_id == 439041101u);
    CHECK(parsed.entries[2].method_slot == 0u);
    CHECK(parsed.entries[2].interface_key() == InterfaceMethodKey{439041101u, 0u});

    CHECK(parsed.entries[3].hash == std::numeric_limits<uint64_t>::max());
    CHECK(parsed.entries[3].name.empty());
    CHECK(!parsed.entries[3].rva.has_value());

    // Bind parsed entries into a NativeRegistry to verify end-to-end integration.
    NativeRegistry registry;
    for (const auto& entry : parsed.entries) {
        if (const auto key = entry.interface_key(); key.has_value()) {
            CHECK(registry.register_interface_method(*key, add_i32_handler, nullptr, entry.hash,
                                                     entry.name) == VISE_OK);
        } else {
            CHECK(registry.register_native(entry.hash, add_i32_handler, nullptr, entry.name) ==
                  VISE_OK);
        }
    }
    CHECK(registry.count() == 4u);
    CHECK(registry.find_hash_by_name("PLAYER::PLAYER_ID") == 0x4F8644AF03D0E0D6ull);
    CHECK(registry.find_hash_by_name("Vehicle::GetChassis") == 3558367838ull);
    CHECK(registry.contains_interface(InterfaceMethodKey{439041101u, 0u}));

    // Empty natives list is valid.
    {
        const auto empty_map =
            parse_native_map_json(R"json({"schema": "vise.native_map.v1", "natives": []})json");
        CHECK(empty_map.error == NativeMapError::none);
        CHECK(empty_map.entries.empty());
    }

    // Syntax errors.
    CHECK(parse_native_map_json(R"json({"schema":"vise.native_map.v1",
        "natives":[{"hash":"0x01","verified_x64_sig":42}]})json").error == NativeMapError::invalid_field);
    CHECK(parse_native_map_json("").error == NativeMapError::json_syntax);
    CHECK(parse_native_map_json("   \t\n ").error == NativeMapError::json_syntax);
    CHECK(parse_native_map_json("{").error == NativeMapError::json_syntax);
    CHECK(parse_native_map_json(R"json({"schema": "vise.native_map.v1", "natives": [],})json")
              .error == NativeMapError::json_syntax);
    CHECK(parse_native_map_json(R"json({"schema": "vise.native_map.v1", "natives": []} extra)json")
              .error == NativeMapError::json_syntax);
    CHECK(parse_native_map_json(R"json({"a": 1, "a": 2})json").error ==
          NativeMapError::json_syntax);
    {
        std::string deep;
        for (int i = 0; i < 40; ++i)
            deep.push_back('[');
        for (int i = 0; i < 40; ++i)
            deep.push_back(']');
        CHECK(parse_native_map_json(deep).error == NativeMapError::json_syntax);
    }

    // Schema errors.
    CHECK(parse_native_map_json("[]").error == NativeMapError::invalid_schema);
    CHECK(parse_native_map_json(R"json({"schema": "vise.native_map.v2", "natives": [], "future": 1})json")
              .error == NativeMapError::invalid_schema);

    // Missing required fields.
    CHECK(parse_native_map_json(R"json({"natives": []})json").error ==
          NativeMapError::missing_field);
    CHECK(parse_native_map_json(R"json({"schema": "vise.native_map.v1"})json").error ==
          NativeMapError::missing_field);
    CHECK(parse_native_map_json(R"json({
        "schema": "vise.native_map.v1",
        "natives": [{"name": "ORPHAN"}]
    })json").error == NativeMapError::missing_field);

    // Unknown fields.
    CHECK(parse_native_map_json(R"json({
        "schema": "vise.native_map.v1",
        "natives": [],
        "extra": true
    })json").error == NativeMapError::unknown_field);
    CHECK(parse_native_map_json(R"json({
        "schema": "vise.native_map.v1",
        "natives": [{"hash": "0x1", "unexpected": 42}]
    })json").error == NativeMapError::unknown_field);

    // Invalid fields.
    CHECK(parse_native_map_json(R"json({
        "schema": "vise.native_map.v1",
        "natives": [{"hash": 0}]
    })json").error == NativeMapError::invalid_field);
    CHECK(parse_native_map_json(R"json({
        "schema": "vise.native_map.v1",
        "natives": [{"hash": "0x0"}]
    })json").error == NativeMapError::invalid_field);
    CHECK(parse_native_map_json(R"json({
        "schema": "vise.native_map.v1",
        "natives": [{"hash": "0x10000000000000000"}]
    })json").error == NativeMapError::invalid_field);
    CHECK(parse_native_map_json(R"json({
        "schema": "vise.native_map.v1",
        "natives": [{"hash": -5}]
    })json").error == NativeMapError::invalid_field);
    CHECK(parse_native_map_json(R"json({
        "schema": "vise.native_map.v1",
        "natives": [{"hash": "0x1", "name": ""}]
    })json").error == NativeMapError::invalid_field);
    CHECK(parse_native_map_json(R"json({
        "schema": "vise.native_map.v1",
        "natives": [{"interface_type_id": "0x10"}]
    })json").error == NativeMapError::invalid_field);
    CHECK(parse_native_map_json(R"json({
        "schema": "vise.native_map.v1",
        "natives": [{"method_slot": 2}]
    })json").error == NativeMapError::invalid_field);
    CHECK(parse_native_map_json(R"json({
        "schema": "vise.native_map.v1",
        "natives": [{"interface_type_id": 0, "method_slot": 0}]
    })json").error == NativeMapError::invalid_field);
    CHECK(parse_native_map_json(R"json({
        "schema": "vise.native_map.v1",
        "natives": [{"interface_type_id": "0x100000000", "method_slot": 0}]
    })json").error == NativeMapError::invalid_field);
    CHECK(parse_native_map_json(R"json({
        "schema": "vise.native_map.v1",
        "natives": [{"interface_type_id": 1, "method_slot": 1.5}]
    })json").error == NativeMapError::invalid_field);
    CHECK(parse_native_map_json(R"json({
        "schema": "vise.native_map.v1",
        "natives": [123]
    })json").error == NativeMapError::invalid_field);

    // Invalid rva values (zero, overflow, negative, non-hex, wrong type).
    CHECK(parse_native_map_json(R"json({
        "schema": "vise.native_map.v1",
        "natives": [{"hash": "0x1", "rva": 0}]
    })json").error == NativeMapError::invalid_field);
    CHECK(parse_native_map_json(R"json({
        "schema": "vise.native_map.v1",
        "natives": [{"hash": "0x1", "rva": "0x0"}]
    })json").error == NativeMapError::invalid_field);
    CHECK(parse_native_map_json(R"json({
        "schema": "vise.native_map.v1",
        "natives": [{"hash": "0x1", "rva": "0x00000000"}]
    })json").error == NativeMapError::invalid_field);
    CHECK(parse_native_map_json(R"json({
        "schema": "vise.native_map.v1",
        "natives": [{"hash": "0x1", "rva": "0x100000000"}]
    })json").error == NativeMapError::invalid_field);
    CHECK(parse_native_map_json(R"json({
        "schema": "vise.native_map.v1",
        "natives": [{"hash": "0x1", "rva": 4294967296}]
    })json").error == NativeMapError::invalid_field);
    CHECK(parse_native_map_json(R"json({
        "schema": "vise.native_map.v1",
        "natives": [{"hash": "0x1", "rva": -1}]
    })json").error == NativeMapError::invalid_field);
    CHECK(parse_native_map_json(R"json({
        "schema": "vise.native_map.v1",
        "natives": [{"hash": "0x1", "rva": "0xZZZZ"}]
    })json").error == NativeMapError::invalid_field);
    CHECK(parse_native_map_json(R"json({
        "schema": "vise.native_map.v1",
        "natives": [{"hash": "0x1", "rva": true}]
    })json").error == NativeMapError::invalid_field);

    // Duplicate hash and duplicate interface key.
    CHECK(parse_native_map_json(R"json({
        "schema": "vise.native_map.v1",
        "natives": [
            {"hash": "0xABCD", "name": "FIRST"},
            {"hash": 43981, "name": "SECOND"}
        ]
    })json").error == NativeMapError::duplicate_entry);
    CHECK(parse_native_map_json(R"json({
        "schema": "vise.native_map.v1",
        "natives": [
            {"interface_type_id": "0x10", "method_slot": 2},
            {"interface_type_id": 16, "method_slot": "0x2"}
        ]
    })json").error == NativeMapError::duplicate_entry);

    return true;
}

bool test_parse_native_map_json_hardening()
{
    // Leading UTF-8 BOM is accepted for valid native maps.
    {
        const std::string with_bom =
            "\xEF\xBB\xBF"
            R"json({"schema":"vise.native_map.v1","build":"1.0.2.1","notes":"emoji \uD83D\uDE00","natives":[{"hash":"0x1234","name":"TEST::BOM"}]})json";
        const auto parsed = parse_native_map_json(with_bom);
        CHECK(static_cast<bool>(parsed));
        CHECK(parsed.error == NativeMapError::none);
        CHECK(parsed.build == "1.0.2.1");
        CHECK(parsed.notes == "emoji \xF0\x9F\x98\x80");
        CHECK(parsed.entries.size() == 1u);
        CHECK(parsed.entries[0].hash == 0x1234ull);
        CHECK(parsed.entries[0].name == "TEST::BOM");
    }

    // BOM-only or BOM + whitespace is still an empty JSON document.
    CHECK(parse_native_map_json("\xEF\xBB\xBF").error == NativeMapError::json_syntax);
    CHECK(parse_native_map_json("\xEF\xBB\xBF \t\r\n").error == NativeMapError::json_syntax);

    // Embedded NUL via \u0000 is rejected in keys and string fields.
    CHECK(parse_native_map_json(R"json({
        "schema": "vise.native_map.v1",
        "natives": [{"hash": "0x1", "name": "PLAYER::ID\u0000EXTRA"}]
    })json").error == NativeMapError::json_syntax);
    CHECK(parse_native_map_json(R"json({
        "schema": "vise.native_map.v1",
        "notes": "bad\u0000note",
        "natives": []
    })json").error == NativeMapError::json_syntax);
    CHECK(parse_native_map_json(R"json({
        "schema\u0000": "vise.native_map.v1",
        "natives": []
    })json").error == NativeMapError::json_syntax);

    // Unpaired UTF-16 surrogates are rejected.
    CHECK(parse_native_map_json(R"json({
        "schema": "vise.native_map.v1",
        "notes": "\uD83D",
        "natives": []
    })json").error == NativeMapError::json_syntax);
    CHECK(parse_native_map_json(R"json({
        "schema": "vise.native_map.v1",
        "notes": "\uDE00",
        "natives": []
    })json").error == NativeMapError::json_syntax);

    // Excessive JSON value count is bounded and rejected cleanly well below the 16 MiB byte limit.
    {
        constexpr std::size_t excessive_elements = 262145u;
        std::string value_bomb;
        value_bomb.reserve(excessive_elements * 2u + 2u);
        value_bomb.push_back('[');
        for (std::size_t i = 0; i < excessive_elements; ++i) {
            if (i > 0u)
                value_bomb.push_back(',');
            value_bomb.push_back('0');
        }
        value_bomb.push_back(']');
        const auto parsed = parse_native_map_json(value_bomb);
        CHECK(parsed.error == NativeMapError::json_syntax);
        CHECK(parsed.message.find("value count") != std::string::npos);
    }

    // Large JSON object duplicate-key detection uses hash-set lookup and catches late duplicates.
    {
        constexpr std::size_t key_count = 4096u;
        std::string large_obj;
        large_obj.reserve(key_count * 12u + 32u);
        large_obj.push_back('{');
        for (std::size_t i = 0; i < key_count; ++i) {
            if (i > 0u)
                large_obj.push_back(',');
            large_obj += "\"k" + std::to_string(i) + "\":0";
        }
        std::string with_dup = large_obj + ",\"k0\":1}";
        large_obj.push_back('}');

        const auto dup_result = parse_native_map_json(with_dup);
        CHECK(dup_result.error == NativeMapError::json_syntax);
        CHECK(dup_result.message.find("duplicate") != std::string::npos);

        const auto unique_result = parse_native_map_json(large_obj);
        CHECK(unique_result.error == NativeMapError::unknown_field);
    }

    return true;
}

bool test_load_1021_native_map()
{
    const auto path = std::filesystem::path(natives_1021_path);
    std::ifstream stream(path, std::ios::in | std::ios::binary);
    CHECK(stream.is_open());

    std::ostringstream buffer;
    buffer << stream.rdbuf();
    CHECK(!stream.bad());

    const auto parsed = parse_native_map_json(buffer.str());
    CHECK(static_cast<bool>(parsed));
    CHECK(parsed.error == NativeMapError::none);
    CHECK(parsed.schema == "vise.native_map.v1");
    CHECK(parsed.build == "1.0.2.1");
    CHECK(parsed.entries.size() >= 300u);

    auto find_by_name = [&](std::string_view name) -> const vise::core::NativeMapEntry* {
        for (const auto& entry : parsed.entries) {
            if (entry.name == name)
                return &entry;
        }
        return nullptr;
    };

    for (std::string_view required_name :
         {"PLAYER::PLAYER_PED_ID",
          "ENTITY::GET_ENTITY_COORDS",
          "CLOCK::GET_CLOCK_HOURS",
          "WEAPON::_SET_PED_INFINITE_AMMO_ALL",
          "MAP::_GET_WAYPOINT_COORDS",
          "VEHICLE::SET_VEHICLE_FORWARD_SPEED",
          "MISC::SET_TIME_SCALE"}) {
        const auto* entry = find_by_name(required_name);
        CHECK(entry != nullptr);
        CHECK(entry->hash != 0u);
        CHECK(entry->rva.has_value());
        CHECK(*entry->rva != 0u);
    }

    return true;
}

} // namespace

int main()
{
    if (!test_joaat())
        return 1;
    if (!test_native_call_context())
        return 1;
    if (!test_native_registry())
        return 1;
    if (!test_parse_native_map_json())
        return 1;
    if (!test_parse_native_map_json_hardening())
        return 1;
    if (!test_load_1021_native_map())
        return 1;

    std::puts("VISE native registry tests passed");
    return 0;
}
