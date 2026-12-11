#include "audio/stereo_spatial_beamformer.hpp"
#include "base/project_paths.hpp"
#include "engine/audio_preprocessor.hpp"
#include "engine/native_client.hpp"
#include "util/json_writer.hpp"

#include <psapi.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace
{
using Clock = std::chrono::steady_clock;
using Value = hmi::util::json::Value;
using hmi::audio::MicrophoneCalibration;
using hmi::audio::StereoBeamformerFrameMode;
using hmi::audio::StereoSpatialBeamformer;
constexpr double kSampleRate = 16000;

struct Options
{
    std::filesystem::path input, output, report, vad_model, spatial_output;
    std::array<MicrophoneCalibration, 2> calibration{};
    int channels = 2;
    std::size_t chunk = 4000;
    int iterations = 1;
};

bool read_calibration(Options &selected, std::wstring_view key, const std::wstring &value)
{
    constexpr std::wstring_view left = L"--left-", right = L"--right-";
    const bool is_left = key.starts_with(left);
    if (!is_left && !key.starts_with(right)) return false;
    auto &mic = selected.calibration[is_left ? 0 : 1];
    key.remove_prefix(is_left ? left.size() : right.size());
    if (key == L"inverted" && (value == L"0" || value == L"1")) mic.inverted = value == L"1";
    else if (key == L"gain" || key == L"delay")
    {
        std::size_t consumed = 0;
        const float number = std::stof(value, &consumed);
        if (consumed != value.size()) throw std::runtime_error("invalid microphone calibration value");
        if (key == L"gain") mic.gain = number;
        else mic.delay_samples = number;
    }
    else return false;
    if (!hmi::audio::valid_microphone_calibration(mic))
        throw std::runtime_error("microphone gain must be 0.25..4 and delay 0..8 samples at 16 kHz");
    return true;
}

std::filesystem::path project_path(const std::filesystem::path &path, bool build_only = false)
{
    std::filesystem::path selected;
    std::string error;
    if (!hmi::base::resolve_project_path(path, hmi::base::process_directory(), selected, &error))
        throw std::runtime_error(error);
    if (build_only)
    {
        const auto build = std::filesystem::weakly_canonical(
            hmi::base::project_root(hmi::base::process_directory()) / L"build");
        auto part = selected.begin();
        for (const auto &root_part : build)
        {
            if (part == selected.end() || CompareStringOrdinal(root_part.c_str(), -1, part->c_str(), -1, TRUE) != CSTR_EQUAL)
                throw std::runtime_error("probe outputs must stay in project/build");
            ++part;
        }
    }
    return selected;
}

Options options(int argc, wchar_t **argv)
{
    Options selected;
    for (int index = 1; index < argc; ++index)
    {
        const std::wstring key = argv[index];
        if (++index == argc) throw std::runtime_error("missing option value");
        const std::wstring value = argv[index];
        if (key == L"--input") selected.input = value;
        else if (key == L"--output") selected.output = value;
        else if (key == L"--report") selected.report = value;
        else if (key == L"--vad-model") selected.vad_model = value;
        else if (key == L"--spatial-output") selected.spatial_output = value;
        else if (key == L"--channels" && (value == L"1" || value == L"2")) selected.channels = value == L"1" ? 1 : 2;
        else if (key == L"--chunk")
        {
            std::size_t consumed = 0;
            const auto count = std::stoul(value, &consumed);
            if (consumed != value.size() || count == 0 || count > 480000) throw std::runtime_error("chunk must be 1..480000");
            selected.chunk = count;
        }
        else if (key == L"--iterations")
        {
            std::size_t consumed = 0;
            selected.iterations = std::stoi(value, &consumed);
            if (consumed != value.size() || selected.iterations < 1 || selected.iterations > 20)
                throw std::runtime_error("iterations must be 1..20");
        }
        else if (!read_calibration(selected, key, value)) throw std::runtime_error("invalid probe option");
    }
    if (selected.input.empty() || selected.output.empty() || selected.report.empty())
        throw std::runtime_error("input, output and report are required");
    selected.input = project_path(selected.input);
    selected.output = project_path(selected.output, true);
    selected.report = project_path(selected.report, true);
    if (!selected.vad_model.empty()) selected.vad_model = project_path(selected.vad_model);
    if (!selected.spatial_output.empty())
    {
        if (selected.channels != 2) throw std::runtime_error("spatial comparison requires stereo input");
        selected.spatial_output = project_path(selected.spatial_output, true);
    }
    else if (std::any_of(selected.calibration.begin(), selected.calibration.end(), [](const auto &mic) {
        return mic.gain != 1.0f || mic.delay_samples != 0.0f || mic.inverted;
    })) throw std::runtime_error("microphone calibration requires --spatial-output");
    const std::array paths{selected.input, selected.vad_model, selected.output, selected.report, selected.spatial_output};
    for (std::size_t i = 2; i < paths.size(); ++i)
    {
        if (paths[i].empty()) continue;
        for (std::size_t j = 0; j < i; ++j)
        {
            if (paths[j].empty()) continue;
            std::error_code error;
            if (CompareStringOrdinal(paths[i].c_str(), -1, paths[j].c_str(), -1, TRUE) == CSTR_EQUAL ||
                std::filesystem::equivalent(paths[i], paths[j], error))
                throw std::runtime_error("probe input, model and outputs must use distinct files");
        }
    }
    return selected;
}

double elapsed(Clock::time_point start)
{
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

double process_cpu_ms()
{
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user))
        throw std::runtime_error("cannot read process CPU time");
    const auto ticks = [](FILETIME time) {
        return (static_cast<std::uint64_t>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
    };
    return static_cast<double>(ticks(kernel) + ticks(user)) / 10000.0;
}

Value memory_json()
{
    PROCESS_MEMORY_COUNTERS_EX counters{};
    counters.cb = sizeof(counters);
    if (!GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&counters), sizeof(counters)))
        throw std::runtime_error("cannot read process memory");
    return Value(Value::Object{
        {"working_set_mib", Value(static_cast<double>(counters.WorkingSetSize) / 1048576.0)},
        {"private_mib", Value(static_cast<double>(counters.PrivateUsage) / 1048576.0)},
        {"peak_working_set_mib", Value(static_cast<double>(counters.PeakWorkingSetSize) / 1048576.0)}});
}

