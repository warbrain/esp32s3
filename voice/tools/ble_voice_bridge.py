"""Relay local voice UDP/Opus frames over a paired ESP32-S3 BLE connection.

Install with ``python -m pip install -r voice/tools/requirements-ble.txt``.
``voice BLE`` starts this relay when needed. It can also be run directly.
Open the watch pairing window for first-time pairing or a computer change.
For old firmware without a pairing indicator, open pairing on the watch and
use ``--legacy-pairing`` for the initial setup.
Use ``--device ADDRESS_OR_NAME`` when more than one voice board advertises.
Ctrl+C stops capture/playback and disconnects. No Wi-Fi connection is required.

Bleak API references https://bleak.readthedocs.io/en/latest/api/client.html
and https://bleak.readthedocs.io/en/latest/api/scanner.html.
"""

from __future__ import annotations

import argparse
import asyncio
from collections import deque
from contextlib import AsyncExitStack, suppress
from dataclasses import dataclass
import logging
import math
import os
import re
import socket
import struct
import sys
import threading
import time
from types import SimpleNamespace

try:
    from bleak.exc import BleakGATTProtocolError
except ImportError:
    # Bleak 1.x and 2.x do not expose a typed ATT error.
    GATT_PROTOCOL_ERRORS = ()
else:
    GATT_PROTOCOL_ERRORS = (BleakGATTProtocolError,)


LOG = logging.getLogger("ble_voice_bridge")
SERVICE_UUID = "55c3a500-8ce7-4a82-a587-d4a23a7de738"
RX_UUID = "55c3a501-8ce7-4a82-a587-d4a23a7de738"
TX_UUID = "55c3a502-8ce7-4a82-a587-d4a23a7de738"
DEFAULT_DEVICE_NAME = "S3-Voice"
BLE_ADDRESS = re.compile(r"(?:[0-9a-f]{2}:){5}[0-9a-f]{2}", re.IGNORECASE)
FIRST = 1
LAST = 2
HEADER = struct.Struct("<2sBBHHI")
MAX_PACKET_BYTES = 1612
MAX_GATT_VALUE_BYTES = 244
HELLO = 1
CONTROL = 4
AUDIO_TYPES = (2, 3)
AUDIO_DOWN = 3
# This flag and timestamp slot have meaning only on tagged BLE AudioDown frames.
BLE_PLAYBACK_TRACE_FLAG = 0x80
BLE_PLAYBACK_TRACE_IDLE_SECONDS = 2.0
BACKEND_HELLO = b"backend_hello"
BACKEND_GOODBYE = b"backend_goodbye"
LINK_READY = b"link_ready"
LINK_LOST = b"link_lost"
VOLUME_REQUEST = b"volume_request"
STOP_PLAYBACK = b"stop_playback"
CLOCK_SYNC_PREFIX = b"clock_sync:"
MAX_AUDIO_AGE = 0.5
PEER_TIMEOUT = 10.0
NOTIFY_TIMEOUT = 30.0
WINDOWS_CONNECT_TIMEOUT = 15.0
WINDOWS_PAIR_CONNECT_TIMEOUT = 65.0
PLAYBACK_CONNECTION_IDLE_SECONDS = 1.0
ATT_INSUFFICIENT_RESOURCES = 0x11
CONTROL_RETRY_DELAYS = (0.025, 0.075)

# Exit codes consumed by the Windows Voice supervisor.
EXIT_MISSING_BLEAK = 3
EXIT_AMBIGUOUS_DEVICE = 4


def valid_packet(packet: bytes | bytearray) -> bool:
    return (
        HEADER.size <= len(packet) <= MAX_PACKET_BYTES
        and packet[:2] == b"\xa5\xc3"
        and 1 <= packet[2] <= 5
        and HEADER.size + struct.unpack_from("<H", packet, 6)[0] == len(packet)
    )


def make_packet(kind: int, payload: bytes, sequence: int = 0) -> bytes:
    if not 1 <= kind <= 5 or len(payload) > MAX_PACKET_BYTES - HEADER.size:
        raise ValueError("Invalid voice frame type or payload length")
    timestamp = int(time.monotonic() * 1000) & 0xFFFFFFFF
    return HEADER.pack(b"\xa5\xc3", kind, 0, sequence & 0xFFFF, len(payload), timestamp) + payload


def control_payload(packet: bytes) -> bytes | None:
    return packet[HEADER.size:] if packet[2] == CONTROL else None


def is_audio(packet: bytes | tuple[bytes, ...]) -> bool:
    return isinstance(packet, bytes) and packet[2] in AUDIO_TYPES


