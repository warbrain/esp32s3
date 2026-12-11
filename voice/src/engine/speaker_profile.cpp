#include "engine/speaker_profile.hpp"

#include <windows.h>
#include <dpapi.h>
#include <shlobj.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <memory>

namespace hmi::engine
{
namespace
{
// The profile is Windows-local. Integer fields and IEEE float32 values use
// the native little-endian representation, inside a versioned DPAPI blob.
constexpr std::uint32_t profile_format = 0x31505356; // "VSP1"
constexpr std::size_t model_id_limit = 128;
constexpr std::size_t embedding_limit = 4096;
constexpr DWORD encrypted_limit = 65536;
using Header = std::array<std::uint32_t, 3>;
static_assert(sizeof(float) == 4);

void set_error(std::string *error, const char *message)
{
    if (error) *error = message;
}

void clear_embedding(std::vector<float> &embedding)
{
    if (!embedding.empty()) SecureZeroMemory(embedding.data(), embedding.size() * sizeof(float));
    embedding.clear();
}

bool valid_profile(const SpeakerProfile &profile)
{
    if (profile.model_id.empty() || profile.model_id.size() > model_id_limit ||
        profile.embedding.empty() || profile.embedding.size() > embedding_limit)
        return false;
    if (!std::all_of(profile.model_id.begin(), profile.model_id.end(), [](unsigned char value) {
        return value >= 0x21 && value <= 0x7e;
    })) return false;

    double sum_squares = 0.0;
    for (const float value : profile.embedding)
    {
        if (!std::isfinite(value)) return false;
        sum_squares += static_cast<double>(value) * value;
    }
    return std::abs(std::sqrt(sum_squares) - 1.0) <= 0.001;
}

bool missing_file(DWORD error)
{
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
}

struct FileHandle
{
    HANDLE value = INVALID_HANDLE_VALUE;

    ~FileHandle() { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); }
    FileHandle(const FileHandle &) = delete;
    FileHandle &operator=(const FileHandle &) = delete;
    explicit FileHandle(HANDLE handle) : value(handle) {}
};

struct ProtectedBlob
{
    DATA_BLOB value{};

    ProtectedBlob() = default;
    ProtectedBlob(const ProtectedBlob &) = delete;
    ProtectedBlob &operator=(const ProtectedBlob &) = delete;
    ~ProtectedBlob()
    {
        if (!value.pbData) return;
        SecureZeroMemory(value.pbData, value.cbData);
        LocalFree(value.pbData);
    }
};

struct PlainBytes
{
    std::vector<BYTE> bytes;

    ~PlainBytes() { if (!bytes.empty()) SecureZeroMemory(bytes.data(), bytes.size()); }
};

bool read_profile(const DATA_BLOB &data, SpeakerProfile &profile)
{
    Header header{};
    if (!data.pbData || data.cbData < sizeof(header)) return false;
    std::memcpy(header.data(), data.pbData, sizeof(header));
    const auto [format, model_size, dimensions] = header;
    if (format != profile_format || model_size == 0 || model_size > model_id_limit ||
        dimensions == 0 || dimensions > embedding_limit ||
        data.cbData != sizeof(header) + model_size + dimensions * sizeof(float))
        return false;

    profile.model_id.assign(reinterpret_cast<const char *>(data.pbData + sizeof(header)), model_size);
    profile.embedding.resize(dimensions);
    std::memcpy(profile.embedding.data(), data.pbData + sizeof(header) + model_size, dimensions * sizeof(float));
    if (valid_profile(profile)) return true;
    profile.model_id.clear();
    clear_embedding(profile.embedding);
    return false;
}

bool write_profile(const std::filesystem::path &path, const DATA_BLOB &encrypted, bool replace_existing)
{
    GUID guid{};
    wchar_t nonce[39]{};
    if (FAILED(CoCreateGuid(&guid)) || !StringFromGUID2(guid, nonce, static_cast<int>(std::size(nonce)))) return false;
    auto temporary_path = path;
    temporary_path += nonce;
    temporary_path += L".tmp";
    bool written = false;
    {
        const FileHandle file(CreateFileW(temporary_path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                          FILE_ATTRIBUTE_NORMAL, nullptr));
        if (file.value == INVALID_HANDLE_VALUE) return false;
        DWORD size = 0;
        written = WriteFile(file.value, encrypted.pbData, encrypted.cbData, &size, nullptr) &&
            size == encrypted.cbData && FlushFileBuffers(file.value);
    }
    const DWORD flags = MOVEFILE_WRITE_THROUGH | (replace_existing ? MOVEFILE_REPLACE_EXISTING : 0);
    if (written && MoveFileExW(temporary_path.c_str(), path.c_str(), flags))
        return true;
    DeleteFileW(temporary_path.c_str());
    return false;
}

std::filesystem::path speaker_profile_path(const wchar_t *filename, std::string *error)
{
    if (error) error->clear();
    PWSTR folder = nullptr;
    const HRESULT result = SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &folder);
    const std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> owned(folder, CoTaskMemFree);
    if (FAILED(result) || !folder || !*folder)
    {
        set_error(error, "cannot locate the Windows user's local application data");
        return {};
    }
    return std::filesystem::path(folder) / L"Voice" / L"speaker" / filename;
}
}

