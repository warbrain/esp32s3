#include "certificate.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>
#include <ncrypt.h>
#include <wincrypt.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <vector>

namespace quic_probe
{
namespace
{

bool fail(std::string &error, std::string_view operation, DWORD code)
{
    char status[11]{};
    std::snprintf(status, sizeof(status), "0x%08lX", code);
    error = std::string(operation) + " failed (" + status + ")";
    return false;
}

SYSTEMTIME shift_time(FILETIME time, LONGLONG seconds)
{
    ULARGE_INTEGER ticks{};
    ticks.LowPart = time.dwLowDateTime;
    ticks.HighPart = time.dwHighDateTime;
    ticks.QuadPart = static_cast<ULONGLONG>(static_cast<LONGLONG>(ticks.QuadPart) +
                                           seconds * 10'000'000LL);
    time = {ticks.LowPart, ticks.HighPart};
    SYSTEMTIME shifted{};
    FileTimeToSystemTime(&time, &shifted);
    return shifted;
}

std::uint64_t filetime_ticks(FILETIME time)
{
    return (std::uint64_t{time.dwHighDateTime} << 32) | time.dwLowDateTime;
}

bool valid_dns_name(std::wstring_view name)
{
    if (name.empty() || name.size() > 253 || name.ends_with(L'.')) return false;
    while (!name.empty()) {
        const auto dot = name.find(L'.');
        const auto label = name.substr(0, dot);
        if (label.empty() || label.size() > 63 || label.front() == L'-' || label.back() == L'-' ||
            !std::all_of(label.begin(), label.end(), [](wchar_t ch) {
                return (ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z') ||
                       (ch >= L'0' && ch <= L'9') || ch == L'-';
            })) return false;
        if (dot == std::wstring_view::npos) break;
        name.remove_prefix(dot + 1);
    }
    return true;
}

bool has_idna_label(std::wstring_view name)
{
    while (name.size() >= 4) {
        if (CompareStringOrdinal(name.data(), 4, L"xn--", 4, TRUE) == CSTR_EQUAL) return true;
        const auto dot = name.find(L'.');
        if (dot == std::wstring_view::npos) break;
        name.remove_prefix(dot + 1);
    }
    return false;
}

bool matches_dns_name(std::wstring_view name, std::wstring_view expected)
{
    if (name.ends_with(L'.')) name.remove_suffix(1);
    if (name.starts_with(L"*."))
    {
        const auto dot = expected.find(L'.');
        // Match the firmware's complete left-most label wildcard rules.
        if (dot == std::wstring_view::npos || name.find(L'.', 2) == std::wstring_view::npos ||
            has_idna_label(expected)) return false;
        expected.remove_prefix(dot);
        name.remove_prefix(1);
    }
    return name.size() == expected.size() &&
           CompareStringOrdinal(name.data(), static_cast<int>(name.size()),
                                expected.data(), static_cast<int>(expected.size()), TRUE) == CSTR_EQUAL;
}

bool check_subject_alternative_name(PCERT_INFO certificate, std::string_view expected, std::string &error)
{
    if (expected.empty() || expected.size() > 254 || expected.find('\0') != std::string_view::npos)
    {
        error = "invalid expected QUIC certificate name";
        return false;
    }

    const auto *extension = CertFindExtension(szOID_SUBJECT_ALT_NAME2, certificate->cExtension,
                                               certificate->rgExtension);
    if (extension == nullptr)
    {
        error = "QUIC certificate is missing a Subject Alternative Name extension";
        return false;
    }
    CERT_ALT_NAME_INFO *names = nullptr;
    DWORD size = 0;
    if (!CryptDecodeObjectEx(X509_ASN_ENCODING, X509_ALTERNATE_NAME, extension->Value.pbData,
                             extension->Value.cbData, CRYPT_DECODE_ALLOC_FLAG, nullptr, &names, &size))
    {
        return fail(error, "decode the QUIC certificate Subject Alternative Name", GetLastError());
    }
    const std::unique_ptr<CERT_ALT_NAME_INFO, decltype(&LocalFree)> decoded(names, &LocalFree);

    const std::string address(expected);
    IN_ADDR ipv4{};
    IN6_ADDR ipv6{};
    const void *ip = nullptr;
    std::size_t ip_size = 0;
    if (InetPtonA(AF_INET, address.c_str(), &ipv4) == 1)
    {
        ip = &ipv4;
        ip_size = sizeof(ipv4);
    }
    else if (InetPtonA(AF_INET6, address.c_str(), &ipv6) == 1)
    {
        ip = &ipv6;
        ip_size = sizeof(ipv6);
    }
    const std::wstring hostname(expected.begin(), expected.end());
    std::wstring_view dns_name = hostname;
    if (ip == nullptr) {
        if (dns_name.ends_with(L'.')) dns_name.remove_suffix(1);
        if (!valid_dns_name(dns_name)) {
            error = "invalid expected QUIC certificate name";
            return false;
        }
    }
    for (DWORD i = 0; i < names->cAltEntry; ++i)
    {
        const auto &entry = names->rgAltEntry[i];
        if (ip != nullptr && entry.dwAltNameChoice == CERT_ALT_NAME_IP_ADDRESS &&
            entry.IPAddress.cbData == ip_size && std::memcmp(entry.IPAddress.pbData, ip, ip_size) == 0)
        {
            return true;
        }
        if (ip == nullptr && entry.dwAltNameChoice == CERT_ALT_NAME_DNS_NAME &&
            entry.pwszDNSName != nullptr && matches_dns_name(entry.pwszDNSName, dns_name))
        {
            return true;
        }
    }
    error = ip != nullptr ? "QUIC certificate IP SAN does not match audio.quic.server_name"
                          : "QUIC certificate DNS SAN does not match audio.quic.server_name";
    return false;
}

bool check_server_usage(PCCERT_CONTEXT context, std::string &error)
{
    DWORD size = 0;
    if (!CertGetEnhancedKeyUsage(context, 0, nullptr, &size))
    {
        return fail(error, "read QUIC certificate enhanced key usage", GetLastError());
    }
    std::vector<BYTE> buffer(size);
    auto *usage = reinterpret_cast<CERT_ENHKEY_USAGE *>(buffer.data());
    SetLastError(ERROR_SUCCESS);
    if (!CertGetEnhancedKeyUsage(context, 0, usage, &size))
    {
        return fail(error, "read QUIC certificate enhanced key usage", GetLastError());
    }
    if (usage->cUsageIdentifier == 0)
    {
        // With neither an EKU extension nor a store restriction, Windows allows all usages.
        if (GetLastError() == static_cast<DWORD>(CRYPT_E_NOT_FOUND)) return true;
    }
    else if (std::any_of(usage->rgpszUsageIdentifier,
                         usage->rgpszUsageIdentifier + usage->cUsageIdentifier,
                         [](const char *oid) { return std::strcmp(oid, szOID_PKIX_KP_SERVER_AUTH) == 0; }))
    {
        return true;
    }
    error = "QUIC certificate enhanced key usage does not permit TLS server authentication";
    return false;
}

} // namespace

struct Certificate::Impl
{
    ~Impl()
    {
        if (context != nullptr)
        {
            CertFreeCertificateContext(context);
        }
        if (test_key != 0 && NCryptDeleteKey(test_key, NCRYPT_SILENT_FLAG) != ERROR_SUCCESS)
        {
            NCryptFreeObject(test_key);
        }
        if (provider != 0)
        {
            NCryptFreeObject(provider);
        }
    }

