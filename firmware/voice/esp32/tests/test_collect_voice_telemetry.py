"""Exercise the UART allowlist without opening a serial device."""

from pathlib import Path
import runpy
import unittest


SCRIPT = Path(__file__).resolve().parents[1] / "tools" / "collect_voice_telemetry.py"
telemetry_line = runpy.run_path(str(SCRIPT))["telemetry_line"]


class CollectVoiceTelemetryTest(unittest.TestCase):
    def test_keeps_board_vad_windows_and_excludes_other_uart_output(self) -> None:
        row = (
            "I (5000) bridge: vad_profile: transport=quic phase=idle gain_db=30 capture=0 "
            "window_ms=5000 frames=250 classified=250 speech=5 onsets=1 max_run=5 "
            "host_wait=0 speaker_guard=0 level_frames=27 pcm_samples=25920 "
            "left_rms_dbfs=-54.1 right_rms_dbfs=-53.0 mono_rms_dbfs=-56.7 "
            "left_peak_dbfs=-38.1 right_peak_dbfs=-37.3 left_rail=0 right_rail=0 "
            "vad_samples=27 vad_total_us=4590 vad_max_us=220 dropped=0"
        )
        self.assertEqual(telemetry_line(f"\x1b[32m{row}\x1b[0m\r\n".encode("ascii")), row)
        self.assertIsNone(telemetry_line(row.replace("bridge:", "other:", 1).encode("ascii")))
        self.assertIsNone(telemetry_line(b"I (5000) bridge: vad_profile_other: ignored"))

    def test_keeps_onset_expiry_diagnostic(self) -> None:
        row = b"I (5000) bridge: VAD onset expired: reason=host_not_ready held_ms=600 buffered=42 queue_full=0"
        self.assertEqual(telemetry_line(row), row.decode("ascii"))

    def test_keeps_wiener_capture_diagnostic(self) -> None:
        row = (b"I (5000) bridge: capture wiener: transport=quic id=32 applied=16 peak_us=680 "
               b"pressure_frames=7 estimate_deferred_frames=4")
        self.assertEqual(telemetry_line(row), row.decode("ascii"))
        self.assertIsNone(telemetry_line(row.replace(b"bridge:", b"other:")))

    def test_keeps_capture_report_outcome(self) -> None:
        row = b"I (5000) bridge: capture report: transport=quic id=7 state=acked offered=1514 attempts=2 queued=2"
        self.assertEqual(telemetry_line(row), row.decode("ascii"))
        self.assertIsNone(telemetry_line(row.replace(b"bridge:", b"other:")))

    def test_keeps_capture_slow_frame(self) -> None:
        row = b"I (5000) bridge: capture slow: transport=quic id=7 count=1 seq=6 work_us=22000"
        self.assertEqual(telemetry_line(row), row.decode("ascii"))
        self.assertIsNone(telemetry_line(row.replace(b"bridge:", b"other:")))

    def test_keeps_fir_benchmark_row(self) -> None:
        row = b"I (3800) bridge: fir_ab: frames_per_batch=4 pairs=6 mismatched_pairs=0"
        self.assertEqual(telemetry_line(row), row.decode("ascii"))
        self.assertIsNone(telemetry_line(row.replace(b"fir_ab:", b"fir_debug:")))

    def test_keeps_capture_repair_outcome(self) -> None:
        row = (b"I (5000) bridge: capture repair: transport=quic id=7 start_seq=932 requested=3 checked=3 sent=1 "
               b"cache_miss=2 send_err=0 elapsed_ms=24 state=done")
        self.assertEqual(telemetry_line(row), row.decode("ascii"))

    def test_keeps_sparse_archive_and_stream_completion(self) -> None:
        for row in (
            b"I (5000) bridge: capture archive: transport=quic id=7 state=queued frames=217 bytes=24987",
            b"I (5850) voice_quic: quic_archive: epoch=1 session=2 bytes=24987 sent=24987 acked=24987 elapsed_ms=850 state=acked",
        ):
            self.assertEqual(telemetry_line(row), row.decode("ascii"))

    def test_keeps_negotiated_quic_version(self) -> None:
        for version in (b"0x00000001", b"0x6b3343cf"):
            row = (b"I (5000) voice_quic: quic_version: ngtcp2=1.26.0 wire=" + version +
                   b" tls=TLSv1.3 alpn=s3voice/live/1")
            self.assertEqual(telemetry_line(row), row.decode("ascii"))
            self.assertIsNone(telemetry_line(row.replace(b"quic_version:", b"quic_debug:")))

    def test_keeps_structured_local_ota_events(self) -> None:
        for row in (
            b"I (500) voice.ota: ota_boot running=0x00020000 slot=ota_0 state=1 status=ESP_OK",
            b"I (900) voice.ota: ota_state running=0x00020000 verify=0 installing=0",
            b"I (1000) voice.ota: ota_transfer phase=start running=0x00020000 target=0x00420000",
            b"I (6200) voice.ota: ota_transfer phase=finish running=0x00020000 target=0x00420000 "
            b"bytes=0 total=3936256 elapsed_ms=5200 status=ESP_ERR_TIMEOUT",
            b"I (7200) voice.ota: ota_transfer phase=finish running=0x00020000 target=0x00420000 "
            b"bytes=4096 total=4096 elapsed_ms=6200 status=ESP_OK",
            b"I (8200) voice.ota: ota_trial action=confirm running=0x00420000 status=ESP_OK",
            b"I (8200) voice.ota: ota_trial action=confirm running=0x00420000 status=ESP_ERR_INVALID_STATE",
            b'W (8200) voice.ota: ota_trial action=rollback running=0x00420000 reason="rejected over USB"',
        ):
            with self.subTest(row=row):
                self.assertEqual(telemetry_line(row), row.decode("ascii"))

    def test_excludes_unstructured_local_ota_output(self) -> None:
        row = b"I (900) voice.ota: ota_state running=0x00020000 verify=0 installing=0"
        for unlisted in (
            b">ota.install_same https://example.invalid/firmware.bin",
            b"I (800) voice.ota: downloading https://example.invalid/firmware.bin",
            b"I (800) voice.ota: ota_certificate -----BEGIN CERTIFICATE-----",
            b'I (800) voice.ota: ota_trial action=rollback running=0x00420000 reason="user speech"',
            row + b" key=placeholder",
            row.replace(b"voice.ota:", b"link.ota:"),
        ):
            with self.subTest(row=unlisted):
                self.assertIsNone(telemetry_line(unlisted))

    def test_keeps_structured_boot_and_wake_events(self) -> None:
        for row in (
            b"I (250) boot: Loaded app from partition at offset 0x420000",
            b"I (700) muse_wake: local keyword ready (opt-in off)",
            b"I (702) muse_wake: local keyword ready: model=hey_jarvis_v2 runner=tflm opt_in=1",
            b"I (701) voice_wakeword: hey_jarvis_ready model_bytes=52272 arena_bytes=22864 "
            b"arena_used_bytes=22608 cutoff=242 window=5",
            b"I (15702) voice_wakeword: hey_jarvis_timing inferences=500 infer_avg_us=989 "
            b"infer_max_us=1322 feed_avg_us=1689",
            b"I (9700) muse_wake: local wake audio: blocks=250 scores=167 raw_peak=-17.2 dBFS "
            b"input_peak=-11.2 dBFS score_peak=0.984 clipped=0 gaps=0 dropped_samples=0 "
            b"detected=1 screen_asleep=1",
            b"I (9720) bridge: local wake word heard: screen_was_asleep=1 pc_connected=1",
            b'@wake {"enabled":true,"listening":true,"runner":"executorch","wakes":2,'
            b'"cancels":0,"submits":0,"drops":0}',
            b'@wake {"enabled":true,"listening":true,"runner":"tflm","wakes":2,'
            b'"cancels":0,"submits":0,"drops":0}',
        ):
            with self.subTest(row=row):
                self.assertEqual(telemetry_line(row), row.decode("ascii"))

    def test_keeps_structured_capture_start_events(self) -> None:
        for row in (
            b"I (10000) bridge: -> vad_start: transport=quic id=4 buffered_ms=240 held_ms=0 grant_timeout_ms=2000 "
            b"queued=1 voiced_to_onset_ms=100 start_queue_full=0 control_queue_ms=0 control_send_ms=1",
            b"I (11000) bridge: -> online_assistant_barge_start: transport=ble id=5 buffered_ms=20 held_ms=0 "
            b"grant_timeout_ms=220 queued=1 voiced_to_onset_ms=-1 start_queue_full=0 control_queue_ms=0 "
            b"control_send_ms=1",
            b"I (10800) bridge: VAD start retry: id=4 attempt=2 wait_ms=800 queued=1",
            b"I (11100) bridge: VAD start granted: id=4 wait_ms=1100 attempts=2",
            b"I (11100) bridge: VAD start rejected: id=4 wait_ms=1100 attempts=2",
            b"W (12100) bridge: VAD start grant ignored: id=4 wait_ms=2100",
            b"W (12000) bridge: VAD start ended: id=4 reason=grant_timeout wait_ms=2000 attempts=3",
        ):
            with self.subTest(row=row):
                self.assertEqual(telemetry_line(row), row.decode("ascii"))

    def test_rejects_unlisted_wake_and_capture_start_fields(self) -> None:
        for row in (
            b"I (700) muse_wake: local keyword ready (opt-in off) text=transcript",
            b"I (702) muse_wake: local keyword ready: model=other runner=tflm opt_in=1",
            b"I (15702) voice_wakeword: hey_jarvis_timing inferences=500 infer_avg_us=989 "
            b"infer_max_us=1322 feed_avg_us=1689 text=transcript",
            b"I (9720) bridge: local wake word heard: screen_was_asleep=1 pc_connected=1 pcm=abcd",
            b"I (11100) bridge: VAD start granted: id=private wait_ms=1100 attempts=2",
            b"W (12000) bridge: VAD start ended: id=4 reason=private wait_ms=2000 attempts=3",
            b'@wake {"enabled":true,"listening":true,"runner":"other","wakes":2,'
            b'"cancels":0,"submits":0,"drops":0}',
            b'@wake {"enabled":true,"listening":false,"runner":"executorch","wakes":2,'
            b'"cancels":0,"submits":0,"drops":0,"text":"private"}',
        ):
            with self.subTest(row=row):
                self.assertIsNone(telemetry_line(row))

    def test_keeps_panic_address_pairs_only(self) -> None:
        row = b"Backtrace: 0x4037abc0:0x3fc90000 0x42012345:0x3fc90100 |<-CORRUPTED"
        self.assertEqual(telemetry_line(row), row.decode("ascii"))
        self.assertIsNone(telemetry_line(row + b" other serial output"))
        self.assertIsNone(telemetry_line(b"Backtrace: ordinary serial output"))


if __name__ == "__main__":
    unittest.main()
