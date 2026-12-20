"""Sonos Media Card: the ESPHome side of the plugin.

The id, version, tile memory and the screen's texts are read from tessera-plugin.yaml and translations/ by
smart_display.register_plugin()."""
import esphome.codegen as cg
import esphome.config_validation as cv
from esphome.components import smart_display
from esphome.const import CONF_ID

DEPENDENCIES = ["smart_display"]

sonos_ns = cg.esphome_ns.namespace("sonos_media_card")
SonosMediaCard = sonos_ns.class_("SonosMediaCard", cg.Component)

CONFIG_SCHEMA = cv.Schema({cv.GenerateID(): cv.declare_id(SonosMediaCard)}).extend(cv.COMPONENT_SCHEMA)


async def to_code(config):
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
    await smart_display.register_plugin(var, __file__)
