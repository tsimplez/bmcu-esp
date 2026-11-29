"""Device diagnostics and optional environmental sensor readings."""

from homeassistant.components.sensor import SensorDeviceClass, SensorEntity, SensorStateClass
from homeassistant.const import EntityCategory, PERCENTAGE, UnitOfPressure, UnitOfTemperature, UnitOfTime
from homeassistant.core import callback
from homeassistant.helpers.device_registry import DeviceInfo
from homeassistant.helpers.update_coordinator import CoordinatorEntity

from .api import DOMAIN


DEVICE_SENSORS = (
    ("ip", "设备 IP", "mdi:ip-network", None, None, None),
    ("uptime_s", "运行时长", "mdi:timer-outline", SensorDeviceClass.DURATION,
     SensorStateClass.TOTAL_INCREASING, UnitOfTime.SECONDS),
    ("version", "固件版本", "mdi:information-outline", None, None, None),
    ("build", "编译时间", "mdi:hammer-wrench", None, None, None),
    ("target", "硬件平台", "mdi:chip", None, None, None),
    ("rssi", "Wi-Fi 信号", "mdi:wifi", SensorDeviceClass.SIGNAL_STRENGTH,
     SensorStateClass.MEASUREMENT, "dBm"),
)

ENV_SENSORS = (
    ("aht20", "aht_temp", "AHT20 温度", SensorDeviceClass.TEMPERATURE,
     UnitOfTemperature.CELSIUS, 1),
    ("aht20", "humidity", "AHT20 湿度", SensorDeviceClass.HUMIDITY,
     PERCENTAGE, 1),
    ("bmp280", "bmp_temp", "BMP280 温度", SensorDeviceClass.TEMPERATURE,
     UnitOfTemperature.CELSIUS, 1),
    ("bmp280", "pressure", "BMP280 气压", SensorDeviceClass.ATMOSPHERIC_PRESSURE,
     UnitOfPressure.HPA, 1),
)


async def async_setup_entry(hass, entry, async_add_entities):
    """Add fixed device sensors and discover environment sensors as hardware appears."""
    coordinator = entry.runtime_data
    entities = [DeviceSensor(coordinator, *definition) for definition in DEVICE_SENSORS]
    known_environment = set()

    def discover_environment():
        env = coordinator.data["device"]["env"]
        additions = []
        for definition in ENV_SENSORS:
            present_key = definition[0]
            if env[present_key] and definition[1] not in known_environment:
                additions.append(EnvironmentSensor(coordinator, *definition))
                known_environment.add(definition[1])
        if additions:
            async_add_entities(additions)

    for definition in ENV_SENSORS:
        if coordinator.data["device"]["env"][definition[0]]:
            entities.append(EnvironmentSensor(coordinator, *definition))
            known_environment.add(definition[1])
    async_add_entities(entities)

    @callback
    def update_environment_sensors():
        discover_environment()

    entry.async_on_unload(coordinator.async_add_listener(update_environment_sensors))


class DeviceSensor(CoordinatorEntity, SensorEntity):
    """Expose device identity and network diagnostics as Home Assistant sensors."""

    _attr_has_entity_name = True
    _attr_entity_category = EntityCategory.DIAGNOSTIC

    def __init__(self, coordinator, key, name, icon, device_class, state_class, unit):
        super().__init__(coordinator)
        entry = coordinator.config_entry
        self.key = key
        self._attr_unique_id = f"{entry.unique_id}_{key}"
        self._attr_name = name
        self._attr_icon = icon
        self._attr_device_class = device_class
        self._attr_state_class = state_class
        self._attr_native_unit_of_measurement = unit
        self._attr_device_info = DeviceInfo(identifiers={(DOMAIN, entry.unique_id)}, name=entry.title)

    @property
    def native_value(self):
        """Return the current diagnostic value from the shared device snapshot."""
        value = self.coordinator.data["device"].get(self.key)
        return value if value != "" else None


class EnvironmentSensor(CoordinatorEntity, SensorEntity):
    """Expose a detected AHT20 or BMP280 measurement and track sensor availability."""

    _attr_has_entity_name = True
    _attr_state_class = SensorStateClass.MEASUREMENT

    def __init__(self, coordinator, present_key, value_key, name, device_class, unit, precision):
        super().__init__(coordinator)
        entry = coordinator.config_entry
        self.present_key = present_key
        self.value_key = value_key
        self._attr_unique_id = f"{entry.unique_id}_{value_key}"
        self._attr_name = name
        self._attr_device_class = device_class
        self._attr_native_unit_of_measurement = unit
        self._attr_suggested_display_precision = precision
        self._attr_device_info = DeviceInfo(identifiers={(DOMAIN, entry.unique_id)}, name=entry.title)

    @property
    def available(self):
        """Only report an environmental entity available while its sensor is online."""
        return (super().available and
                self.coordinator.data["device"]["env"][self.present_key])

    @property
    def native_value(self):
        """Return the latest valid reading, or no value before the first sample."""
        return self.coordinator.data["device"]["env"][self.value_key]
