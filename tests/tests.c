#include "util.h"
#include "history.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#define CHECK(expression) do { \
    if (!(expression)) { \
        fwprintf(stderr, L"check failed at line %d: %hs\n", __LINE__, #expression); \
        return __LINE__; \
    } \
} while (0)

int wmain(void) {
    wchar_t *url;
    char *utf8;
    wchar_t *wide;
    wchar_t temporary[MAX_PATH];
    HistoryStore history;
    HistoryRecord record;
    size_t *matches = NULL;
    size_t match_count = 0;
    FILE *file = NULL;

    url = tt_normalize_endpoint(L" https://api.deepseek.com/ ");
    CHECK(url && wcscmp(url, L"https://api.deepseek.com/chat/completions") == 0);
    free(url);

    url = tt_normalize_endpoint(L"https://host/v1/chat/completions");
    CHECK(url && wcscmp(url, L"https://host/v1/chat/completions") == 0);
    free(url);

    CHECK(tt_contains_han(L"hello 中文"));
    CHECK(!tt_contains_han(L"plain English"));
    CHECK(tt_wcs_contains_i(L"Hello World", L"world"));

    utf8 = tt_utf8_from_wide(L"翻译 café");
    CHECK(utf8);
    wide = tt_wide_from_utf8(utf8);
    CHECK(wide && wcscmp(wide, L"翻译 café") == 0);
    free(utf8);
    free(wide);

    memset(&history, 0, sizeof(history));
    GetTempPathW(_countof(temporary), temporary);
    _snwprintf_s(history.path, _countof(history.path), _TRUNCATE,
                 L"%stinta-translate-test-%lu.jsonl",
                 temporary, GetCurrentProcessId());
    DeleteFileW(history.path);
    CHECK(history_reload(&history));
    CHECK(history_append(&history, L"ZH→EN", L"test-model",
                          L"你好", L"Hello"));
    CHECK(history.count == 1);
    CHECK(history_load_record(&history, 0, &record));
    CHECK(wcscmp(record.source, L"你好") == 0);
    CHECK(wcscmp(record.result, L"Hello") == 0);
    history_record_free(&record);
    CHECK(history_search(&history, L"hello", &matches, &match_count, NULL));
    CHECK(match_count == 1 && matches[0] == 0);
    free(matches);
    CHECK(_wfopen_s(&file, history.path, L"ab") == 0);
    CHECK(fwrite("{\"broken\"", 1, 9, file) == 9);
    fclose(file);
    CHECK(history_reload(&history) && history.count == 1);
    CHECK(history_append(&history, L"EN→ZH", L"test-model",
                          L"world", L"世界"));
    CHECK(history_reload(&history) && history.count == 2);
    CHECK(history_delete(&history, 0));
    CHECK(history.count == 1);
    CHECK(history_load_record(&history, 0, &record));
    CHECK(wcscmp(record.source, L"world") == 0);
    history_record_free(&record);
    CHECK(history_clear(&history) && history.count == 0);
    DeleteFileW(history.path);
    history_free(&history);
    return 0;
}

