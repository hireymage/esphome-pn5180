import esphome.codegen as cg
from esphome.components import binary_sensor
import esphome.config_validation as cv
from esphome.const import CONF_UID
from esphome.core import HexInt

from . import CONF_PN5180_ID, PN5180Component, pn5180_ns

DEPENDENCIES = ["pn5180"]

PN5180BinarySensor = pn5180_ns.class_("PN5180BinarySensor", binary_sensor.BinarySensor)


def validate_uid(value):
    """UID as hex, with or without '-', ':' or ' ' between the bytes."""
    value = cv.string_strict(value).strip().upper()
    for sep in "-: ":
        value = value.replace(sep, "")
    if len(value) == 0 or len(value) % 2 != 0:
        raise cv.Invalid("The UID must consist of whole bytes (two hex digits each)")
    try:
        bytes.fromhex(value)
    except ValueError as err:
        raise cv.Invalid("Valid characters for a UID are 0-9 and A-F") from err
    if len(value) // 2 > 10:
        raise cv.Invalid("A UID has at most 10 bytes")
    return value


CONFIG_SCHEMA = binary_sensor.binary_sensor_schema(
    PN5180BinarySensor, icon="mdi:nfc-variant"
).extend(
    {
        cv.GenerateID(CONF_PN5180_ID): cv.use_id(PN5180Component),
        cv.Optional(CONF_UID): validate_uid,
    }
)


async def to_code(config):
    var = await binary_sensor.new_binary_sensor(config)
    hub = await cg.get_variable(config[CONF_PN5180_ID])
    cg.add(hub.register_binary_sensor(var))
    if CONF_UID in config:
        uid = bytes.fromhex(config[CONF_UID])
        cg.add(var.set_uid([HexInt(b) for b in uid]))
