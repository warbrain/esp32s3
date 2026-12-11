# Bundled native SDK

`source/UPSTREAM_REVISION` pins the upstream ShugoAI SDK snapshot. The SDK stages
that commit in `sdk-manifest.json` alongside the ABI and file hashes. Build and
deploy `native.dll` and the GGML DLLs from the same configuration.

The imported tree includes the engine, model specifications, vendored dependencies,
and inputs required by the upstream CMake configuration. Voice packages Qwen3-ASR,
Qwen3-TTS, and VoxCPM2. Use the C ABI headers from the same SDK package as the native
library and its backend plugins.

HMI code in `hmi-extension` adds the PCM frontend with Silero VAD.
**HMI LOGGING** marks log forwarding and the local file sink. **HMI TELEMETRY**
marks operation timing, snapshots, and counters. The
application obtains these additions through `audiocpp_hmi.h`. The upstream
diagnostics sources remain in `source` as the reference for synchronization.

The source patches marked **HMI** preserve Silero frame probability, Qwen3-TTS
stop reasons used to recover truncated speech, and Windows build options for GGML.

The pinned SDK also carries these upstream backports:

- `47128ca4` and `2d58fb25` reduce VoxCPM2 device transfers and keep prefill
  positions intact when the same session processes another request.
- `a9484955` uses double-precision accumulation for dense mel projection on
  platforms where `long double` uses software binary128 arithmetic.
- `7a64fdd9` waits for CUDA graph capture before trimming device memory pools.
- `8986fc6c` aligns the Qwen3-TTS Base reference audio frontend and adds the
  optional incremental text-conditioning mode.

When `voice/models/frontend/silero_vad_16k.safetensors` is available, SDK
packaging copies it into `assets/framework/models/silero_vad` for Qwen3-ASR's
default VAD chunking lookup. The Windows package records the file hash in its
manifest. An application can supply its own file through the session option
`qwen3_asr.vad_model_path`. Silero streaming events are returned by
`audiocpp_stream_push`; the event callback is for sessions that push events.

## macOS Metal SDK

Use the native SDK entry point from the repository root on an Apple Silicon Mac
with Xcode and its selected command line tools. The SDK uses the pinned upstream
Metal backend, links GGML statically, and embeds the shaders in the SDK library.
It uses the same HMI C extensions as the Windows SDK. The default profile uses
Qwen3-ASR, Qwen3-TTS, and VoxCPM2 and can build without an external OpenMP
runtime.

```sh
cmake -S voice/3rd_party/native -B voice/build/macos-metal \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_OSX_ARCHITECTURES=arm64 \
  -DCMAKE_OSX_DEPLOYMENT_TARGET=13.3 -DENGINE_ENABLE_METAL=ON \
  -DENGINE_ENABLE_NATIVE_CPU=OFF
cmake --build voice/build/macos-metal --config Release --parallel
ctest --test-dir voice/build/macos-metal -C Release --output-on-failure
cmake --install voice/build/macos-metal --config Release --prefix voice/build/macos-metal/sdk
```

The Metal smoke test opens the backend explicitly and checks a matrix product
on that device. With Python 3 available, CTest also verifies the Mach-O C exports
against the three SDK headers. The install contains `libaudiocpp.dylib`,
`audiocpp.h`, `audiocpp_hmi.h`, `audiocpp_chat.h`, model specifications,
third-party notices, and the upstream revision. The portable CPU option in the
example keeps the package independent of the build machine's CPU extensions.

Select Metal for an audio inference session with
`audiocpp_backend_config.backend = "metal"`. The Qwen35 chat extension uses
CPU. A macOS CPU build can use `-DENGINE_ENABLE_METAL=OFF` in a separate build
directory.

Use the native SDK entry point and CTest commands above for this curated source
snapshot. The upstream helper's full framework tests and examples require a
complete upstream checkout at the pinned revision.
