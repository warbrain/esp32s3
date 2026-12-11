#pragma once

#include "engine/asr_repetition.hpp"
#include "util/utf8.hpp"

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

namespace hmi::engine::detail
{
inline std::string_view asr_prompt_language(std::string_view language) noexcept
{
    // Qwen3's prompt takes a language name, even when the caller uses a code.
    if (language == "zh") return "Chinese";
    if (language == "en") return "English";
    if (language == "ja") return "Japanese";
    if (language == "auto") return "Auto";
    return language;
}

namespace asr_output
{
struct JapaneseScript
{
    std::size_t kana = 0;
    std::size_t han = 0;
    std::size_t latin = 0;
    std::size_t hiragana_runs = 0;
    bool in_hiragana = false;

    void count(std::uint32_t unit) noexcept
    {
        if (unit >= 0x3041 && unit <= 0x3096)
        {
            if (!in_hiragana) ++hiragana_runs;
            ++kana;
            in_hiragana = true;
            return;
        }
        if (unit == 0x3099 || unit == 0x309a || unit == 0x30fc) return;
        in_hiragana = false;
        if ((unit >= 0x30a1 && unit <= 0x30fa) || (unit >= 0xff66 && unit <= 0xff9d))
            ++kana;
        else if ((unit >= 0x3400 && unit <= 0x4dbf) || (unit >= 0x4e00 && unit <= 0x9fff) ||
                 (unit >= 0xf900 && unit <= 0xfaff) || (unit >= 0x20000 && unit <= 0x323ff))
            ++han;
        else if ((unit >= 'A' && unit <= 'Z') || (unit >= 'a' && unit <= 'z') ||
                 (unit >= 0xff21 && unit <= 0xff3a) || (unit >= 0xff41 && unit <= 0xff5a))
            ++latin;
    }

    bool likely_japanese() const noexcept
    {
        if (latin != 0) return false;
        if (han == 0) return kana >= 2;
        // Mixed text needs evidence beyond one Japanese name or a katakana loanword.
        return kana >= 4 && kana >= han && hiragana_runs >= 2;
    }
};

inline std::uint32_t closing_quote(std::uint32_t unit) noexcept
{
    switch (unit)
    {
    case U'「': return U'」';
    case U'『': return U'』';
    case U'“': return U'”';
    case U'‘': return U'’';
    case U'《': return U'》';
    case U'（': return U'）';
    case U'【': return U'】';
    case U'(': return U')';
    case U'"': return U'"';
    default: return 0;
    }
}

inline bool unexpected_japanese(const std::vector<util::utf8::Codepoint> &points) noexcept
{
    JapaneseScript whole;
    JapaneseScript unquoted;
    std::uint32_t quote_end = 0;
    std::size_t quote_start = 0;
    for (std::size_t i = 0; i < points.size(); ++i)
    {
        const auto unit = points[i].value;
        whole.count(unit);
        if (quote_end != 0)
        {
            if (unit == quote_end) quote_end = 0;
            continue;
        }
        unquoted.count(unit);
        quote_end = closing_quote(unit);
        if (quote_end != 0) quote_start = i + 1;
    }
    if (quote_end != 0)
    {
        // An unclosed quote does not exempt the rest of the transcript.
        for (std::size_t i = quote_start; i < points.size(); ++i) unquoted.count(points[i].value);
    }
    return (unquoted.han != 0 || unquoted.latin != 0 ? unquoted : whole).likely_japanese();
}
}

inline const char *asr_output_rejection(std::string_view text, std::string_view configured_language)
{
    std::vector<util::utf8::Codepoint> points;
    if (!util::utf8::decode(text, points))
        return "ASR output rejected due to invalid UTF-8";
    if (has_excessive_asr_repetition(text))
        return "ASR output rejected due to excessive repetition";
    if (asr_prompt_language(configured_language) == "Chinese" && asr_output::unexpected_japanese(points))
        return "ASR output rejected due to unexpected Japanese text";
    return nullptr;
}
}
