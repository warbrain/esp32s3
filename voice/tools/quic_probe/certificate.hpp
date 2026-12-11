#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

namespace quic_probe
{

struct ServerCertificateInfo
{
    std::int64_t seconds_to_expiry = 0;
    bool expires_soon = false;
};

enum class LoopbackCertificateUsage { Server, Client, Unrestricted };

struct LoopbackCertificateOptions
{
    int start_offset_seconds = -300;
    int end_offset_seconds = 7200;
    LoopbackCertificateUsage usage = LoopbackCertificateUsage::Server;
    std::wstring_view dns_name = L"localhost";
};

class Certificate
{
public:
    Certificate();
    ~Certificate();

    Certificate(const Certificate &) = delete;
    Certificate &operator=(const Certificate &) = delete;

    bool create_for_loopback(std::string &error, LoopbackCertificateOptions options = {});
    bool load_personal_store(std::string_view sha1_thumbprint, std::string &error);
    bool check_server_identity(std::string_view expected_name, ServerCertificateInfo &info, std::string &error) const;
    bool export_public_pem(const std::filesystem::path &path, std::string &error) const;

    explicit operator bool() const;
    const void *native_handle() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace quic_probe
