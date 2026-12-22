"""Generate real ESPHome fixtures and check the capacities shared with core.

Run: uv run --no-project --with esphome==2026.12.2 python -m unittest discover -s test -p test_codegen.py
"""

from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

from esphome.helpers import fnv1a_32bit_hash


ROOT = Path(__file__).resolve().parents[1]


def relation_supported():
    import inspect
    import esphome.core.config as core_config

    return "relation" in inspect.getsource(core_config)


class CodegenTests(unittest.TestCase):
    def generate(self, fixture, child=False):
        work = tempfile.TemporaryDirectory(prefix="sma-codegen-")
        self.addCleanup(work.cleanup)
        root = Path(work.name)
        shutil.copytree(ROOT / "components", root / "components",
                        ignore=shutil.ignore_patterns("__pycache__"))
        shutil.copytree(ROOT / "test/configs", root / "test/configs",
                        ignore=shutil.ignore_patterns(".esphome"))
        if relation_supported():
            # Newer ESPHome requires a relation on user-defined devices, older ones reject it
            config = root / "test/configs/subdevices.yaml"
            relation = "child" if child else "via"
            config.write_text(config.read_text().replace("name: Auxiliary\n", f"name: Auxiliary\n      relation: {relation}\n"))
        result = subprocess.run(
            [sys.executable, "-m", "esphome", "compile", "--only-generate",
             str(root / "test/configs" / fixture)],
            capture_output=True, text=True,
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        source = root / "test/configs/.esphome/build/sma-regression/src"
        return (source / "esphome/core/defines.h").read_text(), (source / "main.cpp").read_text()

    def test_capacities(self):
        # Every inverter in `inverters:` gets 24 sensors, 7 text sensors, 2 binary
        # sensors and a sub-device; manual.yaml declares its entities by hand and
        # creates no sub-device.
        for fixture, devices, sensors, texts, binaries in [
            ("automatic.yaml", 3, 72, 21, 6),
            ("manual.yaml", None, 8, 2, 1),
            ("subdevices.yaml", 4, 73, 21, 6),
        ]:
            with self.subTest(fixture=fixture):
                defines, main = self.generate(fixture)
                counts = re.findall(r"^#define ESPHOME_DEVICE_COUNT (\d+)$", defines, re.M)
                self.assertEqual(counts, [] if devices is None else [str(devices)])
                self.assertIn(f"#define ESPHOME_ENTITY_SENSOR_COUNT {sensors}\n", defines)
                self.assertIn(f"#define ESPHOME_ENTITY_TEXT_SENSOR_COUNT {texts}\n", defines)
                self.assertIn(f"#define ESPHOME_ENTITY_BINARY_SENSOR_COUNT {binaries}\n", defines)
                self.assertNotIn("max_devices", main)
                if fixture == "manual.yaml":
                    self.assertNotIn("add_inverter_config", main)
                    self.assertIn("#define USE_SMA_HISTORY_SERVER\n", defines)
                    self.assertIn("sma_hub->set_history_port(8234);", main)
                else:
                    self.assertIn("add_inverter_config", main)
                    # The archive export is opt-in: no define, no server task
                    self.assertNotIn("USE_SMA_HISTORY_SERVER", defines)
                    self.assertNotIn("set_history_port", main)

    def test_sub_device_ids_match_run_time_discovery(self):
        # 1.x derived the sub-device id from the FNV-1a hash of the MAC, so Home
        # Assistant keeps its devices (and their renames) across the update.
        _, main = self.generate("automatic.yaml")
        for mac in ["00:80:25:AA:BB:01", "00:80:25:AA:BB:02", "00:80:25:AA:BB:03"]:
            clean = mac.replace(":", "")
            self.assertIn(f"set_device_id({fnv1a_32bit_hash(mac)});", main)
            self.assertIn(f'set_name("SMA {clean}");', main)

    def test_names_and_optional_sensors(self):
        defines, main = self.generate("named.yaml")
        self.assertIn('set_name("Sunny Boy East");', main)
        self.assertIn('set_name("SMA 008025AABB02");', main)
        self.assertIn("set_efficiency_sensor", main)
        self.assertIn("set_grid_standard_sensor", main)
        self.assertIn("set_dynamic_interval(true)", main)
        self.assertIn("set_update_interval_ms(30000)", main)
        # 24 sensors and 7 text sensors per inverter, plus the 4 optional sensors
        # and 2 optional text sensors of the first one
        self.assertIn("#define ESPHOME_ENTITY_SENSOR_COUNT 52\n", defines)
        self.assertIn("#define ESPHOME_ENTITY_TEXT_SENSOR_COUNT 16\n", defines)

    def test_without_inverters_only_discovery_runs(self):
        defines, main = self.generate("bare.yaml")
        self.assertIn("sma_hub->set_discovery_enabled(true);", main)
        self.assertNotIn("USE_DEVICES", defines)

    def test_child_relation_is_preserved(self):
        if not relation_supported():
            self.skipTest("this ESPHome has no device relations")
        defines, main = self.generate("subdevices.yaml", child=True)
        self.assertIn("#define USE_DEVICE_RELATION\n", defines)
        self.assertRegex(main, r"auxiliary->set_relation\([^;]*DEVICE_RELATION_CHILD\);")


if __name__ == "__main__":
    unittest.main()
