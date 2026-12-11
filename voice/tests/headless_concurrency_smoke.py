"""Measure concurrent final ASR requests against a running local Voice service."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import http.client
import json
import math
import os
from pathlib import Path
import statistics
import sys
import threading
import time
import wave

from headless_model_smoke import SAMPLE_RATE, read_speech


def parse_args():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--wav", type=Path, required=True, help="speech WAV, mono PCM16 at 16 kHz")
    parser.add_argument("--port", type=int, default=8080, help="Voice HTTP port on 127.0.0.1")
    parser.add_argument("--concurrency", type=int, choices=(1, 2, 4), nargs="+", default=[1, 2, 4])
    parser.add_argument("--rounds", type=int, default=1)
    parser.add_argument("--timeout", type=float, default=180, help="per-request timeout in seconds")
    parser.add_argument("--check-overload", action="store_true", help="fill the queue and verify busy rejection")
    args = parser.parse_args()

    if not 1 <= args.port <= 65535 or not 1 <= args.rounds <= 10:
        parser.error("port must be 1 to 65535 and rounds must be 1 to 10")
    if not math.isfinite(args.timeout) or args.timeout <= 0:
        parser.error("timeout must be finite and positive")
    return args


def request(port, timeout, method, path, body=None):
    headers = {}
    token = os.environ.get("HMI_HTTP_TOKEN")
    if token:
        headers["Authorization"] = f"Bearer {token}"
    if body is not None:
        headers["Content-Type"] = "audio/wav"

    connection = http.client.HTTPConnection("127.0.0.1", port, timeout=timeout)
    started = time.perf_counter()
    try:
        connection.request(method, path, body, headers)
        response = connection.getresponse()
        payload = response.read()
        elapsed_ms = (time.perf_counter() - started) * 1000
        return response, payload, elapsed_ms
    finally:
        connection.close()


def get_health(args):
    response, payload, _ = request(args.port, min(args.timeout, 5), "GET", "/health")
    if response.status != 200:
        raise RuntimeError(f"health check returned HTTP {response.status}")
    result = json.loads(payload)
    if result.get("ready") is not True:
        raise RuntimeError("Voice is not ready")
    return result


def parse_transcript(reply, expected=None):
    response, payload, elapsed_ms = reply
    if response.status != 200:
        raise RuntimeError(f"ASR returned HTTP {response.status}")
    result = json.loads(payload)
    transcript = result.get("text")
    if result.get("final") is not True or not isinstance(transcript, str) or not transcript.strip():
        raise RuntimeError("expected a nonempty final transcript")
    if expected is not None and expected != transcript:
        raise RuntimeError("final transcript differs from the serial reference")

    try:
        slot = int(response.getheader("X-Voice-Inference-Slot", ""))
        queue_ms = float(response.getheader("X-Voice-Queue-Ms", ""))
        inference_ms = float(response.getheader("X-Voice-Inference-Ms", ""))
    except ValueError:
        raise RuntimeError("missing or invalid inference telemetry headers") from None
    if slot <= 0 or any(not math.isfinite(value) or value < 0 for value in (queue_ms, inference_ms)):
        raise RuntimeError("invalid inference timing or slot")

    return transcript, {"slot": slot, "elapsed_ms": round(elapsed_ms, 2),
                        "queue_ms": queue_ms, "inference_ms": inference_ms}


def submit_batch(executor, count, infer):
    launch = threading.Barrier(count + 1, timeout=10)

    def run():
        launch.wait()
        return infer()

    pending = [executor.submit(run) for _ in range(count)]
    launch.wait()
    return pending


def run_batch(count, infer, expected):
    with ThreadPoolExecutor(max_workers=count) as executor:
        return [parse_transcript(future.result(), expected)[1]
                for future in submit_batch(executor, count, infer)]


def verify_overload(args, infer, expected, slots, capacity):
    count = slots + capacity
    with ThreadPoolExecutor(max_workers=count) as executor:
        pending = submit_batch(executor, count, infer)
        deadline = time.monotonic() + min(args.timeout, 5)
        while True:
            health = get_health(args)
            if (health.get("inference_active"), health.get("inference_queued")) == (slots, capacity):
                break
            if any(future.done() for future in pending) or time.monotonic() >= deadline:
                raise RuntimeError("could not observe a full queue before inference completed")
            time.sleep(0.02)

        response, payload, elapsed_ms = infer()
        if (response.status != 503 or response.getheader("Retry-After") != "1"
                or json.loads(payload).get("error") != "Inference queue is full"):
            raise RuntimeError(f"unexpected overload response (HTTP {response.status})")
        for future in pending:
            parse_transcript(future.result(), expected)

    health = get_health(args)
    if (health.get("inference_active"), health.get("inference_queued")) != (0, 0):
        raise RuntimeError("inference queue did not drain")
    print(json.dumps({"probe": "overload", "active": slots, "queued": capacity, "status": 503,
                      "retry_after_seconds": 1, "elapsed_ms": round(elapsed_ms, 2), "drained": True}), flush=True)


def main():
    args = parse_args()
    payload, frames = read_speech(args.wav)
    health = get_health(args)
    slots = health.get("inference_slots")
    capacity = health.get("inference_queue_capacity")
    if slots not in (1, 2) or type(capacity) is not int or not 0 <= capacity <= 4:
        raise RuntimeError("Voice does not expose the expected bounded inference queue")
    if max(args.concurrency) > slots + capacity:
        raise RuntimeError("benchmark concurrency exceeds slots plus queue capacity; use --concurrency")

    def infer():
        return request(args.port, args.timeout, "POST", "/v1/asr", payload)

    expected, _ = parse_transcript(infer())
    warmed = {run["slot"] for run in run_batch(slots, infer, expected)}
    if warmed != set(range(1, slots + 1)):
        raise RuntimeError("warmup did not exercise each inference slot; use a longer speech clip")
    print(json.dumps({"probe": "configuration", "slots": slots, "queue_capacity": capacity,
                      "input_samples": frames, "audio_seconds": round(frames / SAMPLE_RATE, 3),
                      "output_characters": len(expected)}), flush=True)

    for clients in args.concurrency:
        for round_number in range(1, args.rounds + 1):
            runs = run_batch(clients, infer, expected)
            if any(run["slot"] not in warmed for run in runs):
                raise RuntimeError("ASR used a slot outside the advertised pool")
            print(json.dumps({"probe": "asr", "clients": clients, "round": round_number,
                              "median_elapsed_ms": round(statistics.median(run["elapsed_ms"] for run in runs), 2),
                              "transcript_matches": True, "requests": runs}), flush=True)

    if args.check_overload:
        verify_overload(args, infer, expected, slots, capacity)


if __name__ == "__main__":
    try:
        main()
    except (RuntimeError, ValueError) as error:
        sys.exit(str(error))
    except (OSError, http.client.HTTPException, EOFError, wave.Error) as error:
        sys.exit(f"concurrency probe failed ({type(error).__name__})")
