#include "history.h"

#include "cJSON.h"
#include "util.h"

#include <shlobj.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

static bool ensure_entry_capacity(HistoryStore *store, size_t needed) {
    HistoryIndexEntry *grown;
    size_t capacity;
    if (needed <= store->capacity) return true;
    capacity = store->capacity ? store->capacity * 2 : 256;
    while (capacity < needed) capacity *= 2;
    grown = (HistoryIndexEntry *)realloc(
        store->entries, capacity * sizeof(*store->entries));
    if (!grown) return false;
    store->entries = grown;
    store->capacity = capacity;
    return true;
}

static char *read_line(FILE *file, uint32_t *length) {
    char *buffer = NULL;
    size_t used = 0;
    size_t capacity = 0;
    int c;
    while ((c = fgetc(file)) != EOF) {
        if (c == '\n') break;
        if (used + 1 >= capacity) {
            size_t next = capacity ? capacity * 2 : 4096;
            char *grown = (char *)realloc(buffer, next);
            if (!grown) {
                free(buffer);
                return NULL;
            }
            buffer = grown;
            capacity = next;
        }
        buffer[used++] = (char)c;
    }
    if (c == EOF && used == 0) {
        free(buffer);
        return NULL;
    }
    if (used > 0 && buffer[used - 1] == '\r') --used;
    if (used > UINT32_MAX) {
        free(buffer);
        return NULL;
    }
    if (used + 1 >= capacity) {
        char *grown = (char *)realloc(buffer, used + 1);
        if (!grown) {
            free(buffer);
            return NULL;
        }
        buffer = grown;
    }
    buffer[used] = '\0';
    if (length) *length = (uint32_t)used;
    return buffer;
}

static void copy_json_wide(wchar_t *destination, size_t count,
                           const cJSON *object, const char *name) {
    cJSON *item = cJSON_GetObjectItemCaseSensitive(object, name);
    wchar_t *wide;
    if (!destination || count == 0) return;
    destination[0] = L'\0';
    if (!cJSON_IsString(item) || !item->valuestring) return;
    wide = tt_wide_from_utf8(item->valuestring);
    if (!wide) return;
    wcsncpy_s(destination, count, wide, _TRUNCATE);
    free(wide);
}

static void make_preview(wchar_t *value) {
    wchar_t *p;
    bool previous_space = false;
    wchar_t *write = value;
    for (p = value; *p; ++p) {
        bool space = *p == L'\r' || *p == L'\n' || *p == L'\t' || *p == L' ';
        if (space) {
            if (!previous_space) *write++ = L' ';
        } else {
            *write++ = *p;
        }
        previous_space = space;
    }
    *write = L'\0';
}

static bool index_json_line(HistoryStore *store, const char *line,
                            uint64_t offset, uint32_t length) {
    cJSON *root = cJSON_Parse(line);
    HistoryIndexEntry *entry;
    if (!root) return false;
    if (!ensure_entry_capacity(store, store->count + 1)) {
        cJSON_Delete(root);
        return false;
    }
    entry = &store->entries[store->count];
    memset(entry, 0, sizeof(*entry));
    entry->offset = offset;
    entry->length = length;
    copy_json_wide(entry->id, _countof(entry->id), root, "id");
    copy_json_wide(entry->created, _countof(entry->created), root, "created_utc");
    copy_json_wide(entry->direction, _countof(entry->direction), root, "direction");
    copy_json_wide(entry->preview, _countof(entry->preview), root, "source");
    {
        wchar_t mode_key[16];
        copy_json_wide(mode_key, _countof(mode_key), root, "input_mode");
        entry->has_mode = translation_mode_parse(mode_key, &entry->mode);
    }
    make_preview(entry->preview);
    if (!entry->id[0]) {
        cJSON_Delete(root);
        return false;
    }
    ++store->count;
    cJSON_Delete(root);
    return true;
}

bool history_init(HistoryStore *store) {
    PWSTR local = NULL;
    wchar_t directory[MAX_PATH * 4];
    if (!store) return false;
    memset(store, 0, sizeof(*store));
    if (FAILED(SHGetKnownFolderPath(&FOLDERID_LocalAppData, KF_FLAG_CREATE,
                                    NULL, &local))) return false;
    _snwprintf_s(directory, _countof(directory), _TRUNCATE,
                 L"%s\\TintaTranslate", local);
    CoTaskMemFree(local);
    if (!CreateDirectoryW(directory, NULL) &&
        GetLastError() != ERROR_ALREADY_EXISTS) return false;
    _snwprintf_s(store->path, _countof(store->path), _TRUNCATE,
                 L"%s\\history.jsonl", directory);
    return history_reload(store);
}

