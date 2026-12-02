#include "translation.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <wctype.h>

static const wchar_t COMMON_PROMPT[] =
    L"You are a precise English-Chinese translator. The application has "
    L"already classified the input and selected the task. Follow that task "
    L"exactly. Your output is rendered as Markdown. Preserve existing "
    L"Markdown structure when present; when the input is plain text, add "
    L"light, context-appropriate Markdown (headings, lists, paragraph breaks, "
    L"emphasis) for readability without altering meaning or over-formatting "
    L"simple sentences. Return concise Markdown only. Do not add a preface, "
    L"meta commentary, or unrelated explanation.";

static const wchar_t ZH_TERM_PROMPT[] =
    L"Task: The input is a Chinese word or short expression. Give its common "
    L"English translations with parts of speech and General American IPA "
    L"for each English rendering, then exactly five natural English example "
    L"sentences. Put the Simplified Chinese translation immediately below "
    L"each example.";

static const wchar_t ZH_TEXT_PROMPT[] =
    L"Task: Translate the Chinese sentence or paragraph into natural English. "
    L"Output only the translation and preserve paragraphs, lists, emphasis, "
    L"links, and other Markdown structure.";

static const wchar_t EN_TERM_PROMPT[] =
    L"Task: The input is an English word or short expression. Give its "
    L"General American IPA, then its common Simplified Chinese meanings "
    L"with parts of speech, then exactly five natural English example "
    L"sentences. Put the Simplified Chinese translation immediately below "
    L"each example.";

static const wchar_t EN_TEXT_PROMPT[] =
    L"Task: Translate the English sentence or paragraph into natural "
    L"Simplified Chinese. Output only the translation and preserve paragraphs, "
    L"lists, emphasis, links, and other Markdown structure.";

static bool is_han(wchar_t value) {
    unsigned int c = (unsigned int)value;
    return (c >= 0x3400 && c <= 0x4DBF) ||
           (c >= 0x4E00 && c <= 0x9FFF) ||
           (c >= 0xF900 && c <= 0xFAFF);
}

static bool is_ascii_letter(wchar_t value) {
    return (value >= L'A' && value <= L'Z') ||
           (value >= L'a' && value <= L'z');
}

static bool has_text_punctuation(const wchar_t *input) {
    static const wchar_t punctuation[] = L"\r\n.!?。！？,，;；:：";
    for (; input && *input; ++input) {
        if (wcschr(punctuation, *input)) return true;
    }
    return false;
}

static size_t nonspace_count(const wchar_t *input) {
    size_t count = 0;
    for (; input && *input; ++input) {
        if (!iswspace(*input)) ++count;
    }
    return count;
}

static size_t whitespace_word_count(const wchar_t *input) {
    size_t count = 0;
    bool in_word = false;
    for (; input && *input; ++input) {
        if (iswspace(*input)) {
            in_word = false;
        } else if (!in_word) {
            in_word = true;
            ++count;
        }
    }
    return count;
}

TranslationMode translation_detect_mode(const wchar_t *input) {
    const wchar_t *cursor;
    size_t han_count = 0;
    size_t latin_count = 0;
    bool chinese = false;
    bool text;
    for (cursor = input; cursor && *cursor; ++cursor) {
        if (is_han(*cursor)) {
            ++han_count;
        } else if (is_ascii_letter(*cursor)) {
            ++latin_count;
        }
    }
    chinese = han_count > 0 &&
              (latin_count == 0 || han_count * 2 >= latin_count);
    text = has_text_punctuation(input);
    if (chinese) {
        if (!text && nonspace_count(input) <= 8) return TRANSLATION_ZH_TERM;
        return TRANSLATION_ZH_TEXT;
    }
    if (!text && whitespace_word_count(input) <= 3)
        return TRANSLATION_EN_TERM;
    return TRANSLATION_EN_TEXT;
}

const wchar_t *translation_mode_key(TranslationMode mode) {
    switch (mode) {
        case TRANSLATION_ZH_TERM: return L"zh_term";
        case TRANSLATION_ZH_TEXT: return L"zh_text";
        case TRANSLATION_EN_TERM: return L"en_term";
        case TRANSLATION_EN_TEXT: return L"en_text";
        default: return L"en_text";
    }
}

const wchar_t *translation_mode_label(TranslationMode mode) {
    switch (mode) {
        case TRANSLATION_ZH_TERM: return L"ZH Term";
        case TRANSLATION_ZH_TEXT: return L"ZH Text";
        case TRANSLATION_EN_TERM: return L"EN Term";
        case TRANSLATION_EN_TEXT: return L"EN Text";
        default: return L"EN Text";
    }
}

const wchar_t *translation_mode_direction(TranslationMode mode) {
    return mode == TRANSLATION_ZH_TERM || mode == TRANSLATION_ZH_TEXT
        ? L"ZH→EN" : L"EN→ZH";
}

bool translation_mode_parse(const wchar_t *value, TranslationMode *mode) {
    if (!value || !mode) return false;
    if (wcscmp(value, L"zh_term") == 0) *mode = TRANSLATION_ZH_TERM;
    else if (wcscmp(value, L"zh_text") == 0) *mode = TRANSLATION_ZH_TEXT;
    else if (wcscmp(value, L"en_term") == 0) *mode = TRANSLATION_EN_TERM;
    else if (wcscmp(value, L"en_text") == 0) *mode = TRANSLATION_EN_TEXT;
    else return false;
    return true;
}

wchar_t *translation_build_system_prompt(TranslationMode mode) {
    const wchar_t *task;
    wchar_t *result;
    size_t common_length = wcslen(COMMON_PROMPT);
    size_t task_length;
    switch (mode) {
        case TRANSLATION_ZH_TERM: task = ZH_TERM_PROMPT; break;
        case TRANSLATION_ZH_TEXT: task = ZH_TEXT_PROMPT; break;
        case TRANSLATION_EN_TERM: task = EN_TERM_PROMPT; break;
        case TRANSLATION_EN_TEXT: task = EN_TEXT_PROMPT; break;
        default: task = EN_TEXT_PROMPT; break;
    }
    task_length = wcslen(task);
    result = (wchar_t *)calloc(common_length + task_length + 5,
                               sizeof(wchar_t));
    if (!result) return NULL;
    memcpy(result, COMMON_PROMPT, common_length * sizeof(wchar_t));
    memcpy(result + common_length, L"\r\n\r\n", 4 * sizeof(wchar_t));
    memcpy(result + common_length + 4, task,
           (task_length + 1) * sizeof(wchar_t));
    return result;
}
