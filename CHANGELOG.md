# Changelog

## 2.0.0

**Breaking.** Inverters must be listed in the configuration. Works on ESPHome 2025.8 and newer, including 2026.12.

ESPHome 2026.12 builds the lists of entities and devices at code generation and rejects `App.register_sensor`, `register_text_sensor`, `register_binary_sensor` and `register_device` at compile time. Run-time discovery of entities (issue #11) is therefore replaced by entities generated from the configuration.

### Changed

- Inverters must be listed under `inverters:` (`mac_address`, optional `name`, `password`). Each one is declared as a sub-device with 24 sensors, 7 text sensors and 2 binary sensors, named exactly as the run-time entities of 1.x were.
- Sub-device IDs are still the FNV-1a hash of the MAC, so Home Assistant keeps the existing devices and their renames.
- `discovery` defaults to `true` only while `inverters:` is empty. It scans, logs every unlisted inverter with the YAML to add it, and never creates entities.
- The ESP no longer reboots after discovering inverters.
- `max_devices` is obsolete and ignored (a warning is logged).
- The inverter-level options `update_interval` and `dynamic_interval` are available inside `inverters:`; `optional_sensors` selects `efficiency`, `insulation_resistance`, `residual_current`, `wakeup_time`, `grid_standard` and `inverter_time`.
- Pin `source:` to a release tag, for example `github://egnerfl/esphome_sma_bluetooth@v2.0.0`.

### Fixed

- Build failure on ESPHome 2026.12 (#11).
- printf format warnings (`%d`/`%u` with `uint32_t` arguments).
- No use of the deprecated `get_object_id_hash()` any more.

### Removed

- Run-time creation of sensors, text sensors, binary sensors and devices, and the entity-capacity reservation hack that supported it.

## 1.0.0

Last release that creates entities at run time. Works with ESPHome up to 2026.11.
