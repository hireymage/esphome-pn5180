"""PN5180 NFC reader: UID of ISO14443A and ISO15693 cards, several readers on one SPI bus."""

from esphome import automation, pins
import esphome.codegen as cg
from esphome.components import spi
import esphome.config_validation as cv
from esphome.const import (
    CONF_BUSY_PIN,
    CONF_ID,
    CONF_ON_TAG,
    CONF_ON_TAG_REMOVED,
    CONF_RESET_PIN,
    CONF_TRIGGER_ID,
)

CODEOWNERS = []
DEPENDENCIES = ["spi"]
MULTI_CONF = True

CONF_PN5180_ID = "pn5180_id"
CONF_SCAN_INTERVAL = "scan_interval"
CONF_CLEAR_AFTER = "clear_after"
CONF_PROTOCOLS = "protocols"
CONF_UID_SEPARATOR = "uid_separator"

PROTOCOL_ISO14443A = "iso14443a"
PROTOCOL_ISO15693 = "iso15693"

pn5180_ns = cg.esphome_ns.namespace("pn5180")
PN5180Component = pn5180_ns.class_("PN5180Component", cg.Component, spi.SPIDevice)
PN5180Trigger = pn5180_ns.class_(
    "PN5180Trigger", automation.Trigger.template(cg.std_string)
)


def _validate(config):
    if config[CONF_CLEAR_AFTER] <= config[CONF_SCAN_INTERVAL]:
        raise cv.Invalid(
            f"'{CONF_CLEAR_AFTER}' must be longer than '{CONF_SCAN_INTERVAL}' "
            "(a card has to be missed in at least one scan before its UID is cleared)"
        )
    return config


CONFIG_SCHEMA = cv.All(
    cv.Schema(
        {
            cv.GenerateID(): cv.declare_id(PN5180Component),
            cv.Required(CONF_BUSY_PIN): pins.gpio_input_pin_schema,
            cv.Required(CONF_RESET_PIN): pins.gpio_output_pin_schema,
            cv.Optional(
                CONF_SCAN_INTERVAL, default="200ms"
            ): cv.positive_time_period_milliseconds,
            cv.Optional(
                CONF_CLEAR_AFTER, default="1s"
            ): cv.positive_time_period_milliseconds,
            cv.Optional(
                CONF_PROTOCOLS, default=[PROTOCOL_ISO14443A, PROTOCOL_ISO15693]
            ): cv.All(
                cv.ensure_list(cv.one_of(PROTOCOL_ISO14443A, PROTOCOL_ISO15693, lower=True)),
                cv.Length(min=1),
            ),
            cv.Optional(CONF_UID_SEPARATOR, default=""): cv.string,
            cv.Optional(CONF_ON_TAG): automation.validate_automation(
                {cv.GenerateID(CONF_TRIGGER_ID): cv.declare_id(PN5180Trigger)}
            ),
            cv.Optional(CONF_ON_TAG_REMOVED): automation.validate_automation(
                {cv.GenerateID(CONF_TRIGGER_ID): cv.declare_id(PN5180Trigger)}
            ),
        }
    )
    .extend(cv.COMPONENT_SCHEMA)
    .extend(spi.spi_device_schema(cs_pin_required=True)),
    _validate,
)

FINAL_VALIDATE_SCHEMA = spi.final_validate_device_schema(
    "pn5180", require_miso=True, require_mosi=True
)


async def to_code(config):
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
    await spi.register_spi_device(var, config)

    cg.add(var.set_reader_name(str(config[CONF_ID])))
    cg.add(var.set_busy_pin(await cg.gpio_pin_expression(config[CONF_BUSY_PIN])))
    cg.add(var.set_reset_pin(await cg.gpio_pin_expression(config[CONF_RESET_PIN])))
    cg.add(var.set_scan_interval(config[CONF_SCAN_INTERVAL]))
    cg.add(var.set_clear_after(config[CONF_CLEAR_AFTER]))
    cg.add(var.set_iso14443a(PROTOCOL_ISO14443A in config[CONF_PROTOCOLS]))
    cg.add(var.set_iso15693(PROTOCOL_ISO15693 in config[CONF_PROTOCOLS]))
    cg.add(var.set_uid_separator(config[CONF_UID_SEPARATOR]))

    for conf in config.get(CONF_ON_TAG, []):
        trigger = cg.new_Pvariable(conf[CONF_TRIGGER_ID])
        cg.add(var.register_ontag_trigger(trigger))
        await automation.build_automation(trigger, [(cg.std_string, "x")], conf)

    for conf in config.get(CONF_ON_TAG_REMOVED, []):
        trigger = cg.new_Pvariable(conf[CONF_TRIGGER_ID])
        cg.add(var.register_ontagremoved_trigger(trigger))
        await automation.build_automation(trigger, [(cg.std_string, "x")], conf)
