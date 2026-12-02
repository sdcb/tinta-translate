#include "config.h"
#include "history.h"
#include "llm.h"
#include "resource.h"
#include "settings_dialog.h"
#include "tinta_core.h"
#include "util.h"

#include <commctrl.h>
#include <process.h>
#include <shellapi.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <windowsx.h>

#define WM_APP_OPEN_SETTINGS (WM_APP + 1)
#define WM_APP_SEARCH_DONE   (WM_APP + 2)
#define SEARCH_TIMER 1
#define HISTORY_CLOCK_TIMER 2
#define SPLITTER_GAP 3
#define SPLITTER_HIT 6
#define OUTPUT_REASONING_THEME TINTA_THEME_PAPER
#define OUTPUT_CONTENT_THEME TINTA_THEME_ARCTIC

typedef struct SearchResult {
    unsigned generation;
    size_t *indices;
    size_t count;
} SearchResult;

typedef struct ModelOption {
    wchar_t *provider_id;
    wchar_t *model;
} ModelOption;

typedef struct App App;

typedef struct SearchArgs {
    App *app;
    unsigned generation;
    wchar_t *query;
    HistoryKindFilter kind;
    bool has_date;
    SYSTEMTIME local_date;
} SearchArgs;

struct App {
    HWND window;
    HWND search;
    HWND direction_combo;
    HWND date_enable;
    HWND date_picker;
    HWND history_list;
    HWND delete_button;
    HWND clear_button;
    HWND model_combo;
    HWND input;
    HWND translate_button;
    HWND settings_button;
    HWND output;
    HWND status;
    HFONT font;
    bool owns_font;
    HFONT input_font;
    int dpi;
    int left_width;
    int input_height;
    int drag_mode;
    AppConfig config;
    ModelOption *model_options;
    size_t model_option_count;
    HistoryStore history;
    LlmClient llm;
    wchar_t *current_source;
    wchar_t *current_model;
    wchar_t status_parts[5][192];
    TranslationMode current_mode;
    bool reasoning_started;
    bool content_started;
    bool settings_open;
    double live_ttft_ms;
    double live_content_ms;
    size_t *visible_indices;
    size_t visible_count;
    bool filter_active;
    HANDLE search_thread;
    HANDLE search_cancel;
    unsigned search_generation;
};

static int scale_value(const App *app, int value) {
    return MulDiv(value, app->dpi, 96);
}

static const wchar_t *active_model_label(const App *app) {
    LlmEndpoint endpoint;
    if (app && config_get_active(&app->config, &endpoint) &&
        endpoint.model && endpoint.model[0]) {
        return endpoint.model;
    }
    return L"";
}

static int measure_status_text(const App *app, const wchar_t *text) {
    HDC dc;
    HGDIOBJ old_font;
    SIZE size;
    size_t len;
    if (!app || !app->status || !text || !text[0]) return 0;
    len = wcslen(text);
    dc = GetDC(app->status);
    if (!dc) return 0;
    old_font = app->font ? SelectObject(dc, app->font) : NULL;
    size.cx = 0;
    size.cy = 0;
    GetTextExtentPoint32W(dc, text, (int)len, &size);
    if (old_font) SelectObject(dc, old_font);
    ReleaseDC(app->status, dc);
    return (int)size.cx;
}

static void update_status_parts(App *app) {
    RECT rect;
    int status_width;
    int pad;
    int min_status;
    int min_model;
    int model_w;
    int fixed[5];
    int actual[5];
    int parts[5];
    int sum_right;
    int avail;
    int i;
    if (!app || !app->status) return;
    GetClientRect(app->status, &rect);
    status_width = rect.right - rect.left;
    if (status_width <= 0) return;
    pad = scale_value(app, 18);
    min_status = scale_value(app, 120);
    min_model = scale_value(app, 100);
    model_w = min_model;
    if (app->status_parts[1][0]) {
        int needed = measure_status_text(app, app->status_parts[1]) + pad;
        if (needed > model_w) model_w = needed;
    }
    fixed[0] = min_status;
    fixed[1] = model_w;
    fixed[2] = scale_value(app, 295);
    fixed[3] = scale_value(app, 175);
    fixed[4] = scale_value(app, 150);
    sum_right = fixed[1] + fixed[2] + fixed[3] + fixed[4];
    avail = status_width - min_status;
    if (avail < 0) avail = 0;
    if (sum_right <= avail) {
        for (i = 1; i < 5; ++i) actual[i] = fixed[i];
    } else {
        for (i = 1; i < 5; ++i) {
            actual[i] = sum_right > 0 ? MulDiv(fixed[i], avail, sum_right) : 0;
        }
    }
    actual[0] = status_width - actual[1] - actual[2] - actual[3] - actual[4];
    if (actual[0] < 0) actual[0] = 0;
    parts[0] = actual[0];
    parts[1] = parts[0] + actual[1];
    parts[2] = parts[1] + actual[2];
    parts[3] = parts[2] + actual[3];
    parts[4] = -1;
    SendMessageW(app->status, SB_SETPARTS, 5, (LPARAM)parts);
}

static void set_status_part_text(App *app, int index, const wchar_t *text) {
    if (!app || !app->status || index < 0 || index >= 5) return;
    wcsncpy_s(app->status_parts[index], _countof(app->status_parts[index]),
              text ? text : L"", _TRUNCATE);
    SendMessageW(app->status, SB_SETTEXTW, (WPARAM)index,
                 (LPARAM)app->status_parts[index]);
}

static void set_status_model(App *app, const wchar_t *model) {
    set_status_part_text(app, 1, model ? model : L"");
    update_status_parts(app);
}

static void set_status(App *app, const wchar_t *text) {
    const wchar_t *model = app->current_model
        ? app->current_model : active_model_label(app);
    set_status_part_text(app, 0, text ? text : L"");
    set_status_part_text(app, 1, model);
    set_status_part_text(app, 2, L"");
    set_status_part_text(app, 3, L"");
    set_status_part_text(app, 4, L"");
    update_status_parts(app);
}

