#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace hmi::app
{
// Removes common Mandarin hesitation sounds from dictated UTF-8 text.
std::string clean_dictation(std::string_view text);
std::string finish_dictation(std::string_view text);
bool has_dictation_content(std::string_view text);

struct DictationRevision
{
    std::size_t common_prefix_bytes = 0;
    std::size_t removed_codepoints = 0;
    std::size_t added_codepoints = 0;
};

DictationRevision dictation_revision(std::string_view previous, std::string_view next);

class DictationPreview
{
public:
    // Keep the visible draft through empty previews, while revoking their stability for editor writes.
    std::optional<DictationRevision> publish(std::string text);
    const std::string &latest() const noexcept { return latest_; }
    // Only extend the draft with the prefix shared by two consecutive previews.
    std::string_view stable_extension(std::string_view written) const noexcept;

private:
    std::string latest_;
    std::size_t stable_bytes_ = 0;
    bool previous_has_text_ = false;
};
}
