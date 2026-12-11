#include "app/dictation_text.hpp"

#include <algorithm>
#include <cstdint>
#include <initializer_list>
#include <utility>

namespace hmi::app
{
namespace
{
using std::string_view;

enum class Break { None, Space, Pause, Stop, Emphasis };

struct Separator
{
    string_view text;
    Break strength = Break::None;
};

string_view matching_prefix(string_view text, std::initializer_list<string_view> prefixes)
{
    for (const auto prefix : prefixes)
        if (text.starts_with(prefix)) return prefix;
    return {};
}

Separator separator_at(string_view text)
{
    if (const auto prefix = matching_prefix(text, {"!", "?", "！", "？"}); !prefix.empty())
        return {prefix, Break::Emphasis};
    if (const auto prefix = matching_prefix(text, {".", "。", "…", ";", "；", "\r", "\n"}); !prefix.empty())
        return {prefix, Break::Stop};
    if (const auto prefix = matching_prefix(text, {",", "，", "、"}); !prefix.empty())
        return {prefix, Break::Pause};
    if (const auto prefix = matching_prefix(text, {" ", "\t", "　"}); !prefix.empty())
        return {prefix, Break::Space};
    return {};
}

Separator take_separator(string_view &text)
{
    const auto original = text;
    Break strength = Break::None;
    for (auto part = separator_at(text); !part.text.empty(); part = separator_at(text))
    {
        strength = std::max(strength, part.strength);
        text.remove_prefix(part.text.size());
    }
    return {original.substr(0, original.size() - text.size()), strength};
}

bool ascii_word_char(unsigned char ch)
{
    return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9');
}

std::size_t quoted_length(string_view text, std::size_t offset)
{
    static constexpr std::pair<string_view, string_view> quotes[] = {
        {"“", "”"}, {"‘", "’"}, {"「", "」"}, {"『", "』"}, {"《", "》"},
        {"\"", "\""}, {"'", "'"}, {"`", "`"},
    };
    const auto at = text.substr(offset);
    for (const auto &[opening, closing] : quotes)
    {
        if (!at.starts_with(opening)) continue;
        // An apostrophe inside an ASCII word belongs to the word.
        if (opening == "'" && offset > 0 && ascii_word_char(static_cast<unsigned char>(text[offset - 1]))) return 0;
        const auto end = at.find(closing, opening.size());
        return end == string_view::npos ? at.size() : end + closing.size();
    }
    return 0;
}

string_view take_word(string_view &text)
{
    std::size_t length = 0;
    while (length < text.size() && separator_at(text.substr(length)).text.empty())
    {
        const auto quoted = quoted_length(text, length);
        length += quoted ? quoted : 1;
    }
    const auto word = text.substr(0, length);
    text.remove_prefix(length);
    return word;
}

string_view after_hesitations(string_view word, bool independent)
{
    while (!word.empty())
    {
        auto filler = matching_prefix(word, {"嗯", "啊", "哦", "呃", "噢"});
        if (filler.empty() && independent) filler = matching_prefix(word, {"额"});
        if (filler.empty()) break;
        word.remove_prefix(filler.size());
    }
    return word;
}

string_view clean_word(string_view word, bool at_start, Break previous)
{
    if (after_hesitations(word, true).empty()) return {};
    if (!at_start && previous < Break::Pause) return word;

    const auto rest = after_hesitations(word, false);
    if (rest.empty() || rest.size() == word.size()) return word;
    // Leave acknowledgments, spoken sound descriptions, and lexical compounds intact.
    if (!matching_prefix(rest, {"哼", "呀", "哈", "哟", "喔", "豁", "逆", "了", "着",
                                "过", "的", "地", "得", "呢", "一声", "声"}).empty())
        return word;
    // Inside a sentence require a likely clause opening, even after punctuation.
    if (!at_start && matching_prefix(rest, {"我", "你", "您", "他", "她", "咱", "这个", "那个",
                                           "这样", "那样", "现在", "今天", "明天", "其实", "因为",
                                           "所以", "可以", "应该", "可能", "不要", "不是"}).empty())
        return word;
    const auto first = static_cast<unsigned char>(rest.front());
    const bool starts_with_han = rest.size() >= 3 && first >= 0xe4 && first <= 0xe9;
    return starts_with_han || ascii_word_char(first) ? rest : word;
}

bool ends_in_han(string_view text)
{
    if (text.size() < 3) return false;
    const auto tail = text.substr(text.size() - 3);
    const auto first = static_cast<unsigned char>(tail[0]);
    const auto second = static_cast<unsigned char>(tail[1]);
    const auto third = static_cast<unsigned char>(tail[2]);
    if ((first & 0xf0) != 0xe0 || (second & 0xc0) != 0x80 || (third & 0xc0) != 0x80) return false;
    const std::uint32_t codepoint = ((first & 0x0f) << 12) | ((second & 0x3f) << 6) | (third & 0x3f);
    return (codepoint >= 0x3400 && codepoint <= 0x4dbf) || (codepoint >= 0x4e00 && codepoint <= 0x9fff);
}

bool continuation_byte(unsigned char byte)
{
    return (byte & 0xc0) == 0x80;
}

std::size_t codepoint_count(string_view text)
{
    return static_cast<std::size_t>(std::count_if(text.begin(), text.end(),
        [](unsigned char byte) { return !continuation_byte(byte); }));
}
}

std::string clean_dictation(string_view text)
{
    std::string result;
    result.reserve(text.size());
    auto before = take_separator(text);
    bool omitted_word = false;
    while (!text.empty())
    {
        const auto word = take_word(text);
        const auto after = take_separator(text);
        const auto kept = clean_word(word, result.empty(), before.strength);
        if (kept.empty())
        {
            // Prefer an existing sentence stop to a comma, but don't move the filler’s question or emphasis.
            if (after.strength != Break::Emphasis && after.strength > before.strength) before = after;
            omitted_word = true;
            continue;
        }
        if (!omitted_word || !result.empty()) result.append(before.text);
        result.append(kept);
        before = after;
        omitted_word = false;
    }
    if (!omitted_word || (!result.empty() && before.strength >= Break::Stop))
        result.append(before.text);
    return result;
}

std::string finish_dictation(string_view text)
{
    auto result = clean_dictation(text);
    string_view body(result);
    while (body.ends_with(" ") || body.ends_with("\t") || body.ends_with("　"))
        body.remove_suffix(body.ends_with("　") ? 3 : 1);
    if (ends_in_han(body) && body.find_first_of("`/\\@") == string_view::npos)
    {
        const auto end = body.size();
        const bool question = body.ends_with("吗") || body.ends_with("嗎");
        result.insert(end, question ? "？" : "。");
    }
    return result;
}

bool has_dictation_content(string_view text)
{
    const auto cleaned = clean_dictation(text);
    string_view body(cleaned);
    take_separator(body);
    return !body.empty();
}

DictationRevision dictation_revision(string_view previous, string_view next)
{
    const auto mismatch = std::mismatch(previous.begin(), previous.end(), next.begin(), next.end());
    auto common = static_cast<std::size_t>(mismatch.first - previous.begin());
    while (common != 0 && common < previous.size() &&
           continuation_byte(static_cast<unsigned char>(previous[common])))
        --common;
    return {common, codepoint_count(previous.substr(common)), codepoint_count(next.substr(common))};
}

std::optional<DictationRevision> DictationPreview::publish(std::string text)
{
    string_view body(text);
    take_separator(body);
    if (body.empty())
    {
        stable_bytes_ = 0;
        previous_has_text_ = false;
        return std::nullopt;
    }
    const auto revision = dictation_revision(latest_, text);
    stable_bytes_ = previous_has_text_ ? revision.common_prefix_bytes : 0;
    previous_has_text_ = true;
    if (revision.removed_codepoints == 0 && revision.added_codepoints == 0)
        return std::nullopt;
    latest_ = std::move(text);
    return revision;
}

string_view DictationPreview::stable_extension(string_view written) const noexcept
{
    const auto stable = string_view(latest_).substr(0, stable_bytes_);
    if (stable.size() <= written.size() || !stable.starts_with(written))
        return {};
    return stable;
}
}
