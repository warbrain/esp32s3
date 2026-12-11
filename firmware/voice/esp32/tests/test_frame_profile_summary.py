"""Exercise the frame profile CLI on representative serial output."""

from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


SCRIPT = Path(__file__).resolve().parents[1] / "tools" / "summarize_frame_profile.py"


def frame(*, capture=1, seq=7, transport="ble", sample=8, result="ok", **timings):
    stages = dict(read_us=200, decimate_us=-1, vad_us=-1, prequeue_us=50, queue_us=-1,
                  unpack_us=-1, lock_us=-1, encode_us=-1, send_us=-1)
    stages.update(timings)
    times = " ".join(f"{key}={value}" for key, value in stages.items())
    return (f"frame_profile: capture={capture} seq={seq} transport={transport} {times} "
            f"result={result} sample={sample} read_end_us={sample * 20000}")


def host(category: str, body: str) -> str:
    return f"2026-12-07 08:28:23.065 [info] [thread 121] [{category}] {body}"


def vad_profile(*, transport="quic", phase="idle", gain=30, capture=0, mode=1, **values) -> str:
    fields = dict(window_ms=5000, frames=250, classified=240, speech=15, onsets=1, max_run=5,
                  host_wait=10, speaker_guard=10, level_frames=27, pcm_samples=25920,
                  left_rms_dbfs=-44.3, right_rms_dbfs=-45.5, mono_rms_dbfs=-48.1,
                  left_peak_dbfs=-12.0, right_peak_dbfs=-14.1, left_rail=0, right_rail=0,
                  vad_samples=25, vad_total_us=3000, vad_max_us=170, dropped=0)
    fields.update(values)
    body = " ".join(f"{key}={value}" for key, value in fields.items())
    mode_field = "" if mode is None else f"vad_mode={mode} "
    return (f"I (6100) bridge: vad_profile: transport={transport} phase={phase} gain_db={gain} "
            f"{mode_field}capture={capture} {body}")


