#include "capture/playback_reference.hpp"

#include <windows.h>
#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>
#include <wrl/implements.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <future>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace hmi::capture
{
namespace
{
using Microsoft::WRL::ComPtr;

constexpr DWORD kSampleRate = 16000;
constexpr std::int64_t kTicksPerSecond = 10'000'000;
constexpr std::int64_t kSampleTicks = kTicksPerSecond / kSampleRate;
constexpr std::int64_t kHistoryFrames = 40 * kSampleRate;
// Wait for the endpoint to deliver its recent packets before accepting their
// absence as silence. WASAPI can stop sending packets when playback is idle.
constexpr std::int64_t kMinimumSilenceGuardTicks = 300'000;

struct Event
{
    HANDLE handle = nullptr;
    ~Event() { if (handle) CloseHandle(handle); }
};

std::string error_text(HRESULT status)
{
    char text[80]{};
    std::snprintf(text, sizeof(text), "Cannot open the default playback reference (0x%08lX)",
                  static_cast<unsigned long>(status));
    return text;
}

std::wstring endpoint_id(IMMDevice &device)
{
    LPWSTR id = nullptr;
    if (FAILED(device.GetId(&id))) return {};
    const std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> owned(id, CoTaskMemFree);
    return id ? id : L"";
}

class LoopbackActivation final : public Microsoft::WRL::RuntimeClass<
    Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
    IActivateAudioInterfaceCompletionHandler, Microsoft::WRL::FtmBase>
{
public:
    HRESULT open(ComPtr<IAudioClient> &client)
    {
        completed_.handle = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!completed_.handle) return HRESULT_FROM_WIN32(GetLastError());
        parameters_.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
        parameters_.ProcessLoopbackParams.TargetProcessId = GetCurrentProcessId();
        parameters_.ProcessLoopbackParams.ProcessLoopbackMode = PROCESS_LOOPBACK_MODE_EXCLUDE_TARGET_PROCESS_TREE;
        variant_.vt = VT_BLOB;
        variant_.blob.cbSize = sizeof(parameters_);
        variant_.blob.pBlobData = reinterpret_cast<BYTE *>(&parameters_);
        ComPtr<IActivateAudioInterfaceAsyncOperation> operation;
        const HRESULT started = ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK,
            __uuidof(IAudioClient), &variant_, this, &operation);
        if (FAILED(started)) return started;
        if (WaitForSingleObject(completed_.handle, 3000) != WAIT_OBJECT_0)
            return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        if (FAILED(status_)) return status_;
        client = std::move(client_);
        return S_OK;
    }

    STDMETHODIMP ActivateCompleted(IActivateAudioInterfaceAsyncOperation *operation) override
    {
        HRESULT activation = E_FAIL;
        ComPtr<IUnknown> activated;
        status_ = operation->GetActivateResult(&activation, &activated);
        if (SUCCEEDED(status_)) status_ = activation;
        if (SUCCEEDED(status_)) status_ = activated.As(&client_);
        SetEvent(completed_.handle);
        return S_OK;
    }

private:
    AUDIOCLIENT_ACTIVATION_PARAMS parameters_{};
    PROPVARIANT variant_{};
    Event completed_;
    ComPtr<IAudioClient> client_;
    HRESULT status_ = E_FAIL;
};

struct LoopbackStream
{
    Event ready;
    ComPtr<IMMDeviceEnumerator> enumerator;
    ComPtr<IAudioClient> client;
    ComPtr<IAudioCaptureClient> capture;
    std::wstring id;
    WORD channels = 1;
    std::int64_t silence_guard = kMinimumSilenceGuardTicks;

    ~LoopbackStream() { if (client) client->Stop(); }

    HRESULT initialize(WORD count)
    {
        WAVEFORMATEX format{};
        format.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
        format.nChannels = count;
        format.nSamplesPerSec = kSampleRate;
        format.wBitsPerSample = 32;
        format.nBlockAlign = static_cast<WORD>(count * sizeof(float));
        format.nAvgBytesPerSec = kSampleRate * format.nBlockAlign;
        const HRESULT status = client->Initialize(AUDCLNT_SHAREMODE_SHARED,
            AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
            AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
            0, 0, &format, nullptr);
        if (SUCCEEDED(status)) channels = count;
        return status;
    }