std::vector<float> read_pcm(const Options &selected)
{
    std::ifstream file(selected.input, std::ios::binary | std::ios::ate);
    if (!file) throw std::runtime_error("cannot open input PCM");
    const auto length = file.tellg();
    const auto block = static_cast<std::streamoff>(sizeof(float) * selected.channels);
    if (length <= 0 || length % block != 0 || length / block > 480000)
        throw std::runtime_error("input must contain 1..480000 complete float32 frames at 16000 Hz");
    std::vector<float> samples(static_cast<std::size_t>(length) / sizeof(float));
    file.seekg(0);
    if (!file.read(reinterpret_cast<char *>(samples.data()), static_cast<std::streamsize>(length)))
        throw std::runtime_error("cannot read input PCM");
    if (!std::all_of(samples.begin(), samples.end(), [](float value) { return std::isfinite(value); }))
        throw std::runtime_error("input PCM must be finite");
    return samples;
}

Value frontend_json(const hmi::engine::AudioPreprocessorStatistics &s)
{
    return Value(Value::Object{
        {"input_frames", Value(static_cast<double>(s.input_frames))},
        {"output_frames", Value(static_cast<double>(s.output_frames))},
        {"pending_frames", Value(static_cast<double>(s.pending_frames))},
        {"vad_chunks", Value(static_cast<double>(s.vad_chunks))},
        {"voiced_chunks", Value(static_cast<double>(s.voiced_chunks))},
        {"uncertain_chunks", Value(static_cast<double>(s.uncertain_chunks))},
        {"speech_seen", Value(s.speech_seen)},
        {"max_vad_probability", Value(static_cast<double>(s.max_vad_probability))},
        {"vad_ms", Value(s.vad_ms)}, {"wall_ms", Value(s.wall_ms)}});
}

void process_frontend(hmi::engine::AudioPreprocessor &frontend, std::span<const float> mono, std::size_t chunk_size,
                      std::uint64_t request, std::vector<float> &output)
{
    std::string error;
    if (!frontend.begin(request, &error)) throw std::runtime_error(error);
    output.clear();
    output.reserve(mono.size());
    std::vector<float> chunk;
    while (!mono.empty())
    {
        const auto count = std::min(chunk_size, mono.size());
        if (!frontend.push(mono.data(), count, chunk, &error)) throw std::runtime_error(error);
        output.insert(output.end(), chunk.begin(), chunk.end());
        mono = mono.subspan(count);
    }
    if (!frontend.finish(chunk, &error)) throw std::runtime_error(error);
    output.insert(output.end(), chunk.begin(), chunk.end());
}