class FrameProfileSummaryTest(unittest.TestCase):
    def run_profile(self, lines: list[str] | None, *args: str, encoding: str = "utf-8-sig",
                    host_logs: tuple[list[str], ...] = ()) -> subprocess.CompletedProcess:
        with tempfile.TemporaryDirectory() as directory:
            command = [sys.executable, "-B", str(SCRIPT)]
            if lines is not None:
                log = Path(directory) / "watch.log"
                log.write_text("\n".join(lines), encoding=encoding)
                command.append(str(log))
            for i, rows in enumerate(host_logs):
                log = Path(directory) / f"host-{i}.log"
                log.write_text("\n".join(rows), encoding=encoding)
                command.extend(("--host-log", str(log)))
            return subprocess.run([*command, *args], capture_output=True, text=True, check=False)

    def test_percentiles_over_valid_stage_samples(self) -> None:
        lines = ["I (777) bridge: other diagnostics"]
        lines.extend(
            "I (5000) bridge: " + frame(capture=3, seq=i, sample=i * 8, read_us=i,
                                       prequeue_us=2 * i, encode_us=3 * i, send_us=0)
            for i in range(1, 21)
        )
        result = self.run_profile(lines)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("BLE  20 sampled frames across 1 captures", result.stdout)
        self.assertRegex(result.stdout, r"(?m)^  read\s+20\s+10\s+19\s+20$")
        self.assertRegex(result.stdout, r"(?m)^  prequeue\s+20\s+20\s+38\s+40$")
        self.assertRegex(result.stdout, r"(?m)^  encode\s+20\s+30\s+57\s+60$")
        self.assertNotIn("decimate", result.stdout)

    def test_filters_outcomes_and_boot_wide_drop_count(self) -> None:
        result = self.run_profile([
            frame(encode_us=400),
            frame(seq=8, transport="quic", sample=16, result="ring_dropped"),
            "\x1b[32m" + frame(capture=2, transport="quic", sample=24, read_us=150,
                               send_us=900, result="send_failed") + "\x1b[0m",
            "frame_profile_stats: stride=8 dropped=3",
        ], "--transport", "quic", "--capture", "2")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("QUIC  1 sampled frames", result.stdout)
        self.assertIn("send_failed=1", result.stdout)
        self.assertNotIn("ring_dropped", result.stdout)
        self.assertNotIn("BLE", result.stdout)
        self.assertIn("cumulative profile queue drops 3 (last stats record)", result.stdout)
        self.assertRegex(result.stdout, r"(?m)^  send\s+1\s+900\s+-\s+900$")

    def test_sums_measured_stages_of_each_frame_and_counts_over_period(self) -> None:
        result = self.run_profile([
            frame(queue_us=5000, unpack_us=400, lock_us=100, encode_us=14000, send_us=1500),
            frame(sample=16, queue_us=20, unpack_us=500, lock_us=0, encode_us=20000, send_us=1000),
            frame(sample=24, queue_us=5000, encode_us=16000),
            frame(sample=32, queue_us=3000, unpack_us=150, lock_us=50, encode_us=19800, result="encode_failed"),
        ])
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertRegex(result.stdout, r"(?m)^  work\s+3\s+20000\s+-\s+20500\s+1$")
        self.assertRegex(result.stdout, r"(?m)^  work_plus_send\s+2\s+16000\s+-\s+21500\s+1$")
        self.assertRegex(result.stdout, r"(?m)^  queue_work_send\s+2\s+21000\s+-\s+21520\s+2$")

    def test_profile_sample_disambiguates_reused_wire_sequence(self) -> None:
        result = self.run_profile([
            frame(transport="udp", encode_us=400),
            frame(transport="udp", sample=16, read_us=650, result="ring_dropped"),
        ])
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("ok=1  ring_dropped=1", result.stdout)

    def test_wiener_time_counts_towards_frame_budget(self) -> None:
        result = self.run_profile([
            frame(transport="quic", queue_us=500, wiener_us=1000, unpack_us=450,
                  lock_us=50, encode_us=19000, send_us=200),
        ])
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertRegex(result.stdout, r"(?m)^  wiener\s+1\s+1000\s+-\s+1000$")
        self.assertRegex(result.stdout, r"(?m)^  work\s+1\s+20500\s+-\s+20500\s+1$")
        self.assertRegex(result.stdout, r"(?m)^  queue_work_send\s+1\s+21200\s+-\s+21200\s+1$")
        self.assertNotIn("wiener_updated", result.stdout)

    def test_opus_resampling_counts_towards_frame_budget(self) -> None:
        result = self.run_profile([
            frame(transport="quic", queue_us=2500, wiener_us=600, unpack_us=0,
                  opus_resample_us=900, lock_us=50, encode_us=17500, send_us=200,
                  pcm_path="buffered", pcm_stage_copy_us=20),
        ])
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertRegex(result.stdout, r"(?m)^  opus_resample\s+1\s+900\s+-\s+900$")
        self.assertRegex(result.stdout, r"(?m)^  work\s+1\s+19050\s+-\s+19050\s+0$")
        self.assertRegex(result.stdout, r"(?m)^  queue_work_send\s+1\s+21750\s+-\s+21750\s+1$")
        self.assertIn("queue_us n=1 p50=2500", result.stdout)

    def test_reports_late_frames_without_biasing_periodic_statistics(self) -> None:
        result = self.run_profile([
            frame(queue_us=50, encode_us=9000, work_us=10200, periodic=1, late=0),
            frame(sample=9, seq=8, queue_us=100, encode_us=14300, work_us=20100, periodic=1, late=1),
            frame(sample=10, seq=9, read_us=-1, prequeue_us=-1, queue_us=180, encode_us=25000,
                  opus_resample_us=1100, work_us=27000, periodic=0, late=1),
        ])
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("BLE  2 sampled frames across 1 captures", result.stdout)
        self.assertRegex(result.stdout, r"(?m)^  work\s+2\s+10200\s+-\s+20100\s+1$")
        self.assertIn("BLE late worker frames (2; timings in us)", result.stdout)
        self.assertIn("capture=1 seq=9 sample=10 periodic=0", result.stdout)
        self.assertIn("opus_resample_us=1100 encode_us=25000 work_us=27000", result.stdout)
        self.assertNotIn("read_us=-1", result.stdout)

    def test_reports_switch_trace_and_keeps_extra_late_samples_out_of_percentiles(self) -> None:
        unavailable = dict(fir_trace_us=-1, fir_off_us=-1, fir_switches=-1, fir_irq_us=-1, fir_irqs=-1)
        valid = dict(fir_trace_us=1000, fir_off_us=50, fir_switches=1, fir_irq_us=10, fir_irqs=2)
        lines = [frame(sample=i, opus_resample_us=1050, encode_us=4500, **valid) for i in range(1, 21)]
        lines.extend([
            frame(sample=21, opus_resample_us=1100, encode_us=4000, **unavailable),
            frame(sample=22, opus_resample_us=980, encode_us=4000),
            frame(sample=23, opus_resample_us=9050, encode_us=25000, work_us=35000, periodic=0, late=1,
                  **dict(valid, fir_trace_us=9000), encode_trace_us=24900, encode_off_us=8000,
                  encode_switches=2, encode_irq_us=500, encode_irqs=4),
            "frame_profile_stats: stride=9 dropped=3",
        ])
        result = self.run_profile(lines)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertRegex(result.stdout, r"(?m)^  fir_trace\s+20\s+1000\s+1000\s+1000$")
        self.assertRegex(result.stdout, r"(?m)^  fir_residual\s+20\s+940\s+940\s+940$")
        self.assertIn("fir periodic trace counts  switches=20 (n=20)  irqs=40 (n=20)", result.stdout)
        self.assertIn("sample=23 periodic=0", result.stdout)
        self.assertIn("encode_trace_us=24900 encode_off_us=8000 encode_switches=2 "
                      "encode_irq_us=500 encode_irqs=4 encode_residual_us=16400", result.stdout)
        self.assertNotIn("fir_trace_us=-1", result.stdout)
        self.assertIn("Profile queue overflowed", result.stdout)
        self.assertIn("untraced interrupts and probe overhead", result.stdout)

    def test_reports_attributed_and_unknown_parts_of_a_late_opus_span(self) -> None:
        result = self.run_profile([
            frame(transport="quic", encode_us=35400, work_us=36500, periodic=0, late=1,
                  encode_trace_us=35361, encode_off_us=28062, encode_switches=3,
                  encode_irq_us=110, encode_irqs=22, encode_peer0="mic:21100",
                  encode_peer1="lcd_send:4100", encode_peer_slices=5,
                  encode_peer_other_us=2000, encode_peer_unknown_us=862),
        ])
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("encode_off_us=28062 encode_switches=3", result.stdout)
        self.assertIn("encode_peer0=mic:21100 encode_peer1=lcd_send:4100 encode_peer_slices=5", result.stdout)
        self.assertIn("encode_peer_other_us=2000 encode_peer_unknown_us=862", result.stdout)
        self.assertIn("Peer times are scheduled intervals", result.stdout)

    def test_separates_wiener_path_and_switch_timings(self) -> None:
        result = self.run_profile([
            frame(wiener_us=710, wiener_applied=0, wiener_guard="coherence"),
            frame(sample=16, wiener_us=2300, wiener_applied=1, wiener_guard="none", wiener_estimate="idle"),
            frame(sample=24, wiener_us=3800, wiener_applied=1, wiener_guard="none", wiener_estimate="updated",
                  wiener_trace_us=3810, wiener_off_us=200, wiener_switches=1, wiener_irq_us=30, wiener_irqs=2),
        ])
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertRegex(result.stdout, r"(?m)^  wiener_guarded\s+1\s+710\s+-\s+710$")
        self.assertRegex(result.stdout, r"(?m)^  wiener_applied\s+1\s+2300\s+-\s+2300$")
        self.assertRegex(result.stdout, r"(?m)^  wiener_applied_update\s+1\s+3800\s+-\s+3800$")
        self.assertRegex(result.stdout, r"(?m)^  wiener_residual\s+1\s+3580\s+-\s+3580$")

    def test_rejects_attribution_that_exceeds_off_task_time(self) -> None:
        result = self.run_profile([
            frame(transport="quic", encode_us=35400, work_us=36500, periodic=0, late=1,
                  encode_trace_us=35361, encode_off_us=28062, encode_switches=3,
                  encode_irq_us=110, encode_irqs=22, encode_peer0="mic:28062",
                  encode_peer1="-:0", encode_peer_slices=3, encode_peer_other_us=0,
                  encode_peer_unknown_us=1),
        ])
        self.assertEqual(result.returncode, 2)
        self.assertIn("invalid frame_profile record", result.stderr)

    def test_reports_fir_benchmark_as_per_frame_elapsed_time(self) -> None:
        result = self.run_profile([
            "I (3800) bridge: fir_ab: frames_per_batch=4 pairs=6 "
            "scalar_min_us=4000 scalar_p50_us=4200 scalar_max_us=4800 "
            "simd_min_us=2800 simd_p50_us=3000 simd_max_us=3500 mismatched_pairs=0"
        ])
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("Watch startup FIR benchmark pairs=6 frames_per_batch=4 mismatched_pairs=0 pcm_parity=PASS",
                      result.stdout)
        self.assertIn("scalar_batch_avg_frame_us p50=1050 min=1000 max=1200", result.stdout)
        self.assertIn("simd_batch_avg_frame_us p50=750 min=700 max=875", result.stdout)

    def test_reports_failed_fir_dot_fixture(self) -> None:
        result = self.run_profile([
            "I (3800) bridge: fir_ab: frames_per_batch=4 pairs=6 "
            "scalar_min_us=4000 scalar_p50_us=4200 scalar_max_us=4800 "
            "simd_min_us=2800 simd_p50_us=3000 simd_max_us=3500 mismatched_pairs=0 dot_mismatches=1"
        ])
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("pcm_parity=FAIL dot_mismatches=1", result.stdout)

    def test_summarizes_wiener_estimate_states_per_transport(self) -> None:
        result = self.run_profile([
            frame(transport="quic", wiener_us=900, wiener_estimate="updated"),
            frame(transport="quic", sample=16, wiener_us=400, wiener_estimate="deferred"),
            frame(transport="quic", sample=24, wiener_us=500, wiener_estimate="deferred"),
            frame(transport="quic", sample=32, wiener_us=350, wiener_estimate="idle"),
            frame(transport="quic", sample=40, wiener_us=600),
            frame(transport="quic", sample=48, wiener_us=-1, wiener_estimate="updated", result="stale"),
            frame(sample=56, wiener_us=9999, wiener_estimate="updated"),
        ], "--transport", "quic")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertRegex(result.stdout, r"(?m)^  wiener\s+5\s+500\s+-\s+900$")
        self.assertRegex(result.stdout, r"(?m)^  wiener_updated\s+1\s+900\s+-\s+900$")
        self.assertRegex(result.stdout, r"(?m)^  wiener_deferred\s+2\s+400\s+-\s+500$")
        self.assertRegex(result.stdout, r"(?m)^  wiener_idle\s+1\s+350\s+-\s+350$")

    def test_repeated_sample_rejects_regrouping_across_boots(self) -> None:
        result = self.run_profile([
            frame(transport="udp", read_us=400),
            frame(capture=2, read_us=650),
        ], "--transport", "ble")
        self.assertEqual(result.returncode, 2)
        self.assertIn("use a UART log from one firmware boot", result.stderr)

    def test_second_start_rejects_mixed_boots_with_distinct_samples(self) -> None:
        result = self.run_profile([
            "frame_profile_stats: stride=8 dropped=0 start=1",
            frame(transport="udp", sample=16, read_us=400),
            "frame_profile_stats: stride=8 dropped=0 start=1",
            frame(sample=24, read_us=650),
        ], "--transport", "ble")
        self.assertEqual(result.returncode, 2)
        self.assertIn("starts another frame profile", result.stderr)

    def test_reads_utf16_windows_capture(self) -> None:
        result = self.run_profile([
            "frame_profile_stats: stride=8 dropped=0 start=1",
            frame(capture=2, seq=3, sample=32, encode_us=400),
        ], encoding="utf-16")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("BLE  1 sampled frames", result.stdout)

    def test_unassigned_transport_can_be_reported_separately(self) -> None:
        result = self.run_profile([
            frame(capture=2, seq=4, transport="none", sample=40, result="stale"),
            frame(capture=2, seq=3, sample=32, encode_us=400),
        ])
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("Transport unavailable  1 sampled frames", result.stdout)
        self.assertIn("stale=1", result.stdout)
        self.assertIn("BLE  1 sampled frames", result.stdout)

    def test_rejects_a_truncated_row(self) -> None:
        result = self.run_profile([frame().split(" sample=", 1)[0]])
        self.assertEqual(result.returncode, 2)
        self.assertIn("invalid frame_profile record", result.stderr)

    def test_idle_log_does_not_produce_empty_statistics(self) -> None:
        result = self.run_profile(["I (1234) bridge: periodic diagnostics"])
        self.assertEqual(result.returncode, 2)
        self.assertIn("no matching frame_profile records", result.stderr)

    def test_summarizes_watch_and_host_without_joining_board_ids(self) -> None:
        result = self.run_profile([
            "I (5) bridge: capture source: transport=quic id=1 state=ended i2s_err=2 ring_drop=1",
            "I (5) bridge: capture uplink: transport=quic id=1 offered=30 encoded=30 sent=28 send_err=2",
            "I (5) bridge: capture uplink: transport=udp id=1 offered=26 encoded=26 sent=26 send_err=0",
        ], host_logs=([
            host("voice", "event=runtime_started run_id=run-1"),
            host("capture", "event=board_capture_statistics request_id=1 transport=wifi_udp "
                 "capture_id=1 offered=40 received=37 missing=3 fec_decode_output=2 plc_concealed=1 unrecovered=0"),
            host("voice", "event=runtime_started run_id=run-2"),
            host("capture", "event=board_capture_statistics request_id=1 transport=wifi_quic "
                 "capture_id=1 offered=50 received=45 missing=5 fec_decode_output=1 plc_concealed=3 unrecovered=1"),
        ],))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("Watch QUIC capture source (1 records)\n  i2s_err=2  ring_drop=1", result.stdout)
        self.assertIn("offered=30  encoded=30  sent=28  send_err=2", result.stdout)
        self.assertIn("Host UDP (1 requests across logged runtimes)", result.stdout)
        self.assertIn("offered=40  received=37  missing=3  fec_decode_output=2  plc_concealed=1  unrecovered=0", result.stdout)
        self.assertIn("Host QUIC (1 requests across logged runtimes)", result.stdout)
        self.assertIn("offered=50  received=45  missing=5  fec_decode_output=1  plc_concealed=3  unrecovered=1", result.stdout)

    def test_summarizes_quic_capture_finish_and_board_report(self) -> None:
        result = self.run_profile([
            "I (10) bridge: capture report: transport=quic id=7 state=acked offered=1514 attempts=2 queued=2",
            "W (10) bridge: capture report: transport=quic id=8 state=timeout offered=79 attempts=3 queued=1",
            "I (10) bridge: capture repair: transport=quic id=7 requested=3 checked=3 sent=1 cache_miss=2 send_err=0 elapsed_ms=24 state=done",
        ], host_logs=([
            host("voice", "event=runtime_started run_id=run-1"),
            host("capture", "event=quic_capture_finish request_id=101 transport=wifi_quic capture_id=7 outcome=reported wait_ms=167"),
            host("capture", "event=quic_capture_finish request_id=102 transport=wifi_quic capture_id=8 outcome=timed_out wait_ms=1200"),
        ],))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("Watch QUIC capture report (2 records)", result.stdout)
        self.assertIn("attempts=5", result.stdout)
        self.assertIn("acked=1", result.stdout)
        self.assertIn("timeout=1", result.stdout)
        self.assertIn("Watch QUIC capture repair (1 records)", result.stdout)
        self.assertIn("cache_miss=2", result.stdout)
        self.assertIn("elapsed_ms n=1", result.stdout)
        self.assertIn("capture_finish_reported=1", result.stdout)
        self.assertIn("capture_finish_timed_out=1", result.stdout)
        self.assertIn("capture_finish_wait_ms n=2", result.stdout)

    def test_reports_quic_archive_and_realtime_decode_separately(self) -> None:
        result = self.run_profile([
            "I (50) bridge: capture archive: transport=quic id=7 state=queued frames=217 bytes=25000",
            "I (90) voice_quic: quic_archive: epoch=1 session=2 bytes=25000 sent=25000 acked=25000 elapsed_ms=40 state=acked",
        ], "--host-run", "archive-1", host_logs=([
            host("voice", "event=runtime_started run_id=archive-0"),
            host("asr", "event=quic_archive_final request_id=1 transport=wifi_quic capture_id=7 outcome=recovered "
                 "archive_frames_requested=999 archive_frames_restored=999"),
            host("voice", "event=runtime_started run_id=archive-1"),
            host("capture", "event=board_capture_statistics request_id=1 transport=wifi_quic capture_id=7 "
                 "missing=365 fec_decode_output=79 plc_concealed=69 unrecovered=217 fec_decode_attempts=79 fec_decode_us=4031"),
            host("asr", "event=quic_archive_final request_id=1 transport=wifi_quic capture_id=7 outcome=recovered "
                 "archive_frames_requested=217 archive_frames_restored=217 archive_live_replay_frames_reused=18 archive_wait_us=40000 "
                 "archive_decode_us=8000 wait_and_prepare_ms=49 windows=2"),
        ],))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("Watch QUIC archive streams (1 ended)", result.stdout)
        self.assertIn("fec_decode_attempts=79  fec_decode_us=4031", result.stdout)
        self.assertIn("archive_recovered=1  archive_frames_requested=217  archive_frames_restored=217", result.stdout)
        self.assertIn("archive_live_replay_frames_reused=18", result.stdout)
        self.assertNotIn("999", result.stdout)
        self.assertIn("archive_wait_us n=1 p50=40000", result.stdout)
        self.assertIn("archive_decode_us n=1 p50=8000", result.stdout)

    def test_reports_release_resample_cost_and_cpu_without_mixing_transports(self) -> None:
        rows = [
            "I (10) bridge: capture uplink: transport=quic id=7 codec=opus offered=2 "
            "opus_input_hz=16000 opus_resample_frames=2 opus_resample_total_us=200 opus_resample_peak_us=120",
            "I (20) bridge: capture uplink: transport=quic id=8 codec=opus offered=6 "
            "opus_input_hz=16000 opus_resample_frames=6 opus_resample_total_us=1200 opus_resample_peak_us=220",
            "I (30) bridge: capture uplink: transport=quic id=9 codec=pcm16 offered=6 "
            "opus_input_hz=0 opus_resample_frames=0 opus_resample_total_us=0 opus_resample_peak_us=0",
            "I (40) bridge: capture uplink: transport=ble id=7 codec=opus offered=2 "
            "opus_input_hz=16000 opus_resample_frames=2 opus_resample_total_us=900 opus_resample_peak_us=500",
            "I (50) bridge: telemetry: cpu_mhz=240 encode_last=4.50ms encode_peak=7.25ms work_peak=9.50ms "
            "queue_peak=0.70ms lock_peak=0.20ms encode_late=1 work_late=2",
            "I (60) bridge: telemetry: cpu_mhz=40",
        ]
        result = self.run_profile(rows, "--transport", "quic")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("opus_resample_us frames=8 mean=175", result.stdout)
        self.assertIn("opus_input_hz n=2 p50=16000", result.stdout)
        self.assertIn("opus_resample_peak_us n=2 p50=120 p95=- min=120 max=220", result.stdout)
        self.assertNotIn("Watch BLE", result.stdout)
        self.assertIn("cpu_mhz n=2 p50=40 p95=- min=40 max=240", result.stdout)
        self.assertIn("capture_work_peak_snapshot_ms n=1 p50=9.5", result.stdout)
        self.assertIn("encode_late=1  work_late=2", result.stdout)

        selected = self.run_profile(rows, "--transport", "ble", "--capture", "7")
        self.assertEqual(selected.returncode, 0, selected.stderr)
        self.assertIn("opus_resample_us frames=2 mean=450", selected.stdout)
        self.assertNotIn("Watch QUIC", selected.stdout)

    def test_summarizes_wiener_and_uplink_counters_for_selected_capture(self) -> None:
        rows = [
            "I (10) bridge: capture wiener: transport=quic id=32 applied=16 peak_us=680 "
            "pressure_frames=7 estimate_deferred_frames=4 learnable=14 estimate_updates=3 estimate_reused=1 "
            "guarded=8 context_resets=2 high_level=2 coherence=5 clipped=1 "
            "learn_high_level=1 learn_coherence=2 learn_clipped=1 "
            "measured_frames=2 input_dbfs=-52.45 output_dbfs=-54.41 attenuation_db=1.96",
            "I (10) bridge: capture wiener: transport=quic id=33 applied=99 budget_bypass=99 peak_us=999",
            "I (10) bridge: capture wiener: transport=ble id=32 applied=99 budget_bypass=99 peak_us=999",
            "W (10) bridge: capture uplink: transport=quic id=32 offered=24 encoded=24 sent=21 "
            "tx_lock_timeout=1 stale_send_drop=2 pcm16_parts_sent=85",
        ]
        result = self.run_profile(rows, "--transport", "quic", "--capture", "32")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("tx_lock_timeout=1  stale_send_drop=2", result.stdout)
        self.assertIn("pcm16_parts_sent=85", result.stdout)
        self.assertIn("Watch QUIC capture wiener (1 records)\n  applied=16  measured_frames=2", result.stdout)
        self.assertIn("pressure_frames=7  estimate_deferred_frames=4", result.stdout)
        self.assertIn("learnable=14  estimate_updates=3  estimate_reused=1", result.stdout)
        self.assertIn("guarded=8  context_resets=2  high_level=2  coherence=5  clipped=1", result.stdout)
        self.assertIn("learn_high_level=1  learn_coherence=2  learn_clipped=1", result.stdout)
        self.assertIn("peak_us n=1 p50=680 p95=- min=680 max=680", result.stdout)
        self.assertIn("input_dbfs n=1 p50=-52.45", result.stdout)
        self.assertIn("attenuation_db n=1 p50=1.96", result.stdout)
        self.assertNotIn("999", result.stdout)

        legacy = self.run_profile(rows, "--transport", "quic", "--capture", "33")
        self.assertEqual(legacy.returncode, 0, legacy.stderr)
        self.assertIn("applied=99  budget_bypass=99", legacy.stdout)
        self.assertNotIn("pressure_frames", legacy.stdout)
        self.assertNotIn("learn_coherence", legacy.stdout)

    def test_joins_legacy_transport_and_stage_timings_across_rotated_logs(self) -> None:
        result = self.run_profile(None, "--transport", "quic", host_logs=([
            host("capture", "event=board_capture_statistics request_id=8 transport=wifi_quic offered=99999"),
            host("voice", "event=runtime_started run_id=run-1"),
            host("capture", "request_id=8 capture started from the board (Opus uplink) transport=wifi_quic"),
            host("asr", "preview replaced; request_id=8 preview_decode_ms=41 preview_wait_after_release_ms=7"),
        ], [
            host("capture", "event=board_capture_statistics request_id=8 capture_id=14 received=16 "
                 "first_pcm_arrival_ms=33 host_ring_peak_samples=480"),
            host("asr", "event=board_asr_timing request_id=8 timing_origin=mic_started release_ms=500 "
                 "final_ms=620 host_pcm_samples=5120 asr_pcm_samples=4800"),
            host("voice", "event=editor_input_timing request_id=8 release_to_delivery_ms=130.5 "
                 "release_to_completion_ms=141 outcome=delivered"),
            host("voice", "event=voice_result request_id=8 private text here"),
        ]))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("Skipped 1 host records", result.stdout)
        self.assertNotIn("99999", result.stdout)
        self.assertNotIn("private text", result.stdout)
        self.assertIn("first_pcm_arrival_ms n=1 p50=33", result.stdout)
        self.assertIn("release_to_final_ms n=1 p50=120", result.stdout)
        self.assertIn("release_to_delivery_ms n=1 p50=130.5", result.stdout)
        self.assertIn("preview_wait_after_release_ms n=1 p50=7", result.stdout)

    def test_reports_last_link_snapshot_within_each_runtime(self) -> None:
        result = self.run_profile(None, host_logs=([
            host("voice", "event=runtime_started run_id=run-1"),
            host("net", "event=board_link_telemetry transport=wifi_quic tx_submit_total=14 "
                 "quic_tx_datagrams_acked_total=12 quic_tx_datagrams_lost_total=2"),
            host("net", "event=board_link_telemetry transport=wifi_quic tx_submit_total=24 "
                 "quic_tx_datagrams_acked_total=22 quic_tx_datagrams_lost_total=2"),
            host("voice", "event=runtime_started run_id=run-2"),
            host("net", "event=board_link_telemetry transport=wifi_quic tx_submit_total=10 "
                 "quic_tx_datagrams_acked_total=8 quic_tx_datagrams_lost_total=1"),
        ],))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("last logged cumulative snapshot of 2 runtimes", result.stdout)
        self.assertIn("tx_submit_total=34  quic_tx_datagrams_acked_total=30  quic_tx_datagrams_lost_total=3", result.stdout)

    def test_reports_task_load_stack_and_hotspots_in_different_sections(self) -> None:
        result = self.run_profile([
            "I (100) bridge: task_runtime: window_us=10000 snapshot_us=14 cores=2 mic_us=3000 "
            "opus_tx_us=1700 idle0_us=5400 idle1_us=6000 quic_present=0 voice_quic_us=0 mic_stack_min_bytes=510",
            "I (110) bridge: task_runtime: window_us=10000 snapshot_us=16 cores=2 mic_us=4000 "
            "opus_tx_us=2500 idle0_us=4600 idle1_us=5100 quic_present=1 voice_quic_us=1000 mic_stack_min_bytes=470",
            "I (105) bridge: hotspot_profile: uptime_us=700 stage=opus_decode elapsed_us=280",
            "I (105) bridge: hotspot_profile: uptime_us=800 stage=board_audio_write elapsed_us=900",
            "I (105) bridge: hotspot_profile: uptime_us=900 stage=opus_decode_48k elapsed_us=520",
            "I (105) bridge: hotspot_profile: uptime_us=1000 stage=board_audio_write_48k elapsed_us=650",
            "I (105) bridge: hotspot_profile_stats: stride=8 dropped=3",
            "I (110) voice_quic: quic_telemetry: epoch=1 session=2 final=0 srtt_us=5300 "
            "audio_accepted=50 audio_socket_sent=49 audio_acked=47 audio_loss_events=2 tx_queue_reject=1 "
            "tx_queue_lock_busy=1 tx_queue_ring_reject=0 tx_queue_wait_total_ms=164 tx_queue_wait_max_ms=17 rx_control_reject=2",
            "I (121) voice_quic: quic_telemetry: epoch=1 session=2 final=0 srtt_us=5400 "
            "audio_accepted=0 tx_queue_wait_total_ms=0 tx_queue_wait_max_ms=0",
            "I (110) down_rx=10 spk_err=0 tts_decoded_frames=10 tts_48k_frames=6",
            "I (120) bridge: telemetry: ble_tx_drop=2 ble_rx_drop=3 ble_tx_admission_drop=4 ble_tx_retry=5",
            "I (130) bridge: telemetry: ble_tx_drop=1 ble_rx_drop=0 ble_tx_admission_drop=3 ble_tx_retry=6",
        ])
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("Watch audio counters (3 logged windows, boot-wide)", result.stdout)
        self.assertIn("tts_decoded_frames=10  tts_48k_frames=6", result.stdout)
        self.assertIn("ble_tx_drop=3  ble_rx_drop=3  ble_tx_admission_drop=7  ble_tx_retry=11", result.stdout)
        self.assertIn("audio_accepted=50  audio_socket_sent=49  audio_acked=47  audio_loss_events=2", result.stdout)
        self.assertIn("rx_control_reject=2", result.stdout)
        self.assertIn("tx_queue_lock_busy=1", result.stdout)
        self.assertIn("tx_queue_wait_window_mean_ms n=1 p50=3.28", result.stdout)
        self.assertIn("tx_queue_wait_max_ms n=1 p50=17", result.stdout)
        self.assertIn("FreeRTOS task runtime (2 windows, percentages of one core)", result.stdout)
        self.assertIn("mic_stack_min_bytes=470", result.stdout)
        self.assertIn("mic_core_pct n=2 p50=30 p95=- min=30 max=40", result.stdout)
        self.assertIn("voice_quic_core_pct n=1 p50=10", result.stdout)
        self.assertIn("Opus decode (us) n=1 p50=280", result.stdout)
        self.assertIn("Board audio write (us) n=1 p50=900", result.stdout)
        self.assertIn("48 kHz Opus decode (us) n=1 p50=520", result.stdout)
        self.assertIn("48 kHz board audio write (us) n=1 p50=650", result.stdout)
        self.assertIn("Cumulative hotspot profile queue drops 3", result.stdout)

    def test_reports_quic_discovery_without_the_hostname(self) -> None:
        lines = [
            "\x1b[32mI (100) voice_quic: QUIC server private.local resolved by DNS-SD instance in 27 ms\x1b[0m",
            "I (1300) voice_quic: QUIC server private.local resolved by hostname in 1120 ms",
            "W (5600) voice_quic: mDNS lookup for private.local failed in 4300 ms: ESP_ERR_NOT_FOUND",
        ]
        result = self.run_profile(lines, "--transport", "quic")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("Watch QUIC mDNS discovery (before handshake)", result.stdout)
        self.assertIn("DNS-SD instance (ms) n=1 p50=27", result.stdout)
        self.assertIn("hostname (ms) n=1 p50=1120", result.stdout)
        self.assertIn("failed (ms) n=1 p50=4300", result.stdout)
        self.assertNotIn("private.local", result.stdout)
        self.assertNotIn("mDNS discovery", self.run_profile(lines, "--transport", "udp").stdout)
        self.assertNotIn("mDNS discovery", self.run_profile(lines, "--capture", "1").stdout)

    def test_reports_pcm_staging_and_separate_quic_processing_and_waits(self) -> None:
        result = self.run_profile([
            frame(transport="quic", sample=8, prequeue_us=31)
            + " pcm_path=direct pcm_stage_copy_us=0 pcm_vad_copy_us=0 pcm_ring_copy_us=12",
            frame(transport="quic", sample=16, prequeue_us=120)
            + " pcm_path=buffered pcm_stage_copy_us=28 pcm_vad_copy_us=13 pcm_ring_copy_us=15",
            "I (710) bridge: capture source: id=1 transport=quic auto_direct_frames=45",
            "I (720) bridge: capture uplink: id=1 transport=quic queue_late_frames=3 work_late_frames=1 "
            "queue_peak_us=31800 work_peak_us=28000",
            "I (725) voice_quic: quic_connect: epoch=1 session=1 phase=handshake outcome=ok elapsed_us=41800",
            "W (736) voice_quic: quic_connect: epoch=2 session=2 phase=auth outcome=failed elapsed_us=360000",
            "I (750) voice_quic: quic_hotspot: epoch=2 session=2 window_us=5000000 final=0 stride=8 "
            "select_samples=4 select_wait_total_us=10000 select_wait_max_us=6000 "
            "rx_samples=2 rx_parse_total_us=140 rx_parse_max_us=80 tx_samples=0 tx_build_total_us=0 tx_build_max_us=0",
        ], "--transport", "quic")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("QUIC PCM staging (direct", result.stdout)
        self.assertIn("pcm_stage_copy_us n=1 p50=0", result.stdout)
        self.assertIn("pcm_ring_copy_us n=1 p50=12", result.stdout)
        self.assertIn("QUIC PCM staging (buffered", result.stdout)
        self.assertIn("pcm_stage_copy_us n=1 p50=28", result.stdout)
        self.assertIn("pcm_vad_copy_us n=1 p50=13", result.stdout)
        self.assertIn("pcm_ring_copy_us n=1 p50=15", result.stdout)
        self.assertIn("auto_direct_frames=45", result.stdout)
        self.assertIn("queue_late_frames=3", result.stdout)
        self.assertIn("work_late_frames=1", result.stdout)
        self.assertIn("queue_peak_us n=1 p50=31800", result.stdout)
        self.assertIn("work_peak_us n=1 p50=28000", result.stdout)
        self.assertIn("handshake_ok_us n=1 p50=41800", result.stdout)
        self.assertIn("auth_failed_us n=1 p50=360000", result.stdout)
        self.assertIn("select_samples=4  rx_samples=2", result.stdout)
        self.assertIn("select_wait_window_mean_us n=1 p50=2500", result.stdout)
        self.assertIn("rx_parse_window_mean_us n=1 p50=70", result.stdout)
        self.assertNotIn("tx_build_max_us", result.stdout)

    def test_reports_boot_identity_and_system_fault_counts(self) -> None:
        lines = [
            "I (420) app_init: ELF file SHA256: 89abcdeff012...",
            "I (424) app_init: ESP-IDF: v6.1.1-dirty",
            "E (887) task_wdt: Task watchdog got triggered. Some tasks did not reset it in time:",
            "E (889) task_wdt: private_task_name",
            "Guru Meditation Error: Core 0 panic'ed",
            "Brownout detector was triggered",
            "assert failed: private detail",
        ]
        result = self.run_profile(lines)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("elf_sha256_prefix=89abcdeff012  esp_idf=v6.1.1-dirty", result.stdout)
        self.assertIn("watchdog_triggers=1  panics=1  brownouts=1  assertions=1", result.stdout)
        self.assertNotIn("private", result.stdout)
        reboot = self.run_profile([*lines, lines[0]])
        self.assertEqual(reboot.returncode, 2)
        self.assertIn("one boot per log", reboot.stderr)

    def test_reports_runtime_identity_and_capture_scoped_diagnostics(self) -> None:
        signature = "a" * 64
        result = self.run_profile([
            "I (40) bridge: telemetry: rssi=0 ch=0 psram=2400K read_gap_peak=0ms",
            "I (140) bridge: telemetry: rssi=-61 ch=1 psram=2300K read_gap_peak=20ms mic_gain=30dB vol=70",
            "I (150) voice_quic: quic_capture: epoch=2 session=3 id=7",
            "I (160) voice_quic: quic_capture: epoch=2 session=4 id=8",
        ], "--host-run", "721-42", "--capture", "7", "--transport", "quic", host_logs=([
            host("voice", f"event=voice_startup pid=721 executable_sha256={signature} config_source=executable_default"),
            host("voice", "event=runtime_started run_id=721-42"),
            host("net", "event=quic_listener result=ready stage=bind"),
            host("net", "event=quic_mdns result=registered interface_index=1 status=0"),
            host("capture", "event=board_capture_statistics request_id=9 transport=wifi_quic capture_id=7 "
                 "offered=1921 longest_opus_gap_frames=36"),
            host("capture", "event=board_capture_statistics request_id=9 transport=wifi_quic capture_id=8 offered=291"),
            host("asr", "event=quic_archive_final request_id=9 capture_id=7 outcome=invalid archive_reason=frame_limit "
                 "archive_limit_frames=1800 recovered_vad_ms=-1"),
            host("asr", "preview request_id=9 preview_decode_ms=80 first_nonempty_preview_ms=140 "
                 "preview_timing_origin=mic_started"),
            host("asr", "preview request_id=9 preview_decode_ms=60 first_nonempty_preview_ms=140 "
                 "preview_timing_origin=mic_started"),
        ],))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(f"executable_sha256={signature} config_source=executable_default", result.stdout)
        self.assertIn("quic_listener_ready=1  quic_mdns_registered=1", result.stdout)
        self.assertIn("capture=7 epoch=2 session=3", result.stdout)
        self.assertNotIn("capture=8 epoch=2 session=4", result.stdout)
        self.assertIn("rssi n=1 p50=-61", result.stdout)
        self.assertIn("read_gap_peak_ms n=2", result.stdout)
        self.assertIn("offered=1921", result.stdout)
        self.assertIn("Skipped 1 host records with conflicting capture IDs", result.stdout)
        self.assertIn("longest_opus_gap_frames n=1 p50=36", result.stdout)
        self.assertIn("first_nonempty_preview_ms n=1 p50=140", result.stdout)
        self.assertIn("archive_reason_frame_limit=1", result.stdout)
        self.assertIn("archive_limit_frames n=1 p50=1800", result.stdout)
        self.assertNotIn("recovered_vad_ms", result.stdout)

    def test_reports_sampled_vad_windows_and_preserves_capture_filters(self) -> None:
        lines = [
            vad_profile(phase="auto", capture=7),
            vad_profile(phase="auto", capture=7, left_rms_dbfs=-56.2, left_peak_dbfs=-22,
                        max_run=2, vad_samples=5, vad_total_us=300, vad_max_us=75, dropped=2),
            vad_profile(phase="manual", gain=24, capture=8),
            vad_profile(transport="ble", phase="auto", gain=18, capture=7),
            vad_profile(dropped=3),
        ]
        result = self.run_profile(lines, "--transport", "quic", "--capture", "7")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("Watch QUIC VAD profile phase=auto gain_db=30 vad_mode=1 (2 windows", result.stdout)
        self.assertIn("frames=500  classified=480  speech=30  onsets=2", result.stdout)
        self.assertIn("max_run=5", result.stdout)
        self.assertIn("left_rms_dbfs windows=2 min=-56.2 max=-44.3", result.stdout)
        self.assertIn("left_peak_dbfs windows=2 max=-12", result.stdout)
        self.assertIn("vad_elapsed_us samples=30 mean=110 max=170", result.stdout)
        self.assertIn("Cumulative VAD diagnostic windows dropped 3 (boot-wide)", result.stdout)
        self.assertNotIn("p95=", result.stdout)
        self.assertNotIn("phase=idle", result.stdout)
        self.assertNotIn("phase=manual", result.stdout)
        self.assertNotIn("Watch BLE", result.stdout)
        all_profiles = self.run_profile(lines)
        self.assertEqual(all_profiles.returncode, 0, all_profiles.stderr)
        self.assertIn("Watch BLE VAD profile phase=auto gain_db=18", all_profiles.stdout)
        self.assertIn("Watch QUIC VAD profile phase=manual gain_db=24", all_profiles.stdout)
        self.assertIn("Watch QUIC VAD profile phase=idle gain_db=30", all_profiles.stdout)
        self.assertEqual(all_profiles.stdout.count("Cumulative VAD diagnostic windows dropped"), 1)

    def test_unsampled_vad_window_does_not_report_placeholder_measurements(self) -> None:
        result = self.run_profile([
            vad_profile(level_frames=0, pcm_samples=0, vad_samples=0, left_rms_dbfs=-200,
                        right_rms_dbfs=-200, mono_rms_dbfs=-200),
            vad_profile(phase="private-message", dropped=55),
        ], "--capture", "0")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("Watch QUIC VAD profile phase=idle gain_db=30 vad_mode=1 (1 windows", result.stdout)
        self.assertIn("level_frames=0  pcm_samples=0", result.stdout)
        self.assertNotIn("_dbfs", result.stdout)
        self.assertNotIn("vad_elapsed_us", result.stdout)
        self.assertNotIn("private-message", result.stdout)
        self.assertNotIn("dropped 55", result.stdout)

    def test_reports_quiet_and_speech_levels_only_for_sampled_votes(self) -> None:
        result = self.run_profile([
            vad_profile(quiet_level_frames=18, quiet_mono_rms_dbfs=-51.2,
                        speech_level_frames=0, speech_mono_rms_dbfs=-200),
            vad_profile(quiet_level_frames=0, quiet_mono_rms_dbfs=-200,
                        speech_level_frames=3, speech_mono_rms_dbfs=-42.8),
            vad_profile(),
        ])
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("quiet_level_frames=18  speech_level_frames=3", result.stdout)
        self.assertIn("quiet_mono_rms_dbfs windows=1 min=-51.2 max=-51.2", result.stdout)
        self.assertIn("speech_mono_rms_dbfs windows=1 min=-42.8 max=-42.8", result.stdout)
        self.assertNotIn("-200", result.stdout)

    def test_vad_modes_are_reported_separately_and_require_board_log_tag(self) -> None:
        result = self.run_profile([
            vad_profile(mode=1),
            vad_profile(mode=2),
            vad_profile(mode=None),
            vad_profile(mode=1, dropped=99).replace("bridge:", "other:", 1),
        ])
        self.assertEqual(result.returncode, 0, result.stderr)
        for mode in ("1", "2", "unknown"):
            self.assertIn(f"phase=idle gain_db=30 vad_mode={mode} (1 windows", result.stdout)
        self.assertNotIn("dropped 99", result.stdout)

    def test_reports_mid_boot_identity_and_scheduler_runtime(self) -> None:
        elf = "8" * 64
        sample = (f"I (1500) bridge: task_runtime: window_us=10000 cores=2 elf_sha256={elf} idf=v6.1.1 "
                  "wifi_us=1000 tcpip_us=200 mdns_us=-1 lvgl_us=400 lcd_send_us=300")
        result = self.run_profile([
            "I (420) app_init: ELF file SHA256: 888888888888...",
            "I (424) app_init: ESP-IDF: v6.1.1",
            sample,
        ])
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(f"elf_sha256={elf}", result.stdout)
        self.assertNotIn("elf_sha256_prefix", result.stdout)
        for task, expected in (("wifi", 10), ("tcpip", 2), ("lvgl", 4), ("lcd_send", 3)):
            self.assertIn(f"{task}_core_pct n=1 p50={expected}", result.stdout)
        self.assertNotIn("mdns_core_pct", result.stdout)
        self.assertEqual(self.run_profile([sample, sample]).returncode, 0)
        changed = self.run_profile([sample, sample.replace(elf, "9" * 64)])
        self.assertEqual(changed.returncode, 2)
        self.assertIn("firmware ELF changed", changed.stderr)


if __name__ == "__main__":
    unittest.main()
