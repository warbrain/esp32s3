#!/usr/bin/env bash
set -euo pipefail
umask 077

workspace=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd -P)
source_fw=$workspace/firmware/voice/esp32
root=${VOICE_WSL_ROOT:-$HOME/.local/share/voice-esp32/v6.1.1}
variant=${1:-gcc-o2}
profile=${2:-release}
case "$variant" in
    clang-o2) compiler=clang; optimization=PERF ;;
    clang-oz) compiler=clang; optimization=SIZE ;;
    gcc-o2) compiler=gcc; optimization=PERF ;;
    gcc-os) compiler=gcc; optimization=SIZE ;;
    *) printf 'Usage: %s [clang-oz|clang-o2|gcc-os|gcc-o2] [release|task-profile|wake-word]\n' "$0" >&2; exit 2 ;;
esac

die() { printf '%s\n' "$*" >&2; exit 1; }
task_profile=OFF
wake_word=OFF
case "$profile" in
    release) ;;
    task-profile) task_profile=ON; variant+=-task-profile ;;
    wake-word) wake_word=ON; variant+=-wake-word ;;
    *) die "Expected release, task-profile or wake-word, got $profile." ;;
esac
[[ -d $root ]] || die "Missing WSL toolchain directory $root. See docs/wsl-firmware-build.md."
root=$(realpath -- "$root")
case "$(stat -f -c %T -- "$root")" in
    ext2/ext3|btrfs|xfs|tmpfs) ;;
    *) die "Use a Linux filesystem for $root (for example, under the WSL home directory)." ;;
esac
exec 9>"$root/build.lock"
flock 9

export IDF_PATH=$root/esp-idf
export IDF_TOOLS_PATH=$root/toolset
export IDF_PYTHON_ENV_PATH=$root/python
export ESP_IDF_VERSION=6.1.1 IDF_TARGET=esp32s3 IDF_TOOLCHAIN=$compiler
export ESP_ROM_ELF_DIR=$IDF_TOOLS_PATH/tools/esp-rom-elfs/20260528/
tools=$IDF_TOOLS_PATH/tools
clang=$tools/esp-clang/esp-21.1.3_20260408/esp-clang/bin
gcc=$tools/xtensa-esp-elf/esp-15.2.0_20251204/xtensa-esp-elf/bin
ninja=$tools/ninja/1.12.1
export ESP_CLANG_LIBS_PATH=$tools/esp-clang-libs/esp-21.1.3_20260408/esp-clang/lib
export PATH="$IDF_PYTHON_ENV_PATH/bin:$ninja:$gcc:$PATH"
python=$IDF_PYTHON_ENV_PATH/bin/python
revision=051e4c4eb20346e043cdd47bc388fde75ff8af63
if [[ -e $IDF_PATH/.git ]]; then
    unset IDF_SKIP_CHECK_SUBMODULES
    [[ $(git -C "$IDF_PATH" rev-parse HEAD) == "$revision" ]] || die "Expected ESP-IDF 6.1.1 at $IDF_PATH."
elif [[ -f $IDF_PATH/voice-sdk-revision && $(<"$IDF_PATH/voice-sdk-revision") == "$revision" ]]; then
    # The SDK snapshot was created after verifying the recursive Git submodules.
    export IDF_SKIP_CHECK_SUBMODULES=1
else
    die "Expected the pinned ESP-IDF snapshot at $IDF_PATH. See docs/wsl-firmware-build.md."
fi
[[ -x $python && -x $ninja/ninja && -x $gcc/xtensa-esp-elf-gcc ]] || die "Missing native Linux toolchain or Python environment under $root."

if [[ $compiler == clang ]]; then
    [[ -x $clang/clang && -d $ESP_CLANG_LIBS_PATH ]] || die "Missing Linux ESP Clang 21.1.3 or its target runtime libraries."
    export PATH="$clang:$PATH"
    target=$("$clang/clang" --target=xtensa-esp-unknown-elf -mcpu=esp32s3 -dumpmachine)
    compiler_version=$("$clang/clang" --version | sed -n '1p')
else
    target=$("$gcc/xtensa-esp-elf-gcc" -dumpmachine)
    compiler_version=$("$gcc/xtensa-esp-elf-gcc" --version | sed -n '1p')
fi
[[ $target == xtensa* ]] || die "Unexpected target $target."

project=$root/src/firmware/voice/esp32
build=$root/build-$variant
report=$source_fw/build/wsl/$variant
mkdir -p -- "$project/build/quic-deps" "$root/src/firmware/common" "$root/src/firmware/tools" "$build" "$report"
log=$report/build-$(date -u +%Y%m%d-%H%M%S-%N).log
{
    printf 'ESP-IDF %s (%s), %s, Linux workspace %s\n' 6.1.1 "${revision:0:12}" "$variant" "$build"
    printf '%s\n' "$compiler_version"
    "$python" --version
    cmake --version | sed -n '1p'
    printf 'Synchronizing source files into %s\n' "$project"
} | tee "$log"
rsync -rlt --delete --exclude='.git' --exclude='/build*' --exclude='/sdkconfig*old' \
    --exclude='/managed_components' \
    --exclude='/dev_signing_key.pem' --exclude='/voice_quic.local.cmake' \
    --exclude='/voice_quic_ca.local.pem' "$source_fw/" "$project/"
# Reuse the Linux component cache after the first source sync.
if [[ ! -d $project/managed_components && -d $source_fw/managed_components ]]; then
    rsync -rlt -- "$source_fw/managed_components/" "$project/managed_components/"