static void set_status_stats(App *app, const wchar_t *label,
                             const wchar_t *model,
                             const TranslationStats *stats) {
    wchar_t tokens[160] = L"";
    wchar_t latency[160] = L"";
    wchar_t speed[128] = L"";
    uint64_t total;
    double generation_ms = 0.0;
    double tokens_per_second = 0.0;
    set_status_part_text(app, 0, label ? label : L"");
    set_status_part_text(app, 1,
                         model ? model
                               : (app->current_model
                                      ? app->current_model
                                      : active_model_label(app)));
    if (!stats) {
        set_status_part_text(app, 2, L"");
        set_status_part_text(app, 3, L"");
        set_status_part_text(app, 4, L"");
        update_status_parts(app);
        return;
    }
    total = stats->prompt_tokens + stats->completion_tokens;
    if (stats->has_usage) {
        if (stats->has_reasoning_tokens) {
            _snwprintf_s(tokens, _countof(tokens), _TRUNCATE,
                L"Input %llu  Output %llu  Reason %llu  Total %llu",
                (unsigned long long)stats->prompt_tokens,
                (unsigned long long)stats->completion_tokens,
                (unsigned long long)stats->reasoning_tokens,
                (unsigned long long)total);
        } else {
            _snwprintf_s(tokens, _countof(tokens), _TRUNCATE,
                L"Input %llu  Output %llu  Total %llu",
                (unsigned long long)stats->prompt_tokens,
                (unsigned long long)stats->completion_tokens,
                (unsigned long long)total);
        }
    }
    if (stats->has_first_output) {
        if (stats->has_first_content) {
            _snwprintf_s(latency, _countof(latency), _TRUNCATE,
                L"TTFT %.2fs  Content %.2fs",
                stats->first_output_ms / 1000.0,
                stats->first_content_ms / 1000.0);
        } else {
            _snwprintf_s(latency, _countof(latency), _TRUNCATE,
                L"TTFT %.2fs", stats->first_output_ms / 1000.0);
        }
    }
    if (stats->has_finished) {
        if (stats->has_first_output &&
            stats->finished_ms > stats->first_output_ms) {
            generation_ms = stats->finished_ms - stats->first_output_ms;
            if (stats->has_usage)
                tokens_per_second =
                    (double)stats->completion_tokens * 1000.0 / generation_ms;
        }
        if (tokens_per_second > 0.0) {
            _snwprintf_s(speed, _countof(speed), _TRUNCATE,
                L"%.1f tok/s  %.2fs", tokens_per_second,
                stats->finished_ms / 1000.0);
        } else {
            _snwprintf_s(speed, _countof(speed), _TRUNCATE,
                L"%.2fs", stats->finished_ms / 1000.0);
        }
    }
    set_status_part_text(app, 2, tokens);
    set_status_part_text(app, 3, latency);
    set_status_part_text(app, 4, speed);
    update_status_parts(app);
}

static void set_live_phase_status(App *app, const wchar_t *phase) {
    wchar_t phase_with_mode[80];
    wchar_t latency[160];
    _snwprintf_s(phase_with_mode, _countof(phase_with_mode), _TRUNCATE,
        L"%s · %s", phase, translation_mode_label(app->current_mode));
    set_status_part_text(app, 0, phase_with_mode);
    set_status_part_text(app, 1,
                         app->current_model ? app->current_model
                                            : active_model_label(app));
    set_status_part_text(app, 2, L"");
    if (app->live_content_ms > 0.0) {
        _snwprintf_s(latency, _countof(latency), _TRUNCATE,
            L"TTFT %.2fs  Content %.2fs",
            app->live_ttft_ms / 1000.0, app->live_content_ms / 1000.0);
    } else {
        _snwprintf_s(latency, _countof(latency), _TRUNCATE,
            L"TTFT %.2fs", app->live_ttft_ms / 1000.0);
    }
    set_status_part_text(app, 3, latency);
    set_status_part_text(app, 4, L"");
    update_status_parts(app);
}

static void free_model_options(App *app) {
    size_t i;
    if (!app) return;
    for (i = 0; i < app->model_option_count; ++i) {
        free(app->model_options[i].provider_id);
        free(app->model_options[i].model);
    }
    free(app->model_options);
    app->model_options = NULL;
    app->model_option_count = 0;
}

static void refresh_model_combo(App *app) {
    size_t i;
    size_t j;
    size_t total = 0;
    int selected_index = 0;
    LlmEndpoint active;
    bool has_active;
    if (!app || !app->model_combo) return;
    free_model_options(app);
    SendMessageW(app->model_combo, CB_RESETCONTENT, 0, 0);
    for (i = 0; i < app->config.provider_count; ++i) {
        const ProviderConfig *p = &app->config.providers[i];
        if (!provider_is_complete(p)) continue;
        total += p->model_count;
    }
    if (total == 0) {
        SendMessageW(app->model_combo, CB_ADDSTRING, 0,
                     (LPARAM)L"(No model configured)");
        SendMessageW(app->model_combo, CB_SETCURSEL, 0, 0);
        EnableWindow(app->model_combo, FALSE);
        if (!app->current_model) set_status_model(app, L"");
        return;
    }
    app->model_options = (ModelOption *)calloc(total, sizeof(*app->model_options));
    if (!app->model_options) return;
    has_active = config_get_active(&app->config, &active);
    for (i = 0; i < app->config.provider_count; ++i) {
        const ProviderConfig *p = &app->config.providers[i];
        const wchar_t *pname;
        if (!provider_is_complete(p)) continue;
        pname = provider_display_name(p);
        for (j = 0; j < p->model_count; ++j) {
            const wchar_t *model = p->models[j].id;
            const wchar_t *effort = p->models[j].reasoning_effort;
            wchar_t label[320];
            if (!model || !model[0]) continue;
            if (effort && effort[0]) {
                _snwprintf_s(label, _countof(label), _TRUNCATE,
                             L"%s · %s (%s)", pname, model, effort);
            } else {
                _snwprintf_s(label, _countof(label), _TRUNCATE,
                             L"%s · %s", pname, model);
            }
            SendMessageW(app->model_combo, CB_ADDSTRING, 0, (LPARAM)label);
            app->model_options[app->model_option_count].provider_id =
                tt_wcsdup(p->id);
            app->model_options[app->model_option_count].model =
                tt_wcsdup(model);
            if (has_active && p->endpoint == active.endpoint &&
                p->api_key == active.api_key &&
                wcscmp(model, active.model) == 0) {
                selected_index = (int)app->model_option_count;
            }
            ++app->model_option_count;
        }
    }
    SendMessageW(app->model_combo, CB_SETCURSEL, (WPARAM)selected_index, 0);
    EnableWindow(app->model_combo, !llm_is_running(&app->llm));
    if (!app->current_model) {
        set_status_model(app, has_active ? active.model : L"");
    }
}

static size_t visible_count(const App *app) {
    return app->filter_active ? app->visible_count : app->history.count;
}

static size_t history_index_for_row(const App *app, int row) {
    size_t count = visible_count(app);
    size_t position;
    if (row < 0 || (size_t)row >= count) return SIZE_MAX;
    position = count - 1 - (size_t)row;
    return app->filter_active ? app->visible_indices[position] : position;
}

static void refresh_history_list(App *app) {
    ListView_SetItemCountEx(app->history_list, (int)visible_count(app),
                            LVSICF_NOINVALIDATEALL | LVSICF_NOSCROLL);
    InvalidateRect(app->history_list, NULL, TRUE);
}

