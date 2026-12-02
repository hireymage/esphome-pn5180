import esphome.codegen as cg
from esphome.components import text_sensor
import esphome.config_validation as cv
from esphome.const import CONF_TYPE

from . import CONF_PN5180_ID, PN5180Component

DEPENDENCIES = ["pn5180"]

TYPE_UID = "uid"
TYPE_PROTOCOL = "protocol"

CONFIG_SCHEMA = text_sensor.text_sensor_schema(icon="mdi:nfc-variant").extend(
    {
        cv.GenerateID(CONF_PN5180_ID): cv.use_id(PN5180Component),
        cv.Optional(CONF_TYPE, default=TYPE_UID): cv.one_of(
            TYPE_UID, TYPE_PROTOCOL, lower=True
        ),
    }
)


async def to_code(config):
    var = await text_sensor.new_text_sensor(config)
    hub = await cg.get_variable(config[CONF_PN5180_ID])
    if config[CONF_TYPE] == TYPE_UID:
        cg.add(hub.set_uid_text_sensor(var))
    else:
        cg.add(hub.set_protocol_text_sensor(var))
