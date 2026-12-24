#include "../include/texture_metadata.hpp"
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <stdio.h>

int main() {
    acv::Tag tag = {{'A','C','V','U','I','2','X',0},1,2,1,4,2};
    uint8_t dds[128] = {};
    memcpy(dds,"DDS ",4);
    uint32_t header = 124, pixel_header = 32;
    memcpy(dds+4,&header,4); memcpy(dds+76,&pixel_header,4);
    memcpy(dds+12,&tag.physical_height,4); memcpy(dds+16,&tag.physical_width,4);
    memcpy(dds+32,&tag,sizeof tag);
    acv::Tag parsed{};
    assert(acv::parse_tag(dds,sizeof dds,parsed));
    assert(!acv::parse_tag(dds,127,parsed));
    dds[32] = '?'; assert(!acv::parse_tag(dds,sizeof dds,parsed)); dds[32] = 'A';
    dds[16] = 8; assert(!acv::parse_tag(dds,sizeof dds,parsed)); dds[16] = 4;
    dds[48] = 0; assert(!acv::parse_tag(dds,sizeof dds,parsed)); dds[48] = 1;
    uint8_t pixels[40] = {}; // Two ARGB rows with four padding bytes each.
    pixels[3] = 7; pixels[7] = 255; pixels[20+3] = 9;
    pixels[11] = 100; pixels[20+15] = 200;
    uint8_t mask[2] = {};
    assert(acv::build_alpha(mask,tag,pixels,20,21,4,2));
    assert(mask[0] == 255 && mask[1] == 200);
    assert(!acv::build_alpha(mask,tag,pixels,15,21,4,2));
    assert(!acv::build_alpha(mask,tag,pixels,20,21,2,2));
    assert(!acv::build_alpha(mask,tag,pixels,20,999,4,2));
    uint8_t argb4444[] = {0,0xf0,0,0x70};
    assert(acv::alpha_at(argb4444,4,26,0,0) == 15);
    assert(acv::alpha_at(argb4444,4,26,1,0) == 7);
    uint8_t dxt1[16] = {};
    dxt1[4] = 3; dxt1[8+7] = 0xc0;
    assert(acv::alpha_at(dxt1,16,0x31545844,0,0) == 0);
    assert(acv::alpha_at(dxt1,16,0x31545844,1,0) == 255);
    assert(acv::alpha_at(dxt1,16,0x31545844,7,3) == 0);
    dxt1[0] = 1; assert(acv::alpha_at(dxt1,16,0x31545844,0,0) == 255);
    uint8_t dxt3[16] = {}; dxt3[0] = 0xf1; dxt3[7] = 0xa0;
    assert(acv::alpha_at(dxt3,16,0x33545844,0,0) == 17);
    assert(acv::alpha_at(dxt3,16,0x33545844,1,0) == 255);
    assert(acv::alpha_at(dxt3,16,0x33545844,3,3) == 170);
    uint8_t dxt5[16] = {255,0,2};
    assert(acv::alpha_at(dxt5,16,0x35545844,0,0) == 218);
    dxt5[0] = 0; dxt5[1] = 255; dxt5[2] = 6;
    assert(acv::alpha_at(dxt5,16,0x35545844,0,0) == 0);
    dxt5[2] = 7; assert(acv::alpha_at(dxt5,16,0x35545844,0,0) == 255);
    assert(acv::alpha_at(pixels,20,22,0,0) == 255);
    // A non-integer scale must include every covered source texel.
    tag.logical_width = 3;
    uint8_t uneven[3];
    assert(acv::build_alpha(uneven,tag,pixels,20,21,4,2));
    assert(uneven[0] == 255 && uneven[1] == 255 && uneven[2] == 200);
    // Version-2 P8 uses an RGBA palette on disk, BGRA8 on the GPU, including all mips.
    uint8_t p8[1163] = {};
    memcpy(p8,dds,128);
    acv::Tag special = {{'A','C','V','U','I','2','X',0},2,2,1,4,2};
    memcpy(p8+32,&special,sizeof special);
    acv::put32(p8+8,0x2100f); acv::put32(p8+28,3); acv::put32(p8+108,0x401008);
    acv::put32(p8+80,0x20); acv::put32(p8+88,8);
    p8[128]=255; p8[131]=7; p8[134]=255; p8[135]=200;
    p8[1153]=1; p8[1162]=1;
    assert(acv::parse_tag(p8,sizeof p8,parsed));
    assert(acv::upload_size(p8,sizeof p8) == 172);
    uint8_t expanded[172] = {};
    assert(acv::prepare_upload(p8,sizeof p8,expanded,sizeof expanded));
    assert(expanded[128]==0 && expanded[130]==255 && expanded[131]==7);
    assert(expanded[132]==255 && expanded[134]==0 && expanded[135]==200);
    assert(expanded[168]==255 && expanded[171]==200); // Last mip, not just the top level.
    assert(acv::u32(expanded+80)==0x41 && acv::u32(expanded+88)==32);
    assert(acv::build_alpha(mask,special,expanded+128,16,21,4,2) && mask[0]==200);
    assert(!acv::prepare_upload(p8,sizeof p8,expanded,sizeof expanded-1));
    assert(!acv::upload_size(p8,sizeof p8-1));
    acv::put32(p8+28,33); assert(!acv::upload_size(p8,sizeof p8)); acv::put32(p8+28,3);
    p8[40]=1; assert(!acv::parse_tag(p8,sizeof p8,parsed)); p8[40]=2;
    // A depth-one volume becomes a temporary 2D upload without changing DXT bytes.
    uint8_t volume[160] = {};
    memcpy(volume,dds,128); memcpy(volume+32,&special,sizeof special);
    acv::put32(volume+8,0x8a1007); acv::put32(volume+24,1); acv::put32(volume+28,2);
    acv::put32(volume+80,4); acv::put32(volume+84,0x35545844);
    acv::put32(volume+108,0x401008); acv::put32(volume+112,0x200000);
    volume[128]=200; volume[159]=73;
    uint8_t flat[160];
    assert(acv::prepare_upload(volume,sizeof volume,flat,sizeof flat));
    assert(!acv::u32(flat+24) && !acv::u32(flat+112) && !(acv::u32(flat+8)&0x800000));
    assert(!memcmp(flat+128,volume+128,32));
    acv::put32(volume+24,2); assert(!acv::upload_size(volume,sizeof volume));
    acv::put32(volume+24,1); acv::put32(volume+112,0x200200);
    assert(!acv::upload_size(volume,sizeof volume));

    // Exhaustively verify optimized build_alpha matches alpha_at reference across all formats & scales.
    auto reference_build = [](uint8_t* out, const acv::Tag& t, const uint8_t* src,
                              size_t pitch, uint32_t fmt, uint32_t aw, uint32_t ah) {
        for (uint32_t y = 0; y < t.logical_height; ++y) {
            uint32_t top = uint64_t(y) * ah / t.logical_height;
            uint32_t bottom = (uint64_t(y + 1) * ah + t.logical_height - 1) / t.logical_height;
            for (uint32_t x = 0; x < t.logical_width; ++x) {
                uint32_t left = uint64_t(x) * aw / t.logical_width;
                uint32_t right = (uint64_t(x + 1) * aw + t.logical_width - 1) / t.logical_width;
                uint8_t maximum = 0;
                for (uint32_t py = top; py < bottom; ++py)
                    for (uint32_t px = left; px < right; ++px) {
                        uint8_t a = acv::alpha_at(src, pitch, fmt, px, py);
                        if (a > maximum) maximum = a;
                    }
                out[size_t(y) * t.logical_width + x] = maximum;
            }
        }
    };
    const uint32_t formats[] = {
        20, 21, 22, 23, 24, 25, 26, 28, 30, 32, 33,
        0x31545844, 0x33545844, 0x35545844
    };
    struct SizeCase { uint32_t lw, lh, pw, ph; };
    const SizeCase cases[] = {
        {1, 1, 2, 2}, {3, 3, 6, 6}, {5, 7, 10, 14}, {16, 12, 32, 24},
        {7, 5, 12, 9}, {300, 3, 600, 5}, {28, 35, 71, 65}, {26, 26, 64, 48}
    };
    static uint8_t buf[65536];
    static uint8_t got[4096], want[4096];
    uint32_t seed = 0x12345678u;
    for (size_t i = 0; i < sizeof buf; ++i) {
        seed = seed * 1664525u + 1013904223u;
        buf[i] = uint8_t(seed >> 24);
    }
    for (uint32_t fmt : formats) {
        for (const auto& c : cases) {
            acv::Tag t = {{'A','C','V','U','I','2','X',0}, 1, c.lw, c.lh, c.pw, c.ph};
            bool compressed = fmt == 0x31545844 || fmt == 0x33545844 || fmt == 0x35545844;
            size_t min_p = acv::minimum_pitch(c.pw, fmt);
            size_t pitch = min_p + 13; // Non-aligned padded pitch
            size_t rows = compressed ? ((c.ph + 3) / 4) : c.ph;
            assert(pitch * rows <= sizeof buf);
            assert(size_t(c.lw) * c.lh <= sizeof got);
            memset(got, 0xcc, size_t(c.lw) * c.lh);
            memset(want, 0xdd, size_t(c.lw) * c.lh);
            assert(acv::build_alpha(got, t, buf, pitch, fmt, c.pw, c.ph));
            reference_build(want, t, buf, pitch, fmt, c.pw, c.ph);
            assert(memcmp(got, want, size_t(c.lw) * c.lh) == 0);
        }
    }
    // LoveParty captured DDS matching, logical UI dimension math and v1 header tagging.
    assert(acv::is_loveparty_photo_dds("SCREENSHOT/LoveParty_Poto_05.dds"));
    assert(acv::is_loveparty_photo_dds("SCREENSHOT\\loveparty_poto_00.DDS"));
    assert(acv::is_loveparty_photo_dds("LoveParty_Poto_04.dds"));
    assert(acv::is_loveparty_photo_dds("D:\\Games\\AyoDance\\SCREENSHOT\\LoveParty_Poto_12.dds"));
    assert(!acv::is_loveparty_photo_dds(nullptr));
    assert(!acv::is_loveparty_photo_dds(""));
    assert(!acv::is_loveparty_photo_dds("SCREENSHOT/LoveParty_Poto_.dds"));
    assert(!acv::is_loveparty_photo_dds("SCREENSHOT/LoveParty_Poto_05.jpg"));
    assert(!acv::is_loveparty_photo_dds("SCREENSHOT/LoveParty_Poto_05.dds.tmp"));
    assert(!acv::is_loveparty_photo_dds("SCREENSHOT/LoveParty_Poto_ab.dds"));
    assert(!acv::is_loveparty_photo_dds("loveparty_re_photo_large_a.dds"));
    assert(!acv::is_power_of_two(0) && acv::is_power_of_two(1) && acv::is_power_of_two(256));
    assert(!acv::is_power_of_two(285) && !acv::is_power_of_two(480) && !acv::is_power_of_two(532));

    uint32_t lw = 0, lh = 0;
    assert(acv::compute_logical_ui_dimensions(532, 654, 2560, 1440, lw, lh) && lw == 284 && lh == 349);
    assert(acv::compute_logical_ui_dimensions(480, 480, 2560, 1440, lw, lh) && lw == 256 && lh == 256);
    assert(acv::compute_logical_ui_dimensions(399, 490, 1920, 1080, lw, lh) && lw == 284 && lh == 348);
    assert(acv::compute_logical_ui_dimensions(360, 360, 1920, 1080, lw, lh) && lw == 256 && lh == 256);
    assert(acv::compute_logical_ui_dimensions(799, 981, 3840, 2160, lw, lh) && lw == 284 && lh == 349);
    assert(acv::compute_logical_ui_dimensions(720, 720, 3840, 2160, lw, lh) && lw == 256 && lh == 256);
    assert(acv::compute_logical_ui_dimensions(535, 654, 3440, 1440, lw, lh) && lw == 285 && lh == 349);
    assert(acv::compute_logical_ui_dimensions(480, 480, 3440, 1440, lw, lh) && lw == 256 && lh == 256);
    assert(acv::compute_logical_ui_dimensions(333, 409, 1600, 900, lw, lh) && lw == 284 && lh == 349);
    assert(acv::compute_logical_ui_dimensions(445, 546, 1600, 1200, lw, lh) && lw == 285 && lh == 349);
    assert(acv::compute_logical_ui_dimensions(380, 465, 1280, 1024, lw, lh) && lw == 285 && lh == 349);
    assert(!acv::compute_logical_ui_dimensions(285, 349, 1024, 768, lw, lh));
    assert(!acv::compute_logical_ui_dimensions(285, 349, 1366, 768, lw, lh));
    assert(!acv::compute_logical_ui_dimensions(267, 349, 1280, 720, lw, lh));
    assert(!acv::compute_logical_ui_dimensions(380, 465, 768, 1024, lw, lh));
    assert(!acv::compute_logical_ui_dimensions(222, 272, 800, 600, lw, lh));
    assert(!acv::compute_logical_ui_dimensions(1, 1, 2560, 1440, lw, lh));

    uint8_t cap[128] = {};
    memcpy(cap, "DDS ", 4);
    acv::put32(cap + 4, 124); acv::put32(cap + 8, 0x100f);
    acv::put32(cap + 12, 654); acv::put32(cap + 16, 532);
    acv::put32(cap + 76, 32); acv::put32(cap + 80, 0x41); acv::put32(cap + 88, 32);
    acv::put32(cap + 108, 0x1000);
    acv::Tag cap_tag{};
    assert(!acv::tag_dds_header_v1(cap, 127, 2560, 1440, &cap_tag));
    assert(!acv::tag_dds_header_v1(cap, sizeof cap, 1024, 768, &cap_tag));
    assert(!acv::tag_dds_header_v1(cap, sizeof cap, 1366, 768, &cap_tag));
    cap[32] = 1; assert(!acv::tag_dds_header_v1(cap, sizeof cap, 2560, 1440, &cap_tag)); cap[32] = 0;
    acv::put32(cap + 112, 0x200000); assert(!acv::tag_dds_header_v1(cap, sizeof cap, 2560, 1440, &cap_tag)); acv::put32(cap + 112, 0);
    // Palette DDS must be rejected and leave reserved bytes zeroed.
    acv::put32(cap + 80, 0x20); acv::put32(cap + 88, 8);
    assert(!acv::tag_dds_header_v1(cap, sizeof cap, 2560, 1440, &cap_tag));
    for (size_t i = 0; i < sizeof(acv::Tag); ++i) assert(cap[32 + i] == 0);
    acv::put32(cap + 80, 0x41); acv::put32(cap + 88, 32);
    assert(acv::tag_dds_header_v1(cap, sizeof cap, 2560, 1440, &cap_tag));
    assert(cap_tag.version == 1 && cap_tag.logical_width == 284 && cap_tag.logical_height == 349 &&
           cap_tag.physical_width == 532 && cap_tag.physical_height == 654);
    assert(acv::parse_tag(cap, sizeof cap, parsed) && parsed.logical_width == 284 && parsed.logical_height == 349);
    assert(!acv::tag_dds_header_v1(cap, sizeof cap, 2560, 1440, &cap_tag)); // Already tagged.
    puts("DDS v1/v2 tags, palette/volume upload normalization, capture tagging and logical alpha checks passed");
}