static void cancel_search(App *app) {
    if (app->search_cancel) SetEvent(app->search_cancel);
    if (app->search_thread) {
        WaitForSingleObject(app->search_thread, INFINITE);
        CloseHandle(app->search_thread);
        app->search_thread = NULL;
    }
    if (app->search_cancel) {
        CloseHandle(app->search_cancel);
        app->search_cancel = NULL;
    }
}

static unsigned __stdcall search_worker(void *parameter) {
    SearchArgs *args = (SearchArgs *)parameter;
    SearchResult *result = (SearchResult *)calloc(1, sizeof(*result));
    if (result) {
        result->generation = args->generation;
        if (history_search(&args->app->history, args->query, args->kind,
                           args->has_date ? &args->local_date : NULL,
                           &result->indices, &result->count,
                           args->app->search_cancel)) {
            if (!PostMessageW(args->app->window, WM_APP_SEARCH_DONE, 0,
                              (LPARAM)result)) {
                free(result->indices);
                free(result);
            }
        } else {
            free(result);
        }
    }
    free(args->query);
    free(args);
    return 0;
}

static HistoryKindFilter selected_kind_filter(const App *app) {
    int selected = (int)SendMessageW(app->direction_combo, CB_GETCURSEL, 0, 0);
    switch (selected) {
        case 1: return HISTORY_KIND_ZH_EN;
        case 2: return HISTORY_KIND_ZH_EN_WORD;
        case 3: return HISTORY_KIND_EN_ZH;
        case 4: return HISTORY_KIND_EN_ZH_WORD;
        default: return HISTORY_KIND_ALL;
    }
}

static bool date_filter_checked(const App *app) {
    return app->date_enable &&
           SendMessageW(app->date_enable, BM_GETCHECK, 0, 0) == BST_CHECKED;
}

static bool selected_date_filter(const App *app, SYSTEMTIME *date) {
    if (!date_filter_checked(app) || !app->date_picker || !date) return false;
    memset(date, 0, sizeof(*date));
    if (DateTime_GetSystemtime(app->date_picker, date) != GDT_VALID)
        return false;
    date->wHour = 0;
    date->wMinute = 0;
    date->wSecond = 0;
    date->wMilliseconds = 0;
    return true;
}

static void sync_date_picker_enabled(App *app, bool running) {
    EnableWindow(app->date_enable, !running);
    EnableWindow(app->date_picker, !running && date_filter_checked(app));
}

static void apply_history_filter(App *app, size_t *indices, size_t count) {
    free(app->visible_indices);
    app->visible_indices = indices;
    app->visible_count = count;
    app->filter_active = true;
    refresh_history_list(app);
}

static void begin_search(App *app) {
    wchar_t *query = tt_get_window_text(app->search);
    HistoryKindFilter kind = selected_kind_filter(app);
    SYSTEMTIME date;
    bool has_date = selected_date_filter(app, &date);
    SearchArgs *args;
    uintptr_t thread;
    if (!query) return;
    tt_trim_wide_in_place(query);
    cancel_search(app);
    ++app->search_generation;
    if (!query[0] && kind == HISTORY_KIND_ALL && !has_date) {
        free(app->visible_indices);
        app->visible_indices = NULL;
        app->visible_count = 0;
        app->filter_active = false;
        free(query);
        refresh_history_list(app);
        set_status(app, L"Ready");
        return;
    }
    if (!query[0]) {
        size_t *matches = NULL;
        size_t count = 0;
        if (history_search(&app->history, L"", kind,
                           has_date ? &date : NULL, &matches, &count, NULL)) {
            apply_history_filter(app, matches, count);
            {
                wchar_t status[80];
                _snwprintf_s(status, _countof(status), _TRUNCATE,
                             L"%zu history item(s) found.", count);
                set_status(app, status);
            }
        } else {
            free(matches);
        }
        free(query);
        return;
    }
    args = (SearchArgs *)calloc(1, sizeof(*args));
    app->search_cancel = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!args || !app->search_cancel) {
        free(args);
        free(query);
        if (app->search_cancel) CloseHandle(app->search_cancel);
        app->search_cancel = NULL;
        return;
    }
    args->app = app;
    args->generation = app->search_generation;
    args->query = query;
    args->kind = kind;
    args->has_date = has_date;
    args->local_date = date;
    set_status(app, L"Searching history...");
    thread = _beginthreadex(NULL, 0, search_worker, args, 0, NULL);
    if (!thread) {
        free(args->query);
        free(args);
        CloseHandle(app->search_cancel);
        app->search_cancel = NULL;
        set_status(app, L"Could not start history search.");
        return;
    }
    app->search_thread = (HANDLE)thread;
}

static int native_combo_height(const App *app, HWND combo) {
    RECT rect;
    int height = 0;
    if (combo && GetWindowRect(combo, &rect)) {
        height = rect.bottom - rect.top;
    }
    if (height <= 4)
        height = scale_value(app, 23);
    return height;
}

