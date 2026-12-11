"""Aggregate numeric Voice telemetry without copying captured text to the report."""

from __future__ import annotations

from codecs import BOM_UTF16_BE, BOM_UTF16_LE
from collections import Counter, defaultdict
from dataclasses import dataclass, field
from io import TextIOWrapper
import math
from pathlib import Path
import re


TRANSPORTS = ("ble", "udp", "quic", "none")
HOST_TRANSPORTS = {"ble_relay": "ble", "wifi_udp": "udp", "wifi_quic": "quic"}
ANSI_COLOR = re.compile(r"\x1b\[[0-9;]*m")
HOST_LOG = re.compile(r"^\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\.\d+ \[[a-z]+\] \[thread \d+\] \[([a-z]+)\] (.*)")
HOST_CAPTURE_START = "capture started from the board"
HOST_EVENT_PREFIXES = tuple(f"event={event} " for event in (
    "board_capture_statistics", "board_asr_timing", "editor_input_timing", "board_playback_pcm", "board_link_telemetry",
    "quic_capture_finish", "quic_archive_final", "board_capture_statistics_unavailable", "archive_asr_window",
    "quic_listener", "quic_mdns",
))
HOST_LINK_COUNTERS = (
    "tx_submit_total", "tx_send_error_total", "playback_pacing_resets_total", "rx_decode_error_total",
    "quic_rx_audio_queue_drops_total", "quic_tx_datagrams_acked_total",
    "quic_tx_datagrams_lost_total", "quic_tx_datagrams_canceled_total",
)
HOST_COUNTERS = (
    "end_report", "offered", "received", "missing", "fec_decode_output", "plc_concealed",
    "unrecovered", "decode_errors", "dma_overflows", "retransmitted", "repair_requests", "reorder_timeouts",
    "pcm16_incomplete_frames", "fec_decode_attempts", "fec_decode_us", "plc_decode_attempts", "plc_decode_us",
)
WATCH_COUNTERS = {
    "capture source:": ("i2s_err", "rx_state_err", "vad_overwritten", "tail_trimmed", "ring_drop", "drain_dropped",
                        "auto_direct_frames", "wifi_catchup", "catchup_pressure", "catchup_budget", "catchup_interval",
                        "catchup_worker_busy"),
    "capture uplink:": ("offered", "encoded", "sent", "send_err", "encode_err", "tx_lock_timeout",
                        "stale_send_drop", "dma_ovf", "udp_retries", "udp_recovered", "pcm16_parts_sent",
                        "opus_weak_link_frames", "queue_late_frames", "work_late_frames"),
    "capture wiener:": ("applied", "budget_bypass", "measured_frames", "pressure_frames", "estimate_deferred_frames",
                        "learnable", "estimate_updates", "estimate_reused", "guarded", "context_resets",
                        "low_level", "high_level", "imbalance", "crest", "group_energy", "coherence", "clipped",
                        "learn_low_level", "learn_high_level", "learn_imbalance", "learn_crest", "learn_group_energy",
                        "learn_coherence", "learn_clipped"),
    "capture slow:": ("count",),
    "capture report:": ("offered", "attempts", "queued"),
    "capture repair:": ("requested", "checked", "sent", "cache_miss", "send_err"),
    "capture archive:": ("frames", "bytes"),
}
WATCH_CAPTURE_SAMPLES = {
    "capture uplink:": ("first_send_ms", "first_live_send_ms", "first_live_age_ms", "queue_peak_us", "work_peak_us"),
    "capture source:": ("backlog_peak_frames", "endpoint_silence_ms"),
    "capture wiener:": ("peak_us", "active_peak_us"),
    "capture slow:": ("work_us", "queue_us", "wiener_us", "conversion_us", "lock_us", "encode_us", "post_encode_us"),
    "capture repair:": ("elapsed_ms",),
    "capture archive:": ("prepare_us",),
}
WIENER_LEVEL_SAMPLES = ("input_dbfs", "output_dbfs", "attenuation_db")
WATCH_WINDOW_COUNTERS = (
    "mic_ring_drop", "rx_dma_ovf", "down_rx", "not_ready", "tts_off", "capture_block", "invalid",
    "rebuffer", "down_drop", "spk_err", "dec_err", "tts_decoded_frames", "tts_48k_frames",
    "ble_tx_drop", "ble_rx_drop", "ble_tx_admission_drop", "ble_tx_retry",
    "encode_late", "work_late", "wifi_catchup", "enc_err", "send_err",
)
WATCH_CAPTURE_PEAK_SNAPSHOTS = ("queue_peak", "lock_peak", "encode_peak", "work_peak")
QUIC_COUNTERS = (
    "audio_accepted", "audio_socket_sent", "audio_acked", "audio_loss_events", "tx_queue_reject",
    "tx_queue_lock_busy", "tx_queue_ring_reject",
    "tx_expired", "tx_local_drop", "tx_closed", "rx_queue_drop", "rx_control_reject", "socket_retries", "socket_drops",
    "socket_recovered", "socket_retry_expired",
)
QUIC_CONNECT_PHASES = ("endpoint", "mdns_config", "mdns_srv", "mdns_txt", "mdns_a", "mdns_browse", "udp_open", "udp_connect",
                       "udp_local", "tls_setup", "quic_setup", "handshake", "auth")
