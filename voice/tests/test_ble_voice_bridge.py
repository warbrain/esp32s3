import asyncio
import socket
import struct
import sys
import unittest
from types import SimpleNamespace
from unittest.mock import AsyncMock, Mock, call, patch

from voice.tools import ble_voice_bridge as ble


class ProtocolError(Exception):
    def __init__(self, code):
        self.code = code


class BlePlaybackConnectionTests(unittest.IsolatedAsyncioTestCase):
    def bluetooth_module(self, open_device):
        return {
            "winrt.windows.devices.bluetooth": SimpleNamespace(
                BluetoothLEDevice=SimpleNamespace(from_bluetooth_address_async=open_device),
                BluetoothLEPreferredConnectionParameters=SimpleNamespace(throughput_optimized=SimpleNamespace(
                    min_connection_interval=12, max_connection_interval=12,
                )),
            ),
        }

    async def test_playback_holds_preference_until_idle_and_keeps_device_open(self):
        released = asyncio.Event()
        request = SimpleNamespace(close=Mock(side_effect=released.set))
        device = SimpleNamespace(
            request_preferred_connection_parameters=Mock(return_value=request),
            get_connection_parameters=Mock(return_value=SimpleNamespace(connection_interval=12)),
            close=Mock(),
        )
        lookup = AsyncMock(return_value=device)
        with patch.dict(sys.modules, self.bluetooth_module(lookup)), \
                patch.object(ble, "PLAYBACK_CONNECTION_IDLE_SECONDS", 0.01):
            connection = ble.WindowsPlaybackConnection("01:23:45:67:89:AB")
            try:
                connection.activity()
                await connection.opening
                connection.activity()
                lookup.assert_awaited_once_with(0x0123456789AB)
                device.request_preferred_connection_parameters.assert_called_once()
                request.close.assert_not_called()
                await asyncio.wait_for(released.wait(), timeout=1)
                request.close.assert_called_once()
                device.close.assert_not_called()
                connection.activity()
                connection.stop()
                self.assertEqual(device.request_preferred_connection_parameters.call_count, 2)
                self.assertEqual(request.close.call_count, 2)
                device.close.assert_not_called()
            finally:
                await connection.close()
        device.close.assert_called_once()

    async def test_readout_switch_prewarms_and_holds_preference_across_stop(self):
        request = SimpleNamespace(close=Mock())
        device = SimpleNamespace(request_preferred_connection_parameters=Mock(return_value=request), close=Mock())
        with patch.dict(sys.modules, self.bluetooth_module(AsyncMock(return_value=device))):
            connection = ble.WindowsPlaybackConnection("01:23:45:67:89:AB")
            bridge = ble.UdpBridge(8)
            bridge.connection_made(Mock())
            bridge.session = object()
            bridge.playback_connection = connection
            address = ("127.0.0.1", 5001)

            def notify(command, session):
                packet = ble.make_packet(ble.CONTROL, command)
                for fragment in ble.fragments(packet, 20):
                    bridge.notification(session, fragment)
                return packet

            try:
                notify(b"tts:1", bridge.session)
                await connection.opening
                device.request_preferred_connection_parameters.assert_called_once()
                self.assertIsNone(connection.idle_timer)
                bridge.datagram_received(ble.make_packet(ble.CONTROL, ble.BACKEND_HELLO), address)
                forwarded = notify(b"tts:1", bridge.session)
                self.assertEqual(await bridge.to_backend.get(), forwarded)
                bridge.datagram_received(ble.make_packet(ble.CONTROL, ble.STOP_PLAYBACK), address)
                notify(b"tts:0", object())
                request.close.assert_not_called()

                forwarded = notify(b"tts:0", bridge.session)
                self.assertEqual(await bridge.to_backend.get(), forwarded)
                request.close.assert_called_once()
                bridge.datagram_received(ble.make_packet(ble.AUDIO_DOWN, b"queued audio"), address)
                device.request_preferred_connection_parameters.assert_called_once()
                device.close.assert_not_called()
            finally:
                await connection.close()
        device.close.assert_called_once()

    async def test_interval_logging_failure_does_not_prevent_idle_release(self):
        released = asyncio.Event()
        request = SimpleNamespace(close=Mock(side_effect=released.set))
        device = SimpleNamespace(request_preferred_connection_parameters=Mock(return_value=request), close=Mock())

        class Parameters:
            @property
            def min_connection_interval(self):
                raise OSError("WinRT property unavailable")

        with patch.dict(sys.modules, self.bluetooth_module(AsyncMock(return_value=device))), \
                patch.object(ble, "PLAYBACK_CONNECTION_IDLE_SECONDS", 0.01):
            connection = ble.WindowsPlaybackConnection("01:23:45:67:89:AB")
            try:
                await connection.opening
                connection.parameters = Parameters()
                connection.activity()
                await asyncio.wait_for(released.wait(), timeout=1)
                request.close.assert_called_once()
            finally:
                await connection.close()

    async def test_connection_preference_lookup_failure_keeps_playback_available(self):
        lookup = AsyncMock(side_effect=OSError("WinRT preference unavailable"))
        with patch.dict(sys.modules, self.bluetooth_module(lookup)):
            connection = ble.WindowsPlaybackConnection("01:23:45:67:89:AB")
            bridge = ble.UdpBridge(8)
            bridge.connection_made(Mock())
            bridge.session = object()
            bridge.playback_connection = connection
            address = ("127.0.0.1", 5001)
            bridge.datagram_received(ble.make_packet(ble.CONTROL, ble.BACKEND_HELLO), address)
            audio = ble.make_packet(ble.AUDIO_DOWN, b"audio")
            try:
                await connection.opening
                bridge.datagram_received(audio, address)
                await bridge.to_board.get()  # Initial reset commands.
                self.assertEqual((await bridge.to_board.get())[ble.HEADER.size:], b"audio")
                bridge.datagram_received(audio, address)
                stop = ble.make_packet(ble.CONTROL, ble.STOP_PLAYBACK)
                bridge.datagram_received(stop, address)
                self.assertEqual(await bridge.to_board.get(), stop)
                self.assertEqual(bridge.to_board.cancelled_playback, 1)
                self.assertEqual(connection.active_until, 0)
            finally:
                await connection.close()