static void layout_controls(App *app) {
    RECT client;
    int width;
    int height;
    int margin = scale_value(app, 8);
    int gap = scale_value(app, 6);
    int status_height;
    int toolbar_height = native_combo_height(app, app->model_combo);
    int button_height = toolbar_height;
    int button_width = scale_value(app, 82);
    int splitter_gap = scale_value(app, SPLITTER_GAP);
    int left;
    int left_content_right;
    int left_inner_width;
    int right_x;
    int right_width;
    int work_height;
    int content_top;
    int buttons_top;
    int output_top;
    GetClientRect(app->window, &client);
    width = client.right;
    height = client.bottom;
    SendMessageW(app->status, WM_SIZE, 0, 0);
    {
        RECT status_rect;
        GetWindowRect(app->status, &status_rect);
        status_height = status_rect.bottom - status_rect.top;
        update_status_parts(app);
    }
    work_height = height - status_height;
    left = app->left_width;
    if (left < scale_value(app, 320)) left = scale_value(app, 320);
    if (left > width - scale_value(app, 390)) left = width - scale_value(app, 390);
    if (left < scale_value(app, 320)) left = scale_value(app, 320);
    app->left_width = left;
    left_content_right = left - splitter_gap;
    left_inner_width = left_content_right - margin;
    right_x = left + splitter_gap;
    right_width = width - right_x;
    content_top = margin + toolbar_height + gap;
    buttons_top = work_height - margin - button_height;

    {
        int combo_width = scale_value(app, 78);
        int check_width = scale_value(app, 16);
        int date_width = scale_value(app, 92);
        int filter_gap = scale_value(app, 4);
        int search_width;
        int search_min = scale_value(app, 80);
        int list_height = buttons_top - gap - content_top;
        int x = margin;
        if (list_height < 0) list_height = 0;
        search_width = left_inner_width - combo_width - check_width -
                       date_width - filter_gap * 3;
        if (search_width < search_min) search_width = search_min;
        MoveWindow(app->search, x, margin, search_width, toolbar_height, TRUE);
        x += search_width + filter_gap;
        MoveWindow(app->direction_combo, x, margin, combo_width,
                   scale_value(app, 220), TRUE);
        x += combo_width + filter_gap;
        MoveWindow(app->date_enable, x, margin, check_width,
                   toolbar_height, TRUE);
        x += check_width + filter_gap;
        MoveWindow(app->date_picker, x, margin, date_width,
                   toolbar_height, TRUE);
        MoveWindow(app->history_list, margin, content_top,
                   left_inner_width, list_height, TRUE);
    }
    {
        int delete_w = (left_inner_width - gap) / 2;
        int clear_w = left_inner_width - gap - delete_w;
        MoveWindow(app->delete_button, margin, buttons_top,
                   delete_w, button_height, TRUE);
        MoveWindow(app->clear_button, margin + delete_w + gap, buttons_top,
                   clear_w, button_height, TRUE);
    }

    {
        int settings_x = width - margin - button_width;
        int send_x = settings_x - gap - button_width;
        int combo_width = send_x - gap - right_x;
        int combo_max = scale_value(app, 360);
        if (combo_width > combo_max) combo_width = combo_max;
        if (combo_width < scale_value(app, 100))
            combo_width = scale_value(app, 100);
        MoveWindow(app->model_combo, right_x, margin,
                   combo_width, scale_value(app, 240), TRUE);
        MoveWindow(app->translate_button, send_x, margin,
                   button_width, toolbar_height, TRUE);
        MoveWindow(app->settings_button, settings_x, margin,
                   button_width, toolbar_height, TRUE);
    }

    if (app->input_height < scale_value(app, 100))
        app->input_height = scale_value(app, 100);
    if (app->input_height > work_height - content_top - scale_value(app, 120))
        app->input_height = work_height - content_top - scale_value(app, 120);
    if (app->input_height < scale_value(app, 60))
        app->input_height = scale_value(app, 60);
    MoveWindow(app->input, right_x, content_top,
               right_width - margin, app->input_height, TRUE);
    output_top = content_top + app->input_height + splitter_gap;
    MoveWindow(app->output, right_x, output_top,
               right_width - margin,
               work_height - output_top - margin, TRUE);
}

static void set_running_ui(App *app, bool running) {
    SetWindowTextW(app->translate_button, running ? L"&Stop" : L"&Send");
    EnableWindow(app->model_combo, !running && app->model_option_count > 0);
    EnableWindow(app->history_list, !running);
    EnableWindow(app->delete_button, !running);
    EnableWindow(app->clear_button, !running);
    EnableWindow(app->search, !running);
    EnableWindow(app->direction_combo, !running);
    sync_date_picker_enabled(app, running);
}

static void show_settings(App *app) {
    if (app->settings_open) return;
    app->settings_open = true;
    if (settings_show_dialog(app->window, &app->config)) {
        refresh_model_combo(app);
    }
    app->settings_open = false;
}

static bool begin_markdown_stream(App *app) {
    TintaStreamBegin begin;
    memset(&begin, 0, sizeof(begin));
    begin.cb_size = sizeof(begin);
    begin.format = TINTA_FORMAT_MARKDOWN;
    begin.refresh_interval_ms = 30;
    return SendMessageW(app->output, TMM_STREAM_BEGIN, 0,
                        (LPARAM)&begin) != 0;
}

static void set_output_theme(App *app, TintaBuiltinTheme theme) {
    SendMessageW(app->output, TMM_SETBUILTINTHEME, (WPARAM)theme, 0);
}

static void begin_translation(App *app) {
    wchar_t *source;
    wchar_t *check;
    LlmEndpoint endpoint;
    if (llm_is_running(&app->llm)) {
        set_status(app, L"Stopping...");
        llm_cancel(&app->llm);
        return;
    }
    if (!config_get_active(&app->config, &endpoint)) {
        show_settings(app);
        if (!config_get_active(&app->config, &endpoint)) return;
    }
    source = tt_get_window_text(app->input);
    if (!source) return;
    check = tt_wcsdup(source);
    if (!check) {
        free(source);
        return;
    }
    tt_trim_wide_in_place(check);
    if (!check[0]) {
        free(check);
        free(source);
        MessageBoxW(app->window, L"Enter text to translate.",
                    L"Tinta Translate", MB_OK | MB_ICONINFORMATION);
        return;
    }
    free(check);
    cancel_search(app);
    free(app->current_source);
    app->current_source = source;
    free(app->current_model);
    app->current_model = tt_wcsdup(endpoint.model);
    app->current_mode = translation_detect_mode(source);
    app->reasoning_started = false;
    app->content_started = false;
    app->live_ttft_ms = 0.0;
    app->live_content_ms = 0.0;
    SetWindowTextW(app->output, L"");
    set_output_theme(app, OUTPUT_REASONING_THEME);
    if (!begin_markdown_stream(app) ||
        !llm_start(&app->llm, app->window, &endpoint,
                   app->current_mode, source)) {
        SendMessageW(app->output, TMM_STREAM_CANCEL, 0, 0);
        free(app->current_model);
        app->current_model = NULL;
        set_status(app, L"Could not start translation.");
        return;
    }
    set_running_ui(app, true);
    {
        wchar_t status[80];
        _snwprintf_s(status, _countof(status), _TRUNCATE,
            L"Translating · %s", translation_mode_label(app->current_mode));
        set_status(app, status);
    }
}

static void restore_history(App *app, size_t index) {
    HistoryRecord record;
    wchar_t label[96];
    if (!history_load_record(&app->history, index, &record)) {
        set_status(app, L"Could not load the selected history item.");
        return;
    }
    SetWindowTextW(app->input, record.source);
    set_output_theme(app, OUTPUT_CONTENT_THEME);
    SetWindowTextW(app->output, record.result);
    if (record.has_mode) {
        _snwprintf_s(label, _countof(label), _TRUNCATE,
            L"History · %s", translation_mode_label(record.mode));
    } else {
        wcsncpy_s(label, _countof(label),
            record.created ? record.created : L"History item loaded",
            _TRUNCATE);
    }
    set_status_stats(app, label,
        record.model ? record.model : L"",
        record.stats.has_usage || record.stats.has_first_output
            ? &record.stats : NULL);
    history_record_free(&record);
}

static int selected_history_row(const App *app) {
    return ListView_GetNextItem(app->history_list, -1, LVNI_SELECTED);
}

