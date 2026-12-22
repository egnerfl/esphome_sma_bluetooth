"""Add the device relation to subdevices.yaml when the installed ESPHome supports it."""

import inspect
from pathlib import Path
import sys


def relation_supported():
    import esphome.core.config as core_config

    return "relation" in inspect.getsource(core_config)


def prepare(config: Path, relation: str = "via"):
    text = config.read_text()
    if relation_supported() and "relation:" not in text:
        config.write_text(text.replace("name: Auxiliary\n", f"name: Auxiliary\n      relation: {relation}\n"))


if __name__ == "__main__":
    prepare(Path(sys.argv[1]))