def fragments(packet: bytes, value_size: int):
    """value_size includes the single fragment flag byte."""
    if not valid_packet(packet) or not 2 <= value_size <= MAX_GATT_VALUE_BYTES:
        raise ValueError("Invalid packet or GATT value size")
    payload_size = value_size - 1
    for offset in range(0, len(packet), payload_size):
        end = min(offset + payload_size, len(packet))
        flags = (FIRST if offset == 0 else 0) | (LAST if end == len(packet) else 0)
        yield bytes((flags,)) + packet[offset:end]


class FrameAssembler:
    def __init__(self):
        self.buffer = bytearray()
        self.started = 0.0
        self.invalid = 0

    def reset(self):
        self.buffer.clear()
        self.started = 0.0

    def feed(self, fragment: bytes | bytearray) -> bytes | None:
        now = time.monotonic()
        if len(fragment) < 2 or len(fragment) > MAX_GATT_VALUE_BYTES or fragment[0] & ~(FIRST | LAST):
            self.invalid += 1
            self.reset()
            return None
        flags = fragment[0]
        if flags & FIRST:
            self.reset()
            self.started = now
        elif not self.buffer or now - self.started > 1.0:
            self.invalid += 1
            self.reset()
            return None
        self.buffer.extend(fragment[1:])
        if len(self.buffer) > MAX_PACKET_BYTES or (
            len(self.buffer) >= HEADER.size
            and (
                self.buffer[:2] != b"\xa5\xc3"
                or not 1 <= self.buffer[2] <= 5
                or HEADER.size + struct.unpack_from("<H", self.buffer, 6)[0] > MAX_PACKET_BYTES
                or len(self.buffer) > HEADER.size + struct.unpack_from("<H", self.buffer, 6)[0]
            )
        ):
            self.invalid += 1
            self.reset()
            return None
        if not flags & LAST:
            return None
        packet = bytes(self.buffer)
        self.reset()
        if not valid_packet(packet):
            self.invalid += 1
            return None
        return packet


class PacketQueue:
    """Keep order, shedding old audio first. A reset batch occupies one slot."""

    def __init__(self, limit: int):
        self.limit = limit
        self.packets = deque()
        self.available = asyncio.Event()
        self.full_drops = 0
        self.expired = 0
        self.cancelled_playback = 0

    @property
    def dropped(self):
        return self.full_drops + self.expired + self.cancelled_playback

    def clear(self):
        self.packets.clear()
        self.available.clear()

    def discard_playback(self):
        retained = deque(
            (packet, queued_at) for packet, queued_at in self.packets
            if not isinstance(packet, bytes) or packet[2] != AUDIO_DOWN
        )
        self.cancelled_playback += len(self.packets) - len(retained)
        self.packets = retained
        if not retained:
            self.available.clear()

    def put(self, packet: bytes | tuple[bytes, ...], *, shed_audio: bool = True) -> bool:
        if len(self.packets) >= self.limit:
            if not shed_audio:
                self.full_drops += 1
                return False
            for index, (queued, _) in enumerate(self.packets):
                if is_audio(queued):
                    del self.packets[index]
                    self.full_drops += 1
                    break
            else:
                self.full_drops += 1
                return False
        self.packets.append((packet, time.monotonic()))
        self.available.set()
        return True

    async def get(self) -> bytes | tuple[bytes, ...]:
        while True:
            await self.available.wait()
            if not self.packets:
                continue
            packet, queued_at = self.packets.popleft()
            if not self.packets:
                self.available.clear()
            if is_audio(packet) and time.monotonic() - queued_at > MAX_AUDIO_AGE:
                self.expired += 1
                continue
            return packet


