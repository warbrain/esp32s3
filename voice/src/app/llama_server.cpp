#include "app/llama_server.hpp"

#include <winsock2.h>
#include <windows.h>
#include <bcrypt.h>
#include <iphlpapi.h>

#include <array>
#include <string_view>
#include <utility>
#include <vector>

namespace hmi::app
{
namespace
{
int free_loopback_port() noexcept
{
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return 0;
    const SOCKET socket_handle = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    int port = 0;
    if (socket_handle != INVALID_SOCKET)
    {
        sockaddr_in endpoint{};
        endpoint.sin_family = AF_INET;
        endpoint.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        int length = static_cast<int>(sizeof(endpoint));
        if (bind(socket_handle, reinterpret_cast<const sockaddr *>(&endpoint), length) == 0 &&
            getsockname(socket_handle, reinterpret_cast<sockaddr *>(&endpoint), &length) == 0)
            port = ntohs(endpoint.sin_port);
        closesocket(socket_handle);
    }
    WSACleanup();
    return port;
}

std::string make_api_key()
{
    std::array<unsigned char, 16> random{};
    if (BCryptGenRandom(nullptr, random.data(), static_cast<ULONG>(random.size()),
            BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) return {};
    constexpr char hex[] = "0123456789abcdef";
    std::string key;
    key.reserve(random.size() * 2);
    for (const auto byte : random)
    {
        key.push_back(hex[byte >> 4]);
        key.push_back(hex[byte & 15]);
    }
    return key;
}

// Quote a single argument for the Windows CRT parser.
std::wstring quote_argument(std::wstring_view value)
{
    std::wstring result(1, L'"');
    std::size_t backslashes = 0;
    for (const wchar_t ch : value)
    {
        if (ch == L'\\') { ++backslashes; continue; }
        result.append(ch == L'"' ? 2 * backslashes + 1 : backslashes, L'\\');
        result.push_back(ch);
        backslashes = 0;
    }
    result.append(2 * backslashes, L'\\');
    result.push_back(L'"');
    return result;
}
}

LlamaServer::~LlamaServer()
{
    stop();
}

bool LlamaServer::start(const LlamaServerOptions &options, std::string &error)
{
    if (running() && options_ == options) return true;
    stop();
    std::error_code path_error;
    const auto executable = std::filesystem::absolute(options.executable, path_error);
    if (path_error || !std::filesystem::is_regular_file(executable, path_error))
    {
        error = "找不到 llama-server 程序";
        return false;
    }
    DWORD executable_type = 0;
    if (!GetBinaryTypeW(executable.c_str(), &executable_type) ||
        (executable_type != SCS_32BIT_BINARY && executable_type != SCS_64BIT_BINARY))
    {
        error = "llama-server 需要有效的 32 位或 64 位 Windows 可执行文件";
        return false;
    }
    const auto weights = std::filesystem::absolute(options.weights, path_error);
    if (path_error || !std::filesystem::is_regular_file(weights, path_error))
    {
        error = "找不到本地模型权重";
        return false;
    }
    const int port = free_loopback_port();
    auto api_key = make_api_key();
    if (port == 0 || api_key.empty())
    {
        error = "无法为本地模型建立运行环境";
        return false;
    }
    const std::filesystem::path alias(std::u8string(options.alias.begin(), options.alias.end()));
    auto command = quote_argument(executable.native()) + L" --model " + quote_argument(weights.native()) +
        L" --alias " + quote_argument(alias.native()) +
        L" --host 127.0.0.1 --port " + std::to_wstring(port) +
        L" --ctx-size 4096 --parallel 1 --gpu-layers " + std::to_wstring(options.gpu_layers) +
        L" --threads 8 --reasoning off --no-webui --api-key " + std::wstring(api_key.begin(), api_key.end());
    const auto directory = executable.parent_path();
    options_ = options;
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!job || !SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
    {
        if (job) CloseHandle(job);
        error = "无法为本地模型建立运行环境";
        return false;
    }
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION child{};
    if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, directory.c_str(), &startup, &child))
    {
        const auto code = GetLastError();
        CloseHandle(job);
        error = "无法启动 llama-server，错误 " + std::to_string(code);
        return false;
    }
    if (!AssignProcessToJobObject(job, child.hProcess) || ResumeThread(child.hThread) == static_cast<DWORD>(-1))
    {
        const auto code = GetLastError();
        TerminateProcess(child.hProcess, 1);
        WaitForSingleObject(child.hProcess, 2000);
        CloseHandle(child.hThread);
        CloseHandle(child.hProcess);
        CloseHandle(job);
        error = "无法启动受管的本地模型进程，错误 " + std::to_string(code);
        return false;
    }
    CloseHandle(child.hThread);
    job_ = job;
    process_ = child.hProcess;
    process_id_ = child.dwProcessId;
    port_ = port;
    api_key_ = std::move(api_key);
    return true;
}

void LlamaServer::stop() noexcept
{
    if (job_) CloseHandle(std::exchange(job_, nullptr));
    if (process_)
    {
        WaitForSingleObject(process_, 2000);
        CloseHandle(std::exchange(process_, nullptr));
    }
    process_id_ = 0;
    port_ = 0;
    api_key_.clear();
}

bool LlamaServer::running() const noexcept
{
    return process_ && WaitForSingleObject(process_, 0) == WAIT_TIMEOUT;
}

std::optional<bool> LlamaServer::owns_loopback_listener() const
{
    if (!running()) return false;
    DWORD size = 0;
    const auto size_result = GetExtendedTcpTable(nullptr, &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0);
    if (size_result == ERROR_ACCESS_DENIED || size_result == ERROR_NOT_SUPPORTED) return std::nullopt;
    if (size_result != ERROR_INSUFFICIENT_BUFFER) return false;
    std::vector<unsigned char> bytes(size);
    if (GetExtendedTcpTable(bytes.data(), &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0) != NO_ERROR)
        return false;
    const auto &table = *reinterpret_cast<const MIB_TCPTABLE_OWNER_PID *>(bytes.data());
    for (DWORD i = 0; i < table.dwNumEntries; ++i)
    {
        const auto &row = table.table[i];
        if (row.dwOwningPid == process_id_ && row.dwLocalAddr == htonl(INADDR_LOOPBACK) &&
            ntohs(static_cast<unsigned short>(row.dwLocalPort)) == port_) return true;
    }
    return false;
}
}