static void delete_selected(App *app) {
    int row = selected_history_row(app);
    size_t index = history_index_for_row(app, row);
    if (index == SIZE_MAX) return;
    cancel_search(app);
    if (!history_delete(&app->history, index)) {
        MessageBoxW(app->window, L"Could not delete the history item.",
                    L"Tinta Translate", MB_OK | MB_ICONERROR);
        return;
    }
    begin_search(app);
    set_status(app, L"History item deleted.");
}

static void clear_history(App *app) {
    if (app->history.count == 0) return;
    if (MessageBoxW(app->window,
        L"Delete all translation history? This cannot be undone.",
        L"Tinta Translate", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES)
        return;
    cancel_search(app);
    if (!history_clear(&app->history)) {
        MessageBoxW(app->window, L"Could not clear history.",
                    L"Tinta Translate", MB_OK | MB_ICONERROR);
        return;
    }
    free(app->visible_indices);
    app->visible_indices = NULL;
    app->visible_count = 0;
    app->filter_active = false;
    SetWindowTextW(app->search, L"");
    SendMessageW(app->direction_combo, CB_SETCURSEL, 0, 0);
    SendMessageW(app->date_enable, BM_SETCHECK, BST_UNCHECKED, 0);
    sync_date_picker_enabled(app, false);
    refresh_history_list(app);
    set_status(app, L"History cleared.");
}

static void show_history_menu(App *app) {
    HMENU menu = CreatePopupMenu();
    POINT point;
    int command;
    if (!menu) return;
    AppendMenuW(menu, MF_STRING |
        (selected_history_row(app) >= 0 ? 0 : MF_GRAYED), IDC_DELETE,
        L"Delete selected");
    AppendMenuW(menu, MF_STRING |
        (app->history.count ? 0 : MF_GRAYED), IDC_CLEAR, L"Clear all");
    GetCursorPos(&point);
    command = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON,
                             point.x, point.y, 0, app->window, NULL);
    DestroyMenu(menu);
    if (command) SendMessageW(app->window, WM_COMMAND,
                              MAKEWPARAM(command, BN_CLICKED), 0);
}

static LRESULT CALLBACK input_subclass(HWND window, UINT message,
                                       WPARAM wparam, LPARAM lparam,
                                       UINT_PTR id, DWORD_PTR data) {
    App *app = (App *)data;
    (void)id;
    if (message == WM_KEYDOWN && wparam == VK_RETURN &&
        (GetKeyState(VK_CONTROL) & 0x8000) != 0) {
        SendMessageW(app->window, WM_COMMAND,
                     MAKEWPARAM(IDC_TRANSLATE, BN_CLICKED),
                     (LPARAM)app->translate_button);
        return 0;
    }
    if (message == WM_NCDESTROY)
        RemoveWindowSubclass(window, input_subclass, 1);
    return DefSubclassProc(window, message, wparam, lparam);
}

