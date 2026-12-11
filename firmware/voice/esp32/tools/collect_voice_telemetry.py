#!/usr/bin/env python3
"""Collect a bounded set of local Voice telemetry from UART without resetting the board."""

import argparse
from datetime import datetime
from pathlib import Path
import re
import time


ANSI = re.compile(r"\x1b\[[0-9;]*m")
METRIC = re.compile(
    r"^[IWE] \(\d+\) (?:"
    r"bridge: (?:telemetry|ble_playback_watch|capture (?:source|uplink|wiener|slow|report|repair|archive)|frame_profile(?:_stats)?|fir_ab|task_runtime|"
    r"vad_profile|VAD onset expired|hotspot_profile(?:_stats)?|playback DMA (?:stop|tail)):|"
    r"voice_quic: (?:(?:quic_telemetry|quic_connect|quic_capture|quic_version|quic_hotspot|quic_archive|(?:QUIC )?audio transport totals):|"
    r"QUIC server \S+ resolved by |mDNS lookup for \S+ failed in )|"
    r"voice_ui: avatar telemetry:|"
    r"app_init: +(?:Project name|App version|ELF file SHA256|ESP-IDF):|"
    r"task_wdt:)"
)
OTA_ADDRESS = r"0x[0-9a-f]{8}"
OTA_STATUS = r"(?:ESP_[A-Z0-9_]+|UNKNOWN ERROR)"
# Match complete OTA rows so free-form diagnostics and added fields stay out of the capture.
OTA_METRIC = re.compile(
    r"[IWE] \(\d+\) voice\.ota: (?:"
    rf"ota_boot running={OTA_ADDRESS} slot=ota_[01] state=\d+ status={OTA_STATUS}|"
    rf"ota_state running={OTA_ADDRESS} verify=[012] installing=[01]|"
    rf"ota_transfer (?:phase=start running={OTA_ADDRESS} target={OTA_ADDRESS}|"
    rf"phase=finish running={OTA_ADDRESS} target={OTA_ADDRESS} bytes=\d+ total=\d+ "
    rf"elapsed_ms=\d+ status={OTA_STATUS})|"
    rf"ota_trial (?:action=confirm running={OTA_ADDRESS} status={OTA_STATUS}|"
    rf'action=rollback running={OTA_ADDRESS} reason="(?:USB confirmation timeout|health watchdog unavailable|rejected over USB)"))',
    re.ASCII,
)
# These rows contain timing, signal levels and state only. Keep the field sets
# closed so unrelated console text cannot be appended to the capture.
VOICE_EVENT = re.compile(
    r"(?:[IWE] \(\d+\) (?:"
    r"boot: Loaded app from partition at offset 0x[0-9a-f]{1,8}|"
    r"voice_wakeword: (?:hey_jarvis_ready model_bytes=\d+ arena_bytes=\d+ arena_used_bytes=\d+ cutoff=(?:242|247) window=5|"
    r"hey_jarvis_timing inferences=\d+ infer_avg_us=\d+ infer_max_us=\d+ feed_avg_us=\d+)|"
    r"muse_wake: (?:local keyword ready(?: \(opt-in (?:on|off)\)|: model=hey_jarvis_v2 runner=tflm opt_in=[01])|"
    r"local wake audio: blocks=\d+ scores=\d+ raw_peak=-?\d+\.\d dBFS input_peak=-?\d+\.\d dBFS "
    r"score_peak=\d+\.\d{3} clipped=\d+ gaps=\d+ dropped_samples=\d+ detected=[01] screen_asleep=[01])|"
    r"bridge: (?:local wake word heard: screen_was_asleep=[01] pc_connected=[01]|"
    r"-> (?:(?:(?:online_)?assistant_)?barge_start|(?:online_)?assistant_start|vad_start): "
    r"transport=(?:quic|ble) id=\d+ buffered_ms=\d+ held_ms=\d+ grant_timeout_ms=\d+ "
    r"queued=[01] voiced_to_onset_ms=(?:-1|\d+) start_queue_full=\d+ "
    r"control_queue_ms=\d+ control_send_ms=\d+|"
    r"VAD start (?:retry: id=\d+ attempt=\d+ wait_ms=\d+ queued=[01]|"
    r"(?:granted|rejected): id=\d+ wait_ms=\d+ attempts=\d+|"
    r"grant ignored: id=\d+ wait_ms=\d+|"
    r"ended: id=\d+ reason=(?:silence|grant_timeout|audio_error) wait_ms=\d+ attempts=\d+)))|"
    r'@wake \{"enabled":(?:true|false),"listening":(?:true|false),"runner":"(?:executorch|tflm)",'
    r'"wakes":\d+,"cancels":\d+,"submits":\d+,"drops":\d+\})',
    re.ASCII,
)
SYSTEM_FAILURE = ("Guru Meditation Error:", "Brownout detector was triggered", "assert failed:",
                  "***ERROR*** A stack overflow in task ")
BACKTRACE = re.compile(r"Backtrace:(?: 0x[0-9a-fA-F]{8}:0x[0-9a-fA-F]{8})+(?: \|<-(?:CORRUPTED|CONTINUES))?")
MAX_LINE = 4096


def telemetry_line(raw: bytes) -> str | None:
    line = ANSI.sub("", raw.decode("utf-8", "replace").strip())
    if (METRIC.match(line) or OTA_METRIC.fullmatch(line) or VOICE_EVENT.fullmatch(line)
            or line.startswith(SYSTEM_FAILURE) or BACKTRACE.fullmatch(line)):
        return line
    return None


def collect(port: str, output: Path, seconds: int) -> int:
    import serial

    count = 0
    pending = bytearray()
    overlong = False
    with serial.Serial(baudrate=115200, timeout=0.2) as uart:
        uart.port = port
        uart.dtr = False
        uart.rts = False
        uart.open()
        deadline = time.monotonic() + seconds
        with output.open("x", encoding="utf-8", newline="\n") as log:
            while time.monotonic() < deadline:
                chunk = uart.read_until(b"\n", MAX_LINE)
                if len(pending) + len(chunk) > MAX_LINE:
                    overlong = True
                if not overlong:
                    pending.extend(chunk)
                if chunk.endswith(b"\n"):
                    line = None if overlong else telemetry_line(pending)
                    if line is not None:
                        log.write(line + "\n")
                        log.flush()
                        count += 1
                    pending.clear()
                    overlong = False
    return count


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", required=True, help="USB serial port for the watch")
    parser.add_argument("--seconds", type=int, default=30)
    args = parser.parse_args()
    if not 1 <= args.seconds <= 600:
        parser.error("--seconds must be in 1..600")

    directory = Path(__file__).resolve().parents[1] / "build" / "telemetry"
    directory.mkdir(parents=True, exist_ok=True)
    output = directory / f"uart-{datetime.now():%Y%m%d-%H%M%S-%f}.log"
    try:
        count = collect(args.port, output, args.seconds)
    except (ImportError, OSError) as error:
        parser.exit(1, f"UART collection failed: {error}\n")
    print(f"Captured {count} telemetry rows in {output}")


if __name__ == "__main__":
    main()
