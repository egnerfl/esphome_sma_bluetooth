# ESPHome SMA Bluetooth Component

ESPHome external component for reading data from SMA solar inverters via Bluetooth Classic. Supports **multiple inverters** on a single ESP32 — each inverter you list appears as a **separate sub-device** in Home Assistant with its full sensor set.

> **Version 2.0 is a breaking change.** ESPHome 2026.12 no longer allows creating entities at run time, so inverters must now be listed under `inverters:` (works on ESPHome 2025.8 and newer). See [Upgrading from 1.x](#upgrading-from-1x).

## Features

- **Multi-inverter support** — connect to 1-10+ SMA inverters sequentially from one ESP32
- **Inverter discovery helper** — scans for nearby SMA inverters and logs the YAML to add for each one
- **Sub-devices** — each inverter appears as its own device in Home Assistant
- **Smart password handling** — configurable default password list, per-inverter overrides, auto-caching of working passwords
- **Full sensor set** — AC/DC power, voltage, current, frequency, energy, temperature, status
- **Inverter clock sync** — once a day the inverter clock is set from the ESP's SNTP time when it is off by more than 60 s (also repairs inverters whose RTC was reset by a dead backup battery)
- **Event log / fault reporting** — newest entry of the inverter's event log and an active-fault flag
- **Archive export (opt-in)** — download the inverter's stored 5-minute data, daily yields and event log as CSV over HTTP
- **Generated entities** — every inverter in `inverters:` gets the full sensor set without listing sensors by hand

## Requirements

- **ESP32 (original only)** — ESP32-S2/S3/C3/C6 do NOT support Bluetooth Classic
- **ESP-IDF framework** (not Arduino)
- **ESPHome 2025.8+**, tested in CI against 2025.8, 2025.12, 2026.6, 2026.11, 2026.12 and the latest release (entities are declared at build time)
- **Home Assistant 2025.7.0+** (for sub-device display)

## Quick Start

### 1. Find your inverters

Flash a minimal config first. Without `inverters:` the component only scans and logs what it finds:

```yaml
external_components:
  - source: github://egnerfl/esphome_sma_bluetooth@v2.0.0
    components: [sma_bluetooth]

sma_bluetooth:
```

The log then shows, for every SMA inverter in range:

```
Found SMA inverter 'SN: 2100123456'. Add it to the configuration to get its sensors:
  sma_bluetooth:
    inverters:
      - mac_address: "00:80:25:AA:BB:CC"
```

### 2. List them

```yaml
sma_bluetooth:
  passwords:
    - "0000"
    - "1111"
  inverters:
    - mac_address: "00:80:25:AA:BB:CC"
      name: "East Roof"
    - mac_address: "00:80:25:DD:EE:FF"
      name: "West Roof"
    - mac_address: "00:80:25:11:22:33"
      name: "Garage"
      password: "1234"
```

Every listed inverter becomes a sub-device named `name` (or `SMA <MAC without colons>` when no name is set) with 24 sensors, 7 text sensors and 2 binary sensors (see [Generated entities](#generated-entities)). A per-inverter `password` overrides the default list.

### Manual Mode (explicit sensors)

```yaml
sma_bluetooth:
  id: sma_hub
  discovery: false

sensor:
  - platform: sma_bluetooth
    sma_bluetooth_id: sma_hub
    mac_address: "00:80:25:AA:BB:CC"
    password: "0000"
    update_interval: 60s
    pv1:
      voltage:
        name: "DC Voltage"
      active_power:
        name: "DC Power"
    frequency:
      name: "Grid Frequency"
    energy_production_day:
      name: "Daily Energy"
    total_energy_production:
      name: "Total Energy"
```

See `examples/` for more configurations.

## ESP32 Configuration

Your YAML must use the ESP-IDF framework (BT Classic sdkconfig options are set automatically by the component):

```yaml
esp32:
  board: esp32dev
  framework:
    type: esp-idf
```

## Hub Configuration

| Option | Default | Description |
|--------|---------|-------------|
| `inverters` | (empty) | Inverters to read: `mac_address` (required), `name`, `password`, `update_interval` (`60s`), `dynamic_interval` (`false`), `optional_sensors` |
| `discovery` | `true` without `inverters:`, otherwise `false` | Scan for inverters that are not listed yet and log the YAML to add them |
| `passwords` | `["0000", "1111"]` | Default passwords to try |
| `query_delay` | `200ms` | Delay between data queries to one inverter |
| `inter_inverter_delay` | `5s` | Delay between polling different inverters |
| `max_devices` | | Obsolete, ignored. The number of inverters is the length of `inverters:` |
| `history_server` | (off) | Opt-in archive export over HTTP, see below |

### Generated entities

Entity names are the same as in 1.x, so entity IDs stay the same when the sub-device name is unchanged.

| Platform | Entities |
|----------|----------|
| `sensor` | `Voltage L1-L3`, `Current L1-L3`, `Power L1-L3`, `DC Voltage / DC Current / DC Power MPPT1-2`, `Power`, `Grid Frequency`, `Energy Today`, `Total Energy`, `Temperature`, `Signal Strength`, `Operating Time`, `Feed-in Time`, `Last Event Code` |
| `text_sensor` | `Status`, `Serial Number`, `Firmware Version`, `Device Type`, `Device Class`, `MAC Address`, `Last Event` |
| `binary_sensor` | `Grid Connection`, `Fault Active` |

`optional_sensors` adds more per inverter, because many models do not report them: `efficiency`, `insulation_resistance`, `residual_current`, `wakeup_time` (sensors) and `grid_standard`, `inverter_time` (text sensors).

```yaml
sma_bluetooth:
  inverters:
    - mac_address: "00:80:25:AA:BB:CC"
      name: "East Roof"
      update_interval: 30s
      dynamic_interval: true   # poll at half speed while the inverter feeds less than 50 W
      optional_sensors: [efficiency, grid_standard]
```

## Upgrading from 1.x

Version 2.0 works on ESPHome 2025.8 and newer, including 2026.12. Run-time discovery of entities is gone, because ESPHome no longer lets a component create entities or devices while the device runs.

1. Read the MAC of each inverter. Your existing sub-devices in Home Assistant are named `SMA <MAC without colons>`, for example `SMA 0080251AF252` is `00:80:25:1A:F2:52`.
2. List every inverter under `inverters:`. Without a `name:` the sub-device keeps the 1.x name `SMA <MAC>`.
3. Remove `max_devices`. It is ignored now.
4. Change `source:` to `github://egnerfl/esphome_sma_bluetooth@v2.0.0` (pin a release instead of a commit or `main`).

Home Assistant keeps the sub-devices (including renames you made in HA), because their device IDs are derived from the MAC exactly as before. Entity names are unchanged, but ESPHome 2026.12 itself changes how entity keys are computed, so check the entities and energy dashboard after the first update.

To keep run-time discovery, pin `@v1.0.0`. It only builds on ESPHome 2026.11 and older.

### `history_server` (archive export)

SMA inverters keep their own archives: 5-minute energy readings for the last
few months, daily lifetime totals for years, and the user event log. With
`history_server` the ESP serves them as CSV, for example to backfill Home
Assistant or InfluxDB after installing the ESP, to compare against the utility
meter, or to document faults.

```yaml
sma_bluetooth:
  history_server:
    port: 8234  # default
```

Without this block no server task is started and no port is opened.

| Request | Returns |
|---------|---------|
| `GET /history?days=N` | 5-minute data of the last N days (1–180, `all` = 120): `timestamp,datetime,inverter_mac,total_kwh,power_w` |
| `GET /history?from=EPOCH&to=EPOCH` | 5-minute data for a time window |
| `GET /history?type=daily&years=N` | Daily lifetime totals (default 4 years, `all` = since 2000), or `&start_year=YYYY`: `timestamp,date,inverter_mac,total_kwh,day_kwh` |
| `GET /history?type=events` | User event log, default the last 400 days, or `&from=EPOCH&to=EPOCH`: `timestamp,datetime,inverter_mac,entry_id,event_code,flags,category,type,group,tag,description` |

Add `&mac=AA:BB:CC:DD:EE:FF` to export one inverter only; otherwise all
inverters are exported one after the other.

```bash
curl -o daily.csv 'http://sma-reader.local:8234/history?type=daily&years=all'
```

Notes:

- Polling pauses while an export runs. Large exports (many days of 5-minute
  data, many years of daily totals) take several minutes per inverter, so use
  a generous client timeout (e.g. `curl -m 900`).
- Requests are refused (HTTP 503) while the ESP clock is not synchronized or
  polling is paused with `set_paused()`. Inverters that are off (at night)
  show up as a `# … connect/logon failed` line.
- `from`/`to` are epoch seconds **in the inverter's clock**, and timestamps are
  exported as the inverter stores them. This lets you read out inverters whose
  clock is wrong, for example records dated 2001 after an RTC reset.
- Lines starting with `#` are status comments (e.g. `pandas.read_csv(..., comment="#")`).
- There is no authentication, the same as the ESPHome web server without a
  password. Only enable it on a trusted network.

## Available Sensors

### Sensor Platform (numeric values)

| Key | Unit | Description |
|-----|------|-------------|
| `phase_a/b/c.voltage` | V | AC voltage per phase |
| `phase_a/b/c.current` | A | AC current per phase |
| `phase_a/b/c.active_power` | W | AC power per phase |
| `pv1/pv2.voltage` | V | DC voltage per MPPT |
| `pv1/pv2.current` | A | DC current per MPPT |
| `pv1/pv2.active_power` | W | DC power per MPPT |
| `frequency` | Hz | Grid frequency |
| `energy_production_day` | kWh | Daily energy yield |
| `total_energy_production` | kWh | Lifetime energy yield |
| `inverter_module_temp` | °C | Module temperature |
| `bt_signal_strength` | % | Bluetooth signal |
| `today_generation_time` | h | Operating time |
| `total_generation_time` | h | Feed-in time |
| `last_event_code` | — | Code of the newest event-log entry (diagnostic) |
| `efficiency` | % | AC/DC conversion efficiency (only published with ≥ 100 W DC; 0 while not feeding) |
| `insulation_resistance` | kΩ | PV array insulation resistance (Riso), if the inverter reports it |
| `residual_current` | mA | Residual / leakage current, if the inverter reports it |

### Text Sensor Platform

| Key | Description |
|-----|-------------|
| `inverter_status` | Operating status |
| `serial_number` | Inverter serial number |
| `software_version` | Firmware version |
| `device_type` | Device type label |
| `device_class` | Device class |
| `mac_address` | Bluetooth MAC address |
| `inverter_time` | Inverter clock |
| `last_event` | Newest event-log entry as text, e.g. `Time adjusted / new time` |
| `grid_standard` | Configured country / grid standard (e.g. `[DE] VDE-AR-N4105`), read once, if the inverter reports it |

### Binary Sensor Platform

| Key | Description |
|-----|-------------|
| `grid_relay` | Grid relay state (on = closed) |
| `inverter_fault` | On while the newest event-log entry is an incoming error |

## How It Works

The ESP32 can only maintain one Bluetooth Classic SPP connection at a time. This component polls inverters **sequentially**:

```
[Discover] → [Connect Inv1] → [Read] → [Disconnect] → [Connect Inv2] → ...
```

A full cycle for 3 inverters takes ~45-60 seconds.

With `dynamic_interval: true` on the sensor platform, an inverter is polled at its `update_interval` only while it feeds more than 50 W; otherwise every 2× the interval, but at least every 5 minutes (dawn, dusk, overcast days).

Insulation resistance, residual current and grid standard are not available on every model (for example the SB x000TL-20/-21 answer these queries with an error). The queries are treated as optional, and the sensors simply stay `unknown`.

Besides the measurements, each poll also:

- **sets the inverter clock** once per day (as soon as SNTP time is valid) when it differs by more than 60 s. Differences over a year are treated as a bad read and skipped, unless the inverter clock is before 2020, which means its RTC was reset. An invalid inverter time zone (`0x88888888`) is replaced by the ESP's standard-time offset, because the inverter ignores a set-time request that carries it.
- **reads the user event log** for the last 7 days every 4th cycle, or every cycle while a fault is active. The newest entry feeds `last_event` / `last_event_code`; `inverter_fault` is on while that entry is an incoming error (category 2, type 0).

### Discovery and Passwords

1. **Declared inverters**: every inverter under `inverters:` is a sub-device with its sensors from the moment the ESP boots, even while the inverter is off (at night), so Home Assistant always sees the full entity list.
2. **Discovery scan**: with `discovery: true` (the default while `inverters:` is empty) the component scans every 5 minutes and logs each SMA inverter that is not declared yet, together with the YAML to add it. It never creates entities by itself.
3. **Password cache**: the password that worked for an inverter is saved to flash (NVS) and tried first after the next reboot.

### Sub-Devices

Each inverter is declared as a separate ESPHome `Device` at build time, with a stable ID derived from its MAC address. In Home Assistant, this means:
- Each inverter appears as its own device under the ESP32 hub
- Sensors are grouped per inverter
- The parent ESP32 device shows as the "via device"

## Development

See [CONTRIBUTING.md](CONTRIBUTING.md) for setup, testing, and architecture details.

### Run protocol tests (no hardware needed)

```bash
.venv/bin/pio test -e native
```

### Compile with ESPHome (Docker)

Mount the local component directory for development:

```bash
docker run --rm \
  -v /path/to/config.yaml:/config/config.yaml \
  -v /path/to/esphome_sma_bluetooth:/local_component \
  ghcr.io/esphome/esphome compile /config/config.yaml
```

The config YAML should reference the local component:

```yaml
external_components:
  - source:
      type: local
      path: /local_component/components
    components: [sma_bluetooth]
```

## Credits

Based on protocol implementations from:
- [keerekeerweere/esphome_smabluetooth](https://github.com/keerekeerweere/esphome_smabluetooth)
- [darrylb123/ESP32_SMA-Inverter-MQTT](https://github.com/darrylb123/ESP32_SMA-Inverter-MQTT)
- [stuartpittaway/SMASolarMQTT](https://github.com/stuartpittaway/SMASolarMQTT)

## License

MIT
