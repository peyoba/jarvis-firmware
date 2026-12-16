"""Regression checks for the optional reference-derived owner avatar."""
import hashlib
import importlib.util
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
AVATAR = ROOT / "components/muse/avatar"

HARNESS = r'''
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <string.h>
#include "muse_pixel.h"
static uint16_t full[512 * 512], tile[520 * 512];
int main(void) {
    const int sizes[] = {32, 64, 96, 128, 192, 256, 320, 512};
    assert(muse_pixel_accent((muse_mode_t)-1) == muse_pixel_accent(MUSE_MODE_IDLE));
    assert(muse_pixel_accent(MUSE_MODE_COUNT) == muse_pixel_accent(MUSE_MODE_IDLE));
    for (unsigned s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++) {
        int size = sizes[s];
        muse_pixel_set_size(size);
        for (int mode = 0; mode < MUSE_MODE_COUNT; mode++) {
            for (int state = 0; state < 3; state++) {
                muse_pose_t p = {.mode = mode, .t = 20 + state * .11f,
                    .mode_t = state ? 2 : 0, .level = state * .5f,
                    .happy = state == 2 ? 1 : 0};
                muse_pixel_render(&p);
                muse_pixel_scale(full, size, 0, size-1, 0, size-1);
                int lit = 0;
                for (int i = 0; i < size * size; i++) lit += full[i] != 0;
                assert((mode == MUSE_MODE_OFF && state) ? lit == 0 : lit > 0);
                /* Non-zero x/y origin and padded stride, as LVGL's decoder uses. */
                int x0 = size/4, x1 = size*3/4, y0 = size/3, y1 = size*2/3;
                int w = x1-x0+1, stride = w+7;
                memset(tile, 0xa5, sizeof(tile));
                muse_pixel_scale(tile, stride, x0, x1, y0, y1);
                for (int y = y0; y <= y1; y++) {
                    for (int x = x0; x <= x1; x++)
                        assert(tile[(y-y0)*stride+x-x0] == full[y*size+x]);
                    for (int x = w; x < stride; x++)
                        assert(tile[(y-y0)*stride+x] == 0xa5a5);
                }
            }
        }
    }
    muse_pose_t invalid = {.mode = (muse_mode_t)-1, .t = NAN,
        .mode_t = NAN, .level = INFINITY, .happy = -5};
    muse_pixel_render(&invalid);
    muse_pixel_render(0);
    muse_pixel_set_size(600);  /* capped at 512 */
    muse_pixel_scale(full, 512, 0, 511, 0, 511);
    memset(tile, 0xa5, sizeof(tile));
    muse_pixel_scale(tile, 512, -1, 10, 0, 10);
    muse_pixel_scale(tile, 512, 0, 512, 0, 10);
    muse_pixel_scale(tile, 1, 0, 10, 0, 10);
    muse_pixel_set_size(0);
    muse_pixel_scale(tile, 512, 0, 10, 0, 10);
    muse_pixel_set_size(-1);
    muse_pixel_scale(tile, 512, 0, 10, 0, 10);
    for (unsigned i = 0; i < sizeof(tile)/sizeof(tile[0]); i++) assert(tile[i] == 0xa5a5);
    return 0;
}
'''


class OwnerAvatarPreparationTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        try:
            from PIL import Image
        except ImportError:
            raise unittest.SkipTest("Pillow is optional for image preparation")
        cls.Image = Image
        spec = importlib.util.spec_from_file_location(
            "prepare_owner_avatar", ROOT / "tools/muse/prepare_owner_avatar.py")
        cls.prepare = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(cls.prepare)

    def test_removes_only_edge_connected_neutral_background(self):
        image = self.Image.new("RGB", (20, 20), (200, 200, 200))
        for y in range(5, 15):
            for x in range(5, 15):
                image.putpixel((x, y), (240, 130, 70))
        image.putpixel((10, 10), (200, 200, 200))
        result, box = self.prepare.remove_background(image)
        self.assertEqual(box, (5, 5, 15, 15))
        self.assertEqual(result.getpixel((0, 0))[3], 0)
        self.assertEqual(result.getpixel((10, 10))[3], 255)

    def test_rgb565_channels(self):
        self.assertEqual(self.prepare.rgb565((255, 0, 0)), 0xf800)
        self.assertEqual(self.prepare.rgb565((0, 255, 0)), 0x07e0)
        self.assertEqual(self.prepare.rgb565((0, 0, 255)), 0x001f)
        self.assertEqual(self.prepare.rgb565((0, 0, 0)), 0)

    def test_ui_uses_full_invalidation_for_detailed_avatar(self):
        cmake = (ROOT / "components/muse/CMakeLists.txt").read_text()
        ui = (ROOT / "components/muse/muse_ui.c").read_text()
        self.assertIn('EXISTS "${COMPONENT_DIR}/avatar/muse_avatar_rgb565.h"', cmake)
        self.assertIn("PRIVATE MUSE_AVATAR_BITMAP=1", cmake)
        block = ui[ui.index("static void invalidate_muse(void)"):]
        bitmap_branch = block.split("#ifdef MUSE_AVATAR_BITMAP", 1)[1].split("#endif", 1)[0]
        self.assertIn("lv_obj_invalidate(s_canvas);", bitmap_branch)
        self.assertIn("return;", bitmap_branch)


@unittest.skipUnless((AVATAR / "muse_avatar_rgb565.h").exists(), "No local bitmap avatar installed")
class OwnerAvatarRendererTests(unittest.TestCase):
    def test_asset_has_complete_pixel_data_and_original_digest(self):
        header = (AVATAR / "muse_avatar_rgb565.h").read_text()
        data = header.split("= {", 1)[1]
        self.assertEqual(len(re.findall(r"0x[0-9a-f]{4}", data)), 192 * 192)
        source = AVATAR / "owner_reference.png"
        self.assertIn(hashlib.sha256(source.read_bytes()).hexdigest(), header)

    def test_renderer_strips_modes_and_bounds_with_sanitizers(self):
        with tempfile.TemporaryDirectory(dir=os.environ.get("PI_SCRATCH_DIR")) as tmp:
            tmp = Path(tmp)
            source = tmp / "avatar_test.c"
            source.write_text(HARNESS)
            exe = tmp / "avatar_test"
            command = [os.environ.get("CC", "cc"), "-O1", "-g", "-Wall", "-Werror",
                       "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                       "-fno-omit-frame-pointer", "-I", str(ROOT / "components/muse"),
                       str(source), str(AVATAR / "muse_pixel.c"), "-lm", "-o", str(exe)]
            subprocess.run(command, check=True, capture_output=True, text=True)
            subprocess.run([str(exe)], check=True, capture_output=True, text=True)


if __name__ == "__main__":
    unittest.main()
