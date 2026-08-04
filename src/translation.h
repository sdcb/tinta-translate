#ifndef TINTA_TRANSLATE_TRANSLATION_H
#define TINTA_TRANSLATE_TRANSLATION_H

#include <stdbool.h>
#include <wchar.h>

typedef enum TranslationMode {
    TRANSLATION_ZH_TERM = 0,
    TRANSLATION_ZH_TEXT,
    TRANSLATION_EN_TERM,
    TRANSLATION_EN_TEXT
} TranslationMode;

TranslationMode translation_detect_mode(const wchar_t *input);
const wchar_t *translation_mode_key(TranslationMode mode);
const wchar_t *translation_mode_label(TranslationMode mode);
const wchar_t *translation_mode_direction(TranslationMode mode);
bool translation_mode_parse(const wchar_t *value, TranslationMode *mode);
wchar_t *translation_build_system_prompt(TranslationMode mode);

#endif