void history_free(HistoryStore *store) {
    if (!store) return;
    free(store->entries);
    memset(store, 0, sizeof(*store));
}

bool history_reload(HistoryStore *store) {
    FILE *file = NULL;
    char *line;
    if (!store || !store->path[0]) return false;
    store->count = 0;
    if (_wfopen_s(&file, store->path, L"rb") != 0) {
        if (_wfopen_s(&file, store->path, L"wb") != 0) return false;
        fclose(file);
        return true;
    }
    for (;;) {
        __int64 offset = _ftelli64(file);
        uint32_t length = 0;
        line = read_line(file, &length);
        if (!line) break;
        if (length > 0) index_json_line(store, line, (uint64_t)offset, length);
        free(line);
    }
    fclose(file);
    return true;
}

static void format_utc_now(char text[32]) {
    SYSTEMTIME time;
    GetSystemTime(&time);
    _snprintf_s(text, 32, _TRUNCATE, "%04u-%02u-%02u %02u:%02u:%02uZ",
                time.wYear, time.wMonth, time.wDay,
                time.wHour, time.wMinute, time.wSecond);
}

static void make_id(char text[32]) {
    static LONG sequence;
    FILETIME time;
    ULARGE_INTEGER value;
    GetSystemTimeAsFileTime(&time);
    value.LowPart = time.dwLowDateTime;
    value.HighPart = time.dwHighDateTime;
    _snprintf_s(text, 32, _TRUNCATE, "%llu-%08lx",
                (unsigned long long)value.QuadPart,
                (unsigned long)InterlockedIncrement(&sequence));
}

bool history_append(HistoryStore *store, const wchar_t *direction,
                    const wchar_t *model, const wchar_t *source,
                    const wchar_t *result, TranslationMode mode,
                    const TranslationStats *stats) {
    cJSON *root = NULL;
    char *direction8 = NULL;
    char *model8 = NULL;
    char *source8 = NULL;
    char *result8 = NULL;
    char *mode8 = NULL;
    char *json = NULL;
    char id[32];
    char created[32];
    FILE *file = NULL;
    bool ok = false;
    __int64 offset;
    uint32_t length;
    if (!store || !direction || !model || !source || !result) return false;
    direction8 = tt_utf8_from_wide(direction);
    model8 = tt_utf8_from_wide(model);
    source8 = tt_utf8_from_wide(source);
    result8 = tt_utf8_from_wide(result);
    mode8 = tt_utf8_from_wide(translation_mode_key(mode));
    if (!direction8 || !model8 || !source8 || !result8 || !mode8) goto done;
    make_id(id);
    format_utc_now(created);
    root = cJSON_CreateObject();
    if (!root ||
        !cJSON_AddNumberToObject(root, "version", 3) ||
        !cJSON_AddStringToObject(root, "id", id) ||
        !cJSON_AddStringToObject(root, "created_utc", created) ||
        !cJSON_AddStringToObject(root, "direction", direction8) ||
        !cJSON_AddStringToObject(root, "input_mode", mode8) ||
        !cJSON_AddStringToObject(root, "model", model8) ||
        !cJSON_AddStringToObject(root, "source", source8) ||
        !cJSON_AddStringToObject(root, "result_markdown", result8)) goto done;
    if (stats) {
        cJSON *stats_json = cJSON_CreateObject();
        if (!stats_json) goto done;
        if (stats->has_usage &&
            (!cJSON_AddNumberToObject(stats_json, "prompt_tokens",
                                      (double)stats->prompt_tokens) ||
             !cJSON_AddNumberToObject(stats_json, "completion_tokens",
                                      (double)stats->completion_tokens) ||
             !cJSON_AddNumberToObject(stats_json, "prompt_cache_hit_tokens",
                                      (double)stats->prompt_cache_hit_tokens) ||
             !cJSON_AddNumberToObject(stats_json, "prompt_cache_miss_tokens",
                                      (double)stats->prompt_cache_miss_tokens))) {
            cJSON_Delete(stats_json);
            goto done;
        }
        if (stats->has_reasoning_tokens) {
            if (!cJSON_AddNumberToObject(stats_json, "reasoning_tokens",
                                         (double)stats->reasoning_tokens)) {
                cJSON_Delete(stats_json);
                goto done;
            }
        } else if (!cJSON_AddNullToObject(stats_json, "reasoning_tokens")) {
            cJSON_Delete(stats_json);
            goto done;
        }
        if (stats->has_first_output &&
            !cJSON_AddNumberToObject(stats_json, "first_output_ms",
                                     stats->first_output_ms)) {
            cJSON_Delete(stats_json);
            goto done;
        }
        if (stats->has_first_content &&
            !cJSON_AddNumberToObject(stats_json, "first_content_ms",
                                     stats->first_content_ms)) {
            cJSON_Delete(stats_json);
            goto done;
        }
        if (stats->has_finished &&
            !cJSON_AddNumberToObject(stats_json, "finished_ms",
                                     stats->finished_ms)) {
            cJSON_Delete(stats_json);
            goto done;
        }
        cJSON_AddItemToObject(root, "stats", stats_json);
    }
    json = cJSON_PrintUnformatted(root);
    if (!json || strlen(json) > UINT32_MAX) goto done;
    if (_wfopen_s(&file, store->path, L"ab+") != 0) goto done;
    if (_fseeki64(file, 0, SEEK_END) != 0) goto done;
    offset = _ftelli64(file);
    if (offset > 0) {
        int last;
        if (_fseeki64(file, -1, SEEK_END) != 0) goto done;
        last = fgetc(file);
        if (_fseeki64(file, 0, SEEK_END) != 0) goto done;
        if (last != '\n') {
            if (fwrite("\n", 1, 1, file) != 1) goto done;
        }
    }
    offset = _ftelli64(file);
    length = (uint32_t)strlen(json);
    if (fwrite(json, 1, length, file) != length ||
        fwrite("\n", 1, 1, file) != 1 || fflush(file) != 0) goto done;
    fclose(file);
    file = NULL;
    ok = index_json_line(store, json, (uint64_t)offset, length);
done:
    if (file) fclose(file);
    cJSON_free(json);
    cJSON_Delete(root);
    free(direction8);
    free(model8);
    free(source8);
    free(result8);
    free(mode8);
    return ok;
}