class WindowsPlaybackConnection:
    """Negotiate the playback interval when the watch enables readout."""

    def __init__(self, address):
        self.loop = asyncio.get_running_loop()
        self.device = None
        self.parameters = None
        self.request = None
        self.idle_timer = None
        self.active_until = 0.0
        self.readout_enabled: bool | None = None
        self.opening = asyncio.create_task(self.open(address))

    async def open(self, address):
        try:
            from winrt.windows.devices.bluetooth import BluetoothLEDevice, BluetoothLEPreferredConnectionParameters

            self.parameters = BluetoothLEPreferredConnectionParameters.throughput_optimized
            self.device = await asyncio.wait_for(
                BluetoothLEDevice.from_bluetooth_address_async(int(address.replace(":", ""), 16)), 1
            )
        except (AttributeError, ImportError, OSError, RuntimeError, TypeError, ValueError, asyncio.TimeoutError) as error:
            LOG.debug("BLE playback connection preference unavailable: %r", error)
            return
        if self.readout_enabled or self.loop.time() < self.active_until:
            self.start_request()

    def activity(self):
        if self.readout_enabled is not None:
            return
        # Older watches do not announce the readout switch.
        self.active_until = self.loop.time() + PLAYBACK_CONNECTION_IDLE_SECONDS
        self.start_request()

    def set_readout(self, enabled: bool):
        if self.readout_enabled == enabled:
            return
        self.readout_enabled = enabled
        if enabled:
            self.start_request()
        else:
            self.stop()

    def stop_playback(self):
        # The backend also sends STOP_PLAYBACK immediately before new readout.
        if not self.readout_enabled:
            self.stop()

    def start_request(self):
        if self.device is None or self.parameters is None or self.request is not None:
            return
        try:
            self.request = self.device.request_preferred_connection_parameters(self.parameters)
        except (AttributeError, OSError, RuntimeError, TypeError, ValueError) as error:
            self.parameters = None
            LOG.debug("Could not request faster BLE playback: %r", error)
            return
        if self.request is None:
            self.parameters = None
            return
        if self.readout_enabled is None:
            self.idle_timer = self.loop.call_at(self.active_until, self.check_idle)
        with suppress(AttributeError, OSError, RuntimeError):
            LOG.info("BLE playback connection preference min_ms=%.2f max_ms=%.2f",
                     self.parameters.min_connection_interval * 1.25, self.parameters.max_connection_interval * 1.25)

    def check_idle(self):
        self.idle_timer = None
        if self.readout_enabled:
            return
        if self.loop.time() < self.active_until:
            self.idle_timer = self.loop.call_at(self.active_until, self.check_idle)
        else:
            self.stop()

    def stop(self):
        self.active_until = 0.0
        if self.idle_timer is not None:
            self.idle_timer.cancel()
            self.idle_timer = None
        if self.request is not None:
            request, self.request = self.request, None
            with suppress(AttributeError, OSError, RuntimeError):
                interval = self.device.get_connection_parameters().connection_interval * 1.25
                LOG.info("BLE playback connection preference released active_ms=%.2f", interval)
            with suppress(AttributeError, OSError, RuntimeError):
                request.close()

    async def close(self):
        self.stop()
        self.opening.cancel()
        try:
            await asyncio.gather(self.opening, return_exceptions=True)
        finally:
            # Close the device only during session teardown. Idle releases the request alone.
            if self.device is not None:
                device, self.device = self.device, None
                with suppress(AttributeError, OSError, RuntimeError):
                    device.close()


@dataclass
class BlePlaybackTrace:
    trace_id: int
    first_input_unix_ms: int
    first_sequence: int
    first_input_at: float
    last_input_at: float
    offered: int = 0
    submitted: int = 0
    first_gatt_attempt_unix_ms: int = 0
    first_gatt_wait_ms: float = -1.0
    writing: bool = False


