#include "util.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <wctype.h>

wchar_t *tt_wcsdup(const wchar_t *value) {
    size_t count;
    wchar_t *copy;
    if (!value) return NULL;
    count = wcslen(value) + 1;
    copy = (wchar_t *)malloc(count * sizeof(wchar_t));
    if (copy) memcpy(copy, value, count * sizeof(wchar_t));
    return copy;
}

char *tt_strdup(const char *value) {
    size_t count;
    char *copy;
    if (!value) return NULL;
    count = strlen(value) + 1;
    copy = (char *)malloc(count);
    if (copy) memcpy(copy, value, count);
    return copy;
}

char *tt_utf8_from_wide(const wchar_t *value) {
    int bytes;
    char *result;
    if (!value) return NULL;
    bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value, -1,
                                NULL, 0, NULL, NULL);
    if (bytes <= 0) return NULL;
    result = (char *)malloc((size_t)bytes);
    if (!result) return NULL;
    if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value, -1,
                             result, bytes, NULL, NULL)) {
        free(result);
        return NULL;
    }
    return result;
}

wchar_t *tt_wide_from_utf8_n(const char *value, size_t length) {
    int chars;
    wchar_t *result;
    if (!value || length > INT_MAX) return NULL;
    chars = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value,
                                (int)length, NULL, 0);
    if (chars <= 0 && length != 0) return NULL;
    result = (wchar_t *)calloc((size_t)chars + 1, sizeof(wchar_t));
    if (!result) return NULL;
    if (chars > 0 && !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                          value, (int)length, result, chars)) {
        free(result);
        return NULL;
    }
    return result;
}

wchar_t *tt_wide_from_utf8(const char *value) {
    return value ? tt_wide_from_utf8_n(value, strlen(value)) : NULL;
}

wchar_t *tt_get_window_text(HWND window) {
    int length = GetWindowTextLengthW(window);
    wchar_t *text = (wchar_t *)calloc((size_t)length + 1, sizeof(wchar_t));
    if (!text) return NULL;
    if (length > 0) GetWindowTextW(window, text, length + 1);
    return text;
}

void tt_trim_wide_in_place(wchar_t *value) {
    wchar_t *start;
    size_t length;
    if (!value) return;
    start = value;
    while (*start && iswspace(*start)) ++start;
    if (start != value) memmove(value, start, (wcslen(start) + 1) * sizeof(wchar_t));
    length = wcslen(value);
    while (length > 0 && iswspace(value[length - 1])) value[--length] = L'\0';
}

wchar_t *tt_normalize_endpoint(const wchar_t *value) {
    static const wchar_t suffix[] = L"/chat/completions";
    wchar_t *result;
    size_t length;
    size_t suffix_length = _countof(suffix) - 1;
    if (!value) return NULL;
    result = tt_wcsdup(value);
    if (!result) return NULL;
    tt_trim_wide_in_place(result);
    length = wcslen(result);
    while (length > 0 && result[length - 1] == L'/') result[--length] = L'\0';
    if (length >= suffix_length &&
        _wcsicmp(result + length - suffix_length, suffix) == 0) return result;
    {
        wchar_t *grown = (wchar_t *)realloc(
            result, (length + suffix_length + 1) * sizeof(wchar_t));
        if (!grown) {
            free(result);
            return NULL;
        }
        result = grown;
        memcpy(result + length, suffix, (suffix_length + 1) * sizeof(wchar_t));
    }
    return result;
}

wchar_t *tt_models_endpoint(const wchar_t *value) {
    static const wchar_t chat_suffix[] = L"/chat/completions";
    static const wchar_t models_suffix[] = L"/models";
    wchar_t *result;
    size_t length;
    size_t chat_length = _countof(chat_suffix) - 1;
    size_t models_length = _countof(models_suffix) - 1;
    if (!value) return NULL;
    result = tt_wcsdup(value);
    if (!result) return NULL;
    tt_trim_wide_in_place(result);
    length = wcslen(result);
    while (length > 0 && result[length - 1] == L'/') result[--length] = L'\0';
    if (length == 0) {
        free(result);
        return NULL;
    }
    if (length >= models_length &&
        _wcsicmp(result + length - models_length, models_suffix) == 0) {
        return result;
    }
    if (length >= chat_length &&
        _wcsicmp(result + length - chat_length, chat_suffix) == 0) {
        length -= chat_length;
        result[length] = L'\0';
    }
    {
        wchar_t *grown = (wchar_t *)realloc(
            result, (length + models_length + 1) * sizeof(wchar_t));
        if (!grown) {
            free(result);
            return NULL;
        }
        result = grown;
        memcpy(result + length, models_suffix,
               (models_length + 1) * sizeof(wchar_t));
    }
    return result;
}

bool tt_contains_han(const wchar_t *value) {
    if (!value) return false;
    while (*value) {
        unsigned int c = (unsigned int)*value++;
        if ((c >= 0x3400 && c <= 0x4DBF) ||
            (c >= 0x4E00 && c <= 0x9FFF) ||
            (c >= 0xF900 && c <= 0xFAFF)) return true;
    }
    return false;
}

bool tt_wcs_contains_i(const wchar_t *text, const wchar_t *needle) {
    size_t needle_length;
    if (!text || !needle) return false;
    needle_length = wcslen(needle);
    if (needle_length == 0) return true;
    for (; *text; ++text) {
        if (_wcsnicmp(text, needle, needle_length) == 0) return true;
    }
    return false;
}

void tt_format_system_error(DWORD error, wchar_t *buffer, size_t count) {
    DWORD length;
    if (!buffer || count == 0) return;
    buffer[0] = L'\0';
    length = FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM |
                            FORMAT_MESSAGE_IGNORE_INSERTS,
                            NULL, error, 0, buffer, (DWORD)count, NULL);
    while (length > 0 &&
           (buffer[length - 1] == L'\r' || buffer[length - 1] == L'\n' ||
            buffer[length - 1] == L' ')) {
        buffer[--length] = L'\0';
    }
    if (length == 0) _snwprintf_s(buffer, count, _TRUNCATE, L"Error %lu", error);
}