static wchar_t *json_string_dup(const cJSON *root, const char *name) {
    cJSON *item = cJSON_GetObjectItemCaseSensitive(root, name);
    if (!cJSON_IsString(item) || !item->valuestring) return NULL;
    return tt_wide_from_utf8(item->valuestring);
}

static bool json_number_value(const cJSON *object, const char *name,
                              double *value) {
    cJSON *item = cJSON_GetObjectItemCaseSensitive(object, name);
    if (!cJSON_IsNumber(item)) return false;
    *value = item->valuedouble;
    return true;
}

static uint64_t json_uint64_value(const cJSON *object, const char *name) {
    cJSON *item = cJSON_GetObjectItemCaseSensitive(object, name);
    if (!cJSON_IsNumber(item) || item->valuedouble < 0.0) return 0;
    return (uint64_t)item->valuedouble;
}

static void parse_record_stats(const cJSON *root, TranslationStats *stats) {
    cJSON *object = cJSON_GetObjectItemCaseSensitive(root, "stats");
    cJSON *reasoning;
    double value;
    if (!cJSON_IsObject(object)) return;
    memset(stats, 0, sizeof(*stats));
    if (cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive(
            object, "prompt_tokens")) &&
        cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive(
            object, "completion_tokens"))) {
        stats->has_usage = true;
        stats->prompt_tokens = json_uint64_value(object, "prompt_tokens");
        stats->completion_tokens =
            json_uint64_value(object, "completion_tokens");
        stats->prompt_cache_hit_tokens =
            json_uint64_value(object, "prompt_cache_hit_tokens");
        stats->prompt_cache_miss_tokens =
            json_uint64_value(object, "prompt_cache_miss_tokens");
    }
    reasoning = cJSON_GetObjectItemCaseSensitive(object, "reasoning_tokens");
    if (cJSON_IsNumber(reasoning) && reasoning->valuedouble >= 0.0) {
        stats->has_reasoning_tokens = true;
        stats->reasoning_tokens = (uint64_t)reasoning->valuedouble;
    }
    if (json_number_value(object, "first_output_ms", &value)) {
        stats->has_first_output = true;
        stats->first_output_ms = value;
    }
    if (json_number_value(object, "first_content_ms", &value)) {
        stats->has_first_content = true;
        stats->first_content_ms = value;
    }
    if (json_number_value(object, "finished_ms", &value)) {
        stats->has_finished = true;
        stats->finished_ms = value;
    }
}

