"""`sensors:` data source of ef_pro3em_meter (PLAN_B3): any ESPHome sensor,
including `platform: homeassistant`, feeds the virtual meter.

Two mutually exclusive layouts:
- per phase: `phase_a` / `phase_b` / `phase_c`, each with a required `power`
  and optional `voltage`, `current`, `power_factor`, `frequency`, `energy`,
  `energy_returned`;
- single total: `total_power` (split equally onto phases a/b/c by default,
  `total_split: phase_a` puts it all on phase a) with optional `voltage`,
  `frequency`, `energy`, `energy_returned`.
- per phase may instead take the installation's total counters at the sensors
  level: `energy` / `energy_returned` next to the phase blocks (split equally
  onto the phases; not together with per-phase energy).

Units come from the referenced sensor's `unit_of_measurement` and are
converted to the base units W, V, A, Hz, Wh (power factor 0..1).
"""

import esphome.codegen as cg
from esphome.components import sensor
import esphome.config_validation as cv
from esphome.const import (
    CONF_CURRENT,
    CONF_ENERGY,
    CONF_FREQUENCY,
    CONF_ID,
    CONF_PHASE_A,
    CONF_PHASE_B,
    CONF_PHASE_C,
    CONF_PLATFORM,
    CONF_POWER,
    CONF_POWER_FACTOR,
    CONF_TOTAL_POWER,
    CONF_UNIT_OF_MEASUREMENT,
    CONF_UPDATE_INTERVAL,
    CONF_VOLTAGE,
    SCHEDULER_DONT_RUN,
)
from esphome.core import CORE
import esphome.final_validate as fv

CONF_ENERGY_RETURNED = "energy_returned"
PHASES = (CONF_PHASE_A, CONF_PHASE_B, CONF_PHASE_C)
POWER_KEYS = (CONF_POWER, CONF_TOTAL_POWER)

ef_pro3em_meter_ns = cg.esphome_ns.namespace("ef_pro3em_meter")
SensorSource = ef_pro3em_meter_ns.class_("SensorSource")
CONF_TOTAL_SPLIT = "total_split"
TotalSplit = ef_pro3em_meter_ns.enum("TotalSplit", is_class=True)
TOTAL_SPLITS = {"equal": TotalSplit.EQUAL, "phase_a": TotalSplit.PHASE_A}

# C++ SensorField index (sensor_assembly.h) per YAML key. total_power uses
# the power slot of phase a.
FIELD_INDEX = {
    CONF_POWER: 0,
    CONF_TOTAL_POWER: 0,
    CONF_VOLTAGE: 1,
    CONF_CURRENT: 2,
    CONF_POWER_FACTOR: 3,
    CONF_FREQUENCY: 4,
    CONF_ENERGY: 5,
    CONF_ENERGY_RETURNED: 6,
}
_POWER_UNITS = {"W": 1.0, "kW": 1000.0}
_ENERGY_UNITS = {"Wh": 1.0, "kWh": 1000.0}
# Accepted unit_of_measurement -> factor to the base unit. None = the sensor
# declares no unit.
UNITS = {
    CONF_POWER: _POWER_UNITS,
    CONF_TOTAL_POWER: _POWER_UNITS,
    CONF_VOLTAGE: {None: 1.0, "V": 1.0},
    CONF_CURRENT: {None: 1.0, "A": 1.0, "mA": 0.001},
    CONF_POWER_FACTOR: {None: 1.0, "%": 0.01},
    CONF_FREQUENCY: {None: 1.0, "Hz": 1.0},
    CONF_ENERGY: _ENERGY_UNITS,
    CONF_ENERGY_RETURNED: _ENERGY_UNITS,
}

_SENSOR = cv.use_id(sensor.Sensor)
PHASE_SCHEMA = cv.Schema(
    {
        cv.Required(CONF_POWER): _SENSOR,
        cv.Optional(CONF_VOLTAGE): _SENSOR,
        cv.Optional(CONF_CURRENT): _SENSOR,
        cv.Optional(CONF_POWER_FACTOR): _SENSOR,
        cv.Optional(CONF_FREQUENCY): _SENSOR,
        cv.Optional(CONF_ENERGY): _SENSOR,
        cv.Optional(CONF_ENERGY_RETURNED): _SENSOR,
    }
)