QUIC_HOTSPOTS = (("select", "select_wait"), ("rx", "rx_parse"), ("tx", "tx_build"))
MDNS_LOOKUP = re.compile(
    r"^[IW] \(\d+\) voice_quic: (?:"
    r"QUIC server \S+ resolved by (?P<method>DNS-SD instance|hostname|DNS-SD browse)|"
    r"mDNS lookup for \S+ failed) in (?P<elapsed>\d+) ms\b"
)
WATCH_BUILD = re.compile(r"^I \(\d+\) app_init: +(ELF file SHA256|ESP-IDF): +(\S+)")
WATCH_VAD_PROFILE = re.compile(r"^I \(\d+\) bridge: vad_profile: (.*)")
WATCH_BUILD_FIELDS = {
    "ELF file SHA256": ("elf_sha256_prefix", re.compile(r"[a-fA-F0-9]{8,64}(?:\.\.\.)?")),
    "ESP-IDF": ("esp_idf", re.compile(r"v?\d+\.\d+(?:\.\d+)?(?:[-+._a-zA-Z0-9]*)")),
}
WATCH_FAULTS = {
    "watchdog_triggers": re.compile(r"^E \(\d+\) task_wdt: Task watchdog got triggered"),
    "panics": re.compile(r"^Guru Meditation Error:"),
    "brownouts": re.compile(r"^Brownout detector was triggered"),
    "assertions": re.compile(r"^assert failed:"),
    "stack_overflows": re.compile(r"^\*\*\*ERROR\*\*\* A stack overflow in task "),
}
TASKS = ("mic", "opus_tx", "opus_spk", "voice_net", "voice_quic", "voice_stats", "wifi", "tcpip", "mdns", "lvgl", "lcd_send",
         "idle0", "idle1")
HOTSPOTS = {
    "opus_decode": "Opus decode",
    "board_audio_write": "Board audio write",
    "opus_decode_48k": "48 kHz Opus decode",
    "board_audio_write_48k": "48 kHz board audio write",
}
VAD_PROFILE_PHASES = ("idle", "auto", "manual")
VAD_PROFILE_COUNTERS = ("window_ms", "frames", "classified", "speech", "onsets", "host_wait", "speaker_guard",
                        "level_frames", "pcm_samples", "left_rail", "right_rail")
VAD_PROFILE_RMS = ("left_rms_dbfs", "right_rms_dbfs", "mono_rms_dbfs")
VAD_PROFILE_PEAK = ("left_peak_dbfs", "right_peak_dbfs")
VAD_PROFILE_VOTE_LEVELS = (("quiet_level_frames", "quiet_mono_rms_dbfs"),
                           ("speech_level_frames", "speech_mono_rms_dbfs"))


def log_lines(log: Path):
    with log.open("rb") as raw:
        encoding = "utf-16" if raw.peek(2).startswith((BOM_UTF16_LE, BOM_UTF16_BE)) else "utf-8-sig"
        yield from TextIOWrapper(raw, encoding=encoding, errors="replace")


def read_fields(body: str) -> dict[str, str]:
    return dict(part.split("=", 1) for part in ANSI_COLOR.sub("", body).split() if "=" in part)