class BleWriteTests(unittest.IsolatedAsyncioTestCase):
    async def test_queue_full_retries_the_whole_control_from_first_fragment(self):
        characteristic = SimpleNamespace(max_write_without_response_size=20)
        packet = ble.make_packet(ble.CONTROL, b"vad_capture_start:123456789")
        writes = [call(characteristic, part, response=bool(part[0] & ble.LAST))
                  for part in ble.fragments(packet, 20)]
        client = SimpleNamespace(is_connected=True, write_gatt_char=AsyncMock(side_effect=[
            None, None, ProtocolError(0x11), None, None, None,
        ]))

        with patch.object(ble, "GATT_PROTOCOL_ERRORS", (ProtocolError,)), \
                patch.object(ble.asyncio, "sleep", AsyncMock()) as sleep:
            self.assertTrue(await ble.write_packet(client, characteristic, packet))

        self.assertEqual(client.write_gatt_char.await_args_list, writes + writes)
        sleep.assert_awaited_once_with(ble.CONTROL_RETRY_DELAYS[0])

    async def test_audio_and_uncertain_or_other_errors_are_never_retried(self):
        characteristic = SimpleNamespace(max_write_without_response_size=244)
        cases = (
            (ble.AUDIO_DOWN, ProtocolError(0x11)),
            (ble.CONTROL, ProtocolError(0x0F)),
            (ble.CONTROL, TimeoutError()),
            (ble.CONTROL, OSError("Insufficient Resource")),
        )
        for kind, error in cases:
            with self.subTest(kind=kind, error=type(error)):
                packet = ble.make_packet(kind, b"sample")
                client = SimpleNamespace(is_connected=True, write_gatt_char=AsyncMock(side_effect=error))
                with patch.object(ble, "GATT_PROTOCOL_ERRORS", (ProtocolError,)), \
                        patch.object(ble.asyncio, "sleep", AsyncMock()) as sleep:
                    with self.assertRaises(type(error)):
                        await ble.write_packet(client, characteristic, packet)
                client.write_gatt_char.assert_awaited_once()
                sleep.assert_not_awaited()

    async def test_queue_full_retry_budget_and_backend_change(self):
        characteristic = SimpleNamespace(max_write_without_response_size=244)
        packet = ble.make_packet(ble.CONTROL, b"capture_stop")
        busy = ProtocolError(0x11)
        for changed in (False, True):
            with self.subTest(backend_changed=changed):
                client = SimpleNamespace(is_connected=True, write_gatt_char=AsyncMock(side_effect=busy))
                with patch.object(ble, "GATT_PROTOCOL_ERRORS", (ProtocolError,)), \
                        patch.object(ble.asyncio, "sleep", AsyncMock()):
                    if changed:
                        self.assertFalse(await ble.write_packet(client, characteristic, packet,
                                                                still_current=lambda: False))
                    else:
                        with self.assertRaises(ProtocolError):
                            await ble.write_packet(client, characteristic, packet)
                self.assertEqual(client.write_gatt_char.await_count,
                                 1 if changed else 1 + len(ble.CONTROL_RETRY_DELAYS))