def _check_layout(config):
    phases = [p for p in PHASES if p in config]
    total = CONF_TOTAL_POWER in config
    top_level = [k for k in (CONF_VOLTAGE, CONF_FREQUENCY) if k in config]
    total_energy = [k for k in (CONF_ENERGY, CONF_ENERGY_RETURNED) if k in config]
    if total and phases:
        raise cv.Invalid(
            "sensors: use either 'total_power' or 'phase_a'/'phase_b'/'phase_c', not both"
        )
    if not total and len(phases) != 3:
        raise cv.Invalid(
            "sensors: set 'phase_a', 'phase_b' and 'phase_c' (each with 'power'), "
            "or a single 'total_power'"
        )
    if not total and CONF_TOTAL_SPLIT in config:
        raise cv.Invalid("sensors: 'total_split' is only valid with 'total_power'")
    if not total and top_level:
        raise cv.Invalid(
            f"sensors: '{top_level[0]}' at this level is only valid with 'total_power'; "
            "put it into the phase blocks"
        )
    # PLAN_B5 Task 5: after the three-phase check, so config[p] exists for every phase.
    if not total and total_energy and any(
        CONF_ENERGY in config[p] or CONF_ENERGY_RETURNED in config[p] for p in PHASES
    ):
        raise cv.Invalid(
            "sensors: set the energy counters either once at the 'sensors' level "
            "(installation totals, split equally onto the phases) or in the phase blocks, not both"
        )
    blocks = [config] if total else [config[p] for p in PHASES] + ([config] if total_energy else [])
    for block in blocks:
        if CONF_ENERGY_RETURNED in block and CONF_ENERGY not in block:
            raise cv.Invalid("sensors: 'energy_returned' needs 'energy' in the same block")
    if not total:
        with_energy = [p for p in PHASES if CONF_ENERGY in config[p]]
        if with_energy and len(with_energy) != 3:
            raise cv.Invalid(
                "sensors: 'energy' must be set in all three phase blocks or in none"
            )
    return config


SENSORS_SCHEMA = cv.All(
    cv.Schema(
        {
            cv.GenerateID(): cv.declare_id(SensorSource),
            cv.Optional(CONF_PHASE_A): PHASE_SCHEMA,
            cv.Optional(CONF_PHASE_B): PHASE_SCHEMA,
            cv.Optional(CONF_PHASE_C): PHASE_SCHEMA,
            cv.Optional(CONF_TOTAL_POWER): _SENSOR,
            cv.Optional(CONF_TOTAL_SPLIT): cv.enum(TOTAL_SPLITS, lower=True),
            cv.Optional(CONF_VOLTAGE): _SENSOR,
            cv.Optional(CONF_FREQUENCY): _SENSOR,
            cv.Optional(CONF_ENERGY): _SENSOR,
            cv.Optional(CONF_ENERGY_RETURNED): _SENSOR,
            cv.Optional(
                CONF_UPDATE_INTERVAL, default="1s"
            ): cv.All(
                cv.positive_time_period_milliseconds,
                cv.Range(
                    min=cv.TimePeriod(milliseconds=200),
                    max=cv.TimePeriod(seconds=10),
                ),
            ),
        }
    ),
    _check_layout,
)


def iter_slots(config):
    """Yield (phase index, yaml key, sensor id) for every configured sensor."""
    if CONF_TOTAL_POWER in config:
        for key in FIELD_INDEX:
            if key in config and key in (
                CONF_TOTAL_POWER,
                CONF_VOLTAGE,
                CONF_FREQUENCY,
                CONF_ENERGY,
                CONF_ENERGY_RETURNED,
            ):
                yield 0, key, config[key]
        return
    for idx, phase in enumerate(PHASES):
        for key in FIELD_INDEX:
            if key in config[phase]:
                yield idx, key, config[phase][key]
    for key in (CONF_ENERGY, CONF_ENERGY_RETURNED):
        if key in config:  # PLAN_B5 Task 5: installation totals in the free index-0 energy slots
            yield 0, key, config[key]


