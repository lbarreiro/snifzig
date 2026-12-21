import esphome.codegen as cg
import esphome.config_validation as cv
from esphome.components import esp32, wifi
from esphome.const import CONF_ID

DEPENDENCIES = ["esp32", "wifi"]
Router = cg.esphome_ns.namespace("snifzig_router").class_("Router", cg.Component)
def validate(config):
    esp32.require_vfs_select()
    return config


CONFIG_SCHEMA = cv.All(cv.Schema({cv.GenerateID(): cv.declare_id(Router)}).extend(cv.COMPONENT_SCHEMA), validate)


async def to_code(config):
    # The portal needs nearby SSIDs from scans performed before fallback starts.
    wifi.request_wifi_scan_results()
    esp32.include_builtin_idf_component("esp_driver_tsens")
    esp32.add_idf_component(name="espressif/esp-zigbee-lib", ref="2.1.1")
    esp32.require_mbedtls_tls_extras({"CONFIG_MBEDTLS_CCM_C"})
    esp32.add_idf_sdkconfig_option("CONFIG_ZB_ENABLED", True)
    esp32.add_idf_sdkconfig_option("CONFIG_ZB_ZCZR", True)
    esp32.add_partition("zb_fct", "data", "fat", 0x1000)
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
