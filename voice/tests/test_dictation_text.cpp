#include "check.hpp"

#include "app/dictation_text.hpp"

using hmi::app::clean_dictation;

HMI_TEST(dictation_cleanup_removes_pause_delimited_hesitations)
{
    CHECK(clean_dictation("嗯，我，呃，今天去。") == "我，今天去。");
    CHECK(clean_dictation("我 嗯，今天去。") == "我，今天去。");
    CHECK(clean_dictation("好。嗯。明天再说。") == "好。明天再说。");
    CHECK(clean_dictation("好，呃。") == "好。");
    CHECK(clean_dictation("好，呃") == "好");
    CHECK(clean_dictation("确定吗？嗯！") == "确定吗？");
    CHECK(clean_dictation("你先走，嗯？") == "你先走");
    CHECK(clean_dictation("Please 呃 repeat.") == "Please repeat.");
}

HMI_TEST(dictation_cleanup_handles_leading_attached_and_empty_utterances)
{
    CHECK(clean_dictation("嗯我知道了。") == "我知道了。");
    CHECK(clean_dictation("嗯嗯那里能停吗？") == "那里能停吗？");
    CHECK(clean_dictation("哦Windows这个可以。") == "Windows这个可以。");
    CHECK(clean_dictation("嗯额度已经更新。") == "额度已经更新。");
    CHECK(clean_dictation("周五，嗯我们九点见。") == "周五，我们九点见。");
    CHECK(clean_dictation("嗯。啊，哦呃。").empty());
    CHECK(clean_dictation("　嗯啊哦 ").empty());
    CHECK(clean_dictation("嗯？哦！").empty());
    CHECK(clean_dictation("").empty());
}

HMI_TEST(target_final_requires_content_beyond_hesitations_and_punctuation)
{
    using hmi::app::has_dictation_content;
    CHECK(!has_dictation_content("嗯。啊，哦呃。"));
    CHECK(!has_dictation_content("。！？ …"));
    CHECK(!has_dictation_content(" \t　"));
    CHECK(has_dictation_content("明天下午三点。"));
}

HMI_TEST(dictation_cleanup_preserves_meaningful_interjections_and_quoted_words)
{
    CHECK(clean_dictation("你好啊，您先走吧。") == "你好啊，您先走吧。");
    CHECK(clean_dictation("嗯了一声就走了。") == "嗯了一声就走了。");
    CHECK(clean_dictation("啊哈，哦豁，呃逆，额度。") == "啊哈，哦豁，呃逆，额度。");
    CHECK(clean_dictation("他说，嗯了一声。") == "他说，嗯了一声。");
    CHECK(clean_dictation("他说：“嗯，啊，哦。”") == "他说：“嗯，啊，哦。”");
    CHECK(clean_dictation("他说：“嗯，啊，哦。") == "他说：“嗯，啊，哦。");
    CHECK(clean_dictation("嗯，他说 '嗯，啊，哦'，呃，等我。") == "他说 '嗯，啊，哦'，等我。");
    CHECK(clean_dictation("I'm ready. Déjà vu. 日本語 🙂") == "I'm ready. Déjà vu. 日本語 🙂");
}

HMI_TEST(dictation_final_adds_only_missing_terminal_punctuation)
{
    using hmi::app::finish_dictation;
    CHECK(finish_dictation("嗯，今天测试耳语") == "今天测试耳语。");
    CHECK(finish_dictation("可以开始了吗") == "可以开始了吗？");
    CHECK(finish_dictation("今天，测试耳语。") == "今天，测试耳语。");
    CHECK(finish_dictation("他说：“今天可以。”") == "他说：“今天可以。”");
    CHECK(finish_dictation("今天测试耳语　") == "今天测试耳语。　");
    CHECK(finish_dictation("嗯，呃").empty());
    CHECK(finish_dictation("2026-11-25 12:30") == "2026-11-25 12:30");
    CHECK(finish_dictation("https://example.com/耳语") == "https://example.com/耳语");
}

HMI_TEST(dictation_preview_extends_written_text_only_after_two_matching_previews)
{
    hmi::app::DictationPreview preview;
    preview.publish("下周五开");
    CHECK(preview.stable_extension("").empty());
    preview.publish("下周五开会");
    CHECK(preview.stable_extension("") == "下周五开");
    CHECK(preview.stable_extension("下周五开").empty());
    preview.publish("下周五开会。");
    CHECK(preview.stable_extension("下周五开") == "下周五开会");
    preview.publish("下周一开会。");
    preview.publish("下周一开会。");
    CHECK(preview.latest() == "下周一开会。");
    CHECK(preview.stable_extension("下周五开会").empty());
}

HMI_TEST(dictation_revision_counts_codepoints_and_uses_a_utf8_boundary)
{
    using hmi::app::dictation_revision;
    const auto han = dictation_revision("你好吗", "你奶奶");
    CHECK(han.common_prefix_bytes == std::string_view("你").size());
    CHECK(han.removed_codepoints == 2 && han.added_codepoints == 2);
    const auto emoji = dictation_revision("hello🙂", "hello🙃。");
    CHECK(emoji.common_prefix_bytes == 5);
    CHECK(emoji.removed_codepoints == 1 && emoji.added_codepoints == 2);
    const auto appended = dictation_revision("你好", "你好。");
    CHECK(appended.removed_codepoints == 0 && appended.added_codepoints == 1);
    const auto cleared = dictation_revision("你好", "");
    CHECK(cleared.removed_codepoints == 2 && cleared.added_codepoints == 0);
}

HMI_TEST(dictation_preview_retains_visible_text_but_requires_fresh_confirmation_after_blank)
{
    hmi::app::DictationPreview preview;
    CHECK(preview.publish("今天开会").has_value());
    CHECK(!preview.publish("今天开会").has_value());
    CHECK(preview.stable_extension("") == "今天开会");

    CHECK(!preview.publish("。 ").has_value());
    CHECK(preview.latest() == "今天开会" && preview.stable_extension("").empty());
    CHECK(preview.publish("今天开会时间").has_value());
    CHECK(preview.stable_extension("").empty());
    CHECK(!preview.publish("今天开会时间").has_value());
    CHECK(preview.stable_extension("今天开会") == "今天开会时间");
}
