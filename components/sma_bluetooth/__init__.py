import logging
import re

import esphome.codegen as cg
import esphome.config_validation as cv
from esphome import core
from esphome.components import binary_sensor, sensor, text_sensor
from esphome.const import (
    CONF_DEVICE_ID,
    CONF_ID,
    CONF_NAME,
    CONF_PORT,
    DEVICE_CLASS_CURRENT,
    DEVICE_CLASS_ENERGY,
    DEVICE_CLASS_FREQUENCY,
    DEVICE_CLASS_POWER,
    DEVICE_CLASS_TEMPERATURE,
    DEVICE_CLASS_VOLTAGE,
    STATE_CLASS_MEASUREMENT,
    STATE_CLASS_TOTAL,
    STATE_CLASS_TOTAL_INCREASING,
    UNIT_AMPERE,
    UNIT_CELSIUS,
    UNIT_HERTZ,
    UNIT_KILOWATT_HOURS,
    UNIT_PERCENT,
    UNIT_VOLT,
    UNIT_WATT,
    __version__ as ESPHOME_VERSION,
)
from esphome.core import CORE, coroutine_with_priority
from esphome.helpers import fnv1a_32bit_hash

try:
    # ESPHome 2026.12+: devices and entities are const lists built at codegen
    from esphome.core.app_lists import add_to_list as _add_to_app_list
except ImportError:  # older ESPHome registers devices with App.register_device
    _add_to_app_list = None

CODEOWNERS = ["@egnerfl"]
DEPENDENCIES = ["esp32"]
AUTO_LOAD = ["sensor", "text_sensor", "binary_sensor"]
MULTI_CONF = False  # One BT stack per ESP32

sma_bluetooth_ns = cg.esphome_ns.namespace("sma_bluetooth")
SmaBluetoothHub = sma_bluetooth_ns.class_("SmaBluetoothHub", cg.Component)
SmaInverterDevice = sma_bluetooth_ns.class_("SmaInverterDevice")
Device = cg.esphome_ns.class_("Device")

CONF_SMA_BLUETOOTH_ID = "sma_bluetooth_id"
CONF_DISCOVERY = "discovery"
CONF_QUERY_DELAY = "query_delay"
CONF_INTER_INVERTER_DELAY = "inter_inverter_delay"
CONF_PASSWORDS = "passwords"
CONF_INVERTERS = "inverters"
CONF_MAC_ADDRESS = "mac_address"
CONF_PASSWORD = "password"
CONF_MAX_DEVICES = "max_devices"
CONF_HISTORY_SERVER = "history_server"
CONF_UPDATE_INTERVAL = "update_interval"
CONF_DYNAMIC_INTERVAL = "dynamic_interval"
CONF_OPTIONAL_SENSORS = "optional_sensors"

_LOGGER = logging.getLogger(__name__)

MIN_ESPHOME_VERSION = (2025, 8)  # first release with per-device entity names

InverterConfig = sma_bluetooth_ns.struct("InverterConfig")

MAC_RE = re.compile(r"^([0-9A-Fa-f]{2}:){5}[0-9A-Fa-f]{2}$")

# Entities that exist only when listed under `optional_sensors:` of an inverter
OPTIONAL_SENSOR_KEYS = [
    "wakeup_time",
    "efficiency",
    "insulation_resistance",
    "residual_current",
    "inverter_time",
    "grid_standard",
]


def _mac(value):
    value = cv.string_strict(value).strip()
    if not MAC_RE.match(value):
        raise cv.Invalid(
            f"'{value}' is not a MAC address, expected the form 00:80:25:AA:BB:CC"
        )
    return value.upper()


HISTORY_SERVER_SCHEMA = cv.Schema(
    {
        cv.Optional(CONF_PORT, default=8234): cv.port,
    }
)

