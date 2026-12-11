#include "net/ble_relay_process.hpp"

#include <winsock2.h>
#include <windows.h>

#include <algorithm>
#include <array>
#include <memory>
#include <string_view>
#include <type_traits>
#include <utility>

namespace hmi::net
{
namespace
{
using namespace std::chrono_literals;
namespace fs = std::filesystem;

// The managed bridge uses these exit codes for failures that a retry cannot fix.
constexpr DWORD kInvalidArguments = 2;
constexpr DWORD kMissingBleak = 3;
constexpr DWORD kAmbiguousDevice = 4;

struct CloseWindowsHandle
{
    void operator()(HANDLE handle) const noexcept { CloseHandle(handle); }
};
using Handle = std::unique_ptr<void, CloseWindowsHandle>;

std::wstring environment(const wchar_t *name)
{
    const DWORD size = GetEnvironmentVariableW(name, nullptr, 0);
    if (size == 0) return {};
    std::wstring value(size, L'\0');
    const DWORD copied = GetEnvironmentVariableW(name, value.data(), size);
    if (copied >= size) return {};
    value.resize(copied);
    return value;
}

bool regular_file(const fs::path &path)
{
    std::error_code error;
    return fs::is_regular_file(path, error);
}

std::string utf8(const fs::path &path)
{
    const auto value = path.u8string();
    return {value.begin(), value.end()};
}

fs::path bridge_script(const fs::path &directory)
{
    const auto deployed = directory / L"tools/ble_voice_bridge.py";
    if (regular_file(deployed)) return deployed;
    for (auto root = directory.parent_path(); !root.empty() && root != root.parent_path(); root = root.parent_path())
    {
        const auto source = root / L"tools/ble_voice_bridge.py";
        if (regular_file(source) && regular_file(root / L"src/main.cpp")) return source;
    }
    return {};
}

std::vector<fs::path> python_candidates(const fs::path &script)
{
    const auto configured = environment(L"VOICE_BLE_PYTHON");
    if (!configured.empty())
    {
        const fs::path path(configured);
        return path.is_absolute() && regular_file(path) ? std::vector<fs::path>{path} : std::vector<fs::path>{};
    }

    std::vector<fs::path> paths;
    const auto add = [&paths](const fs::path &path) {
        if (path.is_absolute() && regular_file(path) && std::find(paths.begin(), paths.end(), path) == paths.end())
            paths.push_back(path);
    };
    const auto add_environment = [&add](const wchar_t *variable) {
        const auto value = environment(variable);
        if (!value.empty()) add(fs::path(value) / L"Scripts/python.exe");
    };
    add(script.parent_path() / L".venv/Scripts/python.exe");
    add(script.parent_path().parent_path() / L".venv/Scripts/python.exe");
    add_environment(L"VIRTUAL_ENV");
    add_environment(L"IDF_PYTHON_ENV_PATH");
    const auto idf_tools = environment(L"IDF_TOOLS_PATH");
    if (!idf_tools.empty()) add(fs::path(idf_tools) / L"tools/python/v6.1.1/venv/Scripts/python.exe");
    const auto system_drive = environment(L"SystemDrive");
    if (!system_drive.empty())
        add(fs::path(system_drive + L"\\Espressif/tools/python/v6.1.1/venv/Scripts/python.exe"));

    const auto path = environment(L"PATH");
    for (std::wstring_view remaining(path); !remaining.empty();)
    {
        const auto separator = remaining.find(L';');
        auto entry = remaining.substr(0, separator);
        if (entry.size() >= 2 && entry.front() == L'"' && entry.back() == L'"')
            entry = entry.substr(1, entry.size() - 2);
        const fs::path directory = fs::path(entry).lexically_normal();
        const fs::path leaf = directory.has_filename() ? directory.filename() : directory.parent_path().filename();
        // The Store alias opens an installer instead of running a background relay.
        if (_wcsicmp(leaf.c_str(), L"WindowsApps") != 0) add(directory / L"python.exe");
        if (separator == std::wstring_view::npos) break;
        remaining.remove_prefix(separator + 1);
    }
    return paths;
}

std::wstring quote_argument(std::wstring_view value)
{
    std::wstring quoted(1, L'"');
    std::size_t slashes = 0;
    for (const wchar_t ch : value)
    {
        if (ch == L'\\') { ++slashes; continue; }
        quoted.append(ch == L'"' ? 2 * slashes + 1 : slashes, L'\\');
        quoted.push_back(ch);
        slashes = 0;
    }
    quoted.append(2 * slashes, L'\\');
    quoted.push_back(L'"');
    return quoted;
}

// Probe with a bind rather than a voice packet, which would change a running relay's peer.
std::optional<bool> port_occupied(int port, int &error)
{
    WSADATA data{};
    error = WSAStartup(MAKEWORD(2, 2), &data);
    if (error != 0) return std::nullopt;
    const SOCKET probe = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (probe != INVALID_SOCKET)
    {
        const BOOL exclusive = TRUE;
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = htons(static_cast<unsigned short>(port));
        if (setsockopt(probe, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                reinterpret_cast<const char *>(&exclusive), sizeof(exclusive)) != 0 ||
            bind(probe, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) != 0)
            error = WSAGetLastError();
        closesocket(probe);
    }
    else
    {
        error = WSAGetLastError();
    }
    WSACleanup();
    if (error == 0) return false;
    if (error == WSAEADDRINUSE || error == WSAEACCES) return true;
    return std::nullopt;
}
}

BleRelayProcess::BleRelayProcess(fs::path executable_directory, int port)
    : executable_directory_(std::move(executable_directory)), port_(port)
{
}

BleRelayProcess::~BleRelayProcess()
{
    stop();
}

bool BleRelayProcess::start(std::string &error)
{
    const auto &python = python_candidates_[python_index_];
    auto command = quote_argument(python.native()) + L" -X utf8 -u " + quote_argument(script_.native()) +
        L" --udp-port " + std::to_wstring(port_) + L" --managed-stdin";
    if (!device_.empty()) command += L" --device=" + quote_argument(device_);

    SECURITY_ATTRIBUTES inherited{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    HANDLE input_read = nullptr;
    HANDLE input_write = nullptr;
    if (!CreatePipe(&input_read, &input_write, &inherited, 0))
    {
        error = "无法建立 BLE 转发的退出信号，Windows 错误 " + std::to_string(GetLastError());
        return false;
    }
    Handle input(input_read);
    Handle shutdown(input_write);
    const HANDLE output_file = CreateFileW(log_.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
        &inherited, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (output_file == INVALID_HANDLE_VALUE)
    {
        error = "无法打开 BLE 日志 " + utf8(log_) + "，Windows 错误 " + std::to_string(GetLastError());
        return false;
    }
    Handle output(output_file);
    Handle job(CreateJobObjectW(nullptr, nullptr));
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!job || !SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
    {
        error = "无法建立受管 BLE 转发，Windows 错误 " + std::to_string(GetLastError());
        return false;
    }

    SIZE_T attribute_size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attribute_size);
    std::vector<std::byte> attribute_storage(attribute_size);
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = input.get();
    startup.StartupInfo.hStdOutput = startup.StartupInfo.hStdError = output.get();
    startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attribute_storage.data());
    if (attribute_size == 0 || !InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &attribute_size))
    {
        error = "无法初始化 BLE 转发进程，Windows 错误 " + std::to_string(GetLastError());
        return false;
    }
    const std::unique_ptr<std::remove_pointer_t<LPPROC_THREAD_ATTRIBUTE_LIST>, decltype(&DeleteProcThreadAttributeList)>
        attributes(startup.lpAttributeList, &DeleteProcThreadAttributeList);
    std::array handles{input.get(), output.get()};
    if (!UpdateProcThreadAttribute(attributes.get(), 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
            handles.data(), sizeof(handles), nullptr, nullptr))
    {
        error = "无法配置 BLE 转发进程，Windows 错误 " + std::to_string(GetLastError());
        return false;
    }