class BridgeSessionTests(unittest.IsolatedAsyncioTestCase):
    async def test_capture_id_keepalive_and_uplink_survive_ble_relay(self):
        bridge = ble.UdpBridge(8)
        bridge.connection_made(Mock())
        address = ("127.0.0.1", 5001)
        bridge.set_peer(address)
        session = object()
        bridge.session = session

        capture_id_flag = 0x01
        ping = bytearray(ble.make_packet(ble.CONTROL, b"ping"))
        ping[3] = capture_id_flag
        bridge.datagram_received(bytes(ping), address)
        self.assertEqual(await asyncio.wait_for(bridge.to_board.get(), 1), ping)

        capture_id = (0x12345678).to_bytes(4, "little")
        audio_up = 2
        audio = bytearray(ble.make_packet(audio_up, capture_id + b"\xf8\xff\xfe"))
        audio[3] = capture_id_flag | 0x02
        for fragment in ble.fragments(bytes(audio), 8):
            bridge.notification(session, fragment)
        self.assertEqual(await asyncio.wait_for(bridge.to_backend.get(), 1), audio)

    async def test_udp_cannot_supply_a_clock_sync_packet(self):
        bridge = ble.UdpBridge(8)
        bridge.connection_made(Mock())
        address = ("127.0.0.1", 5001)
        bridge.set_peer(address)
        bridge.session = object()
        clock = ble.make_packet(ble.CONTROL, b"clock_sync:1795255859011")

        bridge.datagram_received(clock, address)
        self.assertFalse(bridge.to_board.packets)
        self.assertEqual(bridge.invalid_udp, 1)

    async def test_first_ble_write_syncs_clock_and_audio_can_continue_after_failure(self):
        for fail_clock in (False, True):
            with self.subTest(fail_clock=fail_clock):
                bridge = ble.UdpBridge(8)
                audio = ble.make_packet(ble.AUDIO_DOWN, b"sample")
                bridge.to_board.put(audio)
                writes = []
                audio_written = asyncio.Event()

                async def record_write(_client, _characteristic, packet, *, still_current=None):
                    writes.append(packet)
                    if packet == audio:
                        audio_written.set()
                    elif fail_clock:
                        raise OSError("test clock write failure")
                    return True

                with patch.object(ble.time, "time_ns", return_value=1795255859011123456), \
                        patch.object(ble, "write_packet", record_write):
                    task = asyncio.create_task(ble.forward_ble(None, None, bridge))
                    try:
                        await asyncio.wait_for(audio_written.wait(), timeout=1)
                    finally:
                        task.cancel()
                        await asyncio.gather(task, return_exceptions=True)

                self.assertEqual(len(writes), 2)
                self.assertEqual(ble.control_payload(writes[0]), b"clock_sync:1795255859011")
                self.assertEqual(writes[1], audio)

    async def test_repeated_backend_hello_preserves_pending_audio(self):
        bridge = ble.UdpBridge(8)
        bridge.connection_made(Mock())
        bridge.session = object()
        address = ("127.0.0.1", 5001)
        hello = ble.make_packet(ble.CONTROL, ble.BACKEND_HELLO)
        bridge.datagram_received(hello, address)
        audio = ble.make_packet(ble.AUDIO_DOWN, b"sample")
        bridge.datagram_received(audio, address)
        peer_epoch = bridge.peer_epoch

        bridge.datagram_received(hello, address)

        self.assertEqual(bridge.peer_epoch, peer_epoch)
        self.assertEqual(len(bridge.to_board.packets), 2)
        commands = await bridge.to_board.get()
        self.assertEqual(tuple(map(ble.control_payload, commands)), (b"capture_stop", ble.STOP_PLAYBACK))
        self.assertEqual((await bridge.to_board.get())[ble.HEADER.size:], b"sample")

        bridge.datagram_received(ble.make_packet(ble.CONTROL, ble.BACKEND_HELLO, sequence=1), address)
        self.assertEqual(bridge.peer_epoch, peer_epoch + 1)

    async def test_playback_trace_keeps_gatt_audio_payload_and_restarts_after_stop(self):
        bridge = ble.UdpBridge(8)
        bridge.connection_made(Mock())
        bridge.session = object()
        address = ("127.0.0.1", 5001)
        bridge.datagram_received(ble.make_packet(ble.CONTROL, ble.BACKEND_HELLO), address)
        await bridge.to_board.get()  # Initial reset batch.

        with patch.object(ble.time, "time_ns", return_value=1795255859011000000):
            for sequence in (12, 14):
                packet = ble.make_packet(ble.AUDIO_DOWN, b"opus", sequence=sequence)
                bridge.datagram_received(packet, address)
                tagged = await bridge.to_board.get()
                self.assertEqual(tagged[:3], packet[:3])
                self.assertEqual(tagged[3], ble.BLE_PLAYBACK_TRACE_FLAG)
                self.assertEqual(tagged[4:8], packet[4:8])
                self.assertEqual(tagged[ble.HEADER.size:], b"opus")
                self.assertEqual(struct.unpack_from("<I", tagged, 8)[0], bridge.playback_trace.trace_id)
            first_trace = bridge.playback_trace
            self.assertEqual((first_trace.first_sequence, first_trace.offered), (12, 2))
            written = asyncio.Event()

            async def write(_client, _characteristic, data, **_options):
                if data[2] == ble.AUDIO_DOWN:
                    written.set()
                return True

            bridge.to_board.put(tagged)
            with patch.object(ble, "write_packet", side_effect=write):
                writer = asyncio.create_task(ble.forward_ble(None, None, bridge))
                try:
                    await asyncio.wait_for(written.wait(), timeout=1)
                finally:
                    writer.cancel()
                    await asyncio.gather(writer, return_exceptions=True)
            self.assertEqual(first_trace.submitted, 1)
            stop = ble.make_packet(ble.CONTROL, ble.STOP_PLAYBACK)
            with self.assertLogs(ble.LOG, level="INFO") as messages:
                bridge.datagram_received(stop, address)
            self.assertEqual(await bridge.to_board.get(), stop)
            self.assertIn(f"trace_id={first_trace.trace_id} reason=stop offered=2", messages.output[0])
            self.assertIn("gatt_submitted=1 write_in_flight=0", messages.output[0])
            bridge.datagram_received(packet, address)
            self.assertNotEqual(bridge.playback_trace.trace_id, first_trace.trace_id)

    async def test_disconnect_during_subscription_never_reports_ready(self):
        bridge = ble.UdpBridge(8)
        bridge.connection_made(Mock())
        bridge.set_peer(("127.0.0.1", 5001))
        rx = SimpleNamespace(properties=["write", "write-without-response"])
        tx = SimpleNamespace(properties=["notify"])

        async def notify_then_disconnect(*_args):
            bridge.session_ended.set()

        client = SimpleNamespace(
            services=SimpleNamespace(get_characteristic={ble.RX_UUID: rx, ble.TX_UUID: tx}.get),
            start_notify=notify_then_disconnect,
            is_connected=True,
        )

        with self.assertRaises(ConnectionError):
            await ble.connected_session(client, bridge)
        self.assertIsNone(bridge.session)
        bridge.transport.sendto.assert_not_called()

    async def test_expired_or_closed_backend_is_not_sent_link_lost(self):
        bridge = ble.UdpBridge(8)
        bridge.connection_made(Mock())
        bridge.session = object()
        hello = ble.make_packet(ble.CONTROL, ble.BACKEND_HELLO)
        first = ("127.0.0.1", 5001)
        second = ("127.0.0.1", 5002)
        bridge.datagram_received(hello, first)
        bridge.peer_seen -= ble.PEER_TIMEOUT + 1
        bridge.transport.sendto.reset_mock()

        bridge.datagram_received(hello, second)

        self.assertTrue(bridge.transport.sendto.call_args_list)
        self.assertTrue(all(call.args[1] == second for call in bridge.transport.sendto.call_args_list))
        bridge.transport.sendto.reset_mock()
        bridge.datagram_received(ble.make_packet(ble.CONTROL, ble.BACKEND_GOODBYE), second)
        self.assertIsNone(bridge.peer)
        bridge.transport.sendto.assert_not_called()

    async def test_udp_reading_survives_sending_to_a_closed_backend(self):
        bridge = ble.UdpBridge(8)
        transport, _ = await ble.create_udp_endpoint(bridge, 0)
        bridge.session = object()
        bridge_address = transport.get_extra_info("sockname")
        hello = ble.make_packet(ble.CONTROL, ble.BACKEND_HELLO)
        try:
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as second:
                second.bind(("127.0.0.1", 0))
                second.settimeout(2)
                with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as first:
                    first.bind(("127.0.0.1", 0))
                    first.settimeout(2)
                    closed_address = first.getsockname()
                    first.sendto(hello, bridge_address)
                    response, _ = await asyncio.to_thread(first.recvfrom, 1024)
                    self.assertEqual(ble.control_payload(response), ble.LINK_READY)

                # Model a board notification already in flight when Voice exits.
                transport.sendto(ble.make_packet(ble.CONTROL, ble.LINK_LOST), closed_address)
                await asyncio.sleep(0.05)
                second.sendto(hello, bridge_address)
                response, _ = await asyncio.to_thread(second.recvfrom, 1024)
                self.assertEqual(ble.control_payload(response), ble.LINK_READY)
        finally:
            await bridge.close_transport(transport)
        self.assertTrue(bridge.transport_closed.is_set())

    async def test_teardown_error_still_releases_playback_connection(self):
        rx = SimpleNamespace(properties=("write", "write-without-response"), max_write_without_response_size=244)
        tx = SimpleNamespace(properties=("notify",))
        client = SimpleNamespace(
            address="01:23:45:67:89:AB",
            is_connected=True,
            services=SimpleNamespace(get_characteristic={ble.RX_UUID: rx, ble.TX_UUID: tx}.get),
            start_notify=AsyncMock(),
        )
        bridge = ble.UdpBridge(8)
        bridge.end_session = Mock(side_effect=OSError("link-lost notification failed"))
        connection = SimpleNamespace(close=AsyncMock())

        with patch.object(ble.sys, "platform", "win32"), \
                patch.object(ble, "WindowsPlaybackConnection", return_value=connection), \
                patch.object(ble, "forward_ble", AsyncMock()):
            with self.assertRaisesRegex(OSError, "link-lost notification failed"):
                await ble.connected_session(client, bridge)

        connection.close.assert_awaited_once()
        self.assertIsNone(bridge.playback_connection)

    @unittest.skipUnless(sys.platform == "win32", "Winsock-specific UDP setting")
    async def test_windows_socket_suppresses_port_unreachable(self):
        loop = asyncio.get_running_loop()

        async def capture_socket(_factory, *, sock):
            return sock

        with patch.object(loop, "create_datagram_endpoint", capture_socket):
            bridge_socket = await ble.create_udp_endpoint(ble.UdpBridge(8), 0)

        with bridge_socket:
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as closed:
                closed.bind(("127.0.0.1", 0))
                closed_address = closed.getsockname()
            bridge_socket.settimeout(0.25)
            bridge_socket.sendto(b"stale notification", closed_address)
            with self.assertRaises(TimeoutError):
                await asyncio.to_thread(bridge_socket.recvfrom, 1024)

    async def test_subscription_timeout_does_not_mark_the_session_ready(self):
        rx = SimpleNamespace(properties=("write", "write-without-response"), max_write_without_response_size=244)
        tx = SimpleNamespace(properties=("notify",))
        characteristics = {ble.RX_UUID: rx, ble.TX_UUID: tx}

        async def hanging_subscription(_characteristic, _callback):
            await asyncio.Event().wait()

        client = SimpleNamespace(
            is_connected=True,
            services=SimpleNamespace(get_characteristic=characteristics.get),
            start_notify=AsyncMock(side_effect=hanging_subscription),
        )
        bridge = ble.UdpBridge(8)
        on_ready = Mock()

        async def expect_subscription_timeout():
            with self.assertRaises(asyncio.TimeoutError):
                await ble.connected_session(client, bridge, on_ready=on_ready)

        with patch.object(ble, "NOTIFY_TIMEOUT", 0.01):
            await asyncio.wait_for(expect_subscription_timeout(), timeout=1)

        client.start_notify.assert_awaited_once()
        self.assertIsNone(bridge.session)
        on_ready.assert_not_called()

    async def test_ready_session_failure_checks_pairing_after_windows_rediscovery(self):
        for is_paired in (True, False, None):
            with self.subTest(is_paired=is_paired):
                await self.check_windows_rediscovery(is_paired)

    async def check_windows_rediscovery(self, is_paired):
        watch = SimpleNamespace(address="AA:BB:CC:DD:EE:FF", name="S3-Voice")
        rediscovered = SimpleNamespace(address=watch.address, name=watch.name)
        rx = SimpleNamespace(properties=("write", "write-without-response"), max_write_without_response_size=244)
        tx = SimpleNamespace(properties=("notify",))
        characteristics = {ble.RX_UUID: rx, ble.TX_UUID: tx}
        first_client = SimpleNamespace(
            is_connected=True,
            services=SimpleNamespace(get_characteristic=characteristics.get),
            start_notify=AsyncMock(),
        )
        first = AsyncMock()
        first.__aenter__.return_value = first_client
        cached = AsyncMock()
        cached.__aenter__.side_effect = ConnectionError("cached connection unavailable")
        fallback = AsyncMock()
        fallback.__aenter__.side_effect = ble.DeviceSelectionError("end test")
        make_client = Mock(side_effect=[first, cached, fallback])
        find_device = AsyncMock(side_effect=[
            (watch, None), (rediscovered, None), ble.DeviceSelectionError("unexpected extra discovery"),
        ])
        forward = AsyncMock(side_effect=ConnectionError("watch disconnected while forwarding"))
        pairing_state = AsyncMock(return_value=is_paired)
        args = SimpleNamespace(queue_packets=8, udp_port=5000, device=None, scan_timeout=5, legacy_pairing=True)
        transport = Mock()
        fake_bleak = SimpleNamespace(BleakClient=make_client, BleakScanner=object())

        async def wait_for_session_end(bridge):
            await bridge.session_ended.wait()

        with patch.dict(sys.modules, {"bleak": fake_bleak}), \
                patch.object(ble, "sys", SimpleNamespace(platform="win32")), \
                patch.object(ble, "create_udp_endpoint", AsyncMock(return_value=(transport, None))), \
                patch.object(ble, "find_device", find_device), \
                patch.object(ble, "windows_pairing_state", pairing_state), \
                patch.object(ble, "forward_ble", forward), \
                patch.object(ble.UdpBridge, "monitor", wait_for_session_end), \
                patch.object(ble.asyncio, "sleep", AsyncMock()):
            with self.assertRaises(ble.DeviceSelectionError):
                await ble.run(args)

        first_client.start_notify.assert_awaited_once()
        forward.assert_awaited_once()
        self.assertEqual(pairing_state.await_args_list, [call(watch.address)] * 2)
        self.assertEqual([call.args[0] for call in make_client.call_args_list], [watch, watch, rediscovered])
        self.assertEqual([call.kwargs["pair"] for call in make_client.call_args_list],
                         [is_paired is not True, False, is_paired is False])
        self.assertEqual([call.args[1] for call in find_device.await_args_list], [None, watch.address])
        transport.close.assert_called_once()

    async def test_windows_discovery_misses_keep_the_last_ready_paired_device(self):
        for is_paired in (True, False, None):
            with self.subTest(is_paired=is_paired):
                await self.check_windows_discovery_misses(is_paired)

    async def check_windows_discovery_misses(self, is_paired):
        args = SimpleNamespace(queue_packets=8, udp_port=5000, device=None, scan_timeout=5, legacy_pairing=True)
        watch = SimpleNamespace(address="AA:BB:CC:DD:EE:FF", name="S3-Voice")
        rediscovered = SimpleNamespace(address=watch.address, name="Rediscovered S3-Voice")
        discovery = AsyncMock(side_effect=[
            (watch, None),
            (rediscovered, None),
            ConnectionError("watch did not advertise"),
            OSError("Windows scanner unavailable"),
            ble.DeviceSelectionError("end test"),
        ])
        first = AsyncMock()
        failed = AsyncMock()
        failed.__aenter__.side_effect = TimeoutError("connection unavailable")
        stalled_cancelled = asyncio.Event()

        async def stalled_connect(*_args):
            try:
                await asyncio.Event().wait()
            finally:
                stalled_cancelled.set()

        stalled = AsyncMock()
        stalled.__aenter__.side_effect = stalled_connect
        clients = [first, failed, failed]
        if is_paired is True:
            clients.extend((stalled, failed))
        make_client = Mock(side_effect=clients)
        fake_bleak = SimpleNamespace(BleakClient=make_client, BleakScanner=object())
        pairing_state = AsyncMock(return_value=is_paired)
        transport = Mock()

        async def ready_then_disconnect(_client, _bridge, *, on_ready):
            on_ready()
            raise ConnectionError("watch rebooted")

        with patch.dict(sys.modules, {"bleak": fake_bleak}), \
                patch.object(ble, "sys", SimpleNamespace(platform="win32")), \
                patch.object(ble, "create_udp_endpoint", AsyncMock(return_value=(transport, None))), \
                patch.object(ble, "find_device", discovery), \
                patch.object(ble, "windows_pairing_state", pairing_state), \
                patch.object(ble, "connected_session", ready_then_disconnect), \
                patch.object(ble, "WINDOWS_CONNECT_TIMEOUT", 0.01), \
                patch.object(ble.asyncio, "sleep", AsyncMock()):
            with self.assertRaisesRegex(ble.DeviceSelectionError, "end test"):
                await asyncio.wait_for(ble.run(args), timeout=1)

        self.assertEqual([entry.args[1] for entry in discovery.await_args_list], [None] + [watch.address] * 4)
        self.assertEqual(pairing_state.await_args_list, [call(watch.address)] * 4)
        attempted = [entry.args[0] for entry in make_client.call_args_list]
        pairs = [entry.kwargs["pair"] for entry in make_client.call_args_list]
        self.assertEqual(attempted[:3], [watch, watch, rediscovered])
        self.assertEqual(pairs[:3], [is_paired is not True, False, is_paired is False])
        self.assertEqual(stalled_cancelled.is_set(), is_paired is True)
        if is_paired is True:
            self.assertEqual(len(attempted), 5)
            self.assertIs(attempted[3], watch)
            self.assertIs(attempted[4], watch)
            self.assertEqual(pairs[3:], [False, False])
        else:
            self.assertEqual(len(attempted), 3)
        transport.close.assert_called_once()

    async def test_windows_scan_miss_can_retry_a_paired_watch_before_first_ready(self):
        for is_paired in (True, False, None):
            with self.subTest(is_paired=is_paired):
                await self.check_windows_scan_miss_before_first_ready(is_paired)

    async def check_windows_scan_miss_before_first_ready(self, is_paired):
        watch = SimpleNamespace(address="AA:BB:CC:DD:EE:FF", name="S3-Voice")
        another = SimpleNamespace(address="AA:BB:CC:DD:EE:00", name="S3-Voice")
        args = SimpleNamespace(queue_packets=8, udp_port=5000, device=watch.name, scan_timeout=5, legacy_pairing=True)
        discovery = AsyncMock(side_effect=[
            (watch, None), ConnectionError("watch did not advertise"), (another, None),
        ])
        pairing_state = AsyncMock(side_effect=[False, is_paired, True])
        first, saved, last = AsyncMock(), AsyncMock(), AsyncMock()
        first.__aenter__.side_effect = ConnectionError("initial connection failed")
        saved.__aenter__.side_effect = TimeoutError("paired connection unavailable")
        last.__aenter__.side_effect = ble.DeviceSelectionError("end test")
        clients = [first, saved, last] if is_paired is True else [first, last]
        make_client = Mock(side_effect=clients)
        fake_bleak = SimpleNamespace(BleakClient=make_client, BleakScanner=object())
        transport = Mock()

        with patch.dict(sys.modules, {"bleak": fake_bleak}), \
                patch.object(ble, "sys", SimpleNamespace(platform="win32")), \
                patch.object(ble, "create_udp_endpoint", AsyncMock(return_value=(transport, None))), \
                patch.object(ble, "find_device", discovery), \
                patch.object(ble, "windows_pairing_state", pairing_state), \
                patch.object(ble.asyncio, "sleep", AsyncMock()), \
                self.assertLogs(ble.LOG, level="WARNING") as logs:
            with self.assertRaisesRegex(ble.DeviceSelectionError, "end test"):
                await ble.run(args)

        self.assertEqual(discovery.await_args_list, [call(fake_bleak.BleakScanner, watch.name, 5)] * 3)
        self.assertEqual(pairing_state.await_args_list, [call(watch.address)] * 2 + [call(another.address)])
        attempts = [watch, watch, another] if is_paired is True else [watch, another]
        self.assertEqual([entry.args[0] for entry in make_client.call_args_list], attempts)
        self.assertEqual([entry.kwargs["pair"] for entry in make_client.call_args_list],
                         [True] + [False] * (len(attempts) - 1))
        messages = "\n".join(logs.output)
        self.assertIn("BLE connection and pairing failed", messages)
        failure = "BLE connection failed" if is_paired is True else "BLE discovery failed"
        self.assertIn(failure, messages)
        transport.close.assert_called_once()

    async def test_fresh_windows_relay_connects_to_explicit_paired_address_after_scan_failure(self):
        watch = SimpleNamespace(address="AA:BB:CC:DD:EE:FF", name="S3-Voice")
        args = SimpleNamespace(queue_packets=8, udp_port=5000, device=watch.address, scan_timeout=5, legacy_pairing=False)
        discovery = AsyncMock(side_effect=[
            ConnectionError("Windows scanner unavailable"),
            ble.DeviceSelectionError("unexpected second scan"),
        ])
        paired_device = AsyncMock(return_value=watch)
        connection = AsyncMock()
        connection.__aenter__.side_effect = ble.DeviceSelectionError("connected to paired address")
        make_client = Mock(return_value=connection)
        fake_bleak = SimpleNamespace(BleakClient=make_client, BleakScanner=object())
        transport = Mock()
        with patch.dict(sys.modules, {"bleak": fake_bleak}), \
                patch.object(ble, "sys", SimpleNamespace(platform="win32")), \
                patch.object(ble, "create_udp_endpoint", AsyncMock(return_value=(transport, None))), \
                patch.object(ble, "find_device", discovery), \
                patch.object(ble, "windows_pairing_state", AsyncMock(return_value=True)), \
                patch.object(ble, "windows_paired_device", paired_device), \
                patch.object(ble.asyncio, "sleep", AsyncMock()):
            with self.assertRaisesRegex(ble.DeviceSelectionError, "connected to paired address"):
                await ble.run(args)

        discovery.assert_awaited_once_with(fake_bleak.BleakScanner, watch.address, args.scan_timeout)
        paired_device.assert_awaited_once_with(watch.address)
        make_client.assert_called_once()
        self.assertIs(make_client.call_args.args[0], watch)
        self.assertFalse(make_client.call_args.kwargs["pair"])
        self.assertEqual(make_client.call_args.kwargs["winrt"], {"use_cached_services": False})
        transport.close.assert_called_once()

    async def test_discovery_uses_pairing_state_from_scan_response(self):
        watch = SimpleNamespace(address="AA:BB:CC:DD:EE:FF", name=None)
        scanner = SimpleNamespace(discover=AsyncMock())
        for marker, expected in ((b"\x01", True), (b"\x00", False), (b"\x01\x00", False), (None, None)):
            with self.subTest(marker=marker):
                service_data = {} if marker is None else {ble.SERVICE_UUID: marker}
                advertisement = SimpleNamespace(local_name="S3-Voice", service_data=service_data)
                scanner.discover.return_value = {watch.address: (watch, advertisement)}
                self.assertEqual(await ble.find_device(scanner, "S3-Voice", 3), (watch, expected))
        scanner.discover.assert_awaited_with(timeout=3, return_adv=True, scanning_mode="active",
                                            service_uuids=[ble.SERVICE_UUID])

    async def test_windows_never_connects_to_unpaired_watch_until_pairing_opens(self):
        watch = SimpleNamespace(address="AA:BB:CC:DD:EE:FF", name="S3-Voice")
        args = SimpleNamespace(queue_packets=8, udp_port=5000, device=watch.address, scan_timeout=5, legacy_pairing=False)
        discovery = AsyncMock(side_effect=[(watch, False), (watch, None), (watch, True)])
        connect = AsyncMock()
        connect.__aenter__.side_effect = ble.DeviceSelectionError("end test")
        make_client = Mock(return_value=connect)
        fake_bleak = SimpleNamespace(BleakClient=make_client, BleakScanner=object())
        transport = Mock()
        with patch.dict(sys.modules, {"bleak": fake_bleak}), \
                patch.object(ble, "sys", SimpleNamespace(platform="win32")), \
                patch.object(ble, "create_udp_endpoint", AsyncMock(return_value=(transport, None))), \
                patch.object(ble, "find_device", discovery), \
                patch.object(ble, "windows_pairing_state", AsyncMock(side_effect=[False, None, False])), \
                patch.object(ble.asyncio, "sleep", AsyncMock()) as sleep, \
                self.assertLogs(ble.LOG, level="INFO") as logs:
            with self.assertRaisesRegex(ble.DeviceSelectionError, "end test"):
                await ble.run(args)
        self.assertEqual(sleep.await_args_list, [call(1), call(1)])
        self.assertEqual(discovery.await_count, 3)
        make_client.assert_called_once()
        self.assertTrue(make_client.call_args.kwargs["pair"])
        self.assertEqual(make_client.call_args.kwargs["winrt"], {"use_cached_services": False})
        self.assertEqual(sum("Waiting for pairing" in line for line in logs.output), 1)

    async def test_relay_allows_windows_settings_to_pair_outside_its_own_connect(self):
        watch = SimpleNamespace(address="AA:BB:CC:DD:EE:FF", name="S3-Voice")
        args = SimpleNamespace(queue_packets=8, udp_port=5000, device=watch.address, scan_timeout=5, legacy_pairing=False)
        discovery = AsyncMock(return_value=(watch, False))
        connect = AsyncMock()
        connect.__aenter__.side_effect = ble.DeviceSelectionError("end test")
        make_client = Mock(return_value=connect)
        fake_bleak = SimpleNamespace(BleakClient=make_client, BleakScanner=object())
        transport = Mock()
        with patch.dict(sys.modules, {"bleak": fake_bleak}), \
                patch.object(ble, "sys", SimpleNamespace(platform="win32")), \
                patch.object(ble, "create_udp_endpoint", AsyncMock(return_value=(transport, None))), \
                patch.object(ble, "find_device", discovery), \
                patch.object(ble, "windows_pairing_state", AsyncMock(side_effect=[False, True])), \
                patch.object(ble.asyncio, "sleep", AsyncMock()) as sleep:
            with self.assertRaisesRegex(ble.DeviceSelectionError, "end test"):
                await ble.run(args)
        sleep.assert_awaited_once_with(1)
        make_client.assert_called_once()
        self.assertFalse(make_client.call_args.kwargs["pair"])

    async def test_windows_direct_device_requires_exact_address_and_confirmed_pairing(self):
        address = "AA:BB:CC:DD:EE:FF"
        pairing = AsyncMock(side_effect=[False, None])
        discover_paired = AsyncMock(return_value=None)
        with patch.object(ble, "windows_pairing_state", pairing), \
                patch.object(ble, "discover_windows_paired_watch", discover_paired):
            for identifier in (None, "S3-Voice", "AA:BB:CC"):
                self.assertIsNone(await ble.windows_paired_device(identifier))
            pairing.assert_not_awaited()
            self.assertIsNone(await ble.windows_paired_device(address))
            self.assertIsNone(await ble.windows_paired_device(address))
        self.assertEqual(pairing.await_args_list, [call(address), call(address)])
        self.assertEqual(discover_paired.await_args_list, [
            call(ble.DEFAULT_DEVICE_NAME), call("S3-Voice"), call("AA:BB:CC"),
        ])

    async def test_windows_cold_start_uses_only_an_unambiguous_paired_watch(self):
        property_name = "System.Devices.Aep.DeviceAddress"
        address = "AA:BB:CC:DD:EE:FF"

        def device(name, device_address, paired=True):
            return SimpleNamespace(name=name, properties={property_name: device_address},
                                   pairing=SimpleNamespace(is_paired=paired))

        watch = device("S3-Voice", address.lower())
        unrelated = device("Keyboard", "00:11:22:33:44:55")
        unpaired = device("S3-Voice", "10:11:22:33:44:55", paired=False)
        other_watch = device("S3-Voice", "11:22:33:44:55:66")
        selector = Mock(return_value="paired BLE devices")
        enumerate_paired = AsyncMock(side_effect=[
            [unrelated, unpaired, watch, watch],
            [unrelated, watch, other_watch],
            [device("S3-Voice", "unknown"), watch],
            [unrelated],
        ])
        make_device = Mock(return_value=object())
        make_details = Mock(return_value=object())
        modules = {
            "winrt.system": SimpleNamespace(unbox_string=lambda value: value),
            "winrt.windows.devices.bluetooth": SimpleNamespace(
                BluetoothLEDevice=SimpleNamespace(get_device_selector_from_pairing_state=selector)),
            "winrt.windows.devices.enumeration": SimpleNamespace(DeviceInformation=SimpleNamespace(
                find_all_async_aqs_filter_and_additional_properties=enumerate_paired)),
            "bleak.backends.device": SimpleNamespace(BLEDevice=make_device),
            "bleak.backends.winrt.scanner": SimpleNamespace(RawAdvData=make_details),
        }
        with patch.dict(sys.modules, modules):
            self.assertIs(await ble.windows_paired_device(None), make_device.return_value)
            with self.assertRaisesRegex(ble.DeviceSelectionError, "Multiple paired voice boards"):
                await ble.windows_paired_device(None)
            self.assertIsNone(await ble.windows_paired_device(None))
            self.assertIsNone(await ble.windows_paired_device(None))

        self.assertEqual(selector.call_args_list, [call(True)] * 4)
        self.assertEqual(enumerate_paired.await_args_list, [call("paired BLE devices", [property_name])] * 4)
        make_details.assert_called_once()
        self.assertEqual(make_details.call_args.args[0].bluetooth_address, 0xAABBCCDDEEFF)
        make_device.assert_called_once_with(address, "S3-Voice", make_details.return_value)
