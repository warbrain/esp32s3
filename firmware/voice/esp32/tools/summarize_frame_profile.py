#!/usr/bin/env python3
"""Summarize firmware and Windows Voice telemetry without printing recorded text."""

from __future__ import annotations

import argparse
from collections import Counter, defaultdict
from pathlib import Path
import re
import sys

from voice_telemetry_report import Summary, TRANSPORTS, WatchTelemetry, log_lines, percentile, read_fields, show_host

RESULTS = ("ok", "send_failed", "encode_failed", "stale", "ring_dropped")
PCM_PATHS = ("direct", "buffered", "manual")
PCM_COPY_FIELDS = ("pcm_vad_copy_us", "pcm_ring_copy_us")
REQUIRED_STAGES = ("read_us", "decimate_us", "vad_us", "prequeue_us", "queue_us", "unpack_us",
                   "lock_us", "encode_us", "send_us")
WIENER_ESTIMATE_STAGES = {state: f"wiener_{state}_us" for state in ("updated", "deferred", "idle")}
WIENER_PATH_STAGES = ("wiener_guarded_us", "wiener_applied_us", "wiener_applied_update_us")
TRACE_PHASES = ("wiener", "fir", "encode")
TRACE_FIELDS = ("trace_us", "off_us", "switches", "irq_us", "irqs")
TRACE_STAGES = tuple(f"{phase}_{field}" for phase in TRACE_PHASES
                     for field in ("trace_us", "off_us", "irq_us", "residual_us"))
STAGES = (*REQUIRED_STAGES[:5], "wiener_us", *WIENER_ESTIMATE_STAGES.values(), *WIENER_PATH_STAGES,
          "unpack_us", "opus_resample_us", *REQUIRED_STAGES[6:], *TRACE_STAGES)
FRAME_PERIOD_US = 20_000
WORK_STAGES = ("unpack_us", "lock_us", "encode_us")
COMBINED_STAGES = {
    "work": (),
    "work_plus_send": ("send_us",),
    "queue_work_send": ("queue_us", "send_us"),
}
LATE_STAGES = ("read_us", "decimate_us", "vad_us", "pcm_stage_copy_us", *PCM_COPY_FIELDS, "prequeue_us", "queue_us",
               "wiener_us", "unpack_us", "opus_resample_us", "lock_us", "encode_us", "work_us", "send_us",
               *(f"{phase}_{field}" for phase in TRACE_PHASES for field in (*TRACE_FIELDS, "residual_us")))


def trace_values(fields: dict[str, str]) -> dict[str, int]:
    values = {}
    for phase in TRACE_PHASES:
        trace = {field: int(fields.get(f"{phase}_{field}", -1)) for field in TRACE_FIELDS}
        wall, off, irq = (trace[field] for field in ("trace_us", "off_us", "irq_us"))
        if min(off, irq) >= 0 and wall >= off + irq:
            trace["residual_us"] = wall - off - irq
        values.update({f"{phase}_{field}": value for field, value in trace.items()})
    return values


def trace_peers(fields: dict[str, str], stages: dict[str, int]) -> list[str]:
    details = []
    for phase in TRACE_PHASES:
        keys = [f"{phase}_peer{suffix}" for suffix in ("0", "1", "_slices", "_other_us", "_unknown_us")]
        if not any(key in fields for key in keys):
            continue
        first, second, slices, other, unknown = (fields[key] for key in keys)
        durations = []
        for peer in (first, second):
            match = re.fullmatch(r"([A-Za-z0-9_]{1,16}|-):([0-9]+)", peer)
            if match is None:
                raise ValueError("invalid scheduled task")
            duration = int(match[2])
            if (match[1] == "-") != (duration == 0):
                raise ValueError("invalid scheduled duration")
            durations.append(duration)
        count, other_us, unknown_us = map(int, (slices, other, unknown))
        if (min(count, other_us, unknown_us) < 0 or count < stages[f"{phase}_switches"]
                or sum(durations) + other_us + unknown_us != stages[f"{phase}_off_us"]):
            raise ValueError("scheduled task times do not match off-task time")
        details.extend(f"{key}={fields[key]}" for key in keys)
    return details


