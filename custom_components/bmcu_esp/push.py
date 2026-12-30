"""将选定的Home Assistant打印机状态推送到BMCU-ESP"""

import asyncio
import logging

from homeassistant.core import callback
from homeassistant.helpers.aiohttp_client import async_get_clientsession
from homeassistant.helpers.event import async_call_later, async_track_state_change_event

from .api import DeviceError, push_state

LOG = logging.getLogger(__name__)
INVALID_STATES = {"", "unknown", "unavailable"}
PRINT_INTERVAL = 3
IDLE_INTERVAL = 10


class StatePusher:
    """将所选HA实体转发到配置为推送模式的BMCU"""

    def __init__(self, hass, entry, coordinator):
        """初始化一个BMCU配置项的状态转发"""
        self.hass = hass
        self.entry = entry
        self.coordinator = coordinator
        self.session = async_get_clientsession(hass)
        self._active = False
        self._entities = ()
        self._unsub_state = None
        self._unsub_timer = None
        self._lock = asyncio.Lock()
        self._failures = 0

    def _settings(self):
        """Return the BMCU's push entities, or None when push mode is inactive."""
        if not self.coordinator.last_update_success:
            return None
        data = self.coordinator.data if isinstance(self.coordinator.data, dict) else {}
        ha = data.get("ha")
        if not isinstance(ha, dict) or ha.get("enabled") is not True or ha.get("selected") is not True:
            return None
        if ha.get("source") != "push":
            return None
        stage, status, filament = ha.get("stage_entity"), ha.get("status_entity"), ha.get("filament_entity")
        if not isinstance(stage, str) or not stage or not isinstance(status, str) or not status:
            return None
        entities = [stage, status]
        if isinstance(filament, str) and filament:
            entities.append(filament)
        return tuple(entities), stage, status, filament if isinstance(filament, str) else ""

    def _clear_listeners(self):
        """Cancel the state listener and heartbeat timer."""
        if self._unsub_state:
            self._unsub_state()
            self._unsub_state = None
        if self._unsub_timer:
            self._unsub_timer()
            self._unsub_timer = None

    def _stop(self):
        """Stop watching and let any in-flight push finish without rescheduling."""
        self._active = False
        self._entities = ()
        self._clear_listeners()

    def stop(self):
        """Stop the pusher when the config entry is unloaded."""
        self._stop()

    @callback
    def update(self):
        """Reconcile the watched entities after a coordinator refresh."""
        settings = self._settings()
        if not settings:
            self._stop()
            return
        entities = settings[0]
        if self._active and entities == self._entities:
            return
        self._clear_listeners()
        self._entities = entities
        self._active = True
        self._unsub_state = async_track_state_change_event(self.hass, entities, self._on_state_change)
        self.hass.async_create_task(self._async_push())

    @callback
    def _on_state_change(self, _event):
        """Push immediately when one of the watched entities changes."""
        if self._active:
            self.hass.async_create_task(self._async_push())

    def _schedule(self, seconds):
        """Schedule the next heartbeat push."""
        if self._unsub_timer:
            self._unsub_timer()
        self._unsub_timer = async_call_later(self.hass, seconds, self._heartbeat)

    @callback
    def _heartbeat(self, _now):
        """Resend the current state to keep the BMCU snapshot fresh."""
        self._unsub_timer = None
        if self._active:
            self.hass.async_create_task(self._async_push())

    def _snapshot(self, settings):
        """Read the current HA states mapped to the three BMCU fields."""
        _, stage_entity, status_entity, filament_entity = settings

        def state_text(entity_id):
            state = self.hass.states.get(entity_id) if entity_id else None
            return "" if state is None or state.state in INVALID_STATES else state.state

        return state_text(stage_entity), state_text(status_entity), state_text(filament_entity)

    async def _async_push(self):
        """Push one snapshot and schedule the next heartbeat."""
        async with self._lock:
            if not self._active:
                return
            settings = self._settings()
            if not settings:
                self._stop()
                return
            stage, print_status, filament = self._snapshot(settings)
            try:
                await push_state(
                    self.session, self.entry.data["host"], self.entry.unique_id,
                    stage, print_status, filament,
                )
                self._failures = 0
            except DeviceError as err:
                self._failures += 1
                if self._failures == 1 or self._failures % 12 == 0:
                    LOG.warning("BMCU-ESP state push failed: %s", err)
            if self._active:
                delay = PRINT_INTERVAL if stage == "printing" and print_status == "running" else IDLE_INTERVAL
                self._schedule(delay)