class UdpBridge(asyncio.DatagramProtocol):
    def __init__(self, queue_limit: int):
        self.to_board = PacketQueue(queue_limit)
        self.to_backend = PacketQueue(queue_limit)
        self.assembler = FrameAssembler()
        self.transport = None
        self.transport_closed = asyncio.Event()
        self.peer = None
        self.peer_seen = 0.0
        self.peer_epoch = 0
        self.peer_hello: bytes | None = None
        self.peer_volume: bytes | None = None
        self.session = None
        self.playback_connection: WindowsPlaybackConnection | None = None
        self.playback_trace: BlePlaybackTrace | None = None
        self.last_trace_id = 0
        self.session_ended = asyncio.Event()
        self.sent_ble = 0
        self.sent_udp = 0
        self.invalid_udp = 0

    def connection_made(self, transport):
        self.transport = transport
        self.transport_closed.clear()

    def connection_lost(self, _error):
        self.transport = None
        self.transport_closed.set()

    async def close_transport(self, transport):
        transport.close()
        if self.transport is transport:
            try:
                await asyncio.wait_for(self.transport_closed.wait(), timeout=0.25)
            except asyncio.TimeoutError:
                # Windows can leave a pending overlapped datagram on graceful close.
                transport.abort()
                await self.transport_closed.wait()

    def reset(self):
        self.session = None
        self.finish_playback_trace("session_reset")
        if self.playback_connection is not None:
            self.playback_connection.stop()
        self.to_board.clear()
        self.to_backend.clear()
        self.assembler.reset()

    def inform_peer(self, state: bytes):
        if (self.peer is not None and self.transport is not None
                and time.monotonic() - self.peer_seen < PEER_TIMEOUT):
            self.transport.sendto(make_packet(CONTROL, state), self.peer)

    def end_session(self, session):
        if session is self.session:
            self.inform_peer(LINK_LOST)
            self.reset()

    def reset_board_audio(self):
        self.finish_playback_trace("peer_reset")
        if self.playback_connection is not None:
            self.playback_connection.stop_playback()
        self.to_board.clear()
        commands = (b"capture_stop", STOP_PLAYBACK)
        if self.peer_volume is not None:
            commands += (self.peer_volume,)
        self.to_board.put(tuple(make_packet(CONTROL, command) for command in commands))

    def set_peer(self, address):
        if address is not None and self.peer != address and self.session is not None:
            self.inform_peer(LINK_LOST)
        self.peer = address
        self.peer_seen = 0.0
        self.peer_epoch += 1
        self.peer_hello = None
        self.peer_volume = None
        self.to_backend.clear()
        self.assembler.reset()
        if self.session is not None:
            self.reset_board_audio()
        if address is not None:
            LOG.info("Backend peer is 127.0.0.1:%d", address[1])

    def trace_downlink(self, packet, now):
        trace = self.playback_trace
        if trace is not None and now - trace.last_input_at >= BLE_PLAYBACK_TRACE_IDLE_SECONDS:
            self.finish_playback_trace("idle")
        if self.playback_trace is None:
            timestamp_ms = time.time_ns() // 1_000_000
            seed = self.last_trace_id + 1 if self.last_trace_id else timestamp_ms
            trace_id = seed & 0xFFFFFFFF or 1
            self.last_trace_id = trace_id
            first_sequence = struct.unpack_from("<H", packet, 4)[0]
            self.playback_trace = BlePlaybackTrace(trace_id, timestamp_ms, first_sequence, now, now)
        trace = self.playback_trace
        trace.last_input_at = now
        trace.offered += 1
        tagged = bytearray(packet)
        tagged[3] |= BLE_PLAYBACK_TRACE_FLAG
        struct.pack_into("<I", tagged, 8, trace.trace_id)
        return bytes(tagged)

    def finish_playback_trace(self, reason):
        trace, self.playback_trace = self.playback_trace, None
        if trace is not None:
            LOG.info(
                "ble_playback_pc: trace_id=%d reason=%s offered=%d gatt_submitted=%d write_in_flight=%d "
                "first_input_unix_ms=%d first_gatt_attempt_unix_ms=%d first_gatt_wait_ms=%.2f first_seq=%d",
                trace.trace_id, reason, trace.offered, trace.submitted, trace.writing,
                trace.first_input_unix_ms, trace.first_gatt_attempt_unix_ms, trace.first_gatt_wait_ms, trace.first_sequence,
            )

    def datagram_received(self, data, address):
        if address[0] != "127.0.0.1" or not valid_packet(data):
            self.invalid_udp += 1
            return
        control = control_payload(data)
        if control is not None and control.startswith(CLOCK_SYNC_PREFIX):
            # The bridge supplies its own clock. A UDP peer cannot set the watch clock.
            self.invalid_udp += 1
            return
        if control == BACKEND_GOODBYE:
            if address == self.peer:
                self.set_peer(None)
            return

        now = time.monotonic()
        new_backend_hello = control == BACKEND_HELLO and self.peer_hello != data
        if new_backend_hello or address != self.peer:
            if (control != BACKEND_HELLO and self.peer is not None
                    and now - self.peer_seen < PEER_TIMEOUT):
                return
            self.set_peer(address)
        self.peer_seen = now
        if control == BACKEND_HELLO:
            self.peer_hello = data
        if control is not None and control.startswith(b"volume:"):
            volume = control.removeprefix(b"volume:")
            if not 1 <= len(volume) <= 3 or not volume.isdigit() or int(volume) > 100:
                return
            self.peer_volume = control
        if control in (BACKEND_HELLO, b"ping"):
            self.inform_peer(LINK_READY if self.session is not None else LINK_LOST)
            if self.peer_volume is None:
                self.inform_peer(VOLUME_REQUEST)
        if self.session is None or control == BACKEND_HELLO:
            return
        if control == STOP_PLAYBACK:
            self.to_board.discard_playback()
            self.finish_playback_trace("stop")
            if self.playback_connection is not None:
                self.playback_connection.stop_playback()
        if data[2] == AUDIO_DOWN:
            data = self.trace_downlink(data, now)
        queued = self.to_board.put(bytes(data), shed_audio=control != b"ping")
        if queued and data[2] == AUDIO_DOWN and self.playback_connection is not None:
            self.playback_connection.activity()
        if not queued and not is_audio(data) and control != b"ping":
            self.session_ended.set()

    def notification(self, session, data):
        if session is not self.session:
            return
        packet = self.assembler.feed(data)
        if packet is None:
            return
        control = control_payload(packet)
        if self.playback_connection is not None and control in (b"tts:0", b"tts:1"):
            self.playback_connection.set_readout(control == b"tts:1")
        if self.peer is None or control in (BACKEND_HELLO, BACKEND_GOODBYE, LINK_READY, VOLUME_REQUEST):
            return
        if not self.to_backend.put(packet) and not is_audio(packet):
            self.session_ended.set()

    def error_received(self, error):
        LOG.warning("Local UDP error %r", error)

    async def forward_udp(self):
        while True:
            packet = await self.to_backend.get()
            if self.peer is not None and self.transport is not None:
                self.transport.sendto(packet, self.peer)
                self.sent_udp += 1

    async def monitor(self):
        reported_at = time.monotonic()
        while True:
            await asyncio.sleep(1)
            trace = self.playback_trace
            if trace is not None and not trace.writing and time.monotonic() - trace.last_input_at >= BLE_PLAYBACK_TRACE_IDLE_SECONDS:
                self.finish_playback_trace("idle")
            if self.peer is not None and time.monotonic() - self.peer_seen >= PEER_TIMEOUT:
                self.set_peer(None)
                LOG.info("Backend peer expired, capture and playback stopped")
            if time.monotonic() - reported_at >= 10:
                reported_at = time.monotonic()
                LOG.info(
                    "Frames PC->BLE=%d BLE->PC=%d dropped=%d invalid=%d "
                    "down_queue_full=%d down_expired=%d down_cancelled=%d up_queue_full=%d up_expired=%d",
                    self.sent_ble, self.sent_udp,
                    self.to_board.dropped + self.to_backend.dropped,
                    self.invalid_udp + self.assembler.invalid,
                    self.to_board.full_drops, self.to_board.expired, self.to_board.cancelled_playback,
                    self.to_backend.full_drops, self.to_backend.expired,
                )