def print_transport(transport: str, outcomes: Counter[str], samples: dict[str, list[int]],
                    captures: set[int]) -> None:
    label = "Transport unavailable" if transport == "none" else transport.upper()
    print(f"{label}  {sum(outcomes.values())} sampled frames across {len(captures)} captures")
    print("  Outcomes  " + "  ".join(f"{name}={count}" for name, count in sorted(outcomes.items())))
    print(f"  {'Stage (us)':<16} {'n':>6} {'p50':>9} {'p95':>9} {'max':>9}")
    for stage in STAGES:
        if stage not in samples:
            continue
        values = sorted(samples[stage])
        p95 = str(percentile(values, 95)) if len(values) >= 20 else "-"
        print(f"  {stage[:-3]:<16} {len(values):>6} {percentile(values, 50):>9} {p95:>9} {values[-1]:>9}")
    for phase in TRACE_PHASES:
        counters = [(field, samples[f"{phase}_{field}"]) for field in ("switches", "irqs")
                    if f"{phase}_{field}" in samples]
        if counters:
            totals = "  ".join(f"{field}={sum(values)} (n={len(values)})" for field, values in counters)
            print(f"  {phase} periodic trace counts  {totals}")
    if any(stage in samples for stage in COMBINED_STAGES):
        print(f"  {'Frame sum (us)':<16} {'n':>6} {'p50':>9} {'p95':>9} {'max':>9} {'>20ms':>7}")
        for stage in COMBINED_STAGES:
            if stage not in samples:
                continue
            values = sorted(samples[stage])
            p95 = str(percentile(values, 95)) if len(values) >= 20 else "-"
            over_period = sum(value > FRAME_PERIOD_US for value in values)
            print(f"  {stage:<16} {len(values):>6} {percentile(values, 50):>9} {p95:>9} "
                  f"{values[-1]:>9} {over_period:>7}")


