#ifndef TINTA_TRANSLATE_HISTORY_H
#define TINTA_TRANSLATE_HISTORY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <windows.h>

#include "stats.h"
#include "translation.h"

typedef struct HistoryIndexEntry {
    uint64_t offset;
    uint32_t length;
    wchar_t id[32];
    wchar_t created[24];
    wchar_t direction[8];
    wchar_t preview[160];
    bool has_mode;
    TranslationMode mode;
} HistoryIndexEntry;

typedef struct HistoryRecord {
    wchar_t *id;
    wchar_t *created;
    wchar_t *direction;
    wchar_t *model;
    wchar_t *source;
    wchar_t *result;
    bool has_mode;
    TranslationMode mode;
    TranslationStats stats;
} HistoryRecord;

typedef enum HistoryKindFilter {
    HISTORY_KIND_ALL = 0,
    HISTORY_KIND_ZH_EN,
    HISTORY_KIND_ZH_EN_WORD,
    HISTORY_KIND_EN_ZH,
    HISTORY_KIND_EN_ZH_WORD
} HistoryKindFilter;

typedef struct HistoryStore {
    wchar_t path[MAX_PATH * 4];
    HistoryIndexEntry *entries;
    size_t count;
    size_t capacity;
} HistoryStore;

bool history_init(HistoryStore *store);
void history_free(HistoryStore *store);
bool history_reload(HistoryStore *store);
bool history_append(HistoryStore *store, const wchar_t *direction,
                    const wchar_t *model, const wchar_t *source,
                    const wchar_t *result, TranslationMode mode,
                    const TranslationStats *stats);
bool history_load_record(const HistoryStore *store, size_t index,
                         HistoryRecord *record);
void history_record_free(HistoryRecord *record);
bool history_delete(HistoryStore *store, size_t index);
bool history_clear(HistoryStore *store);
bool history_parse_created_utc(const wchar_t *text, SYSTEMTIME *utc);
bool history_created_to_local(const wchar_t *created_utc, SYSTEMTIME *local);
void history_format_display_time(const wchar_t *created_utc,
                                 const SYSTEMTIME *now_utc,
                                 wchar_t *buffer, size_t count);
bool history_matches_local_date(const wchar_t *created_utc,
                                const SYSTEMTIME *local_date);
void history_format_direction(const HistoryIndexEntry *entry,
                              wchar_t *buffer, size_t count);
bool history_search(const HistoryStore *store, const wchar_t *query,
                    HistoryKindFilter kind, const SYSTEMTIME *local_date,
                    size_t **matches, size_t *match_count, HANDLE cancel_event);

#endif
