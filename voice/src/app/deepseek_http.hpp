#pragma once

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace hmi::app::detail
{
struct DeepSeekHttpReply
{
    unsigned status = 0;
    std::string body;
};

std::wstring deepseek_api_key();
std::optional<DeepSeekHttpReply> request_deepseek(std::string_view body, std::wstring_view key,
    std::size_t maximum_bytes, const std::function<bool()> &pending);
}