    PROCESS_INFORMATION child{};
    if (!CreateProcessW(python.c_str(), command.data(), nullptr, nullptr, TRUE,
            CREATE_NO_WINDOW | CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT, nullptr,
            executable_directory_.c_str(), &startup.StartupInfo, &child))
    {
        error = "无法通过 " + utf8(python) + " 启动 BLE 转发，Windows 错误 " + std::to_string(GetLastError());
        return false;
    }
    Handle child_process(child.hProcess);
    Handle child_thread(child.hThread);
    if (!AssignProcessToJobObject(job.get(), child_process.get()) ||
        ResumeThread(child_thread.get()) == static_cast<DWORD>(-1))
    {
        const auto code = GetLastError();
        TerminateProcess(child_process.get(), 1);
        WaitForSingleObject(child_process.get(), 2000);
        error = "无法启动受管 BLE 转发，Windows 错误 " + std::to_string(code);
        return false;
    }
    job_ = job.release();
    process_ = child_process.release();
    shutdown_pipe_ = shutdown.release();
    return true;
}

void BleRelayProcess::stop() noexcept
{
    if (shutdown_pipe_) CloseHandle(std::exchange(shutdown_pipe_, nullptr));
    const bool done = !process_ || WaitForSingleObject(process_, 3000) == WAIT_OBJECT_0;
    if (job_) CloseHandle(std::exchange(job_, nullptr));
    if (process_)
    {
        if (!done) WaitForSingleObject(process_, 1000);
        CloseHandle(std::exchange(process_, nullptr));
    }
}

