"""Domestia DMI wall-button bus (board v0.2, WT32-ETH01): read button presses, emulate buttons, light state via RS485.

The gateway learns by itself which RS485 bit belongs to which output (learning mode); there are no installation tables
in the code.
"""

from esphome import automation
import esphome.codegen as cg
from esphome.components import binary_sensor, button, sensor, switch, text_sensor, uart
from esphome.components.esp32 import add_idf_sdkconfig_option, include_builtin_idf_component
import esphome.config_validation as cv
from esphome.const import (
    CONF_DISABLED_BY_DEFAULT,
    CONF_ID,
    CONF_INDEX,
    CONF_NAME,
    CONF_TRIGGER_ID,
    DEVICE_CLASS_CONNECTIVITY,
    DEVICE_CLASS_CURRENT,
    DEVICE_CLASS_VOLTAGE,
    ENTITY_CATEGORY_CONFIG,
    ENTITY_CATEGORY_DIAGNOSTIC,
    STATE_CLASS_MEASUREMENT,
    UNIT_MILLIAMP,
    UNIT_MILLISECOND,
    UNIT_VOLT,
)

DEPENDENCIES = ["uart", "esp32"]
AUTO_LOAD = ["switch", "button", "sensor", "binary_sensor", "text_sensor"]

dmi_ns = cg.esphome_ns.namespace("dmi")
Dmi = dmi_ns.class_("Dmi", cg.Component, uart.UARTDevice)
DmiOutput = dmi_ns.class_("DmiOutput", switch.Switch)
DmiTransmit = dmi_ns.class_("DmiTransmit", switch.Switch)
DmiButton = dmi_ns.class_("DmiButton", button.Button)
DmiLearning = dmi_ns.class_("DmiLearning", switch.Switch)
DmiClearLearning = dmi_ns.class_("DmiClearLearning", button.Button)
ButtonTrigger = automation.Trigger.template(cg.int_, cg.std_string, cg.int_)

CONF_EDGE_PIN = "edge_pin"
CONF_TRANSMIT_PIN = "transmit_pin"
CONF_CURRENT_PIN = "current_pin"
CONF_VOLTAGE_PIN = "voltage_pin"
CONF_THRESHOLD = "threshold"
CONF_GAIN = "gain"
CONF_DIVIDER = "divider"
CONF_OUTPUTS = "outputs"
CONF_OUTPUT = "output"
CONF_BUTTONS = "buttons"
CONF_CODE = "code"
CONF_TRANSMIT = "transmit"
CONF_SLOTS = "slots_per_frame"
CONF_FRAME_DURATION = "frame_duration"
CONF_BUS_VOLTAGE = "bus_voltage"
CONF_IDLE_CURRENT = "idle_current"
CONF_BUS_ACTIVE = "bus_active"
CONF_RS485_ACTIVE = "rs485_active"
CONF_LAST_BUTTON = "last_button"
CONF_LAST_TRANSMISSION = "last_transmission"
CONF_ON_BUTTON = "on_button"
CONF_OUTPUT_COUNT = "output_count"
CONF_LIGHT_FRAME_TYPE = "light_frame_type"
CONF_RS485 = "rs485"
CONF_FRAME_TYPE = "frame_type"
CONF_BIT = "bit"
CONF_KNOWN_CODES = "known_codes"
CONF_LEARNING = "learning"
CONF_CLEAR_LEARNING = "clear_learning"
CONF_LEARNING_STATUS = "learning_status"
CONF_LEARNED_OUTPUTS = "learned_outputs"
CONF_KNOWN_BUTTONS = "known_buttons"

MAX_OUTPUT = 64
MAX_CODE = 128

ADC1_PINS = [32, 33, 34, 35, 36, 37, 38, 39]

OUTPUT_SCHEMA = switch.switch_schema(DmiOutput, default_restore_mode="DISABLED", icon="mdi:lightbulb").extend(
    {
        cv.Required(CONF_OUTPUT): cv.int_range(min=1, max=MAX_OUTPUT),
        # start value: bit in the light frame (index = value after the type byte, 0 = first); learning may overwrite it
        cv.Optional(CONF_RS485): cv.Schema(
            {
                cv.Optional(CONF_FRAME_TYPE): cv.int_range(min=0, max=15),
                cv.Required(CONF_INDEX): cv.int_range(min=0, max=79),
                cv.Required(CONF_BIT): cv.int_range(min=0, max=6),
            }
        ),
    }
)
BUTTON_SCHEMA = button.button_schema(DmiButton, icon="mdi:gesture-tap-button").extend(
    {cv.Required(CONF_CODE): cv.int_range(min=0, max=MAX_CODE - 1)}
)


