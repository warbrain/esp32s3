#include "check.hpp"
#include "app/voice_archive.hpp"
#include "util/json_reader.hpp"

#include <chrono>
#include <fstream>
#include <sstream>
#include <thread>
#include <vector>

namespace
{
struct ArchiveDirectory
{
    const std::filesystem::path path = std::filesystem::temp_directory_path() /
        ("voice-archive-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));

    ~ArchiveDirectory()
    {
        const auto archive = path / hmi::app::voice_archive_relative_path;
        std::error_code error;
        std::filesystem::remove(archive, error);
        std::filesystem::remove(archive.parent_path(), error);
        std::filesystem::remove(path, error);
    }
};
}

HMI_TEST(voice_archive_retains_complete_utf8_turns_and_recovers_from_a_torn_append)
{
    using hmi::app::append_voice_archive;
    using hmi::app::VoiceArchiveTurn;
    using hmi::app::write_voice_archive;
    using hmi::util::json::Value;
    ArchiveDirectory directory;
    std::ostringstream empty;
    CHECK(write_voice_archive(empty, directory.path));
    CHECK(empty.str().empty());

    constexpr std::string_view text = "第一行，转写。\n第二行：\"你好\"";
    for (std::uint64_t id = 1; id <= 12; ++id)
        CHECK(append_voice_archive(directory.path, "first-run",
            {VoiceArchiveTurn::Kind::Transcript, id, text, "微信", "verified"}));

    {
        std::ofstream file(directory.path / hmi::app::voice_archive_relative_path, std::ios::binary | std::ios::app);
        file << "{\"torn\":";
        CHECK(file.good());
    }
    const std::vector<std::string> choices{"继续", "重试"};
    CHECK(append_voice_archive(directory.path, "second-run", {.kind = VoiceArchiveTurn::Kind::Assistant,
        .request_id = 1, .text = "助手回复。", .question = "收到我的问题了吗？", .choices = choices}));

    std::ostringstream exported;
    CHECK(write_voice_archive(exported, directory.path));
    std::istringstream rows(exported.str());
    std::string line;
    int count = 0;
    while (std::getline(rows, line))
    {
        Value row;
        CHECK(hmi::util::json::parse(line, row));
        ++count;
        const auto *kind = row.find("kind");
        const auto *stored = row.find(count <= 12 ? "text" : "reply");
        CHECK(kind && std::get<std::string>(kind->data) == (count <= 12 ? "transcript" : "assistant"));
        CHECK(stored && std::get<std::string>(stored->data) == (count <= 12 ? text : "助手回复。"));
        const auto *field = row.find(count <= 12 ? "application" : "question");
        CHECK(field && std::get<std::string>(field->data) == (count <= 12 ? "微信" : "收到我的问题了吗？"));
    }
    CHECK(count == 13);
}

HMI_TEST(voice_archive_preserves_overlapping_writes)
{
    using hmi::app::append_voice_archive;
    using hmi::app::VoiceArchiveTurn;
    ArchiveDirectory directory;
    bool written[2]{};
    {
        const auto write = [&](int index) {
            written[index] = true;
            for (std::uint64_t id = 1; id <= 10; ++id)
                if (!append_voice_archive(directory.path, index == 0 ? "first" : "second",
                        {VoiceArchiveTurn::Kind::Transcript, id, "并行写入"})) written[index] = false;
        };
        const std::jthread first(write, 0);
        const std::jthread second(write, 1);
    }
    CHECK(written[0] && written[1]);
    std::ostringstream exported;
    CHECK(hmi::app::write_voice_archive(exported, directory.path));
    std::istringstream rows(exported.str());
    std::string line;
    int count = 0;
    while (std::getline(rows, line)) ++count;
    CHECK(count == 20);
}