    PCCERT_CONTEXT context{};
    NCRYPT_KEY_HANDLE test_key{};
    NCRYPT_PROV_HANDLE provider{};
};

Certificate::Certificate() = default;
Certificate::~Certificate() = default;

bool Certificate::create_for_loopback(std::string &error, LoopbackCertificateOptions options)
{
    auto next = std::make_unique<Impl>();
    std::array<UCHAR, 16> suffix{};
    const auto random_status = BCryptGenRandom(nullptr, suffix.data(),
                                               static_cast<ULONG>(suffix.size()),
                                               BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    if (random_status != 0)
    {
        return fail(error, "BCryptGenRandom", static_cast<DWORD>(random_status));
    }

    std::wstring key_name = L"S3Voice-QUIC-loopback-";
    constexpr std::wstring_view hex = L"0123456789abcdef";
    for (const auto byte : suffix)
    {
        key_name += hex[byte >> 4];
        key_name += hex[byte & 0x0f];
    }

    wchar_t provider_name[] = MS_KEY_STORAGE_PROVIDER;
    auto status = NCryptOpenStorageProvider(&next->provider, provider_name, 0);
    if (status != ERROR_SUCCESS)
    {
        return fail(error, "NCryptOpenStorageProvider", static_cast<DWORD>(status));
    }
    status = NCryptCreatePersistedKey(next->provider, &next->test_key, NCRYPT_ECDSA_P256_ALGORITHM,
                                      key_name.c_str(), 0, 0);
    if (status != ERROR_SUCCESS)
    {
        return fail(error, "NCryptCreatePersistedKey", static_cast<DWORD>(status));
    }
    status = NCryptFinalizeKey(next->test_key, NCRYPT_SILENT_FLAG);
    if (status != ERROR_SUCCESS)
    {
        return fail(error, "NCryptFinalizeKey", static_cast<DWORD>(status));
    }

    std::array<BYTE, 256> name_data{};
    DWORD name_length = static_cast<DWORD>(name_data.size());
    if (!CertStrToNameW(X509_ASN_ENCODING, L"CN=localhost", CERT_X500_NAME_STR, nullptr,
                       name_data.data(), &name_length, nullptr))
    {
        return fail(error, "CertStrToNameW", GetLastError());
    }
    CERT_NAME_BLOB name{name_length, name_data.data()};

    std::wstring host(options.dns_name);
    BYTE address[] = {127, 0, 0, 1};
    CERT_ALT_NAME_ENTRY entries[2]{};
    entries[0].dwAltNameChoice = CERT_ALT_NAME_DNS_NAME;
    entries[0].pwszDNSName = host.data();
    entries[1].dwAltNameChoice = CERT_ALT_NAME_IP_ADDRESS;
    entries[1].IPAddress = {sizeof(address), address};
    CERT_ALT_NAME_INFO alternative_name{static_cast<DWORD>(std::size(entries)), entries};
    char server_auth_oid[] = szOID_PKIX_KP_SERVER_AUTH;
    char client_auth_oid[] = szOID_PKIX_KP_CLIENT_AUTH;
    LPSTR auth_usage[] = {options.usage == LoopbackCertificateUsage::Client ? client_auth_oid : server_auth_oid};
    CERT_ENHKEY_USAGE enhanced_usage{1, auth_usage};
    char san_oid[] = szOID_SUBJECT_ALT_NAME2;
    char eku_oid[] = szOID_ENHANCED_KEY_USAGE;
    std::array<BYTE, 256> san_data{};
    std::array<BYTE, 256> eku_data{};
    DWORD san_length = static_cast<DWORD>(san_data.size());
    DWORD eku_length = static_cast<DWORD>(eku_data.size());
    if (!CryptEncodeObject(X509_ASN_ENCODING, X509_ALTERNATE_NAME, &alternative_name,
                           san_data.data(), &san_length) ||
        !CryptEncodeObject(X509_ASN_ENCODING, X509_ENHANCED_KEY_USAGE, &enhanced_usage,
                           eku_data.data(), &eku_length))
    {
        return fail(error, "CryptEncodeObject", GetLastError());
    }
    CERT_EXTENSION extension[] = {
        {san_oid, FALSE, {san_length, san_data.data()}},
        {eku_oid, FALSE, {eku_length, eku_data.data()}},
    };
    CERT_EXTENSIONS extensions{options.usage == LoopbackCertificateUsage::Unrestricted ? 1u : 2u, extension};

    char sha256_oid[] = szOID_ECDSA_SHA256;
    CRYPT_ALGORITHM_IDENTIFIER signature{sha256_oid, {}};
    CRYPT_KEY_PROV_INFO key_info{};
    key_info.pwszContainerName = key_name.data();
    key_info.pwszProvName = provider_name;
    FILETIME now{};
    GetSystemTimeAsFileTime(&now);
    auto start = shift_time(now, options.start_offset_seconds);
    auto end = shift_time(now, options.end_offset_seconds);

    next->context = CertCreateSelfSignCertificate(next->test_key, &name, 0, &key_info,
                                                  &signature, &start, &end, &extensions);
    if (next->context == nullptr)
    {
        return fail(error, "CertCreateSelfSignCertificate", GetLastError());
    }
    impl_ = std::move(next);
    return true;
}

bool Certificate::load_personal_store(std::string_view sha1_thumbprint, std::string &error)
{
    std::array<BYTE, 20> hash{};
    if (sha1_thumbprint.size() != hash.size() * 2)
    {
        error = "certificate thumbprint must contain 40 hexadecimal digits";
        return false;
    }
    for (std::size_t index = 0; index < hash.size(); ++index)
    {
        const char *start = sha1_thumbprint.data() + index * 2;
        const char *end = start + 2;
        const auto parsed = std::from_chars(start, end, hash[index], 16);
        if (parsed.ec != std::errc{} || parsed.ptr != end)
        {
            error = "certificate thumbprint must contain 40 hexadecimal digits";
            return false;
        }
    }
    auto next = std::make_unique<Impl>();
    const HCERTSTORE store = CertOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0,
                                          CERT_SYSTEM_STORE_CURRENT_USER | CERT_STORE_OPEN_EXISTING_FLAG |
                                              CERT_STORE_READONLY_FLAG,
                                          L"MY");
    if (store == nullptr)
    {
        return fail(error, "open CurrentUser\\My certificate store", GetLastError());
    }
    CRYPT_HASH_BLOB thumbprint{static_cast<DWORD>(hash.size()), hash.data()};
    next->context = CertFindCertificateInStore(store, X509_ASN_ENCODING | PKCS_7_ASN_ENCODING, 0,
                                               CERT_FIND_SHA1_HASH, &thumbprint, nullptr);
    const auto find_status = GetLastError();
    CertCloseStore(store, 0);
    if (next->context == nullptr)
    {
        return fail(error, "find certificate in CurrentUser\\My", find_status);
    }

    HCRYPTPROV_OR_NCRYPT_KEY_HANDLE private_key{};
    DWORD key_spec{};
    BOOL release_key{};
    if (!CryptAcquireCertificatePrivateKey(next->context,
                                           CRYPT_ACQUIRE_SILENT_FLAG | CRYPT_ACQUIRE_ALLOW_NCRYPT_KEY_FLAG,
                                           nullptr, &private_key, &key_spec, &release_key))
    {
        return fail(error, "acquire the certificate private key", GetLastError());
    }
    if (release_key)
    {
        if (key_spec == CERT_NCRYPT_KEY_SPEC)
        {
            NCryptFreeObject(private_key);
        }
        else
        {
            CryptReleaseContext(private_key, 0);
        }
    }
    impl_ = std::move(next);
    return true;
}

bool Certificate::check_server_identity(std::string_view expected_name, ServerCertificateInfo &info,
                                        std::string &error) const
{
    info = {};
    if (!impl_)
    {
        error = "no QUIC server certificate loaded";
        return false;
    }
    const auto *context = impl_->context;
    FILETIME now{};
    GetSystemTimeAsFileTime(&now);
    const LONG validity = CertVerifyTimeValidity(&now, context->pCertInfo);
    if (validity != 0)
    {
        error = validity < 0 ? "QUIC server certificate is not yet valid" : "QUIC server certificate has expired";
        return false;
    }
    if (!check_subject_alternative_name(context->pCertInfo, expected_name, error) ||
        !check_server_usage(context, error))
    {
        return false;
    }

    constexpr std::uint64_t ticks_per_second = 10'000'000;
    constexpr std::int64_t renewal_warning_seconds = 30 * 24 * 60 * 60;
    const std::uint64_t remaining = filetime_ticks(context->pCertInfo->NotAfter) - filetime_ticks(now);
    info.seconds_to_expiry = static_cast<std::int64_t>(remaining / ticks_per_second);
    info.expires_soon = info.seconds_to_expiry <= renewal_warning_seconds;
    error.clear();
    return true;
}

bool Certificate::export_public_pem(const std::filesystem::path &path, std::string &error) const
{
    if (!impl_)
    {
        error = "no certificate loaded";
        return false;
    }
    const auto *context = impl_->context;
    DWORD length{};
    constexpr DWORD flags = CRYPT_STRING_BASE64HEADER | CRYPT_STRING_NOCR;
    if (!CryptBinaryToStringA(context->pbCertEncoded, context->cbCertEncoded, flags, nullptr, &length))
    {
        return fail(error, "CryptBinaryToStringA", GetLastError());
    }
    std::vector<char> pem(length);
    if (!CryptBinaryToStringA(context->pbCertEncoded, context->cbCertEncoded, flags, pem.data(), &length))
    {
        return fail(error, "CryptBinaryToStringA", GetLastError());
    }
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(pem.data(), length);
    output.close();
    if (!output)
    {
        error = "could not write the public certificate PEM file";
        return false;
    }
    return true;
}

Certificate::operator bool() const
{
    return impl_ != nullptr;
}

const void *Certificate::native_handle() const
{
    return impl_ ? impl_->context : nullptr;
}

} // namespace quic_probe