fi
rsync -rlt --delete --exclude='.git' "$workspace/firmware/common/" "$root/src/firmware/common/"
rsync -rlt --delete --exclude='.git' "$workspace/firmware/tools/" "$root/src/firmware/tools/"
rsync -rlt --delete --exclude='.git' "$source_fw/build/quic-deps/" "$project/build/quic-deps/"
[[ -f $source_fw/dev_signing_key.pem ]] || die "Missing the existing machine-local firmware signing key."
ln -sfn -- "$source_fw/dev_signing_key.pem" "$project/dev_signing_key.pem"
if [[ -f $source_fw/voice_quic.local.cmake ]]; then
    sed -E 's@([A-Z]):[/\\]@/mnt/\L\1/@g' "$source_fw/voice_quic.local.cmake" > "$project/voice_quic.local.cmake"
else
    : > "$project/voice_quic.local.cmake"
fi
if [[ -f $source_fw/voice_quic_ca.local.pem ]]; then
    ln -sfn -- "$source_fw/voice_quic_ca.local.pem" "$project/voice_quic_ca.local.pem"
elif [[ -L $project/voice_quic_ca.local.pem ]]; then
    unlink -- "$project/voice_quic_ca.local.pem"
fi

baseline=${VOICE_WSL_BASE_CONFIG:-$source_fw/build/sdkconfig}
seed=$build/sdkconfig.seed
if [[ -f $baseline ]]; then
    awk -v task_profile="$task_profile" -v wake_word="$wake_word" '
        /^(# )?CONFIG_IDF_TOOLCHAIN([_=]| is not set)/ { next }
        /^(# )?CONFIG_COMPILER_OPTIMIZATION_(DEBUG|SIZE|PERF|NONE)(=| is not set)/ { next }
        wake_word == "ON" && /^(# )?CONFIG_VOICE_WAKEWORD_(ENABLE|TFLM)(=| is not set)/ { next }
        task_profile == "ON" && /^(# )?CONFIG_FREERTOS_(GENERATE_RUN_TIME_STATS|USE_TRACE_FACILITY|USE_STATS_FORMATTING_FUNCTIONS|RUN_TIME_STATS_USING_[A-Z_]+|RUN_TIME_COUNTER_TYPE_[A-Z0-9]+)(=| is not set)/ { next }
        task_profile == "ON" && /^(# )?CONFIG_ESP_TRACE_(LIB_[A-Z_]+|TRANSPORT_[A-Z_]+|TS_SOURCE_[A-Z_]+|ENABLE)(=| is not set)/ { next }
        { print }
    ' "$baseline" > "$seed"
else
    : > "$seed"
fi
printf '\nCONFIG_COMPILER_OPTIMIZATION_%s=y\n' "$optimization" >> "$seed"
if [[ $task_profile == ON ]]; then
    cat >> "$seed" <<'EOF'
CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS=y
CONFIG_FREERTOS_USE_TRACE_FACILITY=y
CONFIG_FREERTOS_USE_STATS_FORMATTING_FUNCTIONS=y
CONFIG_FREERTOS_RUN_TIME_STATS_USING_ESP_TIMER=y
CONFIG_FREERTOS_RUN_TIME_COUNTER_TYPE_U64=y
CONFIG_ESP_TRACE_LIB_EXTERNAL=y
CONFIG_ESP_TRACE_TRANSPORT_NONE=y
CONFIG_ESP_TRACE_TS_SOURCE_ESP_TIMER=y
EOF
fi
if [[ ! -f $build/sdkconfig ]] || ! cmp -s -- "$seed" "$build/sdkconfig.input"; then
    cp -- "$seed" "$build/sdkconfig"
    cp -- "$seed" "$build/sdkconfig.input"
fi
lock=$source_fw/dependencies.lock
if [[ ! -f $build/dependencies.lock ]] || ! cmp -s -- "$lock" "$build/dependencies.lock.input"; then
    cp -- "$lock" "$build/dependencies.lock"
    cp -- "$lock" "$build/dependencies.lock.input"
fi
export IDF_COMPONENT_CONSTRAINTS
IDF_COMPONENT_CONSTRAINTS=$("$python" - "$lock" <<'PY'
import sys

import yaml

with open(sys.argv[1], encoding='utf-8') as stream:
    packages = yaml.safe_load(stream)['dependencies']
print(';'.join(f'{name}=={entry["version"]}' for name, entry in packages.items()
               if entry.get('source', {}).get('type') == 'service'))
PY
)

compile_started=$SECONDS
"$python" "$IDF_PATH/tools/idf.py" -C "$project" -B "$build" \
    -D "IDF_TOOLCHAIN=$compiler" -D VOICE_BUILD_LOCAL_LOCK=ON \
    -D "VOICE_WAKE_WORD=$wake_word" \
    -D "VOICE_FRAME_PROFILE=$task_profile" -D "VOICE_AUDIO_SWITCH_PROFILE=$task_profile" build 2>&1 | tee -a "$log"
printf 'idf_build_elapsed_s=%s\n' "$((SECONDS - compile_started))" | tee -a "$log"
"$python" -m esptool --chip esp32s3 image-info "$build/voice-watch.bin" > "$report/image-info.txt"
"$python" -m esp_idf_size --format json2 "$build/voice-watch.map" > "$report/sections.json"
  cp -- "$build/voice-watch.bin" "$build/voice-watch.map" "$build/voice-watch.elf" \
        "$build/dependencies.lock" "$build/sdkconfig" "$report/"
wc -c -- "$report/voice-watch.bin"
