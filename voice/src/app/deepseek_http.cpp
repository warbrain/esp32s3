#include "app/deepseek_http.hpp"

#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>

namespace hmi::app::detail
{
namespace
{
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

struct CloseInternet
{
    void operator()(HINTERNET handle) const noexcept { WinHttpCloseHandle(handle); }
};

using Internet = std::unique_ptr<void, CloseInternet>;

class AsyncResponse
{
public:
    explicit AsyncResponse(HINTERNET handle) : handle_(handle) {}

    ~AsyncResponse()
    {
        if (!handle_) return;
        // WinHTTP can dispatch its last callback after closing the request.
        if (WinHttpCloseHandle(handle_.release()) && callbacks_)
        {
            std::unique_lock lock(mutex_);
            changed_.wait(lock, [this] { return closed_; });
        }
    }

    HINTERNET handle() const noexcept { return handle_.get(); }

    bool configure()
    {
        DWORD_PTR context = reinterpret_cast<DWORD_PTR>(this);
        DWORD redirects = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
        if (!WinHttpSetOption(handle(), WINHTTP_OPTION_CONTEXT_VALUE, &context, sizeof(context)) ||
            !WinHttpSetOption(handle(), WINHTTP_OPTION_REDIRECT_POLICY, &redirects, sizeof(redirects))) return false;
        callbacks_ = WinHttpSetStatusCallback(handle(), callback,
            WINHTTP_CALLBACK_FLAG_ALL_COMPLETIONS | WINHTTP_CALLBACK_FLAG_HANDLES, 0) != WINHTTP_INVALID_STATUS_CALLBACK;
        return callbacks_;
    }

    template<class Start>
    std::optional<DWORD> complete(DWORD expected, Clock::time_point deadline,
                                  const std::function<bool()> &pending, Start start)
    {
        if (!pending() || Clock::now() >= deadline) return std::nullopt;
        {
            std::lock_guard lock(mutex_);
            result_ = 0;
            bytes_ = 0;
        }
        if (!start() && GetLastError() != ERROR_IO_PENDING) return std::nullopt;
        std::unique_lock lock(mutex_);
        while (result_ == 0 && pending())
        {
            const auto now = Clock::now();
            if (now >= deadline) return std::nullopt;
            changed_.wait_until(lock, std::min(deadline, now + 50ms));
        }
        return result_ == expected && pending() ? std::optional<DWORD>(bytes_) : std::nullopt;
    }

private:
    static void CALLBACK callback(HINTERNET, DWORD_PTR context, DWORD result, void *, DWORD bytes) noexcept
    {
        if (context == 0) return;
        auto &request = *reinterpret_cast<AsyncResponse *>(context);
        std::lock_guard lock(request.mutex_);
        if (result == WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING) request.closed_ = true;
        else
        {
            request.result_ = result;
            request.bytes_ = bytes;
        }
        request.changed_.notify_one();
    }

    Internet handle_;
    std::mutex mutex_;
    std::condition_variable changed_;
    DWORD result_ = 0;
    DWORD bytes_ = 0;
    bool callbacks_ = false;
    bool closed_ = false;
};
}

std::wstring deepseek_api_key()
{
    std::array<wchar_t, 513> key{};
    const auto size = GetEnvironmentVariableW(L"DEEPSEEK_API_KEY", key.data(), static_cast<DWORD>(key.size()));
    if (size == 0 || size >= key.size() ||
        !std::all_of(key.begin(), key.begin() + size, [](wchar_t ch) { return ch >= L'!' && ch <= L'~'; }))
        return {};
    return std::wstring(key.data(), size);
}

std::optional<DeepSeekHttpReply> request_deepseek(std::string_view body, std::wstring_view key,
    std::size_t maximum_bytes, const std::function<bool()> &pending)
{
    if (!pending()) return std::nullopt;
    const auto deadline = Clock::now() + 22s;
    Internet session(WinHttpOpen(L"Voice/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY,
        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, WINHTTP_FLAG_ASYNC));
    if (!session || !WinHttpSetTimeouts(session.get(), 3000, 4000, 4000, 20000)) return std::nullopt;
    DWORD protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
    if (!WinHttpSetOption(session.get(), WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols)))
    {
        // Older Windows releases may not support TLS 1.3.
        protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
        if (!WinHttpSetOption(session.get(), WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols)))
            return std::nullopt;
    }

    Internet connection(WinHttpConnect(session.get(), L"api.deepseek.com", INTERNET_DEFAULT_HTTPS_PORT, 0));
    if (!connection) return std::nullopt;
    // Buffers must outlive AsyncResponse's HANDLE_CLOSING callback.
    std::array<char, 4096> chunk{};
    std::wstring headers = L"Content-Type: application/json\r\nAuthorization: Bearer ";
    headers.append(key);
    headers.append(L"\r\n");
    AsyncResponse request(WinHttpOpenRequest(connection.get(), L"POST", L"/chat/completions",
        nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE));
    if (!request.handle() || !request.configure()) return std::nullopt;

    const auto length = static_cast<DWORD>(body.size());
    if (!request.complete(WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE, deadline, pending, [&] {
            return WinHttpSendRequest(request.handle(), headers.c_str(), static_cast<DWORD>(headers.size()),
                const_cast<char *>(body.data()), length, length, reinterpret_cast<DWORD_PTR>(&request));
        }) ||
        !request.complete(WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE, deadline, pending, [&] {
            return WinHttpReceiveResponse(request.handle(), nullptr);
        })) return std::nullopt;

    DWORD status = 0;
    DWORD size = sizeof(status);
    if (!WinHttpQueryHeaders(request.handle(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
        WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX)) return std::nullopt;
    DeepSeekHttpReply reply{static_cast<unsigned>(status), {}};
    if (status != 200) return reply;

    for (;;)
    {
        const auto count = request.complete(WINHTTP_CALLBACK_STATUS_READ_COMPLETE, deadline, pending, [&] {
            return WinHttpReadData(request.handle(), chunk.data(), static_cast<DWORD>(chunk.size()), nullptr);
        });
        if (!count || *count > chunk.size() || *count > maximum_bytes - reply.body.size()) return std::nullopt;
        if (*count == 0) return reply;
        reply.body.append(chunk.data(), *count);
    }
}
}