static bool create_controls(App *app) {
    DWORD list_style = WS_CHILD | WS_VISIBLE | WS_TABSTOP | LVS_REPORT |
                       LVS_OWNERDATA | LVS_SINGLESEL | LVS_SHOWSELALWAYS;
    app->search = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
        0, 0, 1, 1, app->window, (HMENU)IDC_HISTORY_SEARCH, NULL, NULL);
    app->direction_combo = CreateWindowW(L"COMBOBOX", L"",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | CBS_DROPDOWNLIST | CBS_HASSTRINGS,
        0, 0, 1, 1, app->window, (HMENU)IDC_HISTORY_DIRECTION, NULL, NULL);
    app->date_enable = CreateWindowW(L"BUTTON", L"",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
        0, 0, 1, 1, app->window, (HMENU)IDC_HISTORY_DATE_ENABLE, NULL, NULL);
    app->date_picker = CreateWindowExW(0, DATETIMEPICK_CLASSW, L"",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | DTS_SHORTDATEFORMAT,
        0, 0, 1, 1, app->window, (HMENU)IDC_HISTORY_DATE, NULL, NULL);
    app->history_list = CreateWindowExW(WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"",
        list_style, 0, 0, 1, 1, app->window, (HMENU)IDC_HISTORY_LIST, NULL, NULL);
    app->delete_button = CreateWindowW(L"BUTTON", L"Delete",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP, 0, 0, 1, 1,
        app->window, (HMENU)IDC_DELETE, NULL, NULL);
    app->clear_button = CreateWindowW(L"BUTTON", L"Clear All",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP, 0, 0, 1, 1,
        app->window, (HMENU)IDC_CLEAR, NULL, NULL);
    app->model_combo = CreateWindowW(L"COMBOBOX", L"",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL |
        CBS_DROPDOWNLIST | CBS_HASSTRINGS,
        0, 0, 1, 1, app->window, (HMENU)IDC_MODEL_COMBO, NULL, NULL);
    app->input = CreateWindowExW(WS_EX_CLIENTEDGE,
        TINTA_TEXT_EDITOR_CLASSW, L"",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_WANTRETURN | WS_VSCROLL,
        0, 0, 1, 1,
        app->window, (HMENU)IDC_INPUT, NULL, NULL);
    app->translate_button = CreateWindowW(L"BUTTON", L"&Send",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
        0, 0, 1, 1, app->window, (HMENU)IDC_TRANSLATE, NULL, NULL);
    app->settings_button = CreateWindowW(L"BUTTON", L"Settin&gs",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP, 0, 0, 1, 1,
        app->window, (HMENU)IDC_SETTINGS, NULL, NULL);
    app->output = CreateWindowExW(WS_EX_CLIENTEDGE,
        TINTA_MARKDOWN_VIEW_CLASSW, L"",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP, 0, 0, 1, 1,
        app->window, (HMENU)IDC_OUTPUT, NULL, NULL);
    app->status = CreateWindowExW(0, STATUSCLASSNAMEW, L"Ready",
        WS_CHILD | WS_VISIBLE | SBARS_SIZEGRIP,
        0, 0, 1, 1, app->window, (HMENU)IDC_STATUS, NULL, NULL);
    if (!app->search || !app->direction_combo || !app->date_enable ||
        !app->date_picker || !app->history_list || !app->delete_button ||
        !app->clear_button || !app->model_combo || !app->input ||
        !app->translate_button || !app->settings_button || !app->output ||
        !app->status) return false;
    app->font = CreateFontW(
        -MulDiv(9, app->dpi, 72), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    if (app->font) {
        app->owns_font = true;
    } else {
        app->font = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
        app->owns_font = false;
    }
    {
        LOGFONTW input_logfont;
        if (GetObjectW(app->font, sizeof(input_logfont), &input_logfont) ==
            sizeof(input_logfont)) {
            int increase = MulDiv(2, app->dpi, 72);
            if (input_logfont.lfHeight < 0)
                input_logfont.lfHeight -= increase;
            else
                input_logfont.lfHeight += increase;
            input_logfont.lfPitchAndFamily = FIXED_PITCH | FF_MODERN;
            wcsncpy_s(input_logfont.lfFaceName,
                _countof(input_logfont.lfFaceName), L"Consolas", _TRUNCATE);
            app->input_font = CreateFontIndirectW(&input_logfont);
        }
    }
    {
        HWND controls[] = {app->search, app->direction_combo, app->date_enable,
            app->date_picker, app->history_list, app->delete_button,
            app->clear_button, app->model_combo, app->input,
            app->translate_button, app->settings_button, app->status};
        size_t i;
        for (i = 0; i < _countof(controls); ++i)
            SendMessageW(controls[i], WM_SETFONT, (WPARAM)app->font, TRUE);
    }
    SendMessageW(app->search, EM_SETCUEBANNER, TRUE, (LPARAM)L"Search...");
    SendMessageW(app->direction_combo, CB_ADDSTRING, 0, (LPARAM)L"All");
    SendMessageW(app->direction_combo, CB_ADDSTRING, 0, (LPARAM)L"ZH→EN");
    SendMessageW(app->direction_combo, CB_ADDSTRING, 0, (LPARAM)L"ZH→EN · Word");
    SendMessageW(app->direction_combo, CB_ADDSTRING, 0, (LPARAM)L"EN→ZH");
    SendMessageW(app->direction_combo, CB_ADDSTRING, 0, (LPARAM)L"EN→ZH · Word");
    SendMessageW(app->direction_combo, CB_SETCURSEL, 0, 0);
    SendMessageW(app->direction_combo, CB_SETMINVISIBLE, 5, 0);
    SendMessageW(app->direction_combo, CB_SETDROPPEDWIDTH,
                 (WPARAM)scale_value(app, 116), 0);
    SendMessageW(app->date_enable, BM_SETCHECK, BST_UNCHECKED, 0);
    EnableWindow(app->date_picker, FALSE);
    if (app->input_font) {
        SendMessageW(app->input, WM_SETFONT, (WPARAM)app->input_font, TRUE);
    }
    SetWindowSubclass(app->input, input_subclass, 1, (DWORD_PTR)app);
    ListView_SetExtendedListViewStyle(app->history_list,
        LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP);
    {
        LVCOLUMNW column;
        memset(&column, 0, sizeof(column));
        column.mask = LVCF_TEXT | LVCF_WIDTH;
        column.pszText = L"Time";
        column.cx = scale_value(app, 96);
        ListView_InsertColumn(app->history_list, 0, &column);
        column.pszText = L"Lang";
        column.cx = scale_value(app, 54);
        ListView_InsertColumn(app->history_list, 1, &column);
        column.pszText = L"Source";
        column.cx = scale_value(app, 260);
        ListView_InsertColumn(app->history_list, 2, &column);
    }
    {
        TintaOptions options;
        TintaPageMargins margins;
        options.cb_size = sizeof(options);
        options.flags = TINTA_OPTION_SELECTION |
                        TINTA_OPTION_KEYBOARD_NAVIGATION |
                        TINTA_OPTION_MOUSE_ZOOM |
                        TINTA_OPTION_DOCUMENT_COPY_BUTTON;
        SendMessageW(app->output, TMM_SETOPTIONS, 0, (LPARAM)&options);
        margins.cb_size = sizeof(margins);
        margins.left = 20.0f;
        margins.top = 12.0f;
        margins.right = 20.0f;
        margins.bottom = 20.0f;
        SendMessageW(app->output, TMM_SETPAGEMARGINS, 0, (LPARAM)&margins);
        set_output_theme(app, OUTPUT_REASONING_THEME);
    }
    return true;
}

static LRESULT handle_notify(App *app, NMHDR *header) {
    if (header->hwndFrom == app->history_list) {
        if (header->code == LVN_GETDISPINFOW) {
            NMLVDISPINFOW *info = (NMLVDISPINFOW *)header;
            size_t index = history_index_for_row(app, info->item.iItem);
            if (index != SIZE_MAX && (info->item.mask & LVIF_TEXT)) {
                const HistoryIndexEntry *entry = &app->history.entries[index];
                wchar_t time_text[32];
                wchar_t direction_text[16];
                const wchar_t *text = L"";
                if (info->item.iSubItem == 0) {
                    SYSTEMTIME now_utc;
                    GetSystemTime(&now_utc);
                    history_format_display_time(entry->created, &now_utc,
                                                time_text, _countof(time_text));
                    text = time_text;
                } else if (info->item.iSubItem == 1) {
                    history_format_direction(entry, direction_text,
                                            _countof(direction_text));
                    text = direction_text;
                } else if (info->item.iSubItem == 2) {
                    text = entry->preview;
                }
                wcsncpy_s(info->item.pszText, (size_t)info->item.cchTextMax,
                          text, _TRUNCATE);
            }
            return 0;
        }
        if (header->code == LVN_ITEMCHANGED) {
            NMLISTVIEW *change = (NMLISTVIEW *)header;
            if ((change->uNewState & LVIS_SELECTED) &&
                !(change->uOldState & LVIS_SELECTED)) {
                size_t index = history_index_for_row(app, change->iItem);
                if (index != SIZE_MAX) restore_history(app, index);
            }
            return 0;
        }
        if (header->code == NM_RCLICK) {
            show_history_menu(app);
            return 0;
        }
        if (header->code == LVN_KEYDOWN) {
            NMLVKEYDOWN *key = (NMLVKEYDOWN *)header;
            if (key->wVKey == VK_DELETE) delete_selected(app);
            return 0;
        }
    }
    if (header->hwndFrom == app->date_picker &&
        header->code == DTN_DATETIMECHANGE) {
        begin_search(app);
        return 0;
    }
    if (header->hwndFrom == app->output &&
        header->code == TMN_LINKACTIVATE) {
        const TintaLinkNotify *link = (const TintaLinkNotify *)header;
        ShellExecuteW(app->window, L"open", link->uri, NULL, NULL, SW_SHOWNORMAL);
        return TRUE;
    }
    return 0;
}

