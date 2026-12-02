#ifndef TINTA_TRANSLATE_UTIL_H
#define TINTA_TRANSLATE_UTIL_H

#include <stdbool.h>
#include <stddef.h>
#include <windows.h>

wchar_t *tt_wcsdup(const wchar_t *value);
char *tt_strdup(const char *value);
char *tt_utf8_from_wide(const wchar_t *value);
wchar_t *tt_wide_from_utf8_n(const char *value, size_t length);
wchar_t *tt_wide_from_utf8(const char *value);
wchar_t *tt_get_window_text(HWND window);
wchar_t *tt_normalize_endpoint(const wchar_t *value);
wchar_t *tt_models_endpoint(const wchar_t *value);
bool tt_contains_han(const wchar_t *value);
bool tt_wcs_contains_i(const wchar_t *text, const wchar_t *needle);
void tt_trim_wide_in_place(wchar_t *value);
void tt_format_system_error(DWORD error, wchar_t *buffer, size_t count);

#endif