std::filesystem::path default_speaker_profile_path(std::string *error)
{
    return speaker_profile_path(L"profile.bin", error);
}

std::filesystem::path default_whisper_speaker_profile_path(std::string *error)
{
    return speaker_profile_path(L"whisper-profile.bin", error);
}

SpeakerProfileStatus load_speaker_profile(const std::filesystem::path &path, SpeakerProfile &profile,
                                          std::string *error)
{
    if (error) error->clear();
    profile.model_id.clear();
    clear_embedding(profile.embedding);
    if (path.empty())
    {
        set_error(error, "invalid local speaker profile path");
        return SpeakerProfileStatus::Error;
    }
    const FileHandle file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (file.value == INVALID_HANDLE_VALUE)
    {
        if (missing_file(GetLastError())) return SpeakerProfileStatus::Missing;
        set_error(error, "cannot open the local speaker profile");
        return SpeakerProfileStatus::Error;
    }
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file.value, &size) || size.QuadPart <= 0 || size.QuadPart > encrypted_limit)
    {
        set_error(error, "invalid local speaker profile size");
        return SpeakerProfileStatus::Error;
    }
    std::vector<BYTE> bytes(static_cast<std::size_t>(size.QuadPart));
    DWORD read = 0;
    const DWORD length = static_cast<DWORD>(bytes.size());
    if (!ReadFile(file.value, bytes.data(), length, &read, nullptr) || read != length)
    {
        set_error(error, "cannot read the local speaker profile");
        return SpeakerProfileStatus::Error;
    }
    DATA_BLOB encrypted{length, bytes.data()};
    ProtectedBlob plaintext;
    if (!CryptUnprotectData(&encrypted, nullptr, nullptr, nullptr, nullptr,
                            CRYPTPROTECT_UI_FORBIDDEN, &plaintext.value) || !read_profile(plaintext.value, profile))
    {
        set_error(error, "cannot decrypt or validate the local speaker profile");
        return SpeakerProfileStatus::Error;
    }
    return SpeakerProfileStatus::Loaded;
}

bool save_speaker_profile(const std::filesystem::path &path, const SpeakerProfile &profile,
                          std::string *error, bool replace_existing)
{
    if (error) error->clear();
    if (path.empty() || !valid_profile(profile))
    {
        set_error(error, "invalid speaker profile or local storage path");
        return false;
    }
    const auto model_size = static_cast<std::uint32_t>(profile.model_id.size());
    const auto dimensions = static_cast<std::uint32_t>(profile.embedding.size());
    const Header header{profile_format, model_size, dimensions};
    PlainBytes plaintext{std::vector<BYTE>(sizeof(header) + model_size + dimensions * sizeof(float))};
    auto *data = plaintext.bytes.data();
    std::memcpy(data, header.data(), sizeof(header));
    std::memcpy(data + sizeof(header), profile.model_id.data(), model_size);
    std::memcpy(data + sizeof(header) + model_size, profile.embedding.data(), dimensions * sizeof(float));
    DATA_BLOB input{static_cast<DWORD>(plaintext.bytes.size()), data};
    ProtectedBlob encrypted;
    if (!CryptProtectData(&input, L"Voice speaker profile", nullptr, nullptr, nullptr,
                          CRYPTPROTECT_UI_FORBIDDEN, &encrypted.value) ||
        encrypted.value.cbData == 0 || encrypted.value.cbData > encrypted_limit)
    {
        set_error(error, "cannot encrypt the speaker profile for the current Windows user");
        return false;
    }

    std::error_code directory_error;
    if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path(), directory_error);
    if (directory_error || !write_profile(path, encrypted.value, replace_existing))
    {
        set_error(error, "cannot safely write the local speaker profile");
        return false;
    }
    return true;
}

bool remove_speaker_profile(const std::filesystem::path &path, std::string *error)
{
    if (error) error->clear();
    if (!path.empty() && (DeleteFileW(path.c_str()) || missing_file(GetLastError()))) return true;
    set_error(error, "cannot remove the local speaker profile");
    return false;
}
}