struct SignalStatistics
{
    double sum_squares = 0.0;
    double peak = 0.0;

    void add(double sample)
    {
        sum_squares += sample * sample;
        peak = std::max(peak, std::abs(sample));
    }

    double rms(std::size_t frames) const { return std::sqrt(sum_squares / static_cast<double>(frames)); }
};

SignalStatistics signal_statistics(std::span<const float> samples, std::size_t expected_size)
{
    if (samples.size() != expected_size) throw std::runtime_error("processed PCM duration invalid");
    SignalStatistics stats;
    for (const float sample : samples)
    {
        if (!std::isfinite(sample)) throw std::runtime_error("processed PCM value invalid");
        stats.add(sample);
    }
    return stats;
}

Value spatial_json(const Options &selected, std::span<const float> input, std::span<const float> mean,
                   hmi::engine::AudioPreprocessor &frontend, std::uint64_t request, std::vector<float> &output)
{
    const auto started = Clock::now();
    const auto cpu_started = process_cpu_ms();
    const auto frames = mean.size();
    std::vector<float> mono(frames);
    StereoSpatialBeamformer spatial;
    if (!spatial.set_calibration(selected.calibration)) throw std::runtime_error("invalid spatial calibration");
    std::size_t balanced = 0, speech = 0, noise = 0, fallback = 0;
    for (std::size_t offset = 0; offset < frames; offset += StereoSpatialBeamformer::kFrameSamples)
    {
        const auto count = std::min(StereoSpatialBeamformer::kFrameSamples, frames - offset);
        switch (spatial.process_frame(input.subspan(offset * 2, count * 2), std::span(mono).subspan(offset, count), true))
        {
        case StereoBeamformerFrameMode::Balanced: ++balanced; break;
        case StereoBeamformerFrameMode::SpeechProtected: ++speech; break;
        case StereoBeamformerFrameMode::NoiseCandidate: ++noise; break;
        case StereoBeamformerFrameMode::PairFallback: ++fallback; break;
        case StereoBeamformerFrameMode::Synthetic: throw std::runtime_error("spatial probe treats all input frames as real");
        }
    }
    const double spatial_ms = elapsed(started);
    process_frontend(frontend, mono, selected.chunk, request, output);
    const double total_wall_ms = elapsed(started);
    const double cpu_ms = process_cpu_ms() - cpu_started;
    const auto stats = signal_statistics(output, frames);
    SignalStatistics left, right, correction, raw_mix, spatial_mix;
    double cross = 0.0;
    for (std::size_t i = 0; i < frames; ++i)
    {
        const double l = input[2 * i];
        const double r = input[2 * i + 1];
        left.add(l);
        right.add(r);
        cross += l * r;
        raw_mix.add(mean[i]);
        spatial_mix.add(mono[i]);
        correction.add(static_cast<double>(mean[i]) - mono[i]);
    }
    const auto correlation_norm = std::sqrt(left.sum_squares * right.sum_squares);
    const auto calibration_json = [](const auto &mic) {
        return Value(Value::Object{{"gain", Value(static_cast<double>(mic.gain))},
                                   {"delay_samples", Value(static_cast<double>(mic.delay_samples))},
                                   {"inverted", Value(mic.inverted)}});
    };
    return Value(Value::Object{
        {"filter", Value("dual_mic_guarded_gsc")},
        {"left_calibration", calibration_json(selected.calibration[0])},
        {"right_calibration", calibration_json(selected.calibration[1])},
        {"left_rms", Value(left.rms(frames))}, {"right_rms", Value(right.rms(frames))},
        {"stereo_correlation", correlation_norm > 0 ? Value(std::clamp(cross / correlation_norm, -1.0, 1.0)) : Value()},
        {"balanced_blocks", Value(static_cast<double>(balanced))}, {"speech_blocks", Value(static_cast<double>(speech))},
        {"noise_blocks", Value(static_cast<double>(noise))}, {"fallback_blocks", Value(static_cast<double>(fallback))},
        {"raw_mix_rms", Value(raw_mix.rms(frames))}, {"spatial_mix_rms", Value(spatial_mix.rms(frames))},
        {"mix_difference_rms", Value(correction.rms(frames))},
        {"rms", Value(stats.rms(frames))}, {"peak", Value(stats.peak)},
        {"processing_ms", Value(spatial_ms)}, {"total_wall_ms", Value(total_wall_ms)}, {"process_cpu_ms", Value(cpu_ms)},
        {"frontend", frontend_json(frontend.statistics())}});
}