bool history_load_record(const HistoryStore *store, size_t index,
                         HistoryRecord *record) {
    FILE *file = NULL;
    char *line;
    uint32_t length;
    cJSON *root;
    if (!store || !record || index >= store->count) return false;
    memset(record, 0, sizeof(*record));
    if (_wfopen_s(&file, store->path, L"rb") != 0) return false;
    if (_fseeki64(file, (__int64)store->entries[index].offset, SEEK_SET) != 0) {
        fclose(file);
        return false;
    }
    line = read_line(file, &length);
    fclose(file);
    if (!line) return false;
    root = cJSON_ParseWithLength(line, length);
    free(line);
    if (!root) return false;
    record->id = json_string_dup(root, "id");
    record->created = json_string_dup(root, "created_utc");
    record->direction = json_string_dup(root, "direction");
    record->model = json_string_dup(root, "model");
    record->source = json_string_dup(root, "source");
    record->result = json_string_dup(root, "result_markdown");
    {
        wchar_t *mode = json_string_dup(root, "input_mode");
        if (mode) {
            record->has_mode = translation_mode_parse(mode, &record->mode);
            free(mode);
        }
    }
    parse_record_stats(root, &record->stats);
    cJSON_Delete(root);
    if (!record->id || !record->source || !record->result) {
        history_record_free(record);
        return false;
    }
    return true;
}

void history_record_free(HistoryRecord *record) {
    if (!record) return;
    free(record->id);
    free(record->created);
    free(record->direction);
    free(record->model);
    free(record->source);
    free(record->result);
    memset(record, 0, sizeof(*record));
}