std::optional<BleRelayNotice> BleRelayProcess::poll(bool relay_responding)
{
    const auto now = std::chrono::steady_clock::now();
    if (now < next_poll_) return std::nullopt;
    next_poll_ = now + 1s;
    if (process_)
    {
        if (WaitForSingleObject(process_, 0) == WAIT_TIMEOUT)
        {
            if (relay_responding) retry_seconds_ = 1;
            return std::nullopt;
        }
        DWORD exit_code = 1;
        GetExitCodeProcess(process_, &exit_code);
        stop();
        if (exit_code == kMissingBleak && ++python_index_ < python_candidates_.size())
            return BleRelayNotice{false, "当前 Python 缺少 BLE 依赖，正在尝试另一个 Python 环境。"};
        if (exit_code == kMissingBleak)
        {
            blocked_ = true;
            return BleRelayNotice{true, "Python 缺少 BLE 依赖。请按 " + utf8(script_.parent_path() / L"requirements-ble.txt") +
                " 安装依赖，或通过 VOICE_BLE_PYTHON 指定已有环境。日志 " + utf8(log_)};
        }
        if (exit_code == kInvalidArguments || exit_code == kAmbiguousDevice)
        {
            blocked_ = true;
            return BleRelayNotice{true, "BLE 转发需要检查配置。如果附近有多块手表，请通过 VOICE_BLE_DEVICE 指定名称或地址。日志 " +
                utf8(log_)};
        }
        next_poll_ = now + std::chrono::seconds(retry_seconds_);
        retry_seconds_ = std::min(30u, retry_seconds_ * 2);
        return BleRelayNotice{true, "BLE 转发已退出，正在准备重启。退出码 " + std::to_string(exit_code) +
            "，日志 " + utf8(log_)};
    }

    int error_code = 0;
    const auto occupied = port_occupied(port_, error_code);
    if (!occupied)
    {
        next_poll_ = now + 30s;
        return BleRelayNotice{true, "无法检查本机 BLE 转发端口，Windows 错误 " + std::to_string(error_code)};
    }
    if (*occupied)
    {
        if (relay_responding)
        {
            const bool first_response = !external_confirmed_;
            external_confirmed_ = true;
            occupied_since_ = now;
            warned_about_port_ = false;
            if (first_response) return BleRelayNotice{false, "已复用当前运行的 BLE 转发。"};
        }
        else if (occupied_since_ == std::chrono::steady_clock::time_point{})
        {
            occupied_since_ = now;
        }
        else if (now - occupied_since_ >= 8s && !warned_about_port_)
        {
            warned_about_port_ = true;
            return BleRelayNotice{true, "本机 UDP " + std::to_string(port_) +
                " 已占用，但尚未收到 BLE 转发响应。请检查运行中的转发或端口占用。"};
        }
        return std::nullopt;
    }
    occupied_since_ = {};
    external_confirmed_ = false;
    warned_about_port_ = false;
    if (blocked_) return std::nullopt;
    if (!configured_)
    {
        script_ = bridge_script(executable_directory_);
        if (script_.empty())
        {
            blocked_ = true;
            return BleRelayNotice{true, "找不到 BLE 转发脚本 tools/ble_voice_bridge.py。请重新构建或部署 Voice。"};
        }
        python_candidates_ = python_candidates(script_);
        if (python_candidates_.empty())
        {
            blocked_ = true;
            return BleRelayNotice{true, "找不到可用的 Python。请通过 VOICE_BLE_PYTHON 指定 python.exe 的绝对路径。"};
        }
        device_ = environment(L"VOICE_BLE_DEVICE");
        const auto directory = executable_directory_ / L"logs";
        std::error_code error;
        fs::create_directories(directory, error);
        if (error)
        {
            blocked_ = true;
            return BleRelayNotice{true, "无法创建 BLE 日志目录 " + utf8(directory)};
        }
        log_ = directory / (L"ble-bridge-" + std::to_wstring(GetCurrentProcessId()) + L".log");
        configured_ = true;
    }
    std::string error;
    if (start(error)) return BleRelayNotice{false, "Starting BLE bridge. Log: " + utf8(log_)};
    next_poll_ = now + std::chrono::seconds(retry_seconds_);
    retry_seconds_ = std::min(30u, retry_seconds_ * 2);
    return BleRelayNotice{true, std::move(error)};
}
}