INVERTER_CONFIG_SCHEMA = cv.Schema(
    {
        cv.Required(CONF_MAC_ADDRESS): _mac,
        cv.Optional(CONF_NAME, default=""): cv.string,
        cv.Optional(CONF_PASSWORD, default=""): cv.string,
        cv.Optional(CONF_UPDATE_INTERVAL, default="60s"): cv.positive_time_period_seconds,
        cv.Optional(CONF_DYNAMIC_INTERVAL, default=False): cv.boolean,
        cv.Optional(CONF_OPTIONAL_SENSORS, default=[]): cv.ensure_list(
            cv.one_of(*OPTIONAL_SENSOR_KEYS, lower=True)
        ),
    }
)


def _validate_config(config):
    parts = ESPHOME_VERSION.split(".")
    try:
        current = (int(parts[0]), int(parts[1]))
    except (ValueError, IndexError):
        current = MIN_ESPHOME_VERSION
    if current < MIN_ESPHOME_VERSION:
        raise cv.Invalid(
            "sma_bluetooth needs ESPHome 2025.8 or newer (entity names are per sub-device)."
        )
    macs = [entry[CONF_MAC_ADDRESS] for entry in config.get(CONF_INVERTERS, [])]
    if len(macs) != len(set(macs)):
        raise cv.Invalid("The same inverter MAC address is listed twice in 'inverters:'")
    return config


CONFIG_SCHEMA = cv.All(
    cv.Schema(
        {
            cv.GenerateID(): cv.declare_id(SmaBluetoothHub),
            # Discovery only scans and logs inverters that are not in `inverters:` yet
            cv.Optional(CONF_DISCOVERY): cv.boolean,
            cv.Optional(CONF_QUERY_DELAY, default="200ms"): cv.positive_time_period_milliseconds,
            cv.Optional(
                CONF_INTER_INVERTER_DELAY, default="5s"
            ): cv.positive_time_period_milliseconds,
            cv.Optional(CONF_PASSWORDS): cv.ensure_list(cv.string),
            cv.Optional(CONF_INVERTERS): cv.ensure_list(INVERTER_CONFIG_SCHEMA),
            # Obsolete since 2.0: the number of inverters is the length of `inverters:`
            cv.Optional(CONF_MAX_DEVICES): cv.int_range(min=1, max=50),
            # Opt-in archive export over HTTP: no task, no open port unless set
            cv.Optional(CONF_HISTORY_SERVER): HISTORY_SERVER_SCHEMA,
        }
    ).extend(cv.COMPONENT_SCHEMA),
    _validate_config,
)


# ---------------------------------------------------------------------------
# Entities generated for every inverter in `inverters:`
# ---------------------------------------------------------------------------
# (setter, index, name, unit, device_class, icon, accuracy, state_class, category)
def _s(setter, index, name, unit, dc, icon, acc, sc, cat=None):
    return dict(
        setter=setter, index=index, name=name, unit=unit, device_class=dc,
        icon=icon, accuracy=acc, state_class=sc, category=cat,
    )


SENSOR_SPECS = []
for _i in range(3):
    SENSOR_SPECS += [
        _s("set_voltage_sensor", _i, f"Voltage L{_i + 1}", UNIT_VOLT, DEVICE_CLASS_VOLTAGE, "mdi:flash", 1, STATE_CLASS_MEASUREMENT),
        _s("set_current_sensor", _i, f"Current L{_i + 1}", UNIT_AMPERE, DEVICE_CLASS_CURRENT, "mdi:flash", 2, STATE_CLASS_MEASUREMENT),
        _s("set_active_power_sensor", _i, f"Power L{_i + 1}", UNIT_WATT, DEVICE_CLASS_POWER, "mdi:flash", 0, STATE_CLASS_MEASUREMENT),
    ]
for _i in range(2):
    SENSOR_SPECS += [
        _s("set_voltage_sensor_pv", _i, f"DC Voltage MPPT{_i + 1}", UNIT_VOLT, DEVICE_CLASS_VOLTAGE, "mdi:flash", 1, STATE_CLASS_MEASUREMENT),
        _s("set_current_sensor_pv", _i, f"DC Current MPPT{_i + 1}", UNIT_AMPERE, DEVICE_CLASS_CURRENT, "mdi:flash", 2, STATE_CLASS_MEASUREMENT),
        _s("set_active_power_sensor_pv", _i, f"DC Power MPPT{_i + 1}", UNIT_WATT, DEVICE_CLASS_POWER, "mdi:flash", 0, STATE_CLASS_MEASUREMENT),
    ]
