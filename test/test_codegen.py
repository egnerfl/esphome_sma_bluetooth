"""Generate real ESPHome fixtures and check the capacities shared with core.

Run: uv run --no-project --with esphome==2026.11.2 python -m unittest discover -s test -p test_codegen.py
"""

from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


class CodegenTests(unittest.TestCase):
    def generate(self, fixture, child=False):
        work = tempfile.TemporaryDirectory(prefix="sma-codegen-")
        self.addCleanup(work.cleanup)
        root = Path(work.name)
        shutil.copytree(ROOT / "components", root / "components",
                        ignore=shutil.ignore_patterns("__pycache__"))
        shutil.copytree(ROOT / "test/configs", root / "test/configs",
                        ignore=shutil.ignore_patterns(".esphome"))
        if child:
            config = root / "test/configs/subdevices.yaml"
            config.write_text(config.read_text().replace("relation: via", "relation: child"))
        result = subprocess.run(
            [sys.executable, "-m", "esphome", "compile", "--only-generate",
             str(root / "test/configs" / fixture)],
            capture_output=True, text=True,
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        source = root / "test/configs/.esphome/build/sma-regression/src"
        return (source / "esphome/core/defines.h").read_text(), (source / "main.cpp").read_text()

    def test_capacities(self):
        # max_devices=3 reserves 24 sensors, 7 text and 2 binary sensors per inverter;
        # manual.yaml adds explicit entities on top (4 sensors, 2 text, 1 binary).
        for fixture, devices, sensors, texts, binaries in [
            ("automatic.yaml", 3, 72, 21, 6),
            ("manual.yaml", 3, 80, 23, 7),
            ("subdevices.yaml", 4, 73, 21, 6),
        ]:
            with self.subTest(fixture=fixture):
                defines, main = self.generate(fixture)
                self.assertEqual(re.findall(r"^#define ESPHOME_DEVICE_COUNT (\d+)$", defines, re.M), [str(devices)])
                self.assertIn(f"#define ESPHOME_ENTITY_SENSOR_COUNT {sensors}\n", defines)
                self.assertIn(f"#define ESPHOME_ENTITY_TEXT_SENSOR_COUNT {texts}\n", defines)
                self.assertIn(f"#define ESPHOME_ENTITY_BINARY_SENSOR_COUNT {binaries}\n", defines)
                self.assertIn("sma_hub->set_max_devices(3);", main)
                self.assertNotIn("SMA_DC_IDX_SIGNAL_STRENGTH", defines)
                if fixture == "manual.yaml":
                    self.assertNotIn("add_inverter_config", main)
                    self.assertIn("#define USE_SMA_HISTORY_SERVER\n", defines)
                    self.assertIn("sma_hub->set_history_port(8234);", main)
                else:
                    # The archive export is opt-in: no define, no server task
                    self.assertNotIn("USE_SMA_HISTORY_SERVER", defines)
                    self.assertNotIn("set_history_port", main)

    def test_child_relation_is_preserved(self):
        defines, main = self.generate("subdevices.yaml", child=True)
        self.assertIn("#define USE_DEVICE_RELATION\n", defines)
        self.assertRegex(main, r"auxiliary->set_relation\([^;]*DEVICE_RELATION_CHILD\);")


if __name__ == "__main__":
    unittest.main()
