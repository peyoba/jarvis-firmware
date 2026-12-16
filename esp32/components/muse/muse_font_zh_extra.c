/*******************************************************************************
 * Size: 16 px
 * Bpp: 2
 * Opts: --no-compress --no-prefilter --size 16 --bpp 2 --font SourceHanSansSC-Normal.otf --symbols 「」聆 --format lvgl --lv-include lvgl.h --lv-font-name muse_font_zh_extra --lv-fallback lv_font_montserrat_14 -o components/muse/muse_font_zh_extra.c
 ******************************************************************************/

#ifdef LV_LVGL_H_INCLUDE_SIMPLE
#include "lvgl.h"
#else
#include "lvgl.h"
#endif

#ifndef MUSE_FONT_ZH_EXTRA
#define MUSE_FONT_ZH_EXTRA 1
#endif

#if MUSE_FONT_ZH_EXTRA

/*-----------------
 *    BITMAPS
 *----------------*/

/*Store the image of the glyphs*/
static LV_ATTRIBUTE_LARGE_CONST const uint8_t glyph_bitmap[] = {
    /* U+300C "「" */
    0xff, 0xcd, 0x0, 0xd0, 0xd, 0x0, 0xd0, 0xd,
    0x0, 0xd0, 0xd, 0x0, 0xd0, 0xd, 0x0, 0x40,
    0x0,

    /* U+300D "」" */
    0x0, 0x10, 0x7, 0x0, 0x70, 0x7, 0x0, 0x70,
    0x7, 0x0, 0x70, 0x7, 0x0, 0x70, 0x7, 0x3f,
    0xf0,

    /* U+8046 "聆" */
    0x0, 0x0, 0x0, 0x0, 0x3f, 0xfc, 0xa, 0x0,
    0x8, 0x30, 0xa, 0x0, 0x8, 0x30, 0x21, 0x80,
    0xc, 0x30, 0xa0, 0x90, 0xf, 0xf1, 0x84, 0x34,
    0x8, 0x37, 0xa, 0xc, 0x8, 0x30, 0x1, 0x0,
    0xf, 0xf0, 0xff, 0xf0, 0x8, 0x30, 0x0, 0x60,
    0x8, 0x30, 0x0, 0xc0, 0x1e, 0xbc, 0x12, 0x40,
    0x29, 0x30, 0x2e, 0x0, 0x0, 0x30, 0x7, 0x0,
    0x0, 0x30, 0x1, 0x80
};


/*---------------------
 *  GLYPH DESCRIPTION
 *--------------------*/

static const lv_font_fmt_txt_glyph_dsc_t glyph_dsc[] = {
    {.bitmap_index = 0, .adv_w = 0, .box_w = 0, .box_h = 0, .ofs_x = 0, .ofs_y = 0} /* id = 0 reserved */,
    {.bitmap_index = 0, .adv_w = 256, .box_w = 6, .box_h = 11, .ofs_x = 10, .ofs_y = 2},
    {.bitmap_index = 17, .adv_w = 256, .box_w = 6, .box_h = 11, .ofs_x = 0, .ofs_y = -1},
    {.bitmap_index = 34, .adv_w = 256, .box_w = 16, .box_h = 15, .ofs_x = 0, .ofs_y = -1}
};

/*---------------------
 *  CHARACTER MAPPING
 *--------------------*/

static const uint16_t unicode_list_0[] = {
    0x0, 0x1, 0x503a
};

/*Collect the unicode lists and glyph_id offsets*/
static const lv_font_fmt_txt_cmap_t cmaps[] =
{
    {
        .range_start = 12300, .range_length = 20539, .glyph_id_start = 1,
        .unicode_list = unicode_list_0, .glyph_id_ofs_list = NULL, .list_length = 3, .type = LV_FONT_FMT_TXT_CMAP_SPARSE_TINY
    }
};



/*--------------------
 *  ALL CUSTOM DATA
 *--------------------*/

#if LVGL_VERSION_MAJOR == 8
/*Store all the custom data of the font*/
static  lv_font_fmt_txt_glyph_cache_t cache;
#endif

#if LVGL_VERSION_MAJOR >= 8
static const lv_font_fmt_txt_dsc_t font_dsc = {
#else
static lv_font_fmt_txt_dsc_t font_dsc = {
#endif
    .glyph_bitmap = glyph_bitmap,
    .glyph_dsc = glyph_dsc,
    .cmaps = cmaps,
    .kern_dsc = NULL,
    .kern_scale = 0,
    .cmap_num = 1,
    .bpp = 2,
    .kern_classes = 0,
    .bitmap_format = 0,
#if LVGL_VERSION_MAJOR == 8
    .cache = &cache
#endif
};

extern const lv_font_t lv_font_montserrat_14;


/*-----------------
 *  PUBLIC FONT
 *----------------*/

/*Initialize a public general font descriptor*/
#if LVGL_VERSION_MAJOR >= 8
const lv_font_t muse_font_zh_extra = {
#else
lv_font_t muse_font_zh_extra = {
#endif
    .get_glyph_dsc = lv_font_get_glyph_dsc_fmt_txt,    /*Function pointer to get glyph's data*/
    .get_glyph_bitmap = lv_font_get_bitmap_fmt_txt,    /*Function pointer to get glyph's bitmap*/
    .line_height = 15,          /*The maximum line height required by the font*/
    .base_line = 1,             /*Baseline measured from the bottom of the line*/
#if !(LVGL_VERSION_MAJOR == 6 && LVGL_VERSION_MINOR == 0)
    .subpx = LV_FONT_SUBPX_NONE,
#endif
#if LV_VERSION_CHECK(7, 4, 0) || LVGL_VERSION_MAJOR >= 8
    .underline_position = -2,
    .underline_thickness = 1,
#endif
    .dsc = &font_dsc,          /*The custom font data. Will be accessed by `get_glyph_bitmap/dsc` */
#if LV_VERSION_CHECK(8, 2, 0) || LVGL_VERSION_MAJOR >= 9
    .fallback = &lv_font_montserrat_14,
#endif
    .user_data = NULL,
};



#endif /*#if MUSE_FONT_ZH_EXTRA*/

