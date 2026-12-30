"""BMCU channel-only HTTP interface."""

import asyncio
import re

from aiohttp import ClientError

DOMAIN = "bmcu_esp"
PATH = "/api/home-assistant/channels"
CONFIG_PATH = "/api/home-assistant"
STATE_PATH = "/api/home-assistant/state"


class DeviceError(Exception):
    """Device unreachable, disabled, or rejected the request."""


async def request(session, host, path=PATH, data=None):
    """Send one request; never replay a motor command on a redirect or timeout."""
    authority = f"[{host}]" if ":" in host else host
    try:
        async with asyncio.timeout(5), session.request(
            "GET" if data is None else "POST", f"http://{authority}{path}",
            data=data, allow_redirects=False,
        ) as response:
            body = await response.json()
            if not isinstance(body, dict):
                raise DeviceError("Invalid BMCU response")
            if not 200 <= response.status < 300 or (data is not None and body.get("ok") is not True):
                raise DeviceError(body.get("msg") or f"BMCU HTTP {response.status}")
            return body
    except (ClientError, TimeoutError, ValueError) as err:
        raise DeviceError(f"BMCU request failed: {err}") from err


async def snapshot(session, host, expected_id=None):
    """Read channel and device data, verifying identity after address changes."""
    body = await request(session, host)
    uid, channels = body.get("id"), body.get("channels")
    if not isinstance(uid, str) or not re.fullmatch(r"[0-9a-f]{16}", uid) or (expected_id and uid != expected_id):
        raise DeviceError("Unexpected BMCU device ID")
    if not isinstance(channels, list) or len(channels) not in (4, 8, 12, 16) or not all(
        isinstance(ch, dict) and isinstance(ch.get("ready"), bool)
        and type(ch.get("timeout")) is int and 3 <= ch["timeout"] <= 30 for ch in channels
    ):
        raise DeviceError("Invalid BMCU channel list")
    raw_device = body.get("device", {})
    if not isinstance(raw_device, dict):
        raw_device = {}
    raw_env = raw_device.get("env", {})
    if not isinstance(raw_env, dict):
        raw_env = {}

    def number_or_none(value):
        return value if isinstance(value, (int, float)) and not isinstance(value, bool) else None

    device = {
        "ip": raw_device.get("ip") if isinstance(raw_device.get("ip"), str) else "",
        "uptime_s": raw_device.get("uptime_s") if type(raw_device.get("uptime_s")) is int else None,
        "version": raw_device.get("version") if isinstance(raw_device.get("version"), str) else "",
        "build": raw_device.get("build") if isinstance(raw_device.get("build"), str) else "",
        "target": raw_device.get("target") if isinstance(raw_device.get("target"), str) else "",
        "rssi": number_or_none(raw_device.get("rssi")),
        "env": {
            "aht20": raw_env.get("aht20") is True,
            "aht_temp": number_or_none(raw_env.get("aht_temp")),
            "humidity": number_or_none(raw_env.get("humidity")),
            "bmp280": raw_env.get("bmp280") is True,
            "bmp_temp": number_or_none(raw_env.get("bmp_temp")),
            "pressure": number_or_none(raw_env.get("pressure")),
        },
    }
    return uid, channels, device


async def ha_settings(session, host, expected_id=None):
    """Read selected printer entities and state source from the paired BMCU."""
    try:
        body = await request(session, host, CONFIG_PATH)
    except DeviceError:
        return None
    if not isinstance(body, dict):
        return None
    uid = body.get("id")
    if uid is not None and (not isinstance(uid, str) or (expected_id and uid != expected_id)):
        return None

    def entity(value, domain):
        if isinstance(value, str) and re.fullmatch(rf"{domain}\.[a-z0-9_]+", value):
            return value
        return ""

    source = body.get("source") if body.get("source") in ("poll", "push") else "poll"
    return {
        "enabled": body.get("enabled") is True,
        "selected": body.get("selected") is True,
        "source": source,
        "stage_entity": entity(body.get("stage_entity"), "sensor"),
        "status_entity": entity(body.get("status_entity"), "sensor"),
        "filament_entity": entity(body.get("filament_entity"), "binary_sensor"),
    }


async def push_state(session, host, device_id, stage, print_status, filament):
    """Push one bounded printer state snapshot to the paired BMCU."""
    await request(session, host, STATE_PATH, {
        "id": device_id,
        "stage": stage,
        "print_status": print_status,
        "filament": filament,
    })