def summarize(log: Path, selected_transport: str | None, selected_capture: int | None) -> bool:
    outcomes = defaultdict(Counter)
    samples = defaultdict(lambda: defaultdict(list))
    pcm_staging = defaultdict(Summary)
    captures = defaultdict(set)
    late_frames = defaultdict(list)
    seen: set[int] = set()
    stride = dropped = None
    trace_seen = False
    peers_seen = False
    split_copy_seen = False
    watch = WatchTelemetry(selected_transport, selected_capture)
    for number, line in enumerate(log_lines(log), 1):
        _, marker, body = line.partition("frame_profile:")
        if not marker:
            _, marker, body = line.partition("frame_profile_stats:")
            if not marker:
                watch.read(line)
                continue
            fields = read_fields(body)
            try:
                current_stride = int(fields["stride"])
                current_dropped = int(fields["dropped"])
                if current_stride <= 0 or current_dropped < 0:
                    raise ValueError
            except (KeyError, ValueError) as error:
                raise ValueError(f"line {number} has invalid frame_profile_stats") from error
            if fields.get("start") == "1" and (stride is not None or seen):
                raise ValueError(f"line {number} starts another frame profile; "
                                 "use a UART log from one firmware boot")
            if stride is not None and (current_stride != stride or current_dropped < dropped):
                raise ValueError(f"line {number} changes frame profile counters; "
                                 "use a UART log from one firmware boot")
            stride, dropped = current_stride, current_dropped
            continue
        fields = read_fields(body)
        try:
            transport = fields["transport"]
            capture = int(fields["capture"])
            sequence = int(fields["seq"])
            sample = int(fields["sample"])
            read_end = int(fields["read_end_us"])
            result = fields["result"]
            periodic = int(fields.get("periodic", 1))
            late = int(fields.get("late", 0))
            work_us = int(fields.get("work_us", -1))
            copy_us = int(fields.get("pcm_stage_copy_us", -1))
            copy_parts = {name: int(fields.get(name, -1)) for name in PCM_COPY_FIELDS}
            split_copy = any(value >= 0 for value in copy_parts.values())
            if (transport not in TRANSPORTS or result not in RESULTS or capture < 0
                    or not 0 <= sequence <= 65535 or sample <= 0 or read_end < 0
                    or periodic not in (0, 1) or late not in (0, 1)
                    or min(work_us, copy_us, *copy_parts.values()) < -1
                    or (late and work_us <= FRAME_PERIOD_US)
                    or not (periodic or late)):
                raise ValueError
            stage_values = {stage: int(fields[stage]) for stage in REQUIRED_STAGES}
            stage_values["wiener_us"] = int(fields.get("wiener_us", -1))
            stage_values["opus_resample_us"] = int(fields.get("opus_resample_us", -1))
            stage_values.update(trace_values(fields))
            peers = trace_peers(fields, stage_values)
            if ((periodic and min(stage_values["read_us"], stage_values["prequeue_us"]) < 0)
                    or any(value < -1 for value in stage_values.values())):
                raise ValueError
        except (KeyError, ValueError) as error:
            raise ValueError(f"line {number} has an invalid frame_profile record") from error
        if sample in seen:
            raise ValueError(f"line {number} repeats a sample (capture={capture}, seq={sequence}); "
                             "use a UART log from one firmware boot")
        seen.add(sample)
        if selected_transport is not None and selected_transport != transport:
            continue
        if selected_capture is not None and selected_capture != capture:
            continue
        trace_seen |= any(stage_values[f"{phase}_trace_us"] >= 0 for phase in TRACE_PHASES)
        peers_seen |= bool(peers)
        split_copy_seen |= split_copy
        path = fields.get("pcm_path")
        if late:
            timing = dict(stage_values, work_us=work_us, pcm_stage_copy_us=copy_us, **copy_parts)
            times = [f"{key}={timing[key]}" for key in LATE_STAGES if timing.get(key, -1) >= 0]
            late_frames[transport].append(
                f"  capture={capture} seq={sequence} sample={sample} periodic={periodic} "
                f"result={result} pcm_path={path if path in PCM_PATHS else '-'} {' '.join(times + peers)}"
            )
        if not periodic:
            continue
        captures[transport].add(capture)
        outcomes[transport][result] += 1
        for stage, value in stage_values.items():
            if value >= 0:
                samples[transport][stage].append(value)
        wiener_stage = WIENER_ESTIMATE_STAGES.get(fields.get("wiener_estimate", ""))
        wiener_us = stage_values["wiener_us"]
        if wiener_us >= 0:
            if wiener_stage is not None:
                samples[transport][wiener_stage].append(wiener_us)
            if fields.get("wiener_applied") == "1":
                active = "wiener_applied_update_us" if fields.get("wiener_estimate") == "updated" else "wiener_applied_us"
                samples[transport][active].append(wiener_us)
            elif fields.get("wiener_guard", "none") != "none":
                samples[transport]["wiener_guarded_us"].append(wiener_us)
        if work_us < 0 and all(stage_values[part] >= 0 for part in WORK_STAGES):
            work_us = (sum(stage_values[part] for part in WORK_STAGES)
                       + max(0, stage_values["wiener_us"]) + max(0, stage_values["opus_resample_us"]))
        if work_us >= 0:
            for stage, parts in COMBINED_STAGES.items():
                if all(stage_values[part] >= 0 for part in parts):
                    samples[transport][stage].append(work_us + sum(stage_values[part] for part in parts))
        if path in PCM_PATHS:
            pcm_staging[transport, path].sample_fields(fields, ("pcm_stage_copy_us", *PCM_COPY_FIELDS,
                                                               "prequeue_us", "queue_us"))

    if stride is not None:
        print(f"Sample stride {stride}, cumulative profile queue drops {dropped} (last stats record)")
        if dropped:
            print("Profile queue overflowed. Frame rows and percentiles cover the retained samples.")
    if not (outcomes or late_frames):
        return watch.show() or stride is not None
    for transport in TRANSPORTS:
        if transport in outcomes:
            print_transport(transport, outcomes[transport], samples[transport], captures[transport])
            for path in PCM_PATHS:
                staging = pcm_staging.get((transport, path))
                if staging:
                    staging.show(f"{transport.upper()} PCM staging ({path})")
        if transport in late_frames:
            print(f"{transport.upper()} late worker frames ({len(late_frames[transport])}; timings in us)")
            print("\n".join(late_frames[transport]))
    print("p50 and p95 use nearest rank. p95 is shown for stages with at least 20 samples.")
    print("Percentiles include periodic samples. Extra late frames are listed separately.")
    if trace_seen:
        print("Trace spans use the diagnostic clock and overlap the Wiener, FIR and encode timings. "
              "Residual is elapsed time less measured off-task and covered IRQ time. "
              "It can include untraced interrupts and probe overhead.")
    if peers_seen:
        print("Peer times are scheduled intervals, which can include IRQs during those intervals. "
              "Peer slices count switch-ins and can include repeated selections of the same task. "
              "Other covers remaining known tasks. Unknown covers unregistered tasks and scheduler gaps.")
    if any("prequeue_us" in stages for stages in samples.values()):
        print("prequeue covers I2S return to queue offer and includes the measured decimation/VAD subphases.")
    if split_copy_seen:
        print("PCM staging separates the copy into VAD history from the copy into the transmit ring. "
              "Both are part of prequeue; queue time starts just before publication.")
    if any("work" in stages for stages in samples.values()):
        print("work uses the recorded worker span, or sums the available same-frame stages in older logs. "
              "Elapsed timings include any preemption during their intervals.")
        print(">20ms compares against one frame period. Use capture drop counters to verify continuity.")
    print("send measures the local send/admission call. Delivery requires peer-side evidence.")
    watch.show()
    return True


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path, nargs="?", help="UTF-8 or BOM-marked UTF-16 serial log from one firmware boot")
    parser.add_argument("--host-log", type=Path, action="append", default=[],
                        help="Windows Voice log; repeat for rotated files in oldest-to-newest order")
    parser.add_argument("--host-run", help="filter host records by runtime_started run_id")
    parser.add_argument("--transport", choices=TRANSPORTS)
    parser.add_argument("--capture", type=int, help="filter capture records by this ID; retain boot/link totals")
    args = parser.parse_args()
    if not (args.log or args.host_log):
        parser.error("provide a serial log, --host-log, or both")
    if args.host_run and not args.host_log:
        parser.error("--host-run requires --host-log")
    try:
        shown = args.log is not None and summarize(args.log, args.transport, args.capture)
        if args.host_log:
            shown |= show_host(args.host_log, args.transport, args.capture, args.host_run)
        if not shown:
            raise ValueError("no matching frame_profile records or telemetry")
        if args.host_log:
            print("Host joins use the runtime and request ID. Watch records are summarized independently.")
    except (OSError, ValueError) as error:
        print(f"{parser.prog}: {error}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
