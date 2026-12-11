#include "app/voice_archive.hpp"

#include "base/project_paths.hpp"
#include "util/json_writer.hpp"

#include <chrono>
#include <fstream>
#include <ostream>
#include <utility>

namespace hmi::app
{
namespace
{
bool fail(std::string *error, std::string_view message)
{
    if (error) *error = message;
    return false;
}

bool file_error(std::string *error, std::string_view operation)
{
    const auto code = GetLastError();
    return fail(error, std::string(operation) + " (Windows error " + std::to_string(code) + ")");
}

struct ArchiveFile
{
    HANDLE handle;
    ~ArchiveFile() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
};

std::string archive_line(std::string_view run_id, const VoiceArchiveTurn &turn)
{
    using util::json::Value;
    const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch());
    Value::Object fields{{"schema", Value(1.0)}, {"run_id", Value(std::string(run_id))},
        {"request_id", Value(std::to_string(turn.request_id))}, {"recorded_at_ms", Value(static_cast<double>(now.count()))}};
    if (turn.kind == VoiceArchiveTurn::Kind::Assistant)
    {
        fields.emplace("kind", Value("assistant"));
        fields.emplace("reply", Value(std::string(turn.text)));
        if (!turn.question.empty()) fields.emplace("question", Value(std::string(turn.question)));
        if (!turn.choices.empty())
        {
            Value::Array choices;
            for (const auto &choice : turn.choices) choices.emplace_back(choice);
            fields.emplace("choices", Value(std::move(choices)));
        }
    }
    else
    {
        fields.emplace("kind", Value("transcript"));
        fields.emplace("text", Value(std::string(turn.text)));
        if (!turn.application.empty()) fields.emplace("application", Value(std::string(turn.application)));
        if (!turn.delivery.empty()) fields.emplace("delivery", Value(std::string(turn.delivery)));
    }
    return util::json::stringify(Value(std::move(fields))) + '\n';
}
}

bool append_voice_archive(const std::filesystem::path &base_directory, std::string_view run_id,
                          const VoiceArchiveTurn &turn, std::string *error)
{
    if (turn.request_id == 0 || turn.text.empty() || run_id.empty())
        return fail(error, "history entry is missing its identity or text");
    auto line = archive_line(run_id, turn);
    if (line.size() >= MAXDWORD) return fail(error, "history entry is too large");

    std::filesystem::path path;
    if (!base::resolve_project_path(voice_archive_relative_path, base_directory, path, error)) return false;
    std::error_code directory_error;
    std::filesystem::create_directories(path.parent_path(), directory_error);
    if (directory_error) return fail(error, "cannot create the local voice history directory");
    if (!base::resolve_project_path(voice_archive_relative_path, base_directory, path, error)) return false;
    ArchiveFile file{CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr)};
    if (file.handle == INVALID_HANDLE_VALUE) return file_error(error, "cannot open local voice history");

    // Lock a byte past the end of the file so export can read as a writer appends.
    OVERLAPPED lock{};
    lock.Offset = MAXDWORD;
    lock.OffsetHigh = 0x7ffffffe;
    if (!LockFileEx(file.handle, LOCKFILE_EXCLUSIVE_LOCK, 0, 1, 0, &lock))
        return file_error(error, "cannot lock local voice history");
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file.handle, &size)) return file_error(error, "cannot check local voice history size");
    if (size.QuadPart > 0)
    {
        LARGE_INTEGER previous{};
        previous.QuadPart = size.QuadPart - 1;
        if (!SetFilePointerEx(file.handle, previous, nullptr, FILE_BEGIN))
            return file_error(error, "cannot seek to the end of local voice history");
        char last = 0;
        DWORD read = 0;
        if (!ReadFile(file.handle, &last, 1, &read, nullptr))
            return file_error(error, "cannot check the end of local voice history");
        if (read != 1) return fail(error, "local voice history changed during append");
        if (last != '\n') line.insert(line.begin(), '\n');
    }
    DWORD written = 0;
    const auto bytes = static_cast<DWORD>(line.size());
    if (!WriteFile(file.handle, line.data(), bytes, &written, nullptr))
        return file_error(error, "cannot append local voice history");
    if (written != bytes) return fail(error, "local voice history append was incomplete");
    if (!FlushFileBuffers(file.handle)) return file_error(error, "cannot flush local voice history");
    return true;
}

bool write_voice_archive(std::ostream &output, const std::filesystem::path &base_directory, std::string *error)
{
    std::filesystem::path path;
    if (!base::resolve_project_path(voice_archive_relative_path, base_directory, path, error)) return false;
    std::error_code file_status;
    const auto exists = std::filesystem::exists(path, file_status);
    if (file_status) return fail(error, "cannot check local voice history");
    if (!exists) return true;
    std::ifstream input(path, std::ios::binary);
    if (!input) return fail(error, "cannot read local voice history");
    std::string line;
    while (std::getline(input, line) && !input.eof())
    {
        util::json::Value entry;
        if (util::json::parse(line, entry) && entry.find("kind")) output << line << '\n';
    }
    if (!input.eof()) return fail(error, "cannot read local voice history");
    if (!output) return fail(error, "cannot write voice history output");
    return true;
}
}
