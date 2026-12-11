"""Exercise the headless Voice HTTP API with local model weights."""

import argparse
import array
import io
import json
import math
from pathlib import Path
import sys
import time
import wave

from headless_http_smoke import request, serve_voice


SAMPLE_RATE = 16000
MAX_AUDIO_SECONDS = 60
MAX_WAV_BYTES = SAMPLE_RATE * 2 * MAX_AUDIO_SECONDS + 64 * 1024
TTS_REQUEST = json.dumps({"text": "你好。"}, ensure_ascii=False).encode("utf-8")


def parse_args():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("voice", type=Path, help="built headless Voice executable")
    parser.add_argument("--wav", type=Path, help="speech WAV, PCM16 mono at 16 kHz and at most 60 seconds")
    parser.add_argument("--asr-model", type=Path, help="Qwen3-ASR GGUF")
    parser.add_argument("--asr-lora", type=Path, help="optional Qwen3-ASR adapter file or directory")
    parser.add_argument("--vad-model", type=Path, help="Silero weights for an additional VAD-mode ASR probe")
    parser.add_argument("--qwen-tts-model", type=Path, help="Qwen3-TTS GGUF")
    parser.add_argument("--vox-tts-model", type=Path, help="VoxCPM2 GGUF")
    parser.add_argument("--backend", default="cpu", help="compiled Voice inference backend (default cpu)")
    parser.add_argument("--threads", type=int, default=4)
    parser.add_argument("--timeout", type=float, default=180, help="per-request timeout in seconds")
    args = parser.parse_args()

    if not (args.asr_model or args.qwen_tts_model or args.vox_tts_model):
        parser.error("supply at least one ASR or TTS model")
    if bool(args.asr_model) != bool(args.wav):
        parser.error("supply --asr-model and --wav together")
    if (args.vad_model or args.asr_lora) and not args.asr_model:
        parser.error("--vad-model and --asr-lora require --asr-model")
    if not 1 <= args.threads <= 256 or not math.isfinite(args.timeout) or args.timeout <= 0:
        parser.error("threads must be 1 to 256 and timeout must be finite and positive")
    for name in ("voice", "wav", "asr_model", "vad_model", "qwen_tts_model", "vox_tts_model"):
        path = getattr(args, name)
        if path and not path.is_file():
            parser.error(f"{name.replace('_', '-')} must name an existing file")
    if args.asr_lora and not (args.asr_lora.is_file() or args.asr_lora.is_dir()):
        parser.error("--asr-lora must name an existing file or directory")
    args.voice = args.voice.resolve()
    return args


def read_speech(path):
    with path.open("rb") as stream:
        payload = stream.read(MAX_WAV_BYTES + 1)
    if len(payload) > MAX_WAV_BYTES:
        raise ValueError("speech WAV exceeds the HTTP request limit")

    with wave.open(io.BytesIO(payload), "rb") as wav:
        frames = wav.getnframes()
        if ((wav.getnchannels(), wav.getsampwidth(), wav.getframerate()) != (1, 2, SAMPLE_RATE)
                or not 0 < frames <= SAMPLE_RATE * MAX_AUDIO_SECONDS
                or len(wav.readframes(frames)) != frames * 2):
            raise ValueError("expected complete PCM16 mono 16 kHz WAV up to 60 seconds")
    return payload, frames


def transcript_stats(payload, input_frames):
    response = json.loads(payload)
    text = response.get("text")
    if response.get("final") is not True or not isinstance(text, str) or not text.strip():
        raise ValueError("expected a nonempty final transcript")
    return {"input_samples": input_frames, "output_characters": len(text)}


def synthesis_stats(payload, sample_rate):
    with wave.open(io.BytesIO(payload), "rb") as wav:
        frames = wav.getnframes()
        if (wav.getnchannels(), wav.getsampwidth(), wav.getframerate()) != (1, 2, sample_rate) or frames == 0:
            raise ValueError("unexpected synthesized WAV format")
        pcm = array.array("h")
        pcm.frombytes(wav.readframes(frames))
    if sys.byteorder != "little":
        pcm.byteswap()
    if len(pcm) != frames or not any(abs(sample) > 10 for sample in pcm):
        raise ValueError("synthesized WAV is truncated or silent")
    return {"output_samples": frames, "sample_rate_hz": sample_rate}


def probe(args, name, model_args, endpoint, body, content_type, summarize):
    try:
        with serve_voice(args.voice, "--backend", args.backend, "--threads", str(args.threads),
                         *model_args, quiet=True) as (port, authorized):
            headers = {**authorized, "Content-Type": content_type}
            for run in (1, 2):
                started = time.perf_counter()
                code, payload = request(port, "POST", endpoint, body=body, headers=headers, timeout=args.timeout)
                elapsed = time.perf_counter() - started
                if code != 200:
                    raise RuntimeError(f"HTTP status {code}")
                result = summarize(payload)
                print(json.dumps({"probe": name, "run": run, "elapsed_ms": round(elapsed * 1000, 1), **result}),
                      flush=True)
    except (RuntimeError, ValueError) as failure:
        raise RuntimeError(f"{name}: {failure}") from None
    except (OSError, wave.Error, EOFError) as failure:
        raise RuntimeError(f"{name} failed ({failure.__class__.__name__})") from None


def main():
    args = parse_args()
    if args.asr_model:
        wav, frames = read_speech(args.wav)
        model = ["--asr-model", str(args.asr_model), "--max-audio-seconds", str(MAX_AUDIO_SECONDS)]
        if args.asr_lora:
            model.extend(["--asr-lora", str(args.asr_lora)])

        def summarize(payload):
            return transcript_stats(payload, frames)

        probe(args, "asr_fixed", model, "/v1/asr", wav, "audio/wav", summarize)
        if args.vad_model:
            probe(args, "asr_vad", [*model, "--vad-model", str(args.vad_model)], "/v1/asr", wav, "audio/wav", summarize)

    for family, model, rate in (("qwen3_tts", args.qwen_tts_model, 24000), ("voxcpm2", args.vox_tts_model, 48000)):
        if model:
            probe(args, family, ["--tts-family", family, "--tts-model", str(model)], "/v1/tts", TTS_REQUEST,
                  "application/json", lambda payload: synthesis_stats(payload, rate))


if __name__ == "__main__":
    try:
        main()
    except (OSError, RuntimeError, ValueError, wave.Error, EOFError) as error:
        sys.exit(str(error) if isinstance(error, (ValueError, RuntimeError)) else "unable to read speech WAV")