def _unit_factor(key, sensor_id, full_config):
    declaring = fv.get_declaring_config(sensor_id, full_config)
    unit = declaring.get(CONF_UNIT_OF_MEASUREMENT)
    accepted = UNITS[key]
    if unit not in accepted:
        names = ", ".join(f"'{u}'" for u in accepted if u is not None)
        if unit is None:
            raise cv.Invalid(
                f"sensors: '{key}' sensor '{sensor_id}' declares no unit_of_measurement; "
                f"set one of {names} on that sensor"
            )
        raise cv.Invalid(
            f"sensors: '{key}' sensor '{sensor_id}' has unit '{unit}'; accepted: {names}"
        )
    return accepted[unit], declaring.get(CONF_PLATFORM) == "homeassistant"


def _check_poll_interval(key, sensor_id, full_config, stale_timeout):
    """A local power sensor must publish more often than stale_timeout, else the
    freshness gate never finds it fresh. Only the declaring block's own
    update_interval is checked: polling platforms store their default (often
    60s) in the validated config; sensors declared inside another sensor's
    block have none and are skipped. `update_interval: never` marks a
    push-fed sensor (e.g. sensor.template.publish) and is skipped, too; the
    runtime freshness gate still catches it if it stops publishing. Filters
    (e.g. heartbeat) are not considered."""
    declaring = fv.get_declaring_config(sensor_id, full_config)
    interval = declaring.get(CONF_UPDATE_INTERVAL)
    if interval is None or interval.total_milliseconds == SCHEDULER_DONT_RUN:
        return
    if interval.total_milliseconds < stale_timeout.total_milliseconds:
        return
    raise cv.Invalid(
        f"sensors: '{key}' sensor '{sensor_id}' updates every {interval} "
        f"(update_interval; 60s if not set), not more often than stale_timeout "
        f"({stale_timeout}), so it is never fresh. Set a shorter update_interval "
        "on that sensor or a longer stale_timeout"
    )


def final_validate_sensors(config, stale_timeout):
    """Called from ef_pro3em_meter's FINAL_VALIDATE_SCHEMA with the `sensors:`
    block and the meter's stale_timeout."""
    full = fv.full_config.get()
    for _, key, sensor_id in iter_slots(config):
        _, is_ha = _unit_factor(key, sensor_id, full)
        if key in POWER_KEYS and not is_ha:
            _check_poll_interval(key, sensor_id, full, stale_timeout)


async def sensors_to_code(meter, config, stale_timeout):
    """`stale_timeout` is the meter's option: a local power sensor that has not
    published for this long is not fresh (no publish)."""
    cg.add_define("USE_EF_METER_SENSORS")
    src = cg.new_Pvariable(config[CONF_ID])
    cg.add(src.set_update_interval(config[CONF_UPDATE_INTERVAL]))
    cg.add(src.set_stale_timeout(stale_timeout))
    cg.add(src.set_total_mode(CONF_TOTAL_POWER in config))
    if CONF_TOTAL_POWER in config:
        # PLAN_B5 (Human decision 2026-12-09): default equal split of power and energy.
        cg.add(src.set_total_split(TOTAL_SPLITS[config.get(CONF_TOTAL_SPLIT, "equal")]))
    if CONF_TOTAL_POWER not in config and CONF_ENERGY in config:
        cg.add(src.set_energy_total(True))  # PLAN_B5 Task 5
    # Only HA power slots tie the source to the HA API link (review NB2): an
    # optional HA slot (voltage, energy, ...) that goes NaN is simply absent.
    power_from_ha = False
    for phase, key, sensor_id in iter_slots(config):
        factor, is_ha = _unit_factor(key, sensor_id, CORE.config)
        power_from_ha = power_from_ha or (is_ha and key in POWER_KEYS)
        sens = await cg.get_variable(sensor_id)
        cg.add(src.set_sensor(phase, FIELD_INDEX[key], sens, factor, is_ha))
    cg.add(src.set_require_api(power_from_ha))
    cg.add(meter.set_source(src))
