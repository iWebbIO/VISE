--!strict
local T = require("vise_test")
local Shop = require("shop")

T.test("shop.resolve_hash handles ints, hex strings, names, and invalid inputs", function()
    T.equal(Shop.resolve_hash(123), 123)
    T.equal(Shop.resolve_hash(0), nil)
    T.equal(Shop.resolve_hash(-1), nil)
    T.equal(Shop.resolve_hash(1.5), nil)
    T.equal(Shop.resolve_hash(""), nil)
    T.equal(Shop.resolve_hash("0x0000002A"), 42)
    T.equal(Shop.resolve_hash("0XFF"), 255)
    T.equal(Shop.resolve_hash("0x0"), nil)
    T.equal(Shop.resolve_hash("0xZZZZ"), nil)

    local h = Shop.resolve_hash("WEAPON_PISTOL")
    T.truthy(type(h) == "number" and h == vise.joaat("WEAPON_PISTOL"))
end)

T.test("shop catalog bridge add_item, remove_item, observed, and clear", function()
    local orig_shop = (vise :: any).shop
    local added_specs: { any } = {}
    local removed_hashes: { number } = {}

    ;(vise :: any).shop = nil
    T.equal(Shop.catalog_available(), false)
    local ok_missing, err_missing = Shop.add_item("WEAPON_PISTOL")
    T.equal(ok_missing, false)
    T.equal(err_missing, "vise.shop catalog bridge unavailable")
    T.equal(Shop.observed_count(), 0)
    T.equal(#Shop.observed_collections(), 0)
    T.equal(Shop.clear(), 0)

    ;(vise :: any).shop = {
        is_available = function()
            return true
        end,
        add_item = function(spec)
            table.insert(added_specs, spec)
            return true
        end,
        remove_item = function(h)
            table.insert(removed_hashes, h)
            return true
        end,
        clear = function()
            local n = #added_specs
            table.clear(added_specs)
            return n
        end,
        observed_count = function()
            return 2
        end,
        observed_collections = function()
            return {
                { collection_id = 1, sequence = 10, filter_hash = 5, item_count = 3, filter_bytes = {}, sample_hashes = {} },
            }
        end,
    }

    T.equal(Shop.catalog_available(), true)

    local bad_ok, bad_err = Shop.add_item(0)
    T.equal(bad_ok, false)
    T.equal(bad_err, "invalid item hash or name")

    local bad_cat_ok, bad_cat_err = Shop.add_item("0x10", { category_hash = 0 })
    T.equal(bad_cat_ok, false)
    T.equal(bad_cat_err, "invalid category_hash")

    local ok_add, hash_or_err = Shop.add_item("0x10", {
        filter_mask_match = 7,
        price_override = 250,
        force_unlock = false,
        category_hash = "0x20",
    })
    T.equal(ok_add, true)
    T.equal(hash_or_err, 0x10)
    T.equal(#added_specs, 1)
    T.equal(added_specs[1].filter_mask_match, 7)
    T.equal(added_specs[1].price_override, 250)
    T.equal(added_specs[1].force_unlock, false)
    T.equal(added_specs[1].category_hash, 0x20)

    T.equal(Shop.observed_count(), 2)
    T.equal(#Shop.observed_collections(), 1)
    T.equal(Shop.remove_item("0x10"), true)
    T.equal(removed_hashes[1], 0x10)
    T.equal(Shop.clear(), 1)

    ;(vise :: any).shop = orig_shop
end)

T.test("shop scalar ITEMDATABASE native wrappers delegate cleanly", function()
    local orig_native = vise.native
    vise.native = {
        available = function()
            return true
        end,
        handle_valid = function(_h)
            return true
        end,
        call = function(name, _sig, ...)
            if name == "ITEMDATABASE::_ITEMDATABASE_IS_ITEM_BLOCKED" then
                return false
            elseif name == "ITEMDATABASE::_ITEMDATABASE_IS_KEY_VALID" then
                return true
            elseif name == "ITEMDATABASE::_ITEMDATABASE_IS_AWARD_DISABLED" then
                return false
            elseif name == "ITEMDATABASE::_ITEMDATABASE_IS_INTRINSIC_ITEM" then
                return true
            elseif name == "ITEMDATABASE::_ITEMDATABASE_GET_ITEM_SHOP_OVERRIDES_COUNT" then
                return 3
            elseif name == "ITEMDATABASE::_ITEMDATABASE_GET_ACQUIRE_COSTS_COUNT" then
                return 1
            elseif name == "ITEMDATABASE::_ITEMDATABASE_DOES_ITEM_HAVE_TAG" then
                return true
            elseif name == "ITEMDATABASE::_ITEMDATABASE_GET_ITEM_PATHSET" then
                return 9
            elseif name == "ITEMDATABASE::_GET_ITEM_CATEGORY" then
                return 4
            elseif name == "ITEMDATABASE::_ITEMDATABASE_RELEASE_ITEM_COLLECTION" then
                return true
            end
            return true
        end,
    }

    T.equal(Shop.is_item_blocked("0x10"), false)
    T.equal(Shop.is_key_valid("0x10"), true)
    T.equal(Shop.is_award_disabled("0x10"), false)
    T.equal(Shop.is_intrinsic_item("0x10"), true)
    T.equal(Shop.shop_overrides_count("0x10"), 3)
    T.equal(Shop.acquire_costs_count("0x10"), 1)
    T.equal(Shop.has_tag("0x10", "0x20"), true)
    T.equal(Shop.item_pathset("0x10", "0x30"), 9)
    T.equal(Shop.item_category("0x10"), 4)
    T.equal(Shop.release_collection(7), true)

    vise.native = orig_native
end)