async def write_packet(client, characteristic, packet, *, still_current=None):
    value_size = min(characteristic.max_write_without_response_size, MAX_GATT_VALUE_BYTES)
    retries = iter(CONTROL_RETRY_DELAYS)
    retry_count = 0
    while True:
        for fragment in fragments(packet, value_size):
            # One writer serializes complete packets. Only control endings use an ATT response.
            response = packet[2] not in AUDIO_TYPES and bool(fragment[0] & LAST)
            try:
                await asyncio.wait_for(client.write_gatt_char(characteristic, fragment, response=response), timeout=5)
            except GATT_PROTOCOL_ERRORS as error:
                if packet[2] != CONTROL or not response or error.code != ATT_INSUFFICIENT_RESOURCES:
                    raise
                delay = next(retries, None)
                if delay is None or not client.is_connected:
                    raise
                # The watch explicitly rejected admission and reset its fragment assembler.
                # Retry from FIRST. A timeout or other ambiguous result must not be repeated.
                await asyncio.sleep(delay)
                if not client.is_connected:
                    raise
                if still_current is not None and not still_current():
                    return False
                retry_count += 1
                break
        else:
            if retry_count:
                LOG.info("BLE control write recovered after %d queue-full retries", retry_count)
            return True


async def forward_ble(client, characteristic, bridge):
    # Run before forwarding the first queued command, with the normal BLE writer.
    timestamp_ms = time.time_ns() // 1_000_000
    packet = make_packet(CONTROL, CLOCK_SYNC_PREFIX + str(timestamp_ms).encode("ascii"))
    try:
        await asyncio.wait_for(write_packet(client, characteristic, packet), timeout=1)
        bridge.sent_ble += 1
        LOG.info("Clock update sent over BLE")
    except Exception as error:
        # Clock synchronization is best effort and does not prevent audio forwarding.
        LOG.warning("BLE clock update could not be sent: %r", error)

    while True:
        entry = await bridge.to_board.get()
        peer_epoch = bridge.peer_epoch
        for packet in (entry,) if isinstance(entry, bytes) else entry:
            if peer_epoch != bridge.peer_epoch:
                break
            trace = bridge.playback_trace if packet[2] == AUDIO_DOWN else None
            if trace is not None and struct.unpack_from("<I", packet, 8)[0] != trace.trace_id:
                trace = None
            if trace is not None:
                trace.writing = True
                if trace.first_gatt_attempt_unix_ms == 0:
                    trace.first_gatt_attempt_unix_ms = time.time_ns() // 1_000_000
                    trace.first_gatt_wait_ms = (time.monotonic() - trace.first_input_at) * 1000
            try:
                if await write_packet(client, characteristic, packet,
                                      still_current=lambda: peer_epoch == bridge.peer_epoch):
                    bridge.sent_ble += 1
                    if trace is not None:
                        trace.submitted += 1
            finally:
                if trace is not None:
                    trace.writing = False


class DeviceSelectionError(RuntimeError):
    pass


class BleRequirementsError(RuntimeError):
    pass


async def find_device(scanner, identifier, timeout):
    # WinRT reports the advertisement and scan response separately. Bleak's
    # active WinRT scanner merges them by address before publishing each entry.
    discovered = await scanner.discover(timeout=timeout, return_adv=True, scanning_mode="active",
                                        service_uuids=[SERVICE_UUID])
    matches = []
    for device, advertisement in discovered.values():
        names = (device.address, device.name or "", advertisement.local_name or "")
        if identifier is None or any(identifier.casefold() == name.casefold() for name in names):
            marker = advertisement.service_data.get(SERVICE_UUID)
            matches.append((device, None if marker is None else marker == b"\x01"))
    if not matches:
        raise ConnectionError("Voice board was not found in BLE advertisements")
    if len(matches) != 1:
        choices = ", ".join(f"{device.address} {device.name!r}" for device, _ in matches)
        raise DeviceSelectionError(f"Multiple voice boards found. Use --device with an address. {choices}")
    return matches[0]