static LRESULT CALLBACK window_proc(HWND window, UINT message,
                                    WPARAM wparam, LPARAM lparam) {
    App *app = (App *)GetWindowLongPtrW(window, GWLP_USERDATA);
    if (message == WM_NCCREATE) {
        CREATESTRUCTW *create = (CREATESTRUCTW *)lparam;
        app = (App *)create->lpCreateParams;
        app->window = window;
        SetWindowLongPtrW(window, GWLP_USERDATA, (LONG_PTR)app);
    }
    if (!app) return DefWindowProcW(window, message, wparam, lparam);
    switch (message) {
        case WM_CREATE:
            if (!create_controls(app)) return -1;
            SetTimer(window, HISTORY_CLOCK_TIMER, 30000, NULL);
            refresh_history_list(app);
            refresh_model_combo(app);
            set_status(app, L"Ready");
            if (!config_is_complete(&app->config))
                PostMessageW(window, WM_APP_OPEN_SETTINGS, 0, 0);
            return 0;
        case WM_APP_OPEN_SETTINGS:
            show_settings(app);
            return 0;
        case WM_SIZE:
            if (app->status) layout_controls(app);
            return 0;
        case WM_GETMINMAXINFO: {
            MINMAXINFO *info = (MINMAXINFO *)lparam;
            info->ptMinTrackSize.x = scale_value(app, 820);
            info->ptMinTrackSize.y = scale_value(app, 520);
            return 0;
        }
        case WM_COMMAND:
            switch (LOWORD(wparam)) {
                case IDC_TRANSLATE:
                    if (HIWORD(wparam) == BN_CLICKED) begin_translation(app);
                    return 0;
                case IDC_SETTINGS:
                    if (HIWORD(wparam) == BN_CLICKED) show_settings(app);
                    return 0;
                case IDC_MODEL_COMBO:
                    if (HIWORD(wparam) == CBN_SELCHANGE &&
                        !llm_is_running(&app->llm)) {
                        int sel = (int)SendMessageW(
                            app->model_combo, CB_GETCURSEL, 0, 0);
                        if (sel >= 0 && (size_t)sel < app->model_option_count) {
                            const ModelOption *opt = &app->model_options[sel];
                            config_set_active(&app->config, opt->provider_id,
                                              opt->model);
                            config_save(&app->config);
                            set_status_model(app, opt->model);
                        }
                    }
                    return 0;
                case IDC_DELETE:
                    if (HIWORD(wparam) == BN_CLICKED) delete_selected(app);
                    return 0;
                case IDC_CLEAR:
                    if (HIWORD(wparam) == BN_CLICKED) clear_history(app);
                    return 0;
                case IDC_HISTORY_SEARCH:
                    if (HIWORD(wparam) == EN_CHANGE) {
                        KillTimer(window, SEARCH_TIMER);
                        SetTimer(window, SEARCH_TIMER, 300, NULL);
                    }
                    return 0;
                case IDC_HISTORY_DIRECTION:
                    if (HIWORD(wparam) == CBN_SELCHANGE) begin_search(app);
                    return 0;
                case IDC_HISTORY_DATE_ENABLE:
                    if (HIWORD(wparam) == BN_CLICKED) {
                        sync_date_picker_enabled(app, false);
                        begin_search(app);
                    }
                    return 0;
            }
            break;
        case WM_TIMER:
            if (wparam == SEARCH_TIMER) {
                KillTimer(window, SEARCH_TIMER);
                begin_search(app);
                return 0;
            }
            if (wparam == HISTORY_CLOCK_TIMER) {
                if (app->history_list)
                    InvalidateRect(app->history_list, NULL, FALSE);
                return 0;
            }
            break;
        case WM_NOTIFY:
            return handle_notify(app, (NMHDR *)lparam);
        case WM_APP_SEARCH_DONE: {
            SearchResult *result = (SearchResult *)lparam;
            cancel_search(app);
            if (result->generation == app->search_generation) {
                apply_history_filter(app, result->indices, result->count);
                result->indices = NULL;
                {
                    wchar_t status[80];
                    _snwprintf_s(status, _countof(status), _TRUNCATE,
                                 L"%zu history item(s) found.", result->count);
                    set_status(app, status);
                }
            }
            free(result->indices);
            free(result);
            return 0;
        }
        case WM_APP_LLM_CHUNK: {
            LlmChunkMessage *chunk = (LlmChunkMessage *)lparam;
            TintaStreamChunk stream;
            if (chunk->kind == LLM_CHUNK_REASONING) {
                if (!app->reasoning_started) {
                    app->reasoning_started = true;
                    app->live_ttft_ms = chunk->elapsed_ms;
                    set_live_phase_status(app, L"Thinking...");
                }
            } else if (chunk->kind == LLM_CHUNK_CONTENT &&
                       !app->content_started) {
                app->content_started = true;
                if (!app->reasoning_started)
                    app->live_ttft_ms = chunk->elapsed_ms;
                app->live_content_ms = chunk->elapsed_ms;
                set_output_theme(app, OUTPUT_CONTENT_THEME);
                if (!begin_markdown_stream(app)) {
                    set_status(app, L"Could not reset the Markdown stream.");
                    llm_cancel(&app->llm);
                    free(chunk->utf8);
                    free(chunk);
                    return 0;
                }
                set_live_phase_status(app, L"Answering...");
            }
            memset(&stream, 0, sizeof(stream));
            stream.cb_size = sizeof(stream);
            stream.utf8 = chunk->utf8;
            stream.utf8_length = chunk->length;
            SendMessageW(app->output, TMM_STREAM_APPEND, 0, (LPARAM)&stream);
            free(chunk->utf8);
            free(chunk);
            return 0;
        }
        case WM_APP_LLM_DONE: {
            LlmDoneMessage *done = (LlmDoneMessage *)lparam;
            if (done->success) {
                wchar_t *result;
                SendMessageW(app->output, TMM_STREAM_END, 0, 0);
                result = done->full_utf8
                    ? tt_wide_from_utf8(done->full_utf8) : tt_wcsdup(L"");
                if (result && app->current_source) {
                    const wchar_t *direction =
                        translation_mode_direction(app->current_mode);
                    wchar_t status_label[96];
                    if (!history_append(&app->history, direction,
                                        app->current_model
                                            ? app->current_model
                                            : active_model_label(app),
                                        app->current_source, result,
                                        app->current_mode,
                                        &done->stats)) {
                        set_status(app, L"Translated, but history could not be saved.");
                    } else {
                        begin_search(app);
                        _snwprintf_s(status_label, _countof(status_label),
                            _TRUNCATE, L"Complete · %s",
                            translation_mode_label(app->current_mode));
                        set_status_stats(app, status_label,
                                         app->current_model
                                             ? app->current_model
                                             : active_model_label(app),
                                         &done->stats);
                    }
                }
                free(result);
            } else {
                SendMessageW(app->output, TMM_STREAM_CANCEL, 0, 0);
                if (done->cancelled) {
                    set_status(app, L"Translation stopped.");
                } else {
                    HWND owner = GetLastActivePopup(app->window);
                    set_status(app, done->error ? done->error :
                               L"Translation failed.");
                    MessageBoxW(owner ? owner : app->window,
                        done->error ? done->error : L"Translation failed.",
                        L"Tinta Translate", MB_OK | MB_ICONERROR);
                }
            }
            set_running_ui(app, false);
            free(app->current_source);
            app->current_source = NULL;
            free(app->current_model);
            app->current_model = NULL;
            free(done->error);
            free(done->full_utf8);
            free(done);
            llm_acknowledge(&app->llm);
            return 0;
        }
        case WM_LBUTTONDOWN: {
            int x = GET_X_LPARAM(lparam);
            int y = GET_Y_LPARAM(lparam);
            RECT output;
            int splitter = scale_value(app, SPLITTER_HIT);
            GetWindowRect(app->output, &output);
            MapWindowPoints(NULL, window, (POINT *)&output, 2);
            if (abs(x - app->left_width) <= splitter) app->drag_mode = 1;
            else if (abs(y - output.top) <= splitter) app->drag_mode = 2;
            if (app->drag_mode) {
                SetCapture(window);
                return 0;
            }
            break;
        }
        case WM_MOUSEMOVE:
            if (app->drag_mode && (wparam & MK_LBUTTON)) {
                if (app->drag_mode == 1) app->left_width = GET_X_LPARAM(lparam);
                else {
                    int top = scale_value(app, 8 + 26 + 6);
                    app->input_height = GET_Y_LPARAM(lparam) - top;
                }
                layout_controls(app);
                return 0;
            }
            break;
        case WM_LBUTTONUP:
            if (app->drag_mode) {
                app->drag_mode = 0;
                ReleaseCapture();
                return 0;
            }
            break;
        case WM_SETCURSOR:
            if (LOWORD(lparam) == HTCLIENT) {
                POINT point;
                RECT output;
                int splitter = scale_value(app, SPLITTER_HIT);
                GetCursorPos(&point);
                ScreenToClient(window, &point);
                GetWindowRect(app->output, &output);
                MapWindowPoints(NULL, window, (POINT *)&output, 2);
                if (abs(point.x - app->left_width) <= splitter) {
                    SetCursor(LoadCursorW(NULL, IDC_SIZEWE));
                    return TRUE;
                }
                if (abs(point.y - output.top) <= splitter) {
                    SetCursor(LoadCursorW(NULL, IDC_SIZENS));
                    return TRUE;
                }
            }
            break;
        case WM_CLOSE:
            DestroyWindow(window);
            return 0;
        case WM_DESTROY: {
            WINDOWPLACEMENT placement;
            placement.length = sizeof(placement);
            if (GetWindowPlacement(window, &placement))
                config_save_window_state(&placement, app->left_width,
                                         app->input_height);
            cancel_search(app);
            llm_destroy(&app->llm);
            PostQuitMessage(0);
            return 0;
        }
    }
    return DefWindowProcW(window, message, wparam, lparam);
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE previous,
                    PWSTR command_line, int show) {
    INITCOMMONCONTROLSEX controls;
    WNDCLASSEXW window_class;
    WINDOWPLACEMENT placement;
    App app;
    HWND window;
    MSG message;
    HDC screen;
    bool have_placement;
    HRESULT core_result;
    (void)previous;
    (void)command_line;
    SetProcessDPIAware();
    memset(&app, 0, sizeof(app));
    config_init(&app.config);
    config_load(&app.config);
    llm_init(&app.llm);
    if (!history_init(&app.history)) {
        MessageBoxW(NULL, L"Could not initialize translation history.",
                    L"Tinta Translate", MB_OK | MB_ICONERROR);
        config_free(&app.config);
        llm_destroy(&app.llm);
        return 1;
    }
    screen = GetDC(NULL);
    app.dpi = screen ? GetDeviceCaps(screen, LOGPIXELSX) : 96;
    if (screen) ReleaseDC(NULL, screen);
    app.left_width = scale_value(&app, 340);
    app.input_height = scale_value(&app, 180);
    memset(&placement, 0, sizeof(placement));
    placement.length = sizeof(placement);
    have_placement = config_load_window_state(&placement,
                                               &app.left_width,
                                               &app.input_height);

    controls.dwSize = sizeof(controls);
    controls.dwICC = ICC_LISTVIEW_CLASSES | ICC_STANDARD_CLASSES |
                     ICC_BAR_CLASSES | ICC_DATE_CLASSES;
    InitCommonControlsEx(&controls);
    core_result = TintaCoreInitialize();
    if (FAILED(core_result)) {
        MessageBoxW(NULL, L"Could not initialize the Markdown renderer.",
                    L"Tinta Translate", MB_OK | MB_ICONERROR);
        history_free(&app.history);
        config_free(&app.config);
        llm_destroy(&app.llm);
        return 1;
    }
    memset(&window_class, 0, sizeof(window_class));
    window_class.cbSize = sizeof(window_class);
    window_class.lpfnWndProc = window_proc;
    window_class.hInstance = instance;
    window_class.hCursor = LoadCursorW(NULL, IDC_ARROW);
    window_class.hIcon = LoadIconW(instance,
                                   MAKEINTRESOURCEW(IDI_TINTA_TRANSLATE));
    window_class.hIconSm = LoadIconW(instance,
                                     MAKEINTRESOURCEW(IDI_TINTA_TRANSLATE));
    window_class.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    window_class.lpszClassName = L"TintaTranslateMainWindow";
    if (!RegisterClassExW(&window_class)) {
        TintaCoreUninitialize();
        history_free(&app.history);
        config_free(&app.config);
        llm_destroy(&app.llm);
        return 1;
    }
    window = CreateWindowExW(0, window_class.lpszClassName, L"Tinta Translate",
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        CW_USEDEFAULT, CW_USEDEFAULT, scale_value(&app, 1100),
        scale_value(&app, 720), NULL, NULL, instance, &app);
    if (!window) {
        TintaCoreUninitialize();
        history_free(&app.history);
        config_free(&app.config);
        llm_destroy(&app.llm);
        return 1;
    }
    if (have_placement) {
        placement.showCmd = show;
        SetWindowPlacement(window, &placement);
    } else {
        ShowWindow(window, show);
    }
    UpdateWindow(window);
    while (GetMessageW(&message, NULL, 0, 0) > 0) {
        if (!IsDialogMessageW(window, &message)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }
    free(app.visible_indices);
    free(app.current_source);
    free(app.current_model);
    free_model_options(&app);
    if (app.input_font) DeleteObject(app.input_font);
    if (app.owns_font && app.font) DeleteObject(app.font);
    history_free(&app.history);
    config_free(&app.config);
    TintaCoreUninitialize();
    return (int)message.wParam;
}