    HRESULT open_default()
    {
        HRESULT status = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr,
                                          CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&enumerator));
        if (FAILED(status)) return status;
        ComPtr<IMMDevice> device;
        status = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
        if (FAILED(status)) return status;
        id = endpoint_id(*device.Get());
        if (id.empty()) return E_FAIL;

        constexpr std::array<WORD, 2> formats{2, 1};
        for (const WORD count : formats)
        {
            client.Reset();
            status = device->Activate(__uuidof(IAudioClient), CLSCTX_INPROC_SERVER,
                                     nullptr, reinterpret_cast<void **>(client.GetAddressOf()));
            if (FAILED(status)) return status;
            status = initialize(count);
            if (SUCCEEDED(status)) break;
        }
        return status;
    }

    HRESULT open()
    {
        const auto activation = Microsoft::WRL::Make<LoopbackActivation>();
        HRESULT status = activation ? activation->open(client) : E_OUTOFMEMORY;
        if (SUCCEEDED(status)) status = initialize(2);
        if (FAILED(status)) status = open_default();
        if (FAILED(status)) return status;
        REFERENCE_TIME period = 0;
        if (SUCCEEDED(client->GetDevicePeriod(&period, nullptr)))
            silence_guard = std::max(silence_guard, 2 * period);
        ready.handle = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!ready.handle) return HRESULT_FROM_WIN32(GetLastError());
        status = client->SetEventHandle(ready.handle);
        if (FAILED(status)) return status;
        status = client->GetService(IID_PPV_ARGS(&capture));
        if (FAILED(status)) return status;
        return client->Start();
    }

    bool still_default() const
    {
        if (!enumerator) return true;
        ComPtr<IMMDevice> device;
        return SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device)) &&
               endpoint_id(*device.Get()) == id;
    }
};

std::int64_t sample_position(std::int64_t ticks) noexcept
{
    return ticks / kSampleTicks + (ticks % kSampleTicks >= kSampleTicks / 2 + 1 ? 1 : 0);
}

float normalized_sample(float sample) noexcept
{
    return std::isfinite(sample) ? std::clamp(sample, -1.0f, 1.0f) : 0.0f;
}
}

struct PlaybackReference::Impl
{
    mutable std::mutex mutex;
    std::vector<float> history = std::vector<float>(kHistoryFrames);
    std::vector<float> side_history = std::vector<float>(kHistoryFrames);
    std::int64_t from = 0;
    std::int64_t until = 0;
    bool available = false;
    Event stopped;
    std::thread worker;

    void reset(std::int64_t at, bool active)
    {
        std::lock_guard lock(mutex);
        from = until = at;
        available = active;
    }

    // Called with the history lock. A later packet can replace provisional
    // silence at its own timestamp without shifting the reference timeline.
    void extend(std::int64_t end)
    {
        if (end <= until) return;
        const auto first = std::max(until, end - kHistoryFrames);
        const auto count = static_cast<std::size_t>(end - first);
        const auto offset = static_cast<std::size_t>(first % kHistoryFrames);
        const auto tail = std::min(count, history.size() - offset);
        std::fill_n(history.data() + offset, tail, 0.0f);
        std::fill_n(history.data(), count - tail, 0.0f);
        std::fill_n(side_history.data() + offset, tail, 0.0f);
        std::fill_n(side_history.data(), count - tail, 0.0f);
        from = std::max(from, end - kHistoryFrames);
        until = end;
    }

    void append(const BYTE *data, UINT32 frames, DWORD flags, UINT64 qpc, WORD channels)
    {
        const auto now = PlaybackReference::now_100ns();
        if ((flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR) || qpc == 0 ||
            qpc < static_cast<UINT64>(std::max<std::int64_t>(0, now - 2 * kTicksPerSecond)) ||
            qpc > static_cast<UINT64>(now + kTicksPerSecond))
        {
            reset(sample_position(now), true);
            return;
        }

        const auto first = sample_position(static_cast<std::int64_t>(qpc));
        const auto end = first + frames;
        std::lock_guard lock(mutex);
        if (flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) from = until = first;
        extend(end);
        const auto *pcm = reinterpret_cast<const float *>(data);
        const bool silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0 || pcm == nullptr;
        for (auto frame = std::max(first, from); frame < end; ++frame)
        {
            const auto index = static_cast<std::size_t>(frame - first) * channels;
            const auto position = static_cast<std::size_t>(frame % kHistoryFrames);
            const float left = silent ? 0.0f : pcm[index];
            const float right = !silent && channels == 2 ? pcm[index + 1] : left;
            history[position] = normalized_sample(0.5f * (left + right));
            side_history[position] = normalized_sample(0.5f * (left - right));
        }
    }