async def windows_pairing_state(address) -> bool | None:
    """Read Windows' bond metadata without trying to pair or remove the device."""
    state = None
    try:
        from winrt.windows.devices.bluetooth import BluetoothLEDevice
        from winrt.windows.devices.enumeration import DeviceInformation

        watch = await asyncio.wait_for(
            BluetoothLEDevice.from_bluetooth_address_async(int(address.replace(":", ""), 16)), timeout=3
        )
        if watch is not None:
            try:
                info = await asyncio.wait_for(
                    DeviceInformation.create_from_id_async(watch.device_information.id), timeout=3
                )
                state = info.pairing.is_paired
            finally:
                watch.close()
    except (ImportError, OSError, RuntimeError, asyncio.TimeoutError, ValueError) as error:
        LOG.debug("Could not read Windows pairing state for %s: %r", address, error)
    LOG.info("Windows pairing for %s: %s", address, {True: "paired", False: "unpaired", None: "unknown"}[state])
    return state


async def discover_windows_paired_watch(name):
    """Read Windows' paired BLE cache even when the watch is not advertising."""
    property_name = "System.Devices.Aep.DeviceAddress"
    try:
        from winrt.system import unbox_string
        from winrt.windows.devices.bluetooth import BluetoothLEDevice
        from winrt.windows.devices.enumeration import DeviceInformation

        selector = BluetoothLEDevice.get_device_selector_from_pairing_state(True)
        devices = await asyncio.wait_for(
            DeviceInformation.find_all_async_aqs_filter_and_additional_properties(selector, [property_name]),
            timeout=3,
        )
        matches = {}
        for device in devices:
            if device.name.casefold() != name.casefold() or not device.pairing.is_paired:
                continue
            address = unbox_string(device.properties[property_name]).upper()
            # A matching device with an unreadable address makes selection unsafe.
            if not BLE_ADDRESS.fullmatch(address):
                return None
            matches[address] = device.name
    except (AttributeError, ImportError, KeyError, OSError, RuntimeError, TypeError, ValueError, asyncio.TimeoutError) as error:
        LOG.debug("Could not list paired Windows BLE watches: %r", error)
        return None

    if len(matches) > 1:
        choices = ", ".join(sorted(matches))
        raise DeviceSelectionError(f"Multiple paired voice boards found. Use --device with an address. {choices}")
    return next(iter(matches.items()), None)


async def windows_paired_device(identifier):
    name = None
    if identifier and BLE_ADDRESS.fullmatch(identifier):
        address = identifier
        if await windows_pairing_state(address) is not True:
            return None
    else:
        paired = await discover_windows_paired_watch(identifier or DEFAULT_DEVICE_NAME)
        if paired is None:
            return None
        address, name = paired
    from bleak.backends.device import BLEDevice
    from bleak.backends.winrt.scanner import RawAdvData

    # Bleak takes the native address from the WinRT details.
    native_address = SimpleNamespace(bluetooth_address=int(address.replace(":", ""), 16))
    return BLEDevice(address.upper(), name, RawAdvData(native_address, None))


async def connected_session(client, bridge, *, on_ready=None):
    rx = client.services.get_characteristic(RX_UUID)
    tx = client.services.get_characteristic(TX_UUID)
    if rx is None or tx is None:
        raise RuntimeError("Voice BLE service is missing its required RX/TX characteristics")
    if not {"write", "write-without-response"}.issubset(rx.properties):
        raise RuntimeError("Voice RX characteristic is missing write support")
    if "notify" not in tx.properties:
        raise RuntimeError("Voice TX characteristic does not support notifications")
    session = object()
    bridge.reset()
    try:
        await asyncio.wait_for(
            client.start_notify(tx, lambda _, data: bridge.notification(session, data)), timeout=NOTIFY_TIMEOUT
        )
    except asyncio.TimeoutError as error:
        raise asyncio.TimeoutError("Timed out enabling watch notifications") from error
    if not client.is_connected or bridge.session_ended.is_set():
        raise ConnectionError("Watch disconnected before voice notifications were ready")
    bridge.session = session
    address = getattr(client, "address", "")
    if sys.platform == "win32" and BLE_ADDRESS.fullmatch(address):
        bridge.playback_connection = WindowsPlaybackConnection(address)
    tasks = []
    try:
        if on_ready is not None:
            on_ready()
        if bridge.peer is not None and time.monotonic() - bridge.peer_seen < PEER_TIMEOUT:
            bridge.reset_board_audio()
            bridge.inform_peer(LINK_READY)
        LOG.info("Paired BLE voice link ready, GATT value limit %d bytes", min(rx.max_write_without_response_size, MAX_GATT_VALUE_BYTES))
        tasks = [
            asyncio.create_task(forward_ble(client, rx, bridge)),
            asyncio.create_task(bridge.forward_udp()),
            asyncio.create_task(bridge.monitor()),
            asyncio.create_task(bridge.session_ended.wait()),
        ]
        done, _ = await asyncio.wait(tasks, return_when=asyncio.FIRST_COMPLETED)
        for task in done:
            task.result()
    finally:
        try:
            try:
                bridge.end_session(session)
            finally:
                for task in tasks:
                    task.cancel()
                await asyncio.gather(*tasks, return_exceptions=True)
            if client.is_connected and bridge.peer is not None:
                async def stop_board():
                    for command in (b"capture_stop", b"stop_playback"):
                        await write_packet(client, rx, make_packet(CONTROL, command))
                with suppress(Exception):
                    await asyncio.wait_for(stop_board(), timeout=2)
        finally:
            connection, bridge.playback_connection = bridge.playback_connection, None
            if connection is not None:
                await connection.close()


