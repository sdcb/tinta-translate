#include "config.h"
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
    TranslationStats stats;
    wchar_t *prompt;

    url = tt_normalize_endpoint(L" https://api.deepseek.com/ ");
    CHECK(url && wcscmp(url, L"https://api.deepseek.com/chat/completions") == 0);
    free(url);

    url = tt_normalize_endpoint(L"https://host/v1/chat/completions");
    CHECK(url && wcscmp(url, L"https://host/v1/chat/completions") == 0);
    free(url);

    url = tt_models_endpoint(L" https://api.deepseek.com/v1/ ");
    CHECK(url && wcscmp(url, L"https://api.deepseek.com/v1/models") == 0);
    free(url);

    url = tt_models_endpoint(L"https://api.deepseek.com/v1/chat/completions");
    CHECK(url && wcscmp(url, L"https://api.deepseek.com/v1/models") == 0);
    free(url);

    url = tt_models_endpoint(L"https://api.deepseek.com/v1/models");
    CHECK(url && wcscmp(url, L"https://api.deepseek.com/v1/models") == 0);
    free(url);

    CHECK(tt_contains_han(L"hello 中文"));
    CHECK(!tt_contains_han(L"plain English"));
    CHECK(tt_wcs_contains_i(L"Hello World", L"world"));

    {
        SYSTEMTIME now;
        SYSTEMTIME local;
        wchar_t display[32];
        memset(&now, 0, sizeof(now));
        now.wYear = 2026;
        now.wMonth = 9;
        now.wDay = 9;
        now.wHour = 12;
        now.wMinute = 30;
        now.wSecond = 0;
        CHECK(history_parse_created_utc(L"2026-09-09 12:29:20Z", &local));
        CHECK(local.wMinute == 29);
        history_format_display_time(L"2026-09-09 12:29:40Z", &now, display,
                                    _countof(display));
        CHECK(wcscmp(display, L"<1 min") == 0);
        history_format_display_time(L"2026-09-09 12:25:00Z", &now, display,
                                    _countof(display));
        CHECK(wcscmp(display, L"5 min") == 0);
        history_format_display_time(L"2026-09-09 11:30:00Z", &now, display,
                                    _countof(display));
        CHECK(wcslen(display) == 14 && wcschr(display, L'Z') == NULL);
        history_format_display_time(L"2025-09-09 11:30:00Z", &now, display,
                                    _countof(display));
        CHECK(wcslen(display) == 19 && wcsncmp(display, L"2025-", 5) == 0 &&
              wcschr(display, L'Z') == NULL);
        CHECK(history_created_to_local(L"2026-09-09 12:00:00Z", &local));
        CHECK(history_matches_local_date(L"2026-09-09 12:00:00Z", &local));
        local.wDay = (WORD)(local.wDay == 1 ? 2 : local.wDay - 1);
        CHECK(!history_matches_local_date(L"2026-09-09 12:00:00Z", &local));
    }

    CHECK(translation_detect_mode(L"你好") == TRANSLATION_ZH_TERM);
    CHECK(translation_detect_mode(L"中华人民共和国") == TRANSLATION_ZH_TERM);
    CHECK(translation_detect_mode(L"中华人民共和国万岁") == TRANSLATION_ZH_TEXT);
    CHECK(translation_detect_mode(L"你好。") == TRANSLATION_ZH_TEXT);
    CHECK(translation_detect_mode(L"take care") == TRANSLATION_EN_TERM);
    CHECK(translation_detect_mode(L"as soon as") == TRANSLATION_EN_TERM);
    CHECK(translation_detect_mode(L"I love this app") == TRANSLATION_EN_TEXT);
    CHECK(translation_detect_mode(L"hello!") == TRANSLATION_EN_TEXT);
    CHECK(translation_detect_mode(L"hello\nworld") == TRANSLATION_EN_TEXT);
    CHECK(translation_detect_mode(L"API 中文") == TRANSLATION_ZH_TERM);
    CHECK(translation_detect_mode(
              L"Faraday Future announces debt restructuring is still "
              L"progressing, with total liabilities reduced from "
              L"approximately $350 million in 2025 to approximately $230 "
              L"million\r\n\r\nIT之家 reported on August 4 that Faraday "
              L"Future officially announced today.") == TRANSLATION_EN_TEXT);
    prompt = translation_build_system_prompt(TRANSLATION_ZH_TEXT);
    CHECK(prompt && wcsstr(prompt, L"already classified") != NULL);
    CHECK(wcsstr(prompt, L"rendered as Markdown") != NULL);
    CHECK(wcsstr(prompt, L"when the input is plain text") != NULL);
    CHECK(wcsstr(prompt, L"Translate the Chinese sentence") != NULL);
    free(prompt);
    prompt = translation_build_system_prompt(TRANSLATION_ZH_TERM);
    CHECK(prompt && wcsstr(prompt, L"Chinese word or short expression") != NULL);
    CHECK(wcsstr(prompt, L"General American IPA") != NULL);
    free(prompt);
    prompt = translation_build_system_prompt(TRANSLATION_EN_TERM);
    CHECK(prompt && wcsstr(prompt, L"English word or short expression") != NULL);
    CHECK(wcsstr(prompt, L"General American IPA") != NULL);
    free(prompt);
    prompt = translation_build_system_prompt(TRANSLATION_EN_TEXT);
    CHECK(prompt && wcsstr(prompt, L"Translate the English sentence") != NULL);
    free(prompt);

    utf8 = tt_utf8_from_wide(L"翻译 café");
    CHECK(utf8);
    wide = tt_wide_from_utf8(utf8);
    CHECK(wide && wcscmp(wide, L"翻译 café") == 0);
    free(utf8);
    free(wide);

    memset(&history, 0, sizeof(history));
    memset(&stats, 0, sizeof(stats));
    stats.has_usage = true;
    stats.has_first_output = true;
    stats.has_first_content = true;
    stats.has_finished = true;
    stats.prompt_tokens = 10;
    stats.completion_tokens = 20;
    stats.prompt_cache_hit_tokens = 4;
    stats.prompt_cache_miss_tokens = 6;
    stats.first_output_ms = 250.0;
    stats.first_content_ms = 900.0;
    stats.finished_ms = 1900.0;
    GetTempPathW(_countof(temporary), temporary);
    _snwprintf_s(history.path, _countof(history.path), _TRUNCATE,
                 L"%stinta-translate-test-%lu.jsonl",
                 temporary, GetCurrentProcessId());
    DeleteFileW(history.path);
    CHECK(history_reload(&history));
    CHECK(history_append(&history, L"ZH→EN", L"test-model",
                          L"你好", L"Hello", TRANSLATION_ZH_TERM, &stats));
    CHECK(history.count == 1);
    CHECK(_wfopen_s(&file, history.path, L"rb") == 0);
    {
        char persisted[4096];
        CHECK(fgets(persisted, sizeof(persisted), file) != NULL);
        CHECK(strstr(persisted, "\"first_output_ms\":250") != NULL);
        CHECK(strstr(persisted, "\"finished_ms\":1900") != NULL);
        CHECK(strstr(persisted, "\"input_mode\":\"zh_term\"") != NULL);
        CHECK(strstr(persisted, "tokens_per_second") == NULL);
        CHECK(strstr(persisted, "generation_ms") == NULL);
        CHECK(strstr(persisted, "\"total_tokens\"") == NULL);
    }
    fclose(file);
    file = NULL;
    CHECK(history_load_record(&history, 0, &record));
    CHECK(wcscmp(record.source, L"你好") == 0);
    CHECK(wcscmp(record.result, L"Hello") == 0);
    CHECK(record.stats.prompt_tokens == 10);
    CHECK(record.stats.completion_tokens == 20);
    CHECK(record.stats.first_output_ms == 250.0);
    CHECK(record.stats.first_content_ms == 900.0);
    CHECK(record.stats.finished_ms == 1900.0);
    CHECK(record.has_mode && record.mode == TRANSLATION_ZH_TERM);
    history_record_free(&record);
    CHECK(history_search(&history, L"hello", HISTORY_KIND_ALL, NULL, &matches,
                         &match_count, NULL));
    CHECK(match_count == 1 && matches[0] == 0);
    free(matches);
    {
        wchar_t direction[16];
        history_format_direction(&history.entries[0], direction,
                                 _countof(direction));
        CHECK(wcscmp(direction, L"ZH→EN") == 0);
    }
    CHECK(_wfopen_s(&file, history.path, L"ab") == 0);
    CHECK(fwrite("{\"broken\"", 1, 9, file) == 9);
    fclose(file);
    CHECK(history_reload(&history) && history.count == 1);
    CHECK(history_append(&history, L"EN→ZH", L"test-model",
                          L"world", L"世界", TRANSLATION_EN_TERM, NULL));
    CHECK(history_reload(&history) && history.count == 2);
    CHECK(history_search(&history, L"", HISTORY_KIND_ZH_EN_WORD, NULL, &matches,
                         &match_count, NULL));
    CHECK(match_count == 1 && matches[0] == 0);
    free(matches);
    CHECK(history_search(&history, L"", HISTORY_KIND_ZH_EN, NULL, &matches,
                         &match_count, NULL));
    CHECK(match_count == 0);
    free(matches);
    CHECK(history_search(&history, L"", HISTORY_KIND_EN_ZH_WORD, NULL, &matches,
                         &match_count, NULL));
    CHECK(match_count == 1 && matches[0] == 1);
    free(matches);
    CHECK(history_search(&history, L"", HISTORY_KIND_EN_ZH, NULL, &matches,
                         &match_count, NULL));
    CHECK(match_count == 0);
    free(matches);
    {
        SYSTEMTIME local;
        CHECK(history_created_to_local(history.entries[0].created, &local));
        CHECK(history_search(&history, L"", HISTORY_KIND_ALL, &local, &matches,
                             &match_count, NULL));
        CHECK(match_count >= 1);
        free(matches);
    }
    CHECK(history_delete(&history, 0));
    CHECK(history.count == 1);
    CHECK(history_load_record(&history, 0, &record));
    CHECK(wcscmp(record.source, L"world") == 0);
    history_record_free(&record);
    CHECK(history_clear(&history) && history.count == 0);
    CHECK(_wfopen_s(&file, history.path, L"wb") == 0);
    {
        static const char legacy[] =
            "{\"version\":2,\"id\":\"legacy\",\"created_utc\":"
            "\"2026-08-04 00:00:00Z\",\"direction\":\"EN\xE2\x86\x92ZH\","
            "\"model\":\"legacy\",\"source\":\"hello\","
            "\"result_markdown\":\"\xE4\xBD\xA0\xE5\xA5\xBD\"}\n";
        CHECK(fwrite(legacy, 1, sizeof(legacy) - 1, file) ==
              sizeof(legacy) - 1);
    }
    fclose(file);
    file = NULL;
    CHECK(history_reload(&history) && history.count == 1);
    CHECK(!history.entries[0].has_mode);
    {
        wchar_t direction[16];
        history_format_direction(&history.entries[0], direction,
                                 _countof(direction));
        CHECK(wcscmp(direction, L"EN→ZH") == 0);
    }
    CHECK(history_search(&history, L"", HISTORY_KIND_EN_ZH, NULL, &matches,
                         &match_count, NULL));
    CHECK(match_count == 1 && matches[0] == 0);
    free(matches);
    CHECK(history_search(&history, L"", HISTORY_KIND_EN_ZH_WORD, NULL, &matches,
                         &match_count, NULL));
    CHECK(match_count == 1 && matches[0] == 0);
    free(matches);
    CHECK(history_search(&history, L"", HISTORY_KIND_ZH_EN, NULL, &matches,
                         &match_count, NULL));
    CHECK(match_count == 0);
    free(matches);
    CHECK(history_load_record(&history, 0, &record));
    CHECK(!record.has_mode);
    CHECK(wcscmp(record.source, L"hello") == 0);
    history_record_free(&record);
    DeleteFileW(history.path);
    history_free(&history);

    {
        AppConfig cfg;
        AppConfig loaded;
        AppConfig cloned;
        ProviderConfig *p1;
        ProviderConfig *p2;
        LlmEndpoint ep;
        wchar_t cfg_path[MAX_PATH * 2];
        config_init(&cfg);
        config_init(&loaded);
        config_init(&cloned);
        CHECK(!config_is_complete(&cfg));
        p1 = config_add_provider(&cfg, L"DeepSeek",
                                 L"https://api.deepseek.com/v1",
                                 L"sk-secret-deepseek");
        CHECK(p1 != NULL);
        CHECK(provider_add_model(p1, L"deepseek-chat"));
        CHECK(provider_add_model(p1, L"deepseek-reasoner"));
        CHECK(provider_add_model(p1, L"deepseek-chat"));
        CHECK(p1->model_count == 2);
        p2 = config_add_provider(&cfg, L"OpenAI",
                                 L"https://api.openai.com/v1",
                                 L"sk-secret-openai");
        CHECK(p2 != NULL);
        CHECK(provider_add_model(p2, L"gpt-4o-mini"));
        CHECK(provider_set_model_reasoning_effort(p2, 0, L"xhigh"));
        CHECK(config_set_active(&cfg, p2->id, L"gpt-4o-mini"));
        CHECK(config_get_active(&cfg, &ep));
        CHECK(wcscmp(ep.provider_name, L"OpenAI") == 0);
        CHECK(wcscmp(ep.model, L"gpt-4o-mini") == 0);
        CHECK(wcscmp(ep.api_key, L"sk-secret-openai") == 0);
        CHECK(ep.reasoning_effort && wcscmp(ep.reasoning_effort, L"xhigh") == 0);

        _snwprintf_s(cfg_path, _countof(cfg_path), _TRUNCATE,
                     L"%stinta-translate-providers-%lu.json",
                     temporary, GetCurrentProcessId());
        DeleteFileW(cfg_path);
        CHECK(config_save_file(&cfg, cfg_path));
        {
            char raw[4096];
            size_t n;
            CHECK(_wfopen_s(&file, cfg_path, L"rb") == 0 && file);
            n = fread(raw, 1, sizeof(raw) - 1, file);
            raw[n] = '\0';
            fclose(file);
            file = NULL;
            CHECK(strstr(raw, "sk-secret-deepseek") == NULL);
            CHECK(strstr(raw, "sk-secret-openai") == NULL);
            CHECK(strstr(raw, "protected_api_key") != NULL);
            CHECK(strstr(raw, "\"reasoning_effort\"") != NULL);
            CHECK(strstr(raw, "\"xhigh\"") != NULL);
        }
        CHECK(config_load_file(&loaded, cfg_path));
        CHECK(loaded.provider_count == 2);
        CHECK(loaded.providers[0].model_count == 2);
        CHECK(loaded.providers[1].model_count == 1);
        CHECK(config_get_active(&loaded, &ep));
        CHECK(wcscmp(ep.provider_name, L"OpenAI") == 0);
        CHECK(wcscmp(ep.model, L"gpt-4o-mini") == 0);
        CHECK(wcscmp(ep.api_key, L"sk-secret-openai") == 0);
        CHECK(ep.reasoning_effort && wcscmp(ep.reasoning_effort, L"xhigh") == 0);

        CHECK(config_clone(&loaded, &cloned));
        CHECK(config_get_active(&cloned, &ep));
        CHECK(ep.reasoning_effort && wcscmp(ep.reasoning_effort, L"xhigh") == 0);
        CHECK(provider_set_model_reasoning_effort(&cloned.providers[1], 0, NULL));
        CHECK(config_get_active(&cloned, &ep));
        CHECK(ep.reasoning_effort == NULL);
        CHECK(config_remove_provider(&cloned, 1));
        CHECK(config_get_active(&cloned, &ep));
        CHECK(wcscmp(ep.provider_name, L"DeepSeek") == 0);
        CHECK(wcscmp(ep.model, L"deepseek-chat") == 0);
        CHECK(ep.reasoning_effort == NULL);

        DeleteFileW(cfg_path);
        config_free(&cloned);
        config_free(&loaded);
        config_free(&cfg);
    }
    return 0;
}