SENSOR_SPECS += [
    _s("set_total_ac_power_sensor", None, "Power", UNIT_WATT, DEVICE_CLASS_POWER, "mdi:flash", 0, STATE_CLASS_MEASUREMENT),
    _s("set_grid_frequency_sensor", None, "Grid Frequency", UNIT_HERTZ, DEVICE_CLASS_FREQUENCY, "mdi:sine-wave", 2, STATE_CLASS_MEASUREMENT),
    _s("set_today_production_sensor", None, "Energy Today", UNIT_KILOWATT_HOURS, DEVICE_CLASS_ENERGY, "mdi:solar-power", 2, STATE_CLASS_TOTAL_INCREASING),
    _s("set_total_energy_production_sensor", None, "Total Energy", UNIT_KILOWATT_HOURS, DEVICE_CLASS_ENERGY, "mdi:solar-power", 1, STATE_CLASS_TOTAL_INCREASING),
    _s("set_inverter_module_temp_sensor", None, "Temperature", UNIT_CELSIUS, DEVICE_CLASS_TEMPERATURE, "mdi:thermometer", 1, STATE_CLASS_MEASUREMENT),
    _s("set_bt_signal_strength_sensor", None, "Signal Strength", UNIT_PERCENT, None, "mdi:bluetooth", 0, STATE_CLASS_MEASUREMENT),
    _s("set_today_generation_time_sensor", None, "Operating Time", "h", "duration", "mdi:timer-outline", 0, STATE_CLASS_TOTAL),
    _s("set_total_generation_time_sensor", None, "Feed-in Time", "h", "duration", "mdi:timer-outline", 0, STATE_CLASS_TOTAL),
    _s("set_last_event_code_sensor", None, "Last Event Code", None, None, "mdi:numeric", 0, None, "diagnostic"),
]

# Sensors that exist only when requested through `optional_sensors:`
OPTIONAL_SENSOR_SPECS = {
    "wakeup_time": _s("set_wakeup_time_sensor", None, "Wakeup Time", None, "timestamp", "mdi:clock-outline", 0, None, "diagnostic"),
    "efficiency": _s("set_efficiency_sensor", None, "Efficiency", UNIT_PERCENT, None, "mdi:percent-outline", 1, STATE_CLASS_MEASUREMENT),
    "insulation_resistance": _s("set_insulation_resistance_sensor", None, "Insulation Resistance", "kΩ", None, "mdi:shield-alert-outline", 0, STATE_CLASS_MEASUREMENT, "diagnostic"),
    "residual_current": _s("set_residual_current_sensor", None, "Residual Current", "mA", DEVICE_CLASS_CURRENT, "mdi:sine-wave", 0, STATE_CLASS_MEASUREMENT, "diagnostic"),
}

# (setter, name, entity_category, icon)
TEXT_SENSOR_SPECS = [
    ("set_inverter_status_sensor", "Status", None, None),
    ("set_serial_number_sensor", "Serial Number", "diagnostic", None),
    ("set_software_version_sensor", "Firmware Version", "diagnostic", None),
    ("set_device_type_sensor", "Device Type", "diagnostic", None),
    ("set_device_class_sensor", "Device Class", "diagnostic", None),
    ("set_mac_address_sensor", "MAC Address", "diagnostic", None),
    ("set_last_event_sensor", "Last Event", "diagnostic", None),
]
OPTIONAL_TEXT_SENSOR_SPECS = {
    "inverter_time": ("set_inverter_time_sensor", "Inverter Time", "diagnostic", "mdi:clock-outline"),
    "grid_standard": ("set_grid_standard_sensor", "Grid Standard", "diagnostic", "mdi:shield-check"),
}

# (setter, name, device_class, icon, entity_category)
BINARY_SENSOR_SPECS = [
    ("set_grid_relay_sensor", "Grid Connection", "power", "mdi:electric-switch", None),
    ("set_inverter_fault_sensor", "Fault Active", "problem", "mdi:alert-circle", "diagnostic"),
]


