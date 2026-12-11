// vise::swf driven with GFX files built in memory (gfx_test_files.hpp): a
// DefineFont3 square 'H' checked for the same metrics and coverage as
// scripts/ui_kit_swf_font.py, icon exports drawn as ui_kit_swf_icons.py does,
// unknown names, every truncation, and the kit atlas packed as
// make-ui-kit-atlas.py packs it.

#include "gfx_test_files.hpp"

#include <vise/kit_atlas.hpp>
#include <vise/swf_raster.hpp>

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace {

using namespace vise::swf;
using namespace gfx_test;

#define CHECK(...)                                                                \
    do {                                                                          \
        if (!(__VA_ARGS__)) {                                                     \
            std::fprintf(stderr, "%s:%d: %s\n", __func__, __LINE__, #__VA_ARGS__); \
            return false;                                                         \
        }                                                                         \
    } while (false)

std::vector<uint8_t> test_file()
{
    return font_file({"test_font"});
}

std::vector<uint8_t> two_icons()
{
    return icon_file({{"t.Main_Button_1", false}, {"t.Main_Button_2", true}});
}

const GlyphBitmap* find(const FontRaster& raster, uint32_t code)
{
    for (const auto& glyph : raster.glyphs) {
        if (glyph.code == code)
            return &glyph;
    }
    return nullptr;
}

bool test_square_glyph_metrics()
{
    const auto file = test_file();
    const uint32_t codes[] = {72u, 32u};
    FontRaster raster;
    std::string why;
    CHECK(rasterize_font(file, "test_font", 40, codes, raster, why));
    CHECK(raster.ascent == 32);
    CHECK(raster.descent == 8);
    CHECK(raster.line == 40);
    CHECK(raster.glyphs.size() == 1u); // 32 is not in the font
    const GlyphBitmap* h = find(raster, 72u);
    CHECK(h != nullptr);
    CHECK(h->w == 24);
    CHECK(h->h == 44);
    CHECK(h->xoff == -2);
    CHECK(h->advance == 20);
    CHECK(h->alpha.size() == 24u * 44u);
    CHECK(h->alpha[24u * 24u + 12u] == 255u); // the square's middle
    CHECK(h->alpha[24u * 24u + 0u] == 0u);    // left pad
    CHECK(h->alpha[24u * 2u + 12u] == 0u);    // above the square
    CHECK(h->alpha[24u * 40u + 12u] == 0u);   // below the baseline
    // The name matches without case, as the Python tool does.
    CHECK(rasterize_font(file, "TEST_FONT", 40, codes, raster, why));
    return true;
}

bool test_unknown_font_reports_name()
{
    const auto file = test_file();
    const uint32_t codes[] = {72u};
    FontRaster raster;
    std::string why;
    CHECK(!rasterize_font(file, "other", 40, codes, raster, why));
    CHECK(why.find("other") != std::string::npos);
    CHECK(raster.glyphs.empty());
    return true;
}

bool test_truncated_files_fail_cleanly()
{
    const auto file = test_file();
    const uint32_t codes[] = {72u, 32u};
    for (std::size_t n = 0; n < file.size(); ++n) {
        std::vector<uint8_t> cut(file.begin(), file.begin() + static_cast<std::ptrdiff_t>(n));
        FontRaster raster;
        std::string why;
        (void)rasterize_font(cut, "test_font", 40, codes, raster, why);
    }
    // Cut inside the glyph's outline (the 13 bytes after it and the End tag go too).
    std::vector<uint8_t> cut(file.begin(), file.end() - 17);
    FontRaster raster;
    std::string why;
    CHECK(!rasterize_font(cut, "test_font", 40, codes, raster, why));
    CHECK(raster.glyphs.empty() && !why.empty());
    return true;
}

// A glyph's outline ends inside its own bytes: one missing its end record is
// refused, not finished from the code table after it. An empty outline that
// has its end record is still a glyph.
bool test_glyph_needs_its_end_record()
{
    const uint32_t codes[] = {72u};
    auto open = square_glyph();
    open.pop_back(); // the end record's last bits
    std::vector<uint8_t> tags;
    tag(tags, 75, font_tag_body("test_font", open));
    const auto broken = gfx_file(tags);
    FontRaster raster;
    std::string why;
    CHECK(!rasterize_font(broken, "test_font", 40, codes, raster, why));
    CHECK(raster.glyphs.empty());
    CHECK(why.find("no end") != std::string::npos);

    std::vector<uint8_t> empty_tags;
    tag(empty_tags, 75, font_tag_body("test_font", {0x10u, 0x00u})); // 1 fill bit, then the end
    CHECK(rasterize_font(gfx_file(empty_tags), "test_font", 40, codes, raster, why));
    CHECK(raster.glyphs.size() == 1u && raster.glyphs[0].w == 4);
    return true;
}

bool test_bad_sizes_refused()
{
    const auto file = test_file();
    const uint32_t codes[] = {72u};
    FontRaster raster;
    std::string why;
    CHECK(!rasterize_font(file, "test_font", 0, codes, raster, why));
    CHECK(!rasterize_font(file, "test_font", 100000, codes, raster, why));
    std::vector<uint8_t> packed = file;
    packed[0] = 'C'; // zlib-packed files are not read
    CHECK(!rasterize_font(packed, "test_font", 40, codes, raster, why));
    CHECK(!why.empty());
    return true;
}

bool pixel_is(const IconBitmap& icon, int32_t x, int32_t y, uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
    const std::size_t at = (static_cast<std::size_t>(y) * static_cast<std::size_t>(icon.w) +
                            static_cast<std::size_t>(x)) * 4u;
    return icon.rgba[at] == r && icon.rgba[at + 1u] == g && icon.rgba[at + 2u] == b &&
           icon.rgba[at + 3u] == a;
}

bool test_icon_square_renders()
{
    const auto file = two_icons();
    const auto names = list_exports(file);
    CHECK(names.size() == 2u);
    CHECK(names[0] == "t.Main_Button_1");
    IconBitmap icon;
    std::string why;
    CHECK(render_icon(file, "t.Main_Button_1", 1.0 / 20.0, 1, icon, why));
    CHECK(icon.w == 22);
    CHECK(icon.h == 22);
    CHECK(icon.rgba.size() == 22u * 22u * 4u);
    CHECK(pixel_is(icon, 11, 11, 255, 0, 0, 255));
    CHECK(pixel_is(icon, 0, 0, 0, 0, 0, 0));
    return true;
}

bool test_icon_stroke_widens()
{
    const auto file = two_icons();
    IconBitmap icon;
    std::string why;
    // 400 twips long, 40 wide at 1/20 px a twip: 20 x 2 px, half the width
    // added at each end and side, plus the pad.
    CHECK(render_icon(file, "t.Main_Button_2", 1.0 / 20.0, 1, icon, why));
    CHECK(icon.w == 24);
    CHECK(icon.h == 4);
    CHECK(pixel_is(icon, 12, 2, 255, 255, 255, 255));
    return true;
}

bool test_icon_unknown_export()
{
    const auto file = two_icons();
    IconBitmap icon;
    std::string why;
    CHECK(!render_icon(file, "t.Main_Button_9", 1.0 / 20.0, 1, icon, why));
    CHECK(why.find("t.Main_Button_9") != std::string::npos);
    CHECK(!render_icon(file, "t.Main_Button_1", 0.0, 1, icon, why));
    CHECK(!render_icon(file, "t.Main_Button_1", 1000.0, 1, icon, why));
    return true;
}

bool test_icon_truncated_files()
{
    const auto file = two_icons();
    for (std::size_t n = 0; n < file.size(); ++n) {
        std::vector<uint8_t> cut(file.begin(), file.begin() + static_cast<std::ptrdiff_t>(n));
        IconBitmap icon;
        std::string why;
        (void)list_exports(cut);
        (void)render_icon(cut, "t.Main_Button_1", 1.0 / 20.0, 1, icon, why);
        (void)render_icon(cut, "t.Main_Button_2", 1.0 / 20.0, 1, icon, why);
    }
    // Cut inside the export table's last name: nothing is read from it.
    std::vector<uint8_t> cut(file.begin(), file.end() - 5);
    IconBitmap icon;
    std::string why;
    CHECK(list_exports(cut).empty());
    CHECK(!render_icon(cut, "t.Main_Button_1", 1.0 / 20.0, 1, icon, why));
    CHECK(icon.rgba.empty() && !why.empty());
    return true;
}

std::vector<uint8_t> place_tag(uint32_t depth, uint32_t character, bool big_colour = false)
{
    std::vector<uint8_t> place;
    u8(place, big_colour ? 0x0Au : 0x02u); // character (+ colour transform)
    u16(place, depth);
    u16(place, character);
    if (big_colour) {
        BitWriter w;
        w.ub(0, 1);  // no add terms
        w.ub(1, 1);  // mult terms
        w.ub(15, 4); // 15 bits each: the largest the format holds
        for (int k = 0; k < 4; ++k)
            w.sb(16383, 15);
        place.insert(place.end(), w.bytes.begin(), w.bytes.end());
    }
    std::vector<uint8_t> out;
    tag(out, 26, place);
    return out;
}

std::vector<uint8_t> sprite_of(uint32_t id, const std::vector<uint8_t>& frame_tags)
{
    std::vector<uint8_t> out;
    u16(out, id);
    u16(out, 1); // frames
    out.insert(out.end(), frame_tags.begin(), frame_tags.end());
    u16(out, 1u << 6); // show frame
    u16(out, 0);       // end
    return out;
}

std::vector<uint8_t> with_export(std::vector<uint8_t> tags, uint32_t id, const std::string& name,
                                 bool nul = true)
{
    std::vector<uint8_t> table;
    u16(table, 1u);
    u16(table, id);
    text(table, name);
    if (nul)
        u8(table, 0);
    tag(tags, 56, table);
    return gfx_file(tags);
}

// An export name is read inside its tag: one without its NUL does not run on
// into the End tag's zero.
bool test_export_name_ends_in_its_tag()
{
    std::vector<uint8_t> tags;
    tag(tags, 32, shape_tag_body(1u, 400, 0u));
    tag(tags, 39, sprite_tag_body(2u, 1u));
    CHECK(list_exports(with_export(tags, 2u, "t.Main_Button_1")).size() == 1u);
    CHECK(list_exports(with_export(tags, 2u, "t.Main_Button_1", false)).empty());
    return true;
}

// A part removed before the first frame shows is not drawn.
bool test_removed_parts_are_not_drawn()
{
    std::vector<uint8_t> frame = place_tag(1u, 1u);
    const auto line = place_tag(2u, 3u);
    frame.insert(frame.end(), line.begin(), line.end());
    std::vector<uint8_t> remove2;
    u16(remove2, 2u);
    tag(frame, 28, remove2); // RemoveObject2: depth 2
    const auto again = place_tag(3u, 3u);
    frame.insert(frame.end(), again.begin(), again.end());
    std::vector<uint8_t> remove1;
    u16(remove1, 3u);
    u16(remove1, 3u);
    tag(frame, 5, remove1); // RemoveObject: character 3 at depth 3
    std::vector<uint8_t> tags;
    tag(tags, 32, shape_tag_body(1u, 400, 0u));
    tag(tags, 32, shape_tag_body(3u, 400, 40u));
    tag(tags, 39, sprite_of(2u, frame));
    IconBitmap icon;
    std::string why;
    CHECK(render_icon(with_export(tags, 2u, "t.Main_Button_1"), "t.Main_Button_1", 1.0 / 20.0, 1,
                      icon, why));
    CHECK(icon.w == 22 && icon.h == 22); // the square alone
    return true;
}

// A sprite placed many times is expanded each time: the icon's whole work is
// bounded, so 8 levels of 8 copies (16.7 million parts) are refused quickly.
bool test_icon_work_is_bounded()
{
    std::vector<uint8_t> tags;
    tag(tags, 32, shape_tag_body(1u, 400, 0u));
    for (uint32_t id = 2u; id <= 9u; ++id) {
        std::vector<uint8_t> frame;
        for (uint32_t depth = 1u; depth <= 8u; ++depth) {
            const auto place = place_tag(depth, id - 1u);
            frame.insert(frame.end(), place.begin(), place.end());
        }
        tag(tags, 39, sprite_of(id, frame));
    }
    IconBitmap icon;
    std::string why;
    CHECK(!render_icon(with_export(tags, 9u, "t.Main_Button_1"), "t.Main_Button_1", 1.0 / 20.0, 1,
                       icon, why));
    CHECK(why.find("too many parts") != std::string::npos);
    return true;
}

// Colour transforms that multiply up through nested sprites are refused
// before their products leave 64 bits.
bool test_icon_colour_growth_refused()
{
    std::vector<uint8_t> tags;
    tag(tags, 32, shape_tag_body(1u, 400, 0u));
    for (uint32_t id = 2u; id <= 9u; ++id)
        tag(tags, 39, sprite_of(id, place_tag(1u, id - 1u, true)));
    IconBitmap icon;
    std::string why;
    CHECK(!render_icon(with_export(tags, 9u, "t.Main_Button_1"), "t.Main_Button_1", 1.0 / 20.0, 1,
                       icon, why));
    CHECK(why.find("colour") != std::string::npos);
    return true;
}

// A line thinner than a pixel is drawn a pixel wide; the bounds hold that
// width, so it stays off the pad rows.
bool test_thin_line_stays_inside()
{
    const auto file = two_icons();
    IconBitmap icon;
    std::string why;
    CHECK(render_icon(file, "t.Main_Button_2", 0.01, 1, icon, why));
    CHECK(icon.w == 7 && icon.h == 3);
    for (int32_t x = 0; x < icon.w; ++x) {
        CHECK(icon.rgba[static_cast<std::size_t>(x) * 4u + 3u] == 0u); // top pad row
        CHECK(icon.rgba[(static_cast<std::size_t>(2 * icon.w + x)) * 4u + 3u] == 0u);
    }
    CHECK(icon.rgba[(static_cast<std::size_t>(icon.w + 3)) * 4u + 3u] > 0u);
    return true;
}

const std::vector<std::string> kit_faces = {"gta_art_deco_regular", "gta_art_deco_bold",
                                            "gta_art_deco_condensed_bold",
                                            "gta_art_deco_condensed_heavy"};

const vise::core::KitIcon* rect_named(const std::vector<vise::core::KitIcon>& list, const char* name)
{
    for (const auto& r : list) {
        if (r.name == name)
            return &r;
    }
    return nullptr;
}

bool test_atlas_packs_like_the_python_tool()
{
    const auto fonts = font_file(kit_faces);
    const auto icons = icon_file({{"platform_xbsx.input_icons.Main_Button_30", false}});
    vise::core::KitAtlas atlas;
    std::string why;
    CHECK(vise::core::build_kit_atlas(fonts, icons, atlas, why));
    CHECK(atlas.width == 2048u);
    CHECK(atlas.height == 256u);
    CHECK(atlas.rgba.size() == 2048u * 256u * 4u);
    // The kit's own shapes come first, as the Python tool places them.
    CHECK(atlas.shapes.size() == 15u);
    const auto* white = rect_named(atlas.shapes, "white");
    CHECK(white && white->x == 0u && white->y == 0u && white->w == 8u && white->h == 8u);
    CHECK(atlas.rgba[0] == 255u && atlas.rgba[3] == 255u);
    const auto* circle = rect_named(atlas.shapes, "circle");
    CHECK(circle && circle->x == 9u && circle->w == 64u);
    const std::size_t centre = (32u * 2048u + 9u + 32u) * 4u;
    const std::size_t corner = (0u * 2048u + 9u) * 4u;
    CHECK(atlas.rgba[centre + 3u] == 255u && atlas.rgba[corner + 3u] == 0u);
    const auto* lock = rect_named(atlas.shapes, "lock");
    CHECK(lock && lock->x == 504u && lock->w == 32u);
    const auto* backdrop = rect_named(atlas.shapes, "backdrop");
    CHECK(backdrop && backdrop->x == 538u && backdrop->y == 1u && backdrop->w == 5u && backdrop->h == 4u);
    const std::size_t purple = (1u * 2048u + 538u) * 4u; // BACKDROP[0][0]
    CHECK(atlas.rgba[purple] == 97u && atlas.rgba[purple + 1u] == 61u && atlas.rgba[purple + 2u] == 104u);
    const auto* alert = rect_named(atlas.shapes, "alert_backdrop");
    CHECK(alert && alert->x == 546u);
    // The stand-ins point at shapes; the button follows the shapes, cropped by its pad.
    const auto* tick = rect_named(atlas.icons, "tick");
    const auto* check = rect_named(atlas.shapes, "check");
    CHECK(tick && check && tick->x == check->x && tick->y == check->y);
    CHECK(rect_named(atlas.icons, "arrow_right") && rect_named(atlas.icons, "lock"));
    const auto* btn_a = rect_named(atlas.icons, "btn_a");
    CHECK(btn_a && btn_a->x == 554u && btn_a->y == 1u);
    CHECK(btn_a->w == 13u && btn_a->h == 13u); // 400 twips at 40/1280
    CHECK(atlas.icons.size() == 5u);
    const std::size_t red = ((btn_a->y + 6u) * 2048u + btn_a->x + 6u) * 4u;
    CHECK(atlas.rgba[red] == 255u && atlas.rgba[red + 1u] == 0u && atlas.rgba[red + 3u] == 255u);
    // Then the fonts: four faces at 30 and 60 px.
    CHECK(atlas.fonts.size() == 8u);
    const char* faces[] = {"plain", "bold", "condensed", "heavy"};
    for (std::size_t i = 0; i < atlas.fonts.size(); ++i) {
        const auto& font = atlas.fonts[i];
        CHECK(font.face == faces[i / 2u]);
        CHECK(font.size == (i % 2u == 0u ? 30u : 60u));
        CHECK(font.pad == 2);
        CHECK(font.glyphs.size() == 1u); // only 'H' is in the test fonts
        // The square fills the rows from size/2 above the baseline to it.
        const int32_t size = static_cast<int32_t>(font.size);
        CHECK(font.cap_top == font.ascent + 2 - size / 2);
        CHECK(font.cap == size / 2);
    }
    // Shelf packing: the first glyph right of the button, the next face at
    // that size 1 px to its right.
    const auto& first = atlas.fonts[0].glyphs[0];
    CHECK(first.code == 72u && first.x == btn_a->x - 1u + btn_a->w + 2u + 1u && first.y == 0u);
    CHECK(atlas.fonts[2].glyphs[0].x == first.x + first.w + 1u);
    // Glyph pixels are white with the coverage as alpha.
    const std::size_t mid = ((static_cast<std::size_t>(first.y) + 20u) * 2048u +
                             first.x + first.w / 2u) * 4u;
    CHECK(atlas.rgba[mid] == 255u && atlas.rgba[mid + 1u] == 255u && atlas.rgba[mid + 3u] == 255u);
    return true;
}

// A row is as tall as its tallest glyph, so every face at 30 px is placed
// before any at 60 px: no row mixes the two, and the game's own fonts fit
// 2048x1024, the size the game makes a picture of (it made none of 2048x2048).
bool test_atlas_places_each_size_together()
{
    const auto fonts = font_file(kit_faces);
    const auto icons = icon_file({{"platform_xbsx.input_icons.Main_Button_30", false}});
    vise::core::KitAtlas atlas;
    std::string why;
    CHECK(vise::core::build_kit_atlas(fonts, icons, atlas, why));
    CHECK(atlas.fonts.size() == 8u);
    uint32_t last_small = 0u;
    uint32_t first_large = 0xFFFFFFFFu;
    for (const auto& font : atlas.fonts) {
        CHECK(font.glyphs.size() == 1u);
        const uint32_t at = font.glyphs[0].y * 2048u + font.glyphs[0].x;
        if (font.size == 30u)
            last_small = at > last_small ? at : last_small;
        else
            first_large = at < first_large ? at : first_large;
    }
    CHECK(last_small < first_large);
    // the fonts themselves keep their order: each face at 30, then at 60
    CHECK(atlas.fonts[0].face == "plain" && atlas.fonts[0].size == 30u);
    CHECK(atlas.fonts[1].face == "plain" && atlas.fonts[1].size == 60u);
    CHECK(atlas.fonts[7].face == "heavy" && atlas.fonts[7].size == 60u);
    return true;
}

bool test_atlas_needs_every_face()
{
    const auto fonts = font_file({"gta_art_deco_regular", "gta_art_deco_condensed_bold",
                                  "gta_art_deco_condensed_heavy"});
    const auto icons = icon_file({{"platform_xbsx.input_icons.Main_Button_30", false}});
    vise::core::KitAtlas atlas;
    std::string why;
    CHECK(!vise::core::build_kit_atlas(fonts, icons, atlas, why));
    CHECK(why.find("gta_art_deco_bold") != std::string::npos);
    // No buttons at all: the fonts still make an atlas, with no icons.
    CHECK(vise::core::build_kit_atlas(font_file(kit_faces), icon_file({}), atlas, why));
    CHECK(atlas.icons.size() == 4u); // the stand-ins only
    CHECK(rect_named(atlas.icons, "btn_a") == nullptr);
    return true;
}


bool test_truncated_font_header_and_tags_report_cut_short()
{
    const uint32_t codes[] = {72u};
    // Valid 8-byte GFX signature + 1-byte RECT, truncated before frame rate/count.
    std::vector<uint8_t> short_header = {'G', 'F', 'X', 10, 9, 0, 0, 0, 0};
    FontRaster raster;
    std::string why;
    CHECK(!rasterize_font(short_header, "test_font", 40, codes, raster, why));
    CHECK(why.find("cut short") != std::string::npos);

    // Long tag header (length == 63) truncated before its 4-byte length field.
    std::vector<uint8_t> trunc_long = {'G', 'F', 'X', 10, 16, 0, 0, 0, 0, 0, 30, 1, 0};
    u16(trunc_long, (75u << 6) | 63u);
    u16(trunc_long, 10u); // only 2 of 4 length bytes
    CHECK(!rasterize_font(trunc_long, "test_font", 40, codes, raster, why));
    CHECK(why.find("cut short") != std::string::npos);

    // Tag whose declared length extends past EOF.
    std::vector<uint8_t> trunc_body = {'G', 'F', 'X', 10, 20, 0, 0, 0, 0, 0, 30, 1, 0};
    u16(trunc_body, (75u << 6) | 20u);
    u8(trunc_body, 0u); // only 1 of 20 bytes
    CHECK(!rasterize_font(trunc_body, "test_font", 40, codes, raster, why));
    CHECK(why.find("cut short") != std::string::npos);
    return true;
}

bool test_glyph_new_styles_validation()
{
    const uint32_t codes[] = {72u};
    // Unsupported fill style type (0x10 linear gradient) inside StateNewStyles.
    {
        BitWriter w;
        w.ub(1, 4); // nfill
        w.ub(0, 4); // nline
        w.ub(0, 1); // style change
        w.ub(16, 5); // StateNewStyles
        std::vector<uint8_t> shape = w.bytes;
        u8(shape, 1u);    // 1 fill style
        u8(shape, 0x10u); // unsupported gradient fill type
        u8(shape, 0u);    // would be misread as 0 line styles if loop just broke
        u8(shape, 0x00u); // nfill=0, nline=0
        u8(shape, 0x00u); // EndShapeRecord
        std::vector<uint8_t> tags;
        tag(tags, 75, font_tag_body("test_font", shape));
        FontRaster raster;
        std::string why;
        CHECK(!rasterize_font(gfx_file(tags), "test_font", 40, codes, raster, why));
        CHECK(why.find("no end") != std::string::npos);
    }
    // Extended 0xFF line-style count (0 lines) inside StateNewStyles succeeds cleanly.
    {
        BitWriter w;
        w.ub(1, 4);
        w.ub(0, 4);
        w.ub(0, 1);
        w.ub(16, 5); // StateNewStyles
        std::vector<uint8_t> shape = w.bytes;
        u8(shape, 0u);    // 0 fill styles
        u8(shape, 0xFFu); // extended line-style count
        u16(shape, 0u);   // 0 line styles
        u8(shape, 0x10u); // nfill=1, nline=0
        u8(shape, 0x00u); // EndShapeRecord
        std::vector<uint8_t> tags;
        tag(tags, 75, font_tag_body("test_font", shape));
        FontRaster raster;
        std::string why;
        CHECK(rasterize_font(gfx_file(tags), "test_font", 40, codes, raster, why));
        CHECK(raster.glyphs.size() == 1u);
    }
    return true;
}

bool test_negative_font_metrics_refused()
{
    const uint32_t codes[] = {72u};
    const auto check_case = [&](int16_t raw_asc, int16_t raw_desc) {
        auto body = font_tag_body("test_font");
        // Layout starts 11 bytes before the end: ascent(2) descent(2) leading(2) adv(2) bounds(1) kern(2).
        const std::size_t asc_pos = body.size() - 11u;
        const uint16_t asc_u = static_cast<uint16_t>(raw_asc);
        const uint16_t desc_u = static_cast<uint16_t>(raw_desc);
        body[asc_pos] = static_cast<uint8_t>(asc_u & 0xFFu);
        body[asc_pos + 1u] = static_cast<uint8_t>((asc_u >> 8) & 0xFFu);
        body[asc_pos + 2u] = static_cast<uint8_t>(desc_u & 0xFFu);
        body[asc_pos + 3u] = static_cast<uint8_t>((desc_u >> 8) & 0xFFu);
        std::vector<uint8_t> tags;
        tag(tags, 75, body);
        FontRaster raster;
        std::string why;
        if (rasterize_font(gfx_file(tags), "test_font", 40, codes, raster, why))
            return false;
        return why.find("broken metrics") != std::string::npos;
    };
    // Large negative ascent paired with large positive descent (total height > 0).
    CHECK(check_case(-10000, 20000));
    // Raw -1 at px=40 rounds via ceil(-1 * 40 / 20480) to 0 if not rejected pre-scaling.
    CHECK(check_case(-1, 4096));
    CHECK(check_case(16384, -1));
    return true;
}

bool test_icon_truncated_header_and_sprite()
{
    IconBitmap icon;
    std::string why;
    // Valid 8-byte header + 1 byte (RECT nbits = 0 => header needs 5 bytes, only 1 present).
    std::vector<uint8_t> short_header = {'G', 'F', 'X', 10, 9, 0, 0, 0, 0};
    CHECK(!render_icon(short_header, "t.Main_Button_1", 1.0 / 20.0, 1, icon, why));
    CHECK(why.find("cut short") != std::string::npos);

    // DefineSprite with only 2 bytes (missing 2-byte frame count).
    std::vector<uint8_t> tags;
    tag(tags, 39, {2u, 0u});
    CHECK(!render_icon(with_export(tags, 2u, "t.Main_Button_1"), "t.Main_Button_1", 1.0 / 20.0, 1,
                       icon, why));
    CHECK(why.find("cut short") != std::string::npos);
    return true;
}

bool test_icon_shape_requires_end_record()
{
    std::vector<uint8_t> shape;
    u16(shape, 1u);
    u8(shape, 0u); // 0-bit bounds RECT
    u8(shape, 1u); // 1 solid fill
    u8(shape, 0u);
    u8(shape, 255u);
    u8(shape, 0u);
    u8(shape, 0u);
    u8(shape, 255u);
    u8(shape, 0u); // 0 line styles
    BitWriter w;
    w.ub(1, 4); // nfill
    w.ub(0, 4); // nline
    w.ub(0, 1);
    w.ub(0x05, 5); // move + fill1
    w.ub(10, 5);
    w.sb(0, 10);
    w.sb(0, 10);
    w.ub(1, 1);
    // One horizontal straight edge; intentionally omit EndShapeRecord (000000).
    w.ub(1, 1);
    w.ub(1, 1);
    w.ub(8, 4); // 10 bits
    w.ub(0, 1);
    w.ub(0, 1);
    w.sb(100, 10);
    // Pad remaining bits of the last byte with 1s so br.p reaches end without seeing fl==0.
    while (w.bit != 0)
        w.ub(1, 1);
    shape.insert(shape.end(), w.bytes.begin(), w.bytes.end());

    std::vector<uint8_t> tags;
    tag(tags, 32, shape);
    tag(tags, 39, sprite_tag_body(2u, 1u));
    IconBitmap icon;
    std::string why;
    CHECK(!render_icon(with_export(tags, 2u, "t.Main_Button_1"), "t.Main_Button_1", 1.0 / 20.0, 1,
                       icon, why));
    CHECK(why.find("does not draw") != std::string::npos);
    return true;
}

bool test_icon_zero_area_rejected()
{
    // A filled-only horizontal line (y0 == y1 == 0) has zero height when pad == 0.
    std::vector<uint8_t> shape;
    u16(shape, 1u);
    u8(shape, 0u);
    u8(shape, 1u);
    u8(shape, 0u);
    u8(shape, 255u);
    u8(shape, 0u);
    u8(shape, 0u);
    u8(shape, 255u);
    u8(shape, 0u);
    BitWriter w;
    w.ub(1, 4);
    w.ub(0, 4);
    w.ub(0, 1);
    w.ub(0x05, 5);
    w.ub(10, 5);
    w.sb(0, 10);
    w.sb(0, 10);
    w.ub(1, 1);
    w.ub(1, 1);
    w.ub(1, 1);
    w.ub(8, 4);
    w.ub(0, 1);
    w.ub(0, 1);
    w.sb(200, 10);
    w.ub(0, 1); // EndShapeRecord
    w.ub(0, 5);
    shape.insert(shape.end(), w.bytes.begin(), w.bytes.end());

    std::vector<uint8_t> tags;
    tag(tags, 32, shape);
    tag(tags, 39, sprite_tag_body(2u, 1u));
    IconBitmap icon;
    std::string why;
    CHECK(!render_icon(with_export(tags, 2u, "t.Main_Button_1"), "t.Main_Button_1", 1.0 / 20.0, 0,
                       icon, why));
    CHECK(why.find("nothing to draw") != std::string::npos);
    CHECK(icon.w == 0 && icon.h == 0 && icon.rgba.empty());
    return true;
}

bool test_atlas_rejects_out_of_range_glyph_xoff()
{
    // Build a glyph positioned at x = 30,000,000 twips (~43,943 px at 30 px -> overflows int16_t xoff).
    BitWriter w;
    w.ub(1, 4);
    w.ub(0, 4);
    w.ub(0, 1);
    w.ub(0x05, 5);
    w.ub(26, 5);
    w.sb(30000000, 26);
    w.sb(-10240, 26);
    w.ub(1, 1);
    const auto edge = [&w](int32_t dx, int32_t dy) {
        w.ub(1, 1);
        w.ub(1, 1);
        w.ub(14, 4);
        w.ub(0, 1);
        if (dx == 0) {
            w.ub(1, 1);
            w.sb(dy, 16);
        } else {
            w.ub(0, 1);
            w.sb(dx, 16);
        }
    };
    edge(10240, 0);
    edge(0, 10240);
    edge(-10240, 0);
    edge(0, -10240);
    w.ub(0, 1);
    w.ub(0, 5);

    std::vector<uint8_t> tags;
    for (const auto& name : kit_faces)
        tag(tags, 75, font_tag_body(name, w.bytes));
    vise::core::KitAtlas atlas;
    std::string why;
    CHECK(!vise::core::build_kit_atlas(gfx_file(tags), icon_file({}), atlas, why));
    CHECK(why.find("out-of-range glyph metrics") != std::string::npos);
    return true;
}

} // namespace

int main()
{
    struct Test {
        const char* name;
        bool (*fn)();
    };
    const Test tests[] = {
        {"square_glyph_metrics", test_square_glyph_metrics},
        {"unknown_font_reports_name", test_unknown_font_reports_name},
        {"truncated_files_fail_cleanly", test_truncated_files_fail_cleanly},
        {"glyph_needs_its_end_record", test_glyph_needs_its_end_record},
        {"bad_sizes_refused", test_bad_sizes_refused},
        {"icon_square_renders", test_icon_square_renders},
        {"icon_stroke_widens", test_icon_stroke_widens},
        {"icon_unknown_export", test_icon_unknown_export},
        {"icon_truncated_files", test_icon_truncated_files},
        {"export_name_ends_in_its_tag", test_export_name_ends_in_its_tag},
        {"removed_parts_are_not_drawn", test_removed_parts_are_not_drawn},
        {"icon_work_is_bounded", test_icon_work_is_bounded},
        {"icon_colour_growth_refused", test_icon_colour_growth_refused},
        {"thin_line_stays_inside", test_thin_line_stays_inside},
        {"atlas_packs_like_the_python_tool", test_atlas_packs_like_the_python_tool},
        {"atlas_places_each_size_together", test_atlas_places_each_size_together},
        {"atlas_needs_every_face", test_atlas_needs_every_face},
        {"truncated_font_header_and_tags_report_cut_short", test_truncated_font_header_and_tags_report_cut_short},
        {"glyph_new_styles_validation", test_glyph_new_styles_validation},
        {"negative_font_metrics_refused", test_negative_font_metrics_refused},
        {"icon_truncated_header_and_sprite", test_icon_truncated_header_and_sprite},
        {"icon_shape_requires_end_record", test_icon_shape_requires_end_record},
        {"icon_zero_area_rejected", test_icon_zero_area_rejected},
        {"atlas_rejects_out_of_range_glyph_xoff", test_atlas_rejects_out_of_range_glyph_xoff},
    };
    int failed = 0;
    for (const auto& test : tests) {
        const bool ok = test.fn();
        std::printf("%s: %s\n", test.name, ok ? "ok" : "FAILED");
        if (!ok)
            ++failed;
    }
    return failed == 0 ? 0 : 1;
}