def _fill_outputs(config):
    """Fills `outputs` up to `output_count` (default 64): "Output N", disabled by default in Home Assistant.

    This way one firmware works for every installation: after learning, the user enables the real outputs and names them.
    """
    if not isinstance(config, dict):
        return config
    config = dict(config)
    try:
        n = min(int(config.get(CONF_OUTPUT_COUNT, MAX_OUTPUT)), MAX_OUTPUT)
    except (TypeError, ValueError):
        return config  # the schema check reports the error
    outputs = config.get(CONF_OUTPUTS) or []
    outputs = list(outputs) if isinstance(outputs, list) else [outputs]
    taken = set()
    for output in outputs:
        if isinstance(output, dict):
            try:
                taken.add(int(output.get(CONF_OUTPUT)))
            except (TypeError, ValueError):
                pass
    for o in range(1, n + 1):
        if o not in taken:
            outputs.append({CONF_OUTPUT: o, CONF_NAME: f"Output {o}", CONF_DISABLED_BY_DEFAULT: True})
    config[CONF_OUTPUTS] = outputs
    return config
DIAG = {"entity_category": ENTITY_CATEGORY_DIAGNOSTIC}

CONFIG_SCHEMA = cv.All(
    _fill_outputs,
    cv.Schema(
        {
            cv.GenerateID(): cv.declare_id(Dmi),
            cv.Optional(CONF_EDGE_PIN, default=35): cv.int_range(min=0, max=39),
            cv.Optional(CONF_TRANSMIT_PIN, default=4): cv.int_range(min=0, max=31),
            cv.Optional(CONF_CURRENT_PIN, default=39): cv.one_of(*ADC1_PINS, int=True),
            cv.Optional(CONF_VOLTAGE_PIN, default=36): cv.one_of(*ADC1_PINS, int=True),
            cv.Optional(CONF_THRESHOLD, default=8.0): cv.float_range(min=2.0, max=25.0),     # mA
            cv.Optional(CONF_GAIN, default=51.0): cv.positive_float,                         # mV per mA (INA169)
            cv.Optional(CONF_DIVIDER, default=4.7): cv.positive_float,                       # bus voltage / ADC
            cv.Optional(CONF_OUTPUT_COUNT, default=MAX_OUTPUT): cv.int_range(min=0, max=MAX_OUTPUT),
            cv.Optional(CONF_LIGHT_FRAME_TYPE, default=2): cv.int_range(min=0, max=15),
            cv.Optional(CONF_OUTPUTS, default=[]): cv.ensure_list(OUTPUT_SCHEMA),
            cv.Optional(CONF_BUTTONS, default=[]): cv.ensure_list(BUTTON_SCHEMA),
            # codes that may be transmitted without the gateway having seen them from a wall button first
            cv.Optional(CONF_KNOWN_CODES, default=[]): cv.ensure_list(cv.int_range(min=0, max=MAX_CODE - 1)),
            cv.Optional(CONF_LEARNING): switch.switch_schema(
                DmiLearning,
                default_restore_mode="RESTORE_DEFAULT_ON",
                entity_category=ENTITY_CATEGORY_CONFIG,
                icon="mdi:school",
            ),
            cv.Optional(CONF_CLEAR_LEARNING): button.button_schema(
                DmiClearLearning, entity_category=ENTITY_CATEGORY_CONFIG, icon="mdi:eraser"
            ),
            cv.Optional(CONF_LEARNING_STATUS): text_sensor.text_sensor_schema(icon="mdi:school", **DIAG),
            cv.Optional(CONF_LEARNED_OUTPUTS): text_sensor.text_sensor_schema(icon="mdi:lightbulb-group", **DIAG),
            cv.Optional(CONF_KNOWN_BUTTONS): text_sensor.text_sensor_schema(icon="mdi:gesture-tap-button", **DIAG),
            cv.Optional(CONF_TRANSMIT): switch.switch_schema(
                DmiTransmit,
                default_restore_mode="RESTORE_DEFAULT_OFF",
                entity_category=ENTITY_CATEGORY_CONFIG,
                icon="mdi:transmission-tower-export",
            ),
            cv.Optional(CONF_SLOTS): sensor.sensor_schema(
                accuracy_decimals=0, state_class=STATE_CLASS_MEASUREMENT, **DIAG
            ),
            cv.Optional(CONF_FRAME_DURATION): sensor.sensor_schema(
                unit_of_measurement=UNIT_MILLISECOND, accuracy_decimals=1, state_class=STATE_CLASS_MEASUREMENT, **DIAG
            ),
            cv.Optional(CONF_BUS_VOLTAGE): sensor.sensor_schema(
                unit_of_measurement=UNIT_VOLT,
                accuracy_decimals=2,
                device_class=DEVICE_CLASS_VOLTAGE,
                state_class=STATE_CLASS_MEASUREMENT,
                **DIAG,
            ),
            cv.Optional(CONF_IDLE_CURRENT): sensor.sensor_schema(
                unit_of_measurement=UNIT_MILLIAMP,
                accuracy_decimals=1,
                device_class=DEVICE_CLASS_CURRENT,
                state_class=STATE_CLASS_MEASUREMENT,
                **DIAG,
            ),
            cv.Optional(CONF_BUS_ACTIVE): binary_sensor.binary_sensor_schema(
                device_class=DEVICE_CLASS_CONNECTIVITY, **DIAG
            ),
            cv.Optional(CONF_RS485_ACTIVE): binary_sensor.binary_sensor_schema(
                device_class=DEVICE_CLASS_CONNECTIVITY, **DIAG
            ),
            cv.Optional(CONF_LAST_BUTTON): text_sensor.text_sensor_schema(icon="mdi:gesture-tap"),
            cv.Optional(CONF_LAST_TRANSMISSION): text_sensor.text_sensor_schema(icon="mdi:send", **DIAG),
            cv.Optional(CONF_ON_BUTTON): automation.validate_automation(
                {cv.GenerateID(CONF_TRIGGER_ID): cv.declare_id(ButtonTrigger)}
            ),
        }
    )
    .extend(cv.COMPONENT_SCHEMA)
    .extend(uart.UART_DEVICE_SCHEMA),
)