def _drop_none(**kwargs):
    return {k: v for k, v in kwargs.items() if v is not None}


async def _add_sensor(var, spec, id_base, device_id):
    index = spec["index"]
    schema = sensor.sensor_schema(
        **_drop_none(
            unit_of_measurement=spec["unit"],
            icon=spec["icon"],
            accuracy_decimals=spec["accuracy"],
            device_class=spec["device_class"],
            state_class=spec["state_class"],
            entity_category=spec["category"],
        )
    )
    suffix = spec["setter"].removeprefix("set_").removesuffix("_sensor")
    conf = schema(
        {
            CONF_ID: f"{id_base}_{suffix}{'' if index is None else f'_{index}'}",
            CONF_NAME: spec["name"],
            CONF_DEVICE_ID: device_id,
        }
    )
    sens = await sensor.new_sensor(conf)
    args = (sens,) if index is None else (index, sens)
    cg.add(getattr(var, spec["setter"])(*args))


async def _add_text_sensor(var, setter, name, category, icon, id_base, device_id):
    schema = text_sensor.text_sensor_schema(
        **_drop_none(entity_category=category, icon=icon)
    )
    conf = schema(
        {
            CONF_ID: f"{id_base}_{setter.removeprefix('set_').removesuffix('_sensor')}",
            CONF_NAME: name,
            CONF_DEVICE_ID: device_id,
        }
    )
    sens = await text_sensor.new_text_sensor(conf)
    cg.add(getattr(var, setter)(sens))


async def _add_binary_sensor(var, setter, name, device_class, icon, category, id_base, device_id):
    schema = binary_sensor.binary_sensor_schema(
        **_drop_none(device_class=device_class, icon=icon, entity_category=category)
    )
    conf = schema(
        {
            CONF_ID: f"{id_base}_{setter.removeprefix('set_').removesuffix('_sensor')}",
            CONF_NAME: name,
            CONF_DEVICE_ID: device_id,
        }
    )
    sens = await binary_sensor.new_binary_sensor(conf)
    cg.add(getattr(var, setter)(sens))


async def _build_inverter(hub, entry):
    """Declare one inverter: its sub-device, its poller and all of its entities."""
    mac = entry[CONF_MAC_ADDRESS]
    mac_clean = mac.replace(":", "")
    device_name = entry[CONF_NAME] or f"SMA {mac_clean}"
    id_base = f"sma_{mac_clean.lower()}"

    # Sub-device so every inverter is a separate device in Home Assistant. The
    # device id is the FNV-1a hash of the MAC, as it was with run-time discovery.
    dev_id = core.ID(f"{id_base}_device", is_declaration=True, type=Device)
    dev = cg.new_Pvariable(dev_id)
    cg.add(dev.set_device_id(fnv1a_32bit_hash(mac)))
    cg.add(dev.set_name(device_name))
    if _add_to_app_list is not None:
        _add_to_app_list("DEVICE", dev)
    else:
        cg.add(cg.App.register_device(dev))

    inv = cg.new_Pvariable(
        core.ID(f"{id_base}_inverter", is_declaration=True, type=SmaInverterDevice)
    )
    cg.add(inv.set_mac_address(mac))
    if entry[CONF_PASSWORD]:
        cg.add(inv.set_password(entry[CONF_PASSWORD]))
    if entry[CONF_NAME]:
        cg.add(inv.set_name_prefix(entry[CONF_NAME]))
    cg.add(inv.set_update_interval_ms(entry[CONF_UPDATE_INTERVAL].total_milliseconds))
    cg.add(inv.set_dynamic_interval(entry[CONF_DYNAMIC_INTERVAL]))

    device_id = f"{id_base}_device"
    optional = entry[CONF_OPTIONAL_SENSORS]

    for spec in SENSOR_SPECS:
        await _add_sensor(inv, spec, id_base, device_id)
    for key in optional:
        if key in OPTIONAL_SENSOR_SPECS:
            await _add_sensor(inv, OPTIONAL_SENSOR_SPECS[key], id_base, device_id)

    for setter, name, category, icon in TEXT_SENSOR_SPECS:
        await _add_text_sensor(inv, setter, name, category, icon, id_base, device_id)
    for key in optional:
        if key in OPTIONAL_TEXT_SENSOR_SPECS:
            setter, name, category, icon = OPTIONAL_TEXT_SENSOR_SPECS[key]
            await _add_text_sensor(inv, setter, name, category, icon, id_base, device_id)

    for setter, name, dc, icon, category in BINARY_SENSOR_SPECS:
        await _add_binary_sensor(inv, setter, name, dc, icon, category, id_base, device_id)

    cg.add(hub.register_device(inv))
    cg.add(
        hub.add_inverter_config(
            cg.StructInitializer(
                InverterConfig,
                ("mac_string", mac),
                ("name", entry[CONF_NAME]),
                ("password", entry[CONF_PASSWORD]),
            )
        )
    )