void write_pcm(const std::filesystem::path &path, std::span<const float> output)
{
    std::filesystem::create_directories(path.parent_path());
    std::ofstream pcm(path, std::ios::binary | std::ios::trunc);
    if (!pcm.write(reinterpret_cast<const char *>(output.data()), static_cast<std::streamsize>(output.size_bytes())))
        throw std::runtime_error("cannot write processed PCM");
}

}

int wmain(int argc, wchar_t **argv)
{
    try
    {
        if (argc == 1 || (argc == 2 && std::wstring(argv[1]) == L"--help"))
        {
            std::puts("Usage: hmi_audio_frontend_probe --input PCM.f32 --channels 1|2 --output BUILD.f32 --report BUILD.json\n"
                "  [--vad-model MODEL.safetensors] [--chunk 4000] [--iterations 1]\n"
                "  [--spatial-output BUILD.f32] [--left-gain 1] [--right-gain 1] [--left-delay 0] [--right-delay 0]\n"
                "  [--left-inverted 0|1] [--right-inverted 0|1]\n"
                "Input is 16000 Hz interleaved float32. Spatial comparison requires two real channels.\n"
                "It writes mean-mix and calibrated guarded GSC with the same frontend settings.\n"
                "Outputs stay in project/build. No capture, playback or text input.");
            return 0;
        }
        const auto selected = options(argc, argv);
        const auto input = read_pcm(selected);
        const auto frames = input.size() / static_cast<std::size_t>(selected.channels);
        hmi::engine::Client client;
        std::string error;
        const auto sdk_started = Clock::now();
        if (!client.open(&error)) throw std::runtime_error(error);
        const auto sdk_ms = elapsed(sdk_started);
        hmi::engine::AudioPreprocessor frontend;
        hmi::engine::AudioPreprocessorConfig config;
        config.vad_enabled = !selected.vad_model.empty();
        config.vad_model = selected.vad_model;
        if (!frontend.open(client, config, &error)) throw std::runtime_error(error);
        Value::Array reports;
        std::vector<float> output, spatial_output;
        for (int iteration = 1; iteration <= selected.iterations; ++iteration)
        {
            const auto started = Clock::now();
            const auto cpu_started = process_cpu_ms();
            std::vector<float> mono(frames);
            for (std::size_t i = 0; i < frames; ++i)
                mono[i] = selected.channels == 1 ? input[i] : 0.5f * (input[2 * i] + input[2 * i + 1]);
            const auto request = static_cast<std::uint64_t>(iteration);
            process_frontend(frontend, mono, selected.chunk, request, output);
            const double total_wall_ms = elapsed(started);
            const double cpu_ms = process_cpu_ms() - cpu_started;
            const auto stats = signal_statistics(output, frames);
            Value::Object report{
                {"iteration", Value(static_cast<double>(iteration))}, {"sdk_open_ms", Value(sdk_ms)},
                {"audio_seconds", Value(static_cast<double>(frames) / kSampleRate)},
                {"total_wall_ms", Value(total_wall_ms)}, {"rms", Value(stats.rms(frames))}, {"peak", Value(stats.peak)},
                {"process_cpu_ms", Value(cpu_ms)}, {"memory", memory_json()},
                {"frontend", frontend_json(frontend.statistics())}};
            if (!selected.spatial_output.empty())
                report.emplace("spatial", spatial_json(selected, input, mono, frontend,
                    request + static_cast<std::uint64_t>(selected.iterations), spatial_output));
            reports.emplace_back(std::move(report));
        }
        write_pcm(selected.output, output);
        if (!selected.spatial_output.empty()) write_pcm(selected.spatial_output, spatial_output);
        std::filesystem::create_directories(selected.report.parent_path());
        const auto report = hmi::util::json::stringify(Value(std::move(reports)));
        std::ofstream json(selected.report, std::ios::binary | std::ios::trunc);
        if (!(json << report << '\n')) throw std::runtime_error("cannot write statistics report");
        std::puts(report.c_str());
        return 0;
    }
    catch (const std::exception &error)
    {
        std::fprintf(stderr, "Audio frontend probe failed: %s\n", error.what());
        return 1;
    }
}