FINAL_VALIDATE_SCHEMA = uart.final_validate_device_schema("dmi", baud_rate=38400, require_rx=True)


async def to_code(config):
    # ESPHome excludes these IDF components by default (shorter build time)
    include_builtin_idf_component("esp_driver_gptimer")
    include_builtin_idf_component("esp_adc")
    # ISRs must keep running while the flash cache is off (OTA, saving preferences)
    add_idf_sdkconfig_option("CONFIG_GPTIMER_ISR_CACHE_SAFE", True)
    add_idf_sdkconfig_option("CONFIG_GPTIMER_CTRL_FUNC_IN_IRAM", True)
    add_idf_sdkconfig_option("CONFIG_ADC_ONESHOT_CTRL_FUNC_IN_IRAM", True)

    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
    await uart.register_uart_device(var, config)
    cg.add(
        var.set_pins(
            config[CONF_EDGE_PIN], config[CONF_TRANSMIT_PIN], config[CONF_CURRENT_PIN], config[CONF_VOLTAGE_PIN]
        )
    )
    cg.add(var.set_scale(config[CONF_THRESHOLD], config[CONF_GAIN], config[CONF_DIVIDER]))

    cg.add(var.set_light_type(config[CONF_LIGHT_FRAME_TYPE]))
    for conf in config[CONF_OUTPUTS]:
        s = await switch.new_switch(conf)
        cg.add(s.set_parent(var))
        cg.add(s.set_output(conf[CONF_OUTPUT]))
        cg.add(var.add_output(s, conf[CONF_OUTPUT]))
        if rs := conf.get(CONF_RS485):
            ft = rs.get(CONF_FRAME_TYPE, config[CONF_LIGHT_FRAME_TYPE])
            cg.add(var.add_start_bit(conf[CONF_OUTPUT], ft, rs[CONF_INDEX], rs[CONF_BIT]))
    for conf in config[CONF_BUTTONS]:
        b = await button.new_button(conf)
        cg.add(b.set_parent(var))
        cg.add(b.set_code(conf[CONF_CODE]))
        cg.add(var.add_button(b, conf[CONF_CODE]))
    for code in config[CONF_KNOWN_CODES]:
        cg.add(var.add_known_code(code))
    if conf := config.get(CONF_LEARNING):
        s = await switch.new_switch(conf)
        cg.add(s.set_parent(var))
        cg.add(var.set_learning_switch(s))
    if conf := config.get(CONF_CLEAR_LEARNING):
        b = await button.new_button(conf)
        cg.add(b.set_parent(var))
    if conf := config.get(CONF_TRANSMIT):
        s = await switch.new_switch(conf)
        cg.add(s.set_parent(var))
        cg.add(var.set_transmit_switch(s))

    for key, setter in (
        (CONF_SLOTS, var.set_slots_sensor),
        (CONF_FRAME_DURATION, var.set_frame_duration_sensor),
        (CONF_BUS_VOLTAGE, var.set_voltage_sensor),
        (CONF_IDLE_CURRENT, var.set_idle_current_sensor),
    ):
        if conf := config.get(key):
            cg.add(setter(await sensor.new_sensor(conf)))
    for key, setter in (
        (CONF_BUS_ACTIVE, var.set_bus_active_sensor),
        (CONF_RS485_ACTIVE, var.set_rs485_active_sensor),
    ):
        if conf := config.get(key):
            cg.add(setter(await binary_sensor.new_binary_sensor(conf)))
    for key, setter in (
        (CONF_LAST_BUTTON, var.set_last_button_sensor),
        (CONF_LAST_TRANSMISSION, var.set_last_transmission_sensor),
        (CONF_LEARNING_STATUS, var.set_learning_status_sensor),
        (CONF_LEARNED_OUTPUTS, var.set_learned_sensor),
        (CONF_KNOWN_BUTTONS, var.set_known_sensor),
    ):
        if conf := config.get(key):
            cg.add(setter(await text_sensor.new_text_sensor(conf)))

    for conf in config.get(CONF_ON_BUTTON, []):
        trigger = cg.new_Pvariable(conf[CONF_TRIGGER_ID])
        cg.add(var.add_button_trigger(trigger))
        await automation.build_automation(
            trigger, [(cg.int_, "code"), (cg.std_string, "press"), (cg.int_, "duration_ms")], conf
        )