@coroutine_with_priority(-1000)
async def _finalize_devices(inverter_count):
    configured = CORE.config["esphome"].get("devices", [])

    if _add_to_app_list is None:
        # Older ESPHome counts only the devices of its own `devices:` list
        CORE.defines.difference_update(
            {d for d in CORE.defines if d.name == "ESPHOME_DEVICE_COUNT"}
        )
        cg.add_define("ESPHOME_DEVICE_COUNT", len(configured) + inverter_count)

    # When every user-defined device is a child, ESPHome compiles the relation
    # as a constant. Our inverters are separate devices reached via this node,
    # so switch to per-device relations.
    if not any(d.get("relation") == "child" for d in configured):
        return
    CORE.defines.difference_update(
        {d for d in CORE.defines if d.name == "USE_DEVICE_RELATION_ALL_CHILD"}
    )
    cg.add_define("USE_DEVICE_RELATION")
    for device in configured:
        var = await cg.get_variable(device[CONF_ID])
        cg.add(var.set_relation(device["relation"]))


async def to_code(config):
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)

    if CONF_MAX_DEVICES in config:
        _LOGGER.warning(
            "sma_bluetooth: 'max_devices' is obsolete since 2.0 and ignored; "
            "the number of inverters is the length of 'inverters:'"
        )

    inverters = config.get(CONF_INVERTERS, [])
    discovery = config.get(CONF_DISCOVERY, not inverters)
    cg.add(var.set_discovery_enabled(discovery))
    cg.add(var.set_query_delay_ms(config[CONF_QUERY_DELAY].total_milliseconds))
    cg.add(
        var.set_inter_inverter_delay_ms(
            config[CONF_INTER_INVERTER_DELAY].total_milliseconds
        )
    )

    if CONF_HISTORY_SERVER in config:
        cg.add_define("USE_SMA_HISTORY_SERVER")
        cg.add(var.set_history_port(config[CONF_HISTORY_SERVER][CONF_PORT]))

    for pw in config.get(CONF_PASSWORDS, []):
        cg.add(var.add_password(pw))

    # Add BT Classic sdkconfig options for ESP-IDF
    from esphome.components.esp32 import add_idf_sdkconfig_option

    add_idf_sdkconfig_option("CONFIG_BT_ENABLED", True)
    add_idf_sdkconfig_option("CONFIG_BT_BLUEDROID_ENABLED", True)
    add_idf_sdkconfig_option("CONFIG_BT_CLASSIC_ENABLED", True)
    add_idf_sdkconfig_option("CONFIG_BT_SPP_ENABLED", True)
    add_idf_sdkconfig_option("CONFIG_BTDM_CTRL_MODE_BR_EDR_ONLY", True)
    add_idf_sdkconfig_option("CONFIG_BT_BLE_ENABLED", False)
    # Newer ESPHome excludes the IDF 'bt' component by default; ask for it so its
    # headers (esp_bt.h etc.) are on the include path. Older versions have no such helper.
    try:
        from esphome.components.esp32 import request_bluetooth
    except ImportError:
        request_bluetooth = None
    if request_bluetooth is not None:
        request_bluetooth()

    if inverters:
        # Each inverter is a separate sub-device in Home Assistant
        cg.add_define("USE_DEVICES")
        for entry in inverters:
            await _build_inverter(var, entry)
        CORE.add_job(_finalize_devices, len(inverters))