async def create_udp_endpoint(bridge, port):
    address = ("127.0.0.1", port)
    loop = asyncio.get_running_loop()
    if sys.platform != "win32":
        return await loop.create_datagram_endpoint(lambda: bridge, local_addr=address)

    # A port-unreachable ICMP status must not abort the Proactor receive loop
    # when the old local Voice process stops before the next one connects.
    import ctypes
    from ctypes import wintypes

    winsock = ctypes.WinDLL("Ws2_32.dll")
    winsock.WSAIoctl.argtypes = (
        ctypes.c_size_t, wintypes.DWORD, wintypes.LPVOID, wintypes.DWORD,
        wintypes.LPVOID, wintypes.DWORD, ctypes.POINTER(wintypes.DWORD),
        wintypes.LPVOID, wintypes.LPVOID,
    )
    winsock.WSAIoctl.restype = ctypes.c_int
    sio_udp_connreset = 0x9800000C  # _WSAIOW(IOC_VENDOR, 12) from MSWSock.h
    enabled = wintypes.BOOL(False)
    returned_bytes = wintypes.DWORD()
    udp_socket = socket.socket(socket.AF_INET, socket.SOCK_DGRAM, socket.IPPROTO_UDP)
    try:
        udp_socket.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)
        if winsock.WSAIoctl(
            udp_socket.fileno(), sio_udp_connreset,
            ctypes.byref(enabled), ctypes.sizeof(enabled), None, 0,
            ctypes.byref(returned_bytes), None, None,
        ) != 0:
            raise ctypes.WinError(winsock.WSAGetLastError())
        udp_socket.bind(address)
        udp_socket.setblocking(False)
        return await loop.create_datagram_endpoint(lambda: bridge, sock=udp_socket)
    except BaseException:
        udp_socket.close()
        raise


