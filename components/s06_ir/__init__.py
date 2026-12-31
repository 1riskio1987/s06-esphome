import esphome.codegen as cg
import esphome.config_validation as cv
from esphome.components import remote_base
from esphome.const import CONF_ID

DEPENDENCIES = ["remote_receiver", "remote_transmitter", "remote_base", "web_server", "network"]

s06_ir_ns = cg.esphome_ns.namespace("s06_ir")
S06IRComponent = s06_ir_ns.class_(
    "S06IRComponent", cg.Component, remote_base.RemoteReceiverListener
)

CONFIG_SCHEMA = cv.Schema(
    {
        cv.GenerateID(): cv.declare_id(S06IRComponent),
        cv.GenerateID(remote_base.CONF_RECEIVER_ID): cv.use_id(remote_base.RemoteReceiverBase),
        cv.GenerateID(remote_base.CONF_TRANSMITTER_ID): cv.use_id(remote_base.RemoteTransmitterBase),
    }
).extend(cv.COMPONENT_SCHEMA)


async def to_code(config):
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
    receiver = await cg.get_variable(config[remote_base.CONF_RECEIVER_ID])
    cg.add(var.set_receiver(receiver))
    transmitter = await cg.get_variable(config[remote_base.CONF_TRANSMITTER_ID])
    cg.add(var.set_transmitter(transmitter))
