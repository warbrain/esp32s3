#pragma once

#include <functional>
#include <map>
#include <string>
#include <string_view>

namespace hmi::action
{
struct Action
{
    std::string kind; // key | text | speak
    std::map<std::string, std::string, std::less<>> params;
};

struct Result
{
    bool ok = false;
    std::string detail;
    double elapsed_ms = 0.0;
    std::string via; // "key" | "uia:value" | "sendinput" | "tts"
};

// Callbacks for actions that need another layer, so this file never depends on
// the engine: text -> UIA insertion, speak -> TTS synthesis.
struct Context
{
    std::function<bool(std::string_view text)> insert_text;
    std::function<bool(std::string_view text)> speak;
};

// Whitelisted executors. Unknown kinds return ok=false, never throw.
Result execute(const Action &action, const Context &context);
Result send_key_chord(std::string_view chord);
std::string normalize(std::string_view text);
}