    void run(std::promise<std::string> initialized)
    {
        const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(com))
        {
            initialized.set_value(error_text(com));
            return;
        }
        bool announced = false;
        try
        {
            while (WaitForSingleObject(stopped.handle, 0) != WAIT_OBJECT_0)
            {
                LoopbackStream stream;
                const HRESULT status = stream.open();
                if (FAILED(status) && !announced)
                {
                    initialized.set_value(error_text(status));
                    announced = true;
                    break;
                }
                if (SUCCEEDED(status))
                {
                    reset(sample_position(PlaybackReference::now_100ns()), true);
                    if (!announced)
                    {
                        initialized.set_value({});
                        announced = true;
                    }
                    collect(stream);
                    reset(0, false);
                }
                if (WaitForSingleObject(stopped.handle, 200) == WAIT_OBJECT_0) break;
            }
        }
        catch (...)
        {
            if (!announced)
            {
                initialized.set_value("Cannot initialize the default playback reference");
                announced = true;
            }
        }
        if (!announced) initialized.set_value("Playback reference canceled during startup");
        reset(0, false);
        CoUninitialize();
    }

    void collect(LoopbackStream &stream)
    {
        const HANDLE events[]{stopped.handle, stream.ready.handle};
        auto check_at = PlaybackReference::now_100ns() + kTicksPerSecond / 2;
        for (;;)
        {
            const DWORD wait = WaitForMultipleObjects(2, events, FALSE, 20);
            if (wait != WAIT_OBJECT_0 + 1 && wait != WAIT_TIMEOUT) return;

            UINT32 pending = 0;
            HRESULT status = stream.capture->GetNextPacketSize(&pending);
            while (SUCCEEDED(status) && pending != 0)
            {
                BYTE *data = nullptr;
                UINT32 frames = 0;
                DWORD flags = 0;
                UINT64 qpc = 0;
                status = stream.capture->GetBuffer(&data, &frames, &flags, nullptr, &qpc);
                if (status == AUDCLNT_S_BUFFER_EMPTY) break;
                if (FAILED(status)) return;
                append(data, frames, flags, qpc, stream.channels);
                status = stream.capture->ReleaseBuffer(frames);
                if (FAILED(status)) return;
                status = stream.capture->GetNextPacketSize(&pending);
            }
            if (FAILED(status)) return;
            const auto now = PlaybackReference::now_100ns();
            if (now >= check_at)
            {
                if (!stream.still_default()) return;
                check_at = now + kTicksPerSecond / 2;
            }
            std::lock_guard lock(mutex);
            extend(sample_position(std::max<std::int64_t>(0, now - stream.silence_guard)));
        }
    }
};

PlaybackReference::PlaybackReference() : impl_(std::make_unique<Impl>()) {}
PlaybackReference::~PlaybackReference() { stop(); }

bool PlaybackReference::start(std::string *error)
{
    stop();
    if (error) error->clear();
    impl_->stopped.handle = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!impl_->stopped.handle)
    {
        if (error) *error = error_text(HRESULT_FROM_WIN32(GetLastError()));
        return false;
    }
    std::promise<std::string> initialized;
    auto startup = initialized.get_future();
    try
    {
        impl_->worker = std::thread([this, init = std::move(initialized)]() mutable { impl_->run(std::move(init)); });
        const auto failure = startup.get();
        if (failure.empty()) return true;
        if (error) *error = failure;
    }
    catch (...)
    {
        if (error) *error = "Cannot start the playback reference worker";
    }
    stop();
    return false;
}

void PlaybackReference::stop() noexcept
{
    if (impl_->stopped.handle) SetEvent(impl_->stopped.handle);
    if (impl_->worker.joinable()) impl_->worker.join();
    if (impl_->stopped.handle)
    {
        CloseHandle(impl_->stopped.handle);
        impl_->stopped.handle = nullptr;
    }
    impl_->reset(0, false);
    std::lock_guard lock(impl_->mutex);
    SecureZeroMemory(impl_->history.data(), impl_->history.size() * sizeof(float));
    SecureZeroMemory(impl_->side_history.data(), impl_->side_history.size() * sizeof(float));
}

bool PlaybackReference::read(std::int64_t begin_100ns, std::span<float> output, std::span<float> stereo_side) const
{
    if (begin_100ns < 0 || output.size() > impl_->history.size() ||
        (!stereo_side.empty() && stereo_side.size() != output.size())) return false;
    const auto begin = sample_position(begin_100ns);
    std::lock_guard lock(impl_->mutex);
    if (!impl_->available || begin < impl_->from || begin > impl_->until ||
        static_cast<std::int64_t>(output.size()) > impl_->until - begin) return false;
    if (output.empty()) return true;
    const auto offset = static_cast<std::size_t>(begin % kHistoryFrames);
    const auto tail = std::min(output.size(), impl_->history.size() - offset);
    const auto copy = [offset, tail](const std::vector<float> &samples, std::span<float> destination) {
        std::copy_n(samples.data() + offset, tail, destination.begin());
        std::copy_n(samples.data(), destination.size() - tail, destination.begin() + tail);
    };
    copy(impl_->history, output);
    if (!stereo_side.empty()) copy(impl_->side_history, stereo_side);
    return true;
}

std::int64_t PlaybackReference::now_100ns() noexcept
{
    static const auto frequency = [] {
        LARGE_INTEGER value{};
        return QueryPerformanceFrequency(&value) ? value.QuadPart : 0;
    }();
    LARGE_INTEGER current{};
    if (frequency <= 0 || !QueryPerformanceCounter(&current)) return 0;
    return current.QuadPart / frequency * kTicksPerSecond +
           current.QuadPart % frequency * kTicksPerSecond / frequency;
}
}