async def run(args):
    try:
        from bleak import BleakClient, BleakScanner
    except ImportError as error:
        raise BleRequirementsError(
            "Install BLE requirements with python -m pip install -r voice/tools/requirements-ble.txt"
        ) from error

    bridge = UdpBridge(args.queue_packets)
    transport, _ = await create_udp_endpoint(bridge, args.udp_port)
    LOG.info("Listening at 127.0.0.1:%d, discovering paired BLE voice service", args.udp_port)
    LOG.info("Voice BLE may start before or after the bridge. Match audio.ble_relay_port to %d. Ctrl+C exits.", args.udp_port)
    identifier = args.device
    windows = sys.platform == "win32"
    last_ready_device = None
    last_discovered_device = None
    reconnect_device = None
    waiting_for_pairing = None
    retry_delay = 1

    def remember_connection(device):
        nonlocal identifier, last_ready_device, reconnect_device, retry_delay, phase
        identifier = device.address
        last_ready_device = reconnect_device = device
        retry_delay = 1
        phase = "voice session"

    try:
        while True:
            bridge.reset()
            ended = asyncio.Event()
            bridge.session_ended = ended
            phase = "discovery"
            try:
                device = reconnect_device
                reconnect_device = None
                if device is not None:
                    pair = False
                    LOG.info("Reconnecting to saved watch %r (%r)", device.name, device.address)
                else:
                    try:
                        device, pairing_open = await find_device(BleakScanner, identifier, args.scan_timeout)
                    except DeviceSelectionError:
                        raise
                    except Exception as error:
                        if not windows:
                            raise
                        fallback_device = last_ready_device or last_discovered_device
                        if fallback_device is None:
                            device = await windows_paired_device(identifier)
                        elif await windows_pairing_state(fallback_device.address) is True:
                            device = fallback_device
                        if device is None:
                            raise
                        pair = False
                        LOG.info("BLE discovery failed (%r); retrying paired watch %r (%r)",
                                 error, device.name, device.address)
                    else:
                        legacy = pairing_open is None and args.legacy_pairing
                        pair = pairing_open is True or legacy
                        if windows:
                            last_discovered_device = device
                            paired = await windows_pairing_state(device.address)
                            known_peer = last_ready_device is not None and last_ready_device.address == device.address
                            if not pair and (paired is False or (paired is None and not known_peer)):
                                if waiting_for_pairing != device.address:
                                    LOG.info("Waiting for pairing on watch %s. Open Settings and use Pair computer or Repair pairing.",
                                             device.address)
                                    waiting_for_pairing = device.address
                                retry_delay = 1
                                await asyncio.sleep(retry_delay)
                                continue
                            pair = pair and paired is not True and (not legacy or paired is False or not known_peer)
                        LOG.info("Connecting to watch %r (%r)%s", device.name, device.address,
                                 " during its pairing window" if pair else "")
                waiting_for_pairing = None
                phase = "connection and pairing" if pair else "connection"
                client = BleakClient(
                    device, pair=pair, timeout=60 if pair else 10,
                    disconnected_callback=lambda _, event=ended: event.set(),
                    **({"winrt": {"use_cached_services": False}} if windows else {}),
                )
                async with AsyncExitStack() as stack:
                    connecting = stack.enter_async_context(client)
                    if windows:
                        # Bleak's own GATT timeout starts after native WinRT setup.
                        timeout = WINDOWS_PAIR_CONNECT_TIMEOUT if pair else WINDOWS_CONNECT_TIMEOUT
                        client = await asyncio.wait_for(connecting, timeout=timeout)
                    else:
                        client = await connecting
                    phase = "GATT notification setup"
                    await connected_session(client, bridge, on_ready=lambda: remember_connection(device))
                LOG.info("BLE link disconnected, retrying the saved connection")
            except DeviceSelectionError:
                raise
            except Exception as error:
                LOG.warning("BLE %s failed: %r. Retrying in %d seconds", phase, error, retry_delay)
            finally:
                bridge.reset()
            await asyncio.sleep(retry_delay)
            retry_delay = min(retry_delay * 2, 10)
    finally:
        try:
            bridge.reset()
        finally:
            await bridge.close_transport(transport)


async def run_managed(args):
    loop = asyncio.get_running_loop()
    owner_done = asyncio.Event()

    def wait_for_owner():
        # Closing the parent's pipe requests a clean disconnect. A daemon
        # thread can also leave immediately if the relay fails on startup.
        with suppress(OSError):
            os.read(0, 1)
        with suppress(RuntimeError):
            loop.call_soon_threadsafe(owner_done.set)

    threading.Thread(target=wait_for_owner, daemon=True).start()
    relay = asyncio.create_task(run(args))
    shutdown = asyncio.create_task(owner_done.wait())
    try:
        done, _ = await asyncio.wait((relay, shutdown), return_when=asyncio.FIRST_COMPLETED)
        if relay in done:
            await relay
    finally:
        relay.cancel()
        shutdown.cancel()
        await asyncio.gather(relay, shutdown, return_exceptions=True)


def arguments():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--device", help="Exact BLE device address or advertised name")
    parser.add_argument("--legacy-pairing", action="store_true",
                        help="Allow pairing with firmware that does not advertise its pairing window")
    parser.add_argument("--udp-port", type=int, default=5000, help="Local voice UDP port (default 5000)")
    parser.add_argument("--queue-packets", type=int, default=32, help="Each direction's bounded packet queue (default 32)")
    parser.add_argument("--scan-timeout", type=float, default=5, help="BLE scan time in seconds (default 5)")
    parser.add_argument("--managed-stdin", action="store_true", help=argparse.SUPPRESS)
    args = parser.parse_args()
    if not 1 <= args.udp_port <= 65535 or not 2 <= args.queue_packets <= 256:
        parser.error("UDP port must be 1..65535 and queue size must be 2..256")
    if not math.isfinite(args.scan_timeout) or not 1 <= args.scan_timeout <= 60:
        parser.error("Scan timeout must be 1..60 seconds")
    return args


def main():
    args = arguments()
    logging.basicConfig(level=logging.INFO, format="%(asctime)s %(levelname)s %(message)s")
    try:
        asyncio.run(run_managed(args) if args.managed_stdin else run(args))
    except KeyboardInterrupt:
        LOG.info("BLE voice bridge stopped")
        return 0
    except BleRequirementsError as error:
        LOG.error("%s", error)
        return EXIT_MISSING_BLEAK
    except DeviceSelectionError as error:
        LOG.error("%s", error)
        return EXIT_AMBIGUOUS_DEVICE
    except Exception as error:
        LOG.error("Bridge stopped %r", error)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
