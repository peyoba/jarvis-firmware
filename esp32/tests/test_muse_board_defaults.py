# SPDX-License-Identifier: Apache-2.0
"""Board defaults ordering without ESP-IDF, hardware, or real credentials."""

import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]


@unittest.skipUnless(shutil.which("bash"), "Bash is required")
class BoardDefaultsTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="muse_board_test_")
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name) / "esp32 with spaces"
        tools = self.root / "tools" / "muse"
        tools.mkdir(parents=True)
        (self.root / "devices").mkdir()
        self.script = tools / "board.sh"
        source = (ROOT / "tools" / "muse" / "board.sh").read_text()
        # Use the supported override; never touch a real build log.
        self.script.write_text(source)
        self.log_file = Path(self.tmp.name) / "build.log"
        bindir = self.root / "bin"
        bindir.mkdir()
        stub = bindir / "idf.py"
        stub.write_text('#!/bin/bash\nprintf "%s\\n" "$@" > "$TEST_IDF_ARGS"\necho "fake build complete"\n')
        stub.chmod(0o755)
        self.args_file = self.root / "args.txt"
        self.env = os.environ.copy()
        self.env.update(
            PATH=str(bindir) + os.pathsep + self.env.get("PATH", ""),
            IDF_PATH="",
            TEST_IDF_ARGS=str(self.args_file),
            MUSE_BUILD_LOG=str(self.log_file),
        )
        self.env.pop("IDF_EXPORT", None)
        self.env.pop("MUSE_BENCH", None)

    def add_local(self, profile="korvo-1"):
        (self.root / "devices" / f"sdkconfig.muse-{profile}.local").write_text("# local test overlay\n")

    def add_token(self):
        (self.root / "sdkconfig.token").write_text('CONFIG_GADGET_SDK_TOKEN=""\n')

    def check_build(self, extras=(), bench=False, board="korvo", profile="korvo-1", target="esp32s31"):
        if bench:
            self.env["MUSE_BENCH"] = "1"
        result = subprocess.run(
            ["bash", str(self.script), "build", board],
            cwd=self.root.parent,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=15,
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        defaults = ["sdkconfig.defaults", "devices/sdkconfig.muse", f"devices/sdkconfig.muse-{profile}"]
        defaults.extend(extras)
        build = f"build-muse-{profile}"
        if bench:
            build += "-bench"
            defaults.append("devices/sdkconfig.muse-bench")
        expected = ["--preview"] if target == "esp32s31" else []
        expected += [
            "-B", build, f"-DIDF_TARGET={target}", f"-DSDKCONFIG={build}/sdkconfig",
            "-DSDKCONFIG_DEFAULTS=" + ";".join(defaults), "build",
        ]
        self.assertEqual(self.args_file.read_text().splitlines(), expected)
        self.assertIn("fake build complete", self.log_file.read_text())

    def test_public_defaults_without_local_files(self):
        self.check_build()

    def test_token_without_local_override(self):
        self.add_token()
        self.check_build(["sdkconfig.token"])

    def test_local_override_without_token(self):
        self.add_local()
        self.check_build(["devices/sdkconfig.muse-korvo-1.local"])

    def test_local_token_and_bench_order(self):
        self.add_local()
        self.add_token()
        self.check_build(["devices/sdkconfig.muse-korvo-1.local", "sdkconfig.token"], bench=True)

    def test_other_board_ignores_korvo_override(self):
        self.add_local()
        self.add_token()
        self.check_build(["sdkconfig.token"], board="s3", profile="waveshare-s3-175c", target="esp32s3")


if __name__ == "__main__":
    unittest.main()