static bool replace_without_index(HistoryStore *store, size_t skipped) {
    wchar_t temporary[MAX_PATH * 4];
    FILE *source = NULL;
    FILE *target = NULL;
    char *line;
    uint64_t target_offset = store->entries[skipped].offset;
    bool ok = false;
    _snwprintf_s(temporary, _countof(temporary), _TRUNCATE,
                 L"%s.tmp.%lu", store->path, GetCurrentProcessId());
    if (_wfopen_s(&source, store->path, L"rb") != 0) return false;
    if (_wfopen_s(&target, temporary, L"wb") != 0) {
        fclose(source);
        return false;
    }
    for (;;) {
        uint32_t length = 0;
        uint64_t line_offset = (uint64_t)_ftelli64(source);
        line = read_line(source, &length);
        if (!line) break;
        {
            if (line_offset != target_offset &&
            (fwrite(line, 1, length, target) != length ||
             fwrite("\n", 1, 1, target) != 1)) {
                free(line);
                goto done;
            }
        }
        free(line);
    }
    if (fflush(target) != 0) goto done;
    fclose(source);
    source = NULL;
    fclose(target);
    target = NULL;
    if (!MoveFileExW(temporary, store->path,
        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) goto done;
    ok = history_reload(store);
done:
    if (source) fclose(source);
    if (target) fclose(target);
    if (!ok) DeleteFileW(temporary);
    return ok;
}

bool history_delete(HistoryStore *store, size_t index) {
    if (!store || index >= store->count) return false;
    return replace_without_index(store, index);
}

bool history_clear(HistoryStore *store) {
    wchar_t temporary[MAX_PATH * 4];
    FILE *file = NULL;
    if (!store) return false;
    _snwprintf_s(temporary, _countof(temporary), _TRUNCATE,
                 L"%s.tmp.%lu", store->path, GetCurrentProcessId());
    if (_wfopen_s(&file, temporary, L"wb") != 0) return false;
    fclose(file);
    if (!MoveFileExW(temporary, store->path,
        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(temporary);
        return false;
    }
    store->count = 0;
    return true;
}

bool history_parse_created_utc(const wchar_t *text, SYSTEMTIME *utc) {
    unsigned year = 0;
    unsigned month = 0;
    unsigned day = 0;
    unsigned hour = 0;
    unsigned minute = 0;
    unsigned second = 0;
    if (!text || !utc) return false;
    if (swscanf_s(text, L"%u-%u-%u %u:%u:%u",
                  &year, &month, &day, &hour, &minute, &second) != 6) {
        return false;
    }
    if (year < 1601 || month < 1 || month > 12 || day < 1 || day > 31 ||
        hour > 23 || minute > 59 || second > 59) {
        return false;
    }
    memset(utc, 0, sizeof(*utc));
    utc->wYear = (WORD)year;
    utc->wMonth = (WORD)month;
    utc->wDay = (WORD)day;
    utc->wHour = (WORD)hour;
    utc->wMinute = (WORD)minute;
    utc->wSecond = (WORD)second;
    return true;
}

bool history_created_to_local(const wchar_t *created_utc, SYSTEMTIME *local) {
    SYSTEMTIME utc;
    if (!history_parse_created_utc(created_utc, &utc)) return false;
    return SystemTimeToTzSpecificLocalTime(NULL, &utc, local) != 0;
}

static bool systemtime_filetime(const SYSTEMTIME *time, ULARGE_INTEGER *value) {
    FILETIME file_time;
    if (!time || !value || !SystemTimeToFileTime(time, &file_time)) return false;
    value->LowPart = file_time.dwLowDateTime;
    value->HighPart = file_time.dwHighDateTime;
    return true;
}

void history_format_display_time(const wchar_t *created_utc,
                                 const SYSTEMTIME *now_utc,
                                 wchar_t *buffer, size_t count) {
    SYSTEMTIME created_utc_time;
    SYSTEMTIME local;
    SYSTEMTIME now_local = {0};
    bool has_now_local = false;
    ULARGE_INTEGER created_value;
    ULARGE_INTEGER now_value;
    if (!buffer || count == 0) return;
    buffer[0] = L'\0';
    if (!history_parse_created_utc(created_utc, &created_utc_time) ||
        !history_created_to_local(created_utc, &local)) {
        if (created_utc)
            wcsncpy_s(buffer, count, created_utc, _TRUNCATE);
        return;
    }
    if (now_utc) {
        has_now_local =
            SystemTimeToTzSpecificLocalTime(NULL, now_utc, &now_local) != 0;
    }
    if (now_utc && systemtime_filetime(&created_utc_time, &created_value) &&
        systemtime_filetime(now_utc, &now_value) &&
        now_value.QuadPart >= created_value.QuadPart) {
        ULONGLONG age = now_value.QuadPart - created_value.QuadPart;
        if (age < 36000000000ULL) {
            ULONGLONG minutes = age / 600000000ULL;
            if (minutes < 1)
                wcsncpy_s(buffer, count, L"<1 min", _TRUNCATE);
            else
                _snwprintf_s(buffer, count, _TRUNCATE, L"%llu min",
                             (unsigned long long)minutes);
            return;
        }
    }
    if (has_now_local && local.wYear == now_local.wYear) {
        _snwprintf_s(buffer, count, _TRUNCATE, L"%02u-%02u %02u:%02u:%02u",
                     local.wMonth, local.wDay,
                     local.wHour, local.wMinute, local.wSecond);
        return;
    }
    _snwprintf_s(buffer, count, _TRUNCATE, L"%04u-%02u-%02u %02u:%02u:%02u",
                 local.wYear, local.wMonth, local.wDay,
                 local.wHour, local.wMinute, local.wSecond);
}

bool history_matches_local_date(const wchar_t *created_utc,
                                const SYSTEMTIME *local_date) {
    SYSTEMTIME local;
    if (!local_date || !history_created_to_local(created_utc, &local))
        return false;
    return local.wYear == local_date->wYear &&
           local.wMonth == local_date->wMonth &&
           local.wDay == local_date->wDay;
}

static bool append_match(size_t **result, size_t *count, size_t *capacity,
                         size_t index) {
    if (*count == *capacity) {
        size_t next = *capacity ? *capacity * 2 : 256;
        size_t *grown = (size_t *)realloc(*result, next * sizeof(size_t));
        if (!grown) return false;
        *result = grown;
        *capacity = next;
    }
    (*result)[(*count)++] = index;
    return true;
}

void history_format_direction(const HistoryIndexEntry *entry,
                              wchar_t *buffer, size_t count) {
    if (!buffer || count == 0) return;
    buffer[0] = L'\0';
    if (!entry) return;
    if (entry->has_mode &&
        (entry->mode == TRANSLATION_ZH_TEXT ||
         entry->mode == TRANSLATION_ZH_TERM)) {
        wcsncpy_s(buffer, count, L"ZH→EN", _TRUNCATE);
        return;
    }
    if (entry->has_mode &&
        (entry->mode == TRANSLATION_EN_TEXT ||
         entry->mode == TRANSLATION_EN_TERM)) {
        wcsncpy_s(buffer, count, L"EN→ZH", _TRUNCATE);
        return;
    }
    wcsncpy_s(buffer, count, entry->direction, _TRUNCATE);
}

static bool entry_matches_kind(const HistoryIndexEntry *entry,
                               HistoryKindFilter kind) {
    bool zh_en = wcscmp(entry->direction, L"ZH→EN") == 0;
    bool en_zh = wcscmp(entry->direction, L"EN→ZH") == 0;
    switch (kind) {
        case HISTORY_KIND_ALL:
            return true;
        case HISTORY_KIND_ZH_EN:
            return zh_en &&
                   (!entry->has_mode || entry->mode == TRANSLATION_ZH_TEXT);
        case HISTORY_KIND_ZH_EN_WORD:
            return zh_en &&
                   (!entry->has_mode || entry->mode == TRANSLATION_ZH_TERM);
        case HISTORY_KIND_EN_ZH:
            return en_zh &&
                   (!entry->has_mode || entry->mode == TRANSLATION_EN_TEXT);
        case HISTORY_KIND_EN_ZH_WORD:
            return en_zh &&
                   (!entry->has_mode || entry->mode == TRANSLATION_EN_TERM);
        default:
            return false;
    }
}

static bool entry_matches_filters(const HistoryIndexEntry *entry,
                                  HistoryKindFilter kind,
                                  const SYSTEMTIME *local_date) {
    if (!entry_matches_kind(entry, kind)) return false;
    if (local_date && !history_matches_local_date(entry->created, local_date))
        return false;
    return true;
}

bool history_search(const HistoryStore *store, const wchar_t *query,
                    HistoryKindFilter kind, const SYSTEMTIME *local_date,
                    size_t **matches, size_t *match_count, HANDLE cancel_event) {
    FILE *file = NULL;
    size_t *result = NULL;
    size_t count = 0;
    size_t capacity = 0;
    size_t index = 0;
    bool need_text = query && query[0];
    bool ok = true;
    if (!matches || !match_count || !store) return false;
    *matches = NULL;
    *match_count = 0;
    if (!need_text) {
        for (index = 0; index < store->count; ++index) {
            if (cancel_event &&
                WaitForSingleObject(cancel_event, 0) == WAIT_OBJECT_0) {
                ok = false;
                break;
            }
            if (!entry_matches_filters(&store->entries[index], kind,
                                       local_date)) {
                continue;
            }
            if (!append_match(&result, &count, &capacity, index)) {
                ok = false;
                break;
            }
        }
        if (!ok) {
            free(result);
            return false;
        }
        *matches = result;
        *match_count = count;
        return true;
    }
    if (_wfopen_s(&file, store->path, L"rb") != 0) return false;
    for (;;) {
        uint32_t length = 0;
        char *line;
        cJSON *root;
        cJSON *id;
        wchar_t *source;
        wchar_t *markdown;
        bool matched;
        if (cancel_event && WaitForSingleObject(cancel_event, 0) == WAIT_OBJECT_0) {
            ok = false;
            break;
        }
        line = read_line(file, &length);
        if (!line) break;
        root = cJSON_ParseWithLength(line, length);
        free(line);
        if (!root) continue;
        id = cJSON_GetObjectItemCaseSensitive(root, "id");
        if (!cJSON_IsString(id) || !id->valuestring) {
            cJSON_Delete(root);
            continue;
        }
        if (index >= store->count ||
            !entry_matches_filters(&store->entries[index], kind,
                                   local_date)) {
            cJSON_Delete(root);
            ++index;
            continue;
        }
        source = json_string_dup(root, "source");
        markdown = json_string_dup(root, "result_markdown");
        matched = tt_wcs_contains_i(source, query) ||
                  tt_wcs_contains_i(markdown, query);
        free(source);
        free(markdown);
        cJSON_Delete(root);
        if (matched && !append_match(&result, &count, &capacity, index)) {
            ok = false;
            break;
        }
        ++index;
    }
    fclose(file);
    if (!ok) {
        free(result);
        return false;
    }
    *matches = result;
    *match_count = count;
    return true;
}