def percentile(ordered: list[int | float], percent: int) -> int | float:
    return ordered[(len(ordered) * percent + 99) // 100 - 1]


def nonnegative_int(value: str | None) -> int | None:
    try:
        number = int(value) if value is not None else -1
    except ValueError:
        return None
    return number if number >= 0 else None


@dataclass
class Summary:
    rows: int = 0
    totals: Counter[str] = field(default_factory=Counter)
    samples: dict[str, list[float]] = field(default_factory=lambda: defaultdict(list))

    def sum_fields(self, fields: dict[str, str], names: tuple[str, ...]) -> None:
        for name in names:
            value = nonnegative_int(fields.get(name))
            if value is not None:
                self.totals[name] += value

    def sample_fields(self, fields: dict[str, str], names: tuple[str, ...], *, allow_negative: bool = False) -> None:
        for name in names:
            try:
                number = float(fields.get(name, "nan"))
            except ValueError:
                continue
            if math.isfinite(number) and (allow_negative or number >= 0):
                self.samples[name].append(number)

    def show(self, label: str) -> bool:
        if not self.rows and not self.totals and not self.samples:
            return False
        print(label)
        if self.totals:
            print("  " + "  ".join(f"{key}={value}" for key, value in self.totals.items()))
        for name, values in self.samples.items():
            values = sorted(values)
            p95 = f"{percentile(values, 95):g}" if len(values) >= 20 else "-"
            print(f"  {name} n={len(values)} p50={percentile(values, 50):g} p95={p95} "
                  f"min={values[0]:g} max={values[-1]:g}")
        return True


class VadProfile(Summary):
    def add(self, fields: dict[str, str]) -> None:
        self.rows += 1
        self.sum_fields(fields, VAD_PROFILE_COUNTERS)
        self.sample_fields(fields, ("max_run",))
        level_fields = ()
        if nonnegative_int(fields.get("level_frames")) and nonnegative_int(fields.get("pcm_samples")):
            level_fields = VAD_PROFILE_RMS + VAD_PROFILE_PEAK
        for count, rms in VAD_PROFILE_VOTE_LEVELS:
            self.sum_fields(fields, (count,))
            if nonnegative_int(fields.get(count)):
                level_fields += (rms,)
        for name in level_fields:
            try:
                value = float(fields.get(name, "nan"))
            except ValueError:
                continue
            if math.isfinite(value) and value <= 0:
                self.samples[name].append(value)
        if nonnegative_int(fields.get("vad_samples")) and nonnegative_int(fields.get("vad_total_us")) is not None:
            self.sum_fields(fields, ("vad_samples", "vad_total_us"))
            self.sample_fields(fields, ("vad_max_us",))

    def show(self, label: str) -> bool:
        if not self.rows:
            return False
        print(label)
        totals = dict(self.totals)
        if maxima := self.samples.get("max_run"):
            totals["max_run"] = int(max(maxima))
        if totals:
            print("  " + "  ".join(f"{key}={value}" for key, value in totals.items()))
        for name in VAD_PROFILE_RMS + tuple(rms for _, rms in VAD_PROFILE_VOTE_LEVELS):
            if values := self.samples.get(name):
                print(f"  {name} windows={len(values)} min={min(values):g} max={max(values):g}")
        for name in VAD_PROFILE_PEAK:
            if values := self.samples.get(name):
                print(f"  {name} windows={len(values)} max={max(values):g}")
        if count := self.totals["vad_samples"]:
            maximum = self.samples.get("vad_max_us")
            max_text = f" max={max(maximum):g}" if maximum else ""
            print(f"  vad_elapsed_us samples={count} mean={self.totals['vad_total_us'] / count:g}{max_text}")
        return True


class WatchTelemetry:
    def __init__(self, transport: str | None, capture: int | None):
        self.transport = transport
        self.capture = capture
        self.captures = defaultdict(Summary)
        self.quic = Summary()
        self.quic_connect = Summary()
        self.quic_capture_links: set[tuple[int, int, int]] = set()
        self.quic_hotspots = Summary()
        self.quic_archive = Summary()
        self.mdns = Summary()
        self.runtime = Summary()
        self.windows = Summary()
        self.hotspots = Summary()
        self.fir_benchmark: dict[str, str] | None = None
        self.hotspot_stride: int | None = None
        self.hotspot_drops: int | None = None
        self.vad_profile = defaultdict(VadProfile)
        self.vad_profile_drops: int | None = None
        self.build: dict[str, str] = {}
        self.faults: Counter[str] = Counter()

    def read(self, line: str) -> None:
        line = ANSI_COLOR.sub("", line).strip()
        build = WATCH_BUILD.match(line)
        if build:
            name, pattern = WATCH_BUILD_FIELDS[build[1]]
            if pattern.fullmatch(build[2]):
                if name in self.build or "elf_sha256" in self.build:
                    raise ValueError("another firmware boot in the serial log; use one boot per log")
                self.build[name] = build[2].removesuffix("...")
            return

        for name, pattern in WATCH_FAULTS.items():
            if pattern.match(line):
                self.faults[name] += 1
                return

        _, fir, body = line.partition("bridge: fir_ab:")
        if fir:
            if self.fir_benchmark is not None:
                raise ValueError("another FIR benchmark in the serial log; use one boot per log")
            self.fir_benchmark = read_fields(body)
            return

        vad_profile = WATCH_VAD_PROFILE.match(line)
        if vad_profile:
            fields = read_fields(vad_profile[1])
            transport, phase = fields.get("transport"), fields.get("phase")
            gain = nonnegative_int(fields.get("gain_db"))
            capture = nonnegative_int(fields.get("capture"))
            mode = nonnegative_int(fields.get("vad_mode"))
            if (transport in TRANSPORTS and phase in VAD_PROFILE_PHASES and gain is not None and capture is not None
                    and (mode is not None or "vad_mode" not in fields)
                    and nonnegative_int(fields.get("window_ms")) is not None
                    and nonnegative_int(fields.get("frames")) is not None):
                drops = nonnegative_int(fields.get("dropped"))
                if drops is not None:
                    self.vad_profile_drops = max(self.vad_profile_drops or 0, drops)
                if (self.transport in (None, transport) and self.capture in (None, capture)
                        and (phase != "idle" or self.capture in (None, 0))):
                    mode_label = "unknown" if mode is None else str(mode)
                    self.vad_profile[transport, phase, gain, mode_label].add(fields)
            return

        _, found, body = line.partition("voice_quic: quic_capture:")
        if found and self.transport in (None, "quic"):
            fields = read_fields(body)
            capture, epoch, session = (nonnegative_int(fields.get(name)) for name in ("id", "epoch", "session"))
            if capture is not None and epoch is not None and session is not None and self.capture in (None, capture):
                self.quic_capture_links.add((capture, epoch, session))
            return

        if self.transport in (None, "quic") and self.capture is None and "voice_quic: " in line:
            _, found, body = line.partition("voice_quic: quic_archive:")
            if found:
                fields = read_fields(body)
                self.quic_archive.rows += 1
                self.quic_archive.sum_fields(fields, ("bytes", "sent", "acked"))
                self.quic_archive.sample_fields(fields, ("elapsed_ms",))
                if fields.get("state") in ("acked", "timeout", "interrupted", "disconnected"):
                    self.quic_archive.totals[fields["state"] + "_streams"] += 1
                return
            lookup = MDNS_LOOKUP.match(line)
            if lookup:
                method = lookup["method"] or "failed"
                self.mdns.samples[f"{method} (ms)"].append(int(lookup["elapsed"]))
                return

            _, found, body = line.partition("voice_quic: quic_connect:")
            if found:
                fields = read_fields(body)
                phase, outcome = fields.get("phase"), fields.get("outcome")
                elapsed = nonnegative_int(fields.get("elapsed_us"))
                if phase in QUIC_CONNECT_PHASES and outcome in ("ok", "failed", "cancelled") and elapsed is not None:
                    self.quic_connect.samples[f"{phase}_{outcome}_us"].append(elapsed)
                return

            _, found, body = line.partition("voice_quic: quic_hotspot:")
            if found:
                fields = read_fields(body)
                self.quic_hotspots.rows += 1
                for prefix, stage in QUIC_HOTSPOTS:
                    count = nonnegative_int(fields.get(f"{prefix}_samples"))
                    total = nonnegative_int(fields.get(f"{stage}_total_us"))
                    if count and total is not None:
                        self.quic_hotspots.totals[f"{prefix}_samples"] += count
                        self.quic_hotspots.samples[f"{stage}_window_mean_us"].append(total / count)
                        self.quic_hotspots.sample_fields(fields, (f"{stage}_max_us",))
                return

        for marker, names in WATCH_COUNTERS.items():
            _, found, body = line.partition(marker)
            if found:
                fields = read_fields(body)
                transport = fields.get("transport")
                capture = nonnegative_int(fields.get("id"))
                if (transport in TRANSPORTS and capture is not None and self.transport in (None, transport)
                        and self.capture in (None, capture)):
                    summary = self.captures[marker, transport]
                    summary.rows += 1
                    summary.sum_fields(fields, names)
                    summary.sample_fields(fields, WATCH_CAPTURE_SAMPLES.get(marker, ()))
                    if marker == "capture archive:" and fields.get("state") in ("queued", "unavailable"):
                        summary.totals[fields["state"]] += 1
                    if marker == "capture uplink:":
                        count = nonnegative_int(fields.get("opus_resample_frames"))
                        total = nonnegative_int(fields.get("opus_resample_total_us"))
                        if count and total is not None:
                            summary.totals["opus_resample_frames"] += count
                            summary.totals["opus_resample_total_us"] += total
                            summary.sample_fields(fields, ("opus_input_hz", "opus_resample_peak_us"))
                    if marker == "capture wiener:" and nonnegative_int(fields.get("measured_frames")):
                        summary.sample_fields(fields, WIENER_LEVEL_SAMPLES, allow_negative=True)
                    if marker == "capture report:" and fields.get("state") in ("acked", "timeout"):
                        summary.totals[fields["state"]] += 1
                    if marker == "capture repair:" and fields.get("state") in ("done", "stale", "timeout"):
                        summary.totals[fields["state"]] += 1
                return

        _, found, body = line.partition("task_runtime:")
        if found:
            fields = read_fields(body)
            elf = fields.get("elf_sha256", "").lower()
            if re.fullmatch(r"[a-f0-9]{64}", elf):
                prefix = self.build.get("elf_sha256", self.build.get("elf_sha256_prefix", "")).lower()
                if not elf.startswith(prefix):
                    raise ValueError("firmware ELF changed in the serial log; use one boot per log")
                self.build.pop("elf_sha256_prefix", None)
                self.build["elf_sha256"] = elf
            idf = fields.get("idf", "")
            if WATCH_BUILD_FIELDS["ESP-IDF"][1].fullmatch(idf):
                if idf != self.build.get("esp_idf", idf):
                    raise ValueError("ESP-IDF changed in the serial log; use one boot per log")
                self.build["esp_idf"] = idf
            window = nonnegative_int(fields.get("window_us"))
            if window:
                self.runtime.rows += 1
                self.runtime.sample_fields(fields, ("snapshot_us", "stack_scan_us"))
                for task in TASKS:
                    if (task == "voice_quic" and fields.get("quic_present") == "0"
                            or task == "idle1" and fields.get("cores") == "1"):
                        continue
                    elapsed = nonnegative_int(fields.get(f"{task}_us"))
                    if elapsed is not None:
                        self.runtime.samples[f"{task}_core_pct"].append(100 * elapsed / window)
                    minimum = nonnegative_int(fields.get(f"{task}_stack_min_bytes"))
                    if minimum is not None:
                        name = f"{task}_stack_min_bytes"
                        self.runtime.totals[name] = min(self.runtime.totals.get(name, minimum), minimum)
            return

        _, found, body = line.partition("hotspot_profile:")
        if found:
            fields = read_fields(body)
            stage = fields.get("stage", "")
            elapsed = nonnegative_int(fields.get("elapsed_us"))
            if stage in HOTSPOTS and elapsed is not None:
                self.hotspots.samples[f"{HOTSPOTS[stage]} (us)"].append(elapsed)
            return

        _, found, body = line.partition("hotspot_profile_stats:")
        if found:
            fields = read_fields(body)
            self.hotspot_stride = nonnegative_int(fields.get("stride"))
            self.hotspot_drops = nonnegative_int(fields.get("dropped"))
            return

        _, found, body = line.partition("quic_telemetry:")
        if found and self.transport in (None, "quic"):
            fields = read_fields(body)
            self.quic.rows += 1
            self.quic.sum_fields(fields, QUIC_COUNTERS)
            self.quic.sample_fields(fields, ("srtt_us", "rttvar_us", "pto_us", "cwnd_bytes", "in_flight_bytes"))
            accepted = nonnegative_int(fields.get("audio_accepted"))
            queue_wait = nonnegative_int(fields.get("tx_queue_wait_total_ms"))
            if accepted and queue_wait is not None:
                self.quic.samples["tx_queue_wait_window_mean_ms"].append(queue_wait / accepted)
                self.quic.sample_fields(fields, ("tx_queue_wait_max_ms",))

        # Keep compatibility with serial captures that extracted playback counters from telemetry lines.
        _, found, body = line.partition("bridge: telemetry:")
        if not found:
            match = re.match(r"^I \(\d+\) (down_rx=.*)", line)
            body = match[1] if match else ""
        if body:
            fields = read_fields(body)
            self.windows.rows += 1
            self.windows.sum_fields(fields, WATCH_WINDOW_COUNTERS)
            window_samples = {
                "rebuffer_peak_wait_ms": fields.get("rebuffer_peak_wait_ms", fields.get("rebuffer_peak_empty_ms", "")),
                "free_heap_kib": fields.get("heap", "").removesuffix("K"),
                "minimum_heap_kib": fields.get("min", "").removesuffix("K"),
                "largest_dma_block_bytes": fields.get("dma_max", "").removesuffix("B"),
                "cpu_mhz": fields.get("cpu_mhz", ""),
                "encode_last_snapshot_ms": fields.get("encode_last", "").removesuffix("ms"),
                "read_gap_peak_ms": fields.get("read_gap_peak", "").removesuffix("ms"),
                "mic_gain_db": fields.get("mic_gain", "").removesuffix("dB"),
                "speaker_volume": fields.get("vol", ""),
                "free_psram_kib": fields.get("psram", "").removesuffix("K"),
            }
            for peak in WATCH_CAPTURE_PEAK_SNAPSHOTS:
                window_samples[f"capture_{peak}_snapshot_ms"] = fields.get(peak, "").removesuffix("ms")
            self.windows.sample_fields(window_samples, tuple(window_samples))
            if nonnegative_int(fields.get("ch")):
                self.windows.sample_fields(fields, ("ch",))
                self.windows.sample_fields(fields, ("rssi",), allow_negative=True)

    def show(self) -> bool:
        shown = False
        if self.build:
            print("Watch build " + "  ".join(f"{name}={value}" for name, value in self.build.items()))
            shown = True
        if self.faults:
            print("Watch system fault records " + "  ".join(f"{name}={count}" for name, count in self.faults.items()))
            shown = True
        if self.fir_benchmark is not None:
            fields = self.fir_benchmark
            frames = nonnegative_int(fields.get("frames_per_batch"))
            pairs = nonnegative_int(fields.get("pairs"))
            mismatched = nonnegative_int(fields.get("mismatched_pairs"))
            dot_mismatches = nonnegative_int(fields.get("dot_mismatches", "0"))
            if fields.get("result") == "alloc_failed":
                print("Watch FIR benchmark skipped (scratch allocation failed)")
            elif frames and pairs and dot_mismatches is not None and mismatched is not None and mismatched <= pairs:
                summaries = {
                    name: [nonnegative_int(fields.get(f"{name}_{stat}_us")) for stat in ("min", "p50", "max")]
                    for name in ("scalar", "simd")
                }
                for values in summaries.values():
                    if any(value is None for value in values) or values != sorted(values):
                        raise ValueError("invalid FIR benchmark timings")
                parity = "FAIL" if mismatched or dot_mismatches else "PASS"
                dot_detail = f" dot_mismatches={dot_mismatches}" if "dot_mismatches" in fields else ""
                print(f"Watch startup FIR benchmark pairs={pairs} frames_per_batch={frames} "
                      f"mismatched_pairs={mismatched} pcm_parity={parity}{dot_detail}")
                for name, (minimum, median, maximum) in summaries.items():
                    print(f"  {name}_batch_avg_frame_us p50={median / frames:g} "
                          f"min={minimum / frames:g} max={maximum / frames:g}")
            else:
                raise ValueError("invalid FIR benchmark result")
            shown = True
        for marker in WATCH_COUNTERS:
            for transport in TRANSPORTS:
                summary = self.captures.get((marker, transport))
                if summary:
                    shown |= summary.show(f"Watch {transport.upper()} {marker[:-1]} ({summary.rows} records)")
                    count = summary.totals["opus_resample_frames"]
                    if count and "opus_resample_total_us" in summary.totals:
                        print(f"  opus_resample_us frames={count} mean={summary.totals['opus_resample_total_us'] / count:g}")
        for (transport, phase, gain, mode), vad in sorted(self.vad_profile.items()):
            shown |= vad.show(f"Watch {transport.upper()} VAD profile phase={phase} gain_db={gain} vad_mode={mode} "
                              f"({vad.rows} windows; pre-Wiener stereo PCM24, VAD mono PCM16)")
        if self.vad_profile and self.vad_profile_drops is not None:
            print(f"Cumulative VAD diagnostic windows dropped {self.vad_profile_drops} (boot-wide)")
        shown |= self.windows.show(f"Watch audio counters ({self.windows.rows} logged windows, boot-wide)")
        shown |= self.quic.show(f"Watch QUIC transport ({self.quic.rows} logged windows)")
        shown |= self.quic_archive.show(f"Watch QUIC archive streams ({self.quic_archive.rows} ended)")
        shown |= self.mdns.show("Watch QUIC mDNS discovery (before handshake)")
        shown |= self.quic_connect.show("Watch QUIC connection phases (endpoint includes discovery)")
        if self.quic_capture_links:
            print(f"Watch QUIC capture links ({len(self.quic_capture_links)} local capture/session records)")
            if self.capture is not None:
                for capture, epoch, session in sorted(self.quic_capture_links):
                    print(f"  capture={capture} epoch={epoch} session={session}")
            shown = True
        shown |= self.quic_hotspots.show(f"Watch QUIC sampled elapsed times ({self.quic_hotspots.rows} windows)")
        shown |= self.runtime.show(f"FreeRTOS task runtime ({self.runtime.rows} windows, percentages of one core)")
        shown |= self.hotspots.show("Watch sampled TTS hot paths (elapsed time; audio write can wait for DMA)")
        if self.hotspot_drops is not None:
            stride = f" (sample stride {self.hotspot_stride})" if self.hotspot_stride else ""
            print(f"Cumulative hotspot profile queue drops {self.hotspot_drops}{stride}")
            shown = True
        return shown


@dataclass
class HostCapture:
    transport: str | None = None
    delivery: dict[str, str] = field(default_factory=dict)
    asr: dict[str, str] = field(default_factory=dict)
    editor: dict[str, str] = field(default_factory=dict)
    finish: dict[str, str] = field(default_factory=dict)
    archive: dict[str, str] = field(default_factory=dict)
    preview: Summary = field(default_factory=Summary)
    archive_windows: Summary = field(default_factory=Summary)
    statistics_unavailable: bool = False
    first_nonempty_preview_ms: int | None = None
    capture_id: int | None = None


def show_host(logs: list[Path], selected_transport: str | None, selected_capture: int | None,
              selected_run: str | None = None) -> bool:
    run = None
    unscoped = 0
    captures = defaultdict(HostCapture)
    link_totals = defaultdict(dict)
    startup_by_pid = {}
    host_startups = {}
    host_quic = Summary()
    capture_conflicts = 0
    for log in logs:
        for line in log_lines(log):
            match = HOST_LOG.match(line)
            if not match:
                continue
            category, body = match.groups()
            if body.startswith("event=voice_startup "):
                startup = read_fields(body)
                pid = nonnegative_int(startup.get("pid"))
                signature = startup.get("executable_sha256", "")
                source = startup.get("config_source", "")
                if pid is not None and re.fullmatch(r"[a-f0-9]{64}", signature) and source in ("executable_default", "environment"):
                    startup_by_pid[pid] = signature, source
                continue
            if category == "voice" and body.startswith("event=runtime_started "):
                run = read_fields(body).get("run_id")
                pid = nonnegative_int(run.split("-", 1)[0]) if run else None
                startup = startup_by_pid.pop(pid, None)
                if startup and selected_run in (None, run):
                    host_startups[run] = startup
                continue
            preview = category == "asr" and " preview_decode_ms=" in body
            capture_start = category == "capture" and HOST_CAPTURE_START in body
            if not (preview or capture_start or body.startswith(HOST_EVENT_PREFIXES)):
                continue
            fields = read_fields(body)
            if run is None:
                unscoped += 1
                continue
            if selected_run is not None and run != selected_run:
                continue
            event = fields.get("event")
            if event in ("quic_listener", "quic_mdns") and selected_transport in (None, "quic"):
                result = fields.get("result")
                if result in ("ready", "failed", "registered", "no_address", "construct_failed", "submit_failed", "completion_failed"):
                    host_quic.totals[f"{event}_{result}"] += 1
                continue
            transport = HOST_TRANSPORTS.get(fields.get("transport", ""))
            if transport and event in ("board_link_telemetry", "board_playback_pcm", "board_capture_statistics"):
                for name in HOST_LINK_COUNTERS:
                    value = nonnegative_int(fields.get(name))
                    if value is not None:
                        link_totals[run, transport][name] = value
            request_id = nonnegative_int(fields.get("request_id"))
            if request_id is None or event in ("board_link_telemetry", "board_playback_pcm"):
                continue
            capture = captures[run, request_id]
            capture_id = nonnegative_int(fields.get("capture_id"))
            if capture_id is not None:
                if capture.capture_id is not None and capture.capture_id != capture_id:
                    capture_conflicts += 1
                    continue
                capture.capture_id = capture_id
            if transport:
                capture.transport = transport
            if event == "board_capture_statistics":
                capture.delivery = fields
            elif event == "board_capture_statistics_unavailable":
                capture.statistics_unavailable = True
            elif event == "board_asr_timing":
                capture.asr = fields
            elif event == "editor_input_timing":
                capture.editor = fields
            elif event == "quic_capture_finish":
                capture.finish = fields
            elif event == "quic_archive_final":
                capture.archive = fields
            elif event == "archive_asr_window":
                capture.archive_windows.sample_fields({"archive_window_input_samples": fields.get("input_samples", ""),
                                                       "archive_window_elapsed_ms": fields.get("elapsed_ms", "")},
                                                      ("archive_window_input_samples", "archive_window_elapsed_ms"))
            elif preview:
                capture.preview.sample_fields(fields, ("preview_decode_ms", "preview_wait_after_release_ms"))
                if capture.first_nonempty_preview_ms is None and fields.get("preview_timing_origin") == "mic_started":
                    capture.first_nonempty_preview_ms = nonnegative_int(fields.get("first_nonempty_preview_ms"))

    summaries = defaultdict(Summary)
    for capture in captures.values():
        if not capture.transport or selected_transport not in (None, capture.transport):
            continue
        if selected_capture is not None and capture.capture_id != selected_capture:
            continue
        if not (capture.delivery or capture.asr or capture.editor or capture.finish or capture.archive or
                capture.preview.samples or capture.statistics_unavailable):
            continue
        summary = summaries[capture.transport]
        summary.rows += 1
        if capture.statistics_unavailable:
            summary.totals["capture_statistics_unavailable"] += 1
        if capture.delivery:
            summary.totals["capture_statistics_rows"] += 1
            summary.sum_fields(capture.delivery, HOST_COUNTERS)
            summary.sample_fields(capture.delivery, ("first_pcm_arrival_ms", "host_ring_peak_samples", "opus_jitter_peak_ms",
                                                    "opus_jitter_wait_max_ms", "longest_opus_gap_frames"))
        if capture.first_nonempty_preview_ms is not None:
            summary.samples["first_nonempty_preview_ms"].append(capture.first_nonempty_preview_ms)
        if capture.asr.get("timing_origin") == "mic_started":
            release = nonnegative_int(capture.asr.get("release_ms"))
            final = nonnegative_int(capture.asr.get("final_ms"))
            if release is not None and final is not None and final >= release:
                summary.samples["release_to_final_ms"].append(final - release)
            summary.sample_fields(capture.asr, ("host_pcm_samples", "asr_pcm_samples"))
            summary.sum_fields(capture.asr, ("preview_backlog_deferrals",))
        summary.sample_fields(capture.editor, ("release_to_delivery_ms", "release_to_completion_ms"))
        outcome = capture.finish.get("outcome")
        if outcome in ("unsupported", "interrupted", "send_failed", "reported", "timed_out"):
            summary.totals[f"capture_finish_{outcome}"] += 1
            summary.sample_fields({"capture_finish_wait_ms": capture.finish.get("wait_ms", "")}, ("capture_finish_wait_ms",))
        archive_outcome = capture.archive.get("outcome")
        if archive_outcome in ("recovered", "timed_out", "interrupted", "send_failed", "invalid"):
            summary.totals[f"archive_{archive_outcome}"] += 1
            summary.sum_fields(capture.archive, ("archive_frames_requested", "archive_frames_restored",
                                                 "archive_live_replay_frames_reused"))
            reason = capture.archive.get("archive_reason")
            if reason in ("frame_limit", "dma_overflow", "empty_source", "invalid_reply", "decode_failed",
                          "capture_changed", "end_report_unavailable", "allocation_failed", "archive_not_collecting",
                          "send_failed", "archive_deadline", "board_archive_unavailable", "decoder_init_failed",
                          "beamformer_init_failed", "missing_original"):
                summary.totals[f"archive_reason_{reason}"] += 1
            summary.sample_fields(capture.archive, ("archive_limit_frames", "archive_wait_us", "archive_decode_us",
                                                   "recovered_vad_ms", "wait_and_prepare_ms", "windows"))
        for stage in (capture.preview, capture.archive_windows):
            for key, values in stage.samples.items():
                summary.samples[key].extend(values)

    for run_id, (signature, source) in host_startups.items():
        if re.fullmatch(r"[0-9]+-[0-9]+", run_id):
            print(f"Host build run_id={run_id} executable_sha256={signature} config_source={source}")
    shown = host_quic.show("Host QUIC listener and mDNS") or bool(host_startups)
    for transport in TRANSPORTS:
        summary = summaries.get(transport)
        if summary:
            shown |= summary.show(f"Host {transport.upper()} ({summary.rows} requests across logged runtimes)")
    totals = defaultdict(Summary)
    for (_, transport), counters in link_totals.items():
        if selected_transport in (None, transport):
            totals[transport].rows += 1
            totals[transport].totals.update(counters)
    for transport, summary in totals.items():
        shown |= summary.show(f"Host {transport.upper()} link totals (last logged cumulative snapshot of "
                              f"{summary.rows} runtimes)")
    if unscoped:
        print(f"Skipped {unscoped} host records before the first runtime_started marker.")
    if capture_conflicts:
        print(f"Skipped {capture_conflicts} host records with conflicting capture IDs for the same request.")
    return shown
