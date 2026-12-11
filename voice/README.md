# Voice

Voice on Linux runs the HTTP speech service with the bundled native SDK. It serves transcription and speech synthesis and loads model weights on the first matching request. Windows uses its desktop application for watch connectivity and editor input. Build Windows Voice with `tools/build-agent.ps1 -Target Voice` from the repository root.

## Build and run

Use a C++23 compiler, CMake 3.24 or newer, and Python 3 for integration tests. The Linux script uses Ninja when available, including the pinned Ninja in the WSL ESP toolchain. Otherwise it uses Make.

From the repository root:

```bash
bash voice/tools/build-linux.sh
./voice/build/linux/bin/voice --http
```

The headless CMake target is also available for macOS. From the repository root:

```bash
cmake -S voice -B voice/build/macos -DCMAKE_BUILD_TYPE=Release
cmake --build voice/build/macos --config Release
ctest --test-dir voice/build/macos -C Release --output-on-failure
```

Linux defaults to the CPU-only SDK configuration, and macOS follows the native SDK's Metal default. `--backend` selects a backend compiled into the SDK. The validated Linux x86-64 release uses SSE4.2, AVX, AVX2, F16C, FMA, and BMI2. The macOS build and Metal runtime still need verification on a Mac.

Defaults look for `models/asr.gguf` and `models/tts.gguf` under either the Voice working directory or `voice/` under the repository root. Specify absolute model paths to launch from another directory. `--asr-lora` selects a compatible Qwen3-ASR adapter. `--vad-model` selects the optional Silero weights for speech-based segmentation. For VoxCPM2 use `--tts-family voxcpm2` with `--tts-model` pointing to its weights. `--help` lists the available options.

## Use the service

The listener defaults to `127.0.0.1:8080`. The startup check reports native engine readiness and model readiness separately. `HMI_HTTP_TOKEN` enables bearer authentication and is required for a non-loopback bind.

```bash
curl --fail --silent http://127.0.0.1:8080/health
curl --fail --silent http://127.0.0.1:8080/v1/asr \
  -H 'Content-Type: audio/wav' --data-binary @utterance.wav
curl --fail --silent http://127.0.0.1:8080/v1/tts \
  -H 'Content-Type: application/json' --data '{"text":"你好。"}' --output reply.wav
```

ASR accepts 16 kHz mono PCM16 WAV. The default duration limit is 30 seconds. Set `--max-audio-seconds 60` to accept longer input. TTS returns PCM16 WAV at the model’s output rate. `Ctrl+C` stops the listener.

## Verify local model weights

The build runs request and library export checks with no model weights. For a real inference check, use a local Mandarin speech clip in 16 kHz mono PCM16 WAV format and provide the weights for the probes you want to run:

```bash
python3 voice/tests/headless_model_smoke.py voice/build/linux/bin/voice \
  --wav /path/to/speech.wav \
  --asr-model voice/models/asr.gguf \
  --vad-model voice/models/frontend/silero_vad_16k.safetensors \
  --qwen-tts-model voice/models/tts.gguf \
  --vox-tts-model voice/models/VoxCPM2-GGUF/voxcpm2-q8_0.gguf
```

Each selected probe starts a temporary local service and sends two requests. The first includes model loading and the second reuses the loaded session. Add `--vad-model` for a second ASR probe that uses speech-based segmentation, and `--asr-lora` to use the same adapter in both ASR probes. TTS checks that the response is a non-silent 24 kHz Qwen3-TTS or 48 kHz VoxCPM2 WAV. The runner reports elapsed time, sample counts, and transcript length. It leaves audio and transcript content out of the report.

## Verify concurrent inference

Headless Voice defaults to one inference session. `--inference-slots 2` enables two sessions that can serve ASR or TTS concurrently. Model weights load on first use in each session, so budget memory for both sessions. `--threads` applies per session.

`--inference-queue` allows 0 to 4 waiting requests and defaults to 4. `--inference-wait-ms` sets the queue wait limit in milliseconds from 1 to 120000 and defaults to 30000. A full queue or expired wait returns HTTP 503 and `Retry-After: 1`. ASR and TTS share the queue. Requests that disconnect while waiting release their place. Active inference completes before its session can be reused. `/health` reports slot count, active requests, queued requests, and queue capacity. ASR and TTS responses report queue time, inference time, and the 1-based slot in the `X-Voice-Queue-Ms`, `X-Voice-Inference-Ms`, and `X-Voice-Inference-Slot` headers.

Start Voice on a loopback port with your usual model settings. Run the same benchmark against one and two slots, keeping the WAV, model, adapter, backend, and thread count identical:

```bash
python3 voice/tests/headless_concurrency_smoke.py --port 8080 --wav /path/to/speech.wav
```

The probe warms every configured slot and compares all final transcripts against a serial result. It runs 1, 2, and 4 clients and reports per-request times and the median end-to-end time for each batch. `--rounds` repeats the batches. `--concurrency` can restrict the test to loads within the configured capacity. When using `--check-overload`, use a clip long enough to observe a full queue and a queue timeout long enough for admitted requests to finish. The probe uses `HMI_HTTP_TOKEN` from the environment when present. It emits JSON lines without audio, transcript text, or credentials.
