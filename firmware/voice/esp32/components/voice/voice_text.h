/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * The screen's fonts are LVGL's builds of unscii and Montserrat: ASCII, and
 * Montserrat's symbols. Text from elsewhere (replies, network names) gets
 * ASCII stand-ins for what they lack: curly quotes become straight ones, an em
 * dash "--", accented letters their plain ones. Emoji go; anything else stays,
 * and with CONFIG_VOICE_CJK_FONT the captions draw CJK from a fallback font.
 * With CONFIG_VOICE_LATIN_FONT, captions keep their accented letters too, and
 * with CONFIG_VOICE_EMOJI, the emoji their emoji font has.
 */

/* The stand-in for the UTF-8 character at s into out, and its length (0 drops
 * the character); -1 to keep it. *len is the character's length in bytes. */
int voice_text_ascii(const char *s, size_t *len, char out[4]);

/* CJK runs have no spaces, so a caption line may break between their
 * characters, but not before closing punctuation such as "，" or "。". */
typedef enum {
    VOICE_TEXT_NOT_CJK,
    VOICE_TEXT_CJK,          /* a line may break before or after it */
    VOICE_TEXT_CJK_CLOSE,    /* closing punctuation: never starts a line */
} voice_text_cjk_t;

/* What the UTF-8 character at s is, for line breaking. */
voice_text_cjk_t voice_text_cjk(const char *s);

/* Whether the UTF-8 text s has any CJK in it. */
bool voice_text_has_cjk(const char *s);

/* Puts the stand-ins into s, which has room for cap bytes. If one doesn't fit,
 * the text ends there. */
void voice_text_to_ascii(char *s, size_t cap);

/* The caption has a font for accented letters (CONFIG_VOICE_LATIN_FONT): from
 * now on voice_text_to_caption() keeps them and voice_text_has_latin() sees them. */
void voice_text_keep_latin(void);

/* The caption has a font for emoji (CONFIG_VOICE_EMOJI, on screens whose
 * captions use the 16 px caption font): from now on voice_text_to_caption()
 * keeps the ones it has, without their style, skin tone or anything joined to
 * them with U+200D. Other emoji still go. */
void voice_text_keep_emoji(void);

/* Whether the UTF-8 character at s is an emoji a caption keeps; *len is its
 * length in bytes. CONFIG_VOICE_EMOJI only. */
bool voice_text_emoji(const char *s, size_t *len);

/* voice_text_to_ascii() for a caption, which may keep accented letters and emoji. */
void voice_text_to_caption(char *s, size_t cap);

/* voice_text_to_caption() for text in fonts without emoji, such as the menu's. */
void voice_text_to_label(char *s, size_t cap);

/* Whether s has accented letters a caption keeps. */
bool voice_text_has_latin(const char *s);

/* text, or if it needs stand-ins and fits in cap bytes, a copy with them in buf. */
const char *voice_text_showable(const char *text, char *buf, size_t cap);

/*
 * Muse often answers in Markdown, which the screen would show as is. Takes
 * the markers out of s, in place, so a caption reads as plain text:
 * **bold**, *italic*, _italic_, ~~struck~~ and `code` keep only their text
 * (code as it is); "# " headings and "> " quotes lose their marker; "* " and
 * "+ " bullets become "- "; [text](url) links keep their text; table rows
 * lose their outer bars and separate cells with ", "; table dividers, "---"
 * rules and ``` fences go. A lone * or _ inside a word or between spaces
 * ("2 * 3", "snake_case") stays. Works a line ("\n") at a time, so it can
 * run on a wrapped page: bit i of `wrapped` marks line i as wrapped from the
 * line before, so the "+" of a wrapped "7 + 5" isn't taken for a bullet
 * (lines past the 64th count as unwrapped). Returns the new length.
 */
size_t voice_text_strip_markdown(char *s, uint64_t wrapped);

#ifdef __cplusplus
}
#endif
