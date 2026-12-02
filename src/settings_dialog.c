#include "settings_dialog.h"

#include "llm.h"
#include "resource.h"
#include "util.h"

#include <commctrl.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

typedef enum SettingsAsyncMode {
    ASYNC_NONE = 0,
    ASYNC_TESTING,
    ASYNC_FETCHING
} SettingsAsyncMode;

typedef struct SettingsDialogState {
    AppConfig *target;
    AppConfig working;
    int selected_provider;
    bool syncing_fields;
    LlmClient client;
    SettingsAsyncMode async_mode;
    size_t test_content_bytes;
    double test_ttft_ms;
} SettingsDialogState;

typedef struct ModelPickerState {
    wchar_t *const *models;
    size_t model_count;
    const ProviderConfig *provider;
    size_t *visible_indices;
    size_t visible_count;
    wchar_t **selected;
    size_t selected_count;
} ModelPickerState;

static void replace_wide(wchar_t **slot, wchar_t *value) {
    free(*slot);
    *slot = value;
}

static void replace_secret_wide(wchar_t **slot, wchar_t *value) {
    if (*slot) {
        SecureZeroMemory(*slot, (wcslen(*slot) + 1) * sizeof(wchar_t));
    }
    free(*slot);
    *slot = value;
}

static void picker_populate(HWND dialog, ModelPickerState *state) {
    HWND list = GetDlgItem(dialog, IDC_PICKER_LIST);
    wchar_t *filter = tt_get_window_text(GetDlgItem(dialog, IDC_PICKER_SEARCH));
    size_t i;
    wchar_t info[96];
    if (filter) tt_trim_wide_in_place(filter);
    SendMessageW(list, LB_RESETCONTENT, 0, 0);
    state->visible_count = 0;
    for (i = 0; i < state->model_count; ++i) {
        const wchar_t *model = state->models[i];
        wchar_t label[320];
        if (filter && filter[0] && !tt_wcs_contains_i(model, filter)) continue;
        state->visible_indices[state->visible_count++] = i;
        if (state->provider && provider_has_model(state->provider, model)) {
            _snwprintf_s(label, _countof(label), _TRUNCATE,
                         L"%s (added)", model);
        } else {
            wcsncpy_s(label, _countof(label), model, _TRUNCATE);
        }
        SendMessageW(list, LB_ADDSTRING, 0, (LPARAM)label);
    }
    free(filter);
    _snwprintf_s(info, _countof(info), _TRUNCATE,
                 L"%zu of %zu model(s) shown",
                 state->visible_count, state->model_count);
    SetDlgItemTextW(dialog, IDC_PICKER_INFO, info);
}

static INT_PTR CALLBACK model_picker_proc(HWND dialog, UINT message,
                                          WPARAM wparam, LPARAM lparam) {
    ModelPickerState *state =
        (ModelPickerState *)GetWindowLongPtrW(dialog, DWLP_USER);
    switch (message) {
        case WM_INITDIALOG:
            state = (ModelPickerState *)lparam;
            SetWindowLongPtrW(dialog, DWLP_USER, (LONG_PTR)state);
            SendDlgItemMessageW(dialog, IDC_PICKER_SEARCH, EM_SETCUEBANNER,
                                TRUE, (LPARAM)L"Type to filter...");
            picker_populate(dialog, state);
            return TRUE;
        case WM_COMMAND:
            switch (LOWORD(wparam)) {
                case IDC_PICKER_SEARCH:
                    if (HIWORD(wparam) == EN_CHANGE && state) {
                        picker_populate(dialog, state);
                    }
                    return TRUE;
                case IDC_PICKER_LIST:
                    if (HIWORD(wparam) == LBN_DBLCLK) {
                        SendMessageW(dialog, WM_COMMAND,
                                     MAKEWPARAM(IDOK, BN_CLICKED), 0);
                    }
                    return TRUE;
                case IDOK: {
                    HWND list = GetDlgItem(dialog, IDC_PICKER_LIST);
                    int sel_count = (int)SendMessageW(list, LB_GETSELCOUNT, 0, 0);
                    int *items = NULL;
                    int i;
                    if (!state || sel_count <= 0) {
                        MessageBoxW(dialog,
                                    L"Select one or more models to add.",
                                    L"Tinta Translate",
                                    MB_OK | MB_ICONINFORMATION);
                        return TRUE;
                    }
                    items = (int *)calloc((size_t)sel_count, sizeof(*items));
                    state->selected = (wchar_t **)calloc(
                        (size_t)sel_count, sizeof(*state->selected));
                    if (!items || !state->selected) {
                        free(items);
                        free(state->selected);
                        state->selected = NULL;
                        EndDialog(dialog, IDCANCEL);
                        return TRUE;
                    }
                    SendMessageW(list, LB_GETSELITEMS, (WPARAM)sel_count,
                                 (LPARAM)items);
                    for (i = 0; i < sel_count; ++i) {
                        if (items[i] >= 0 &&
                            (size_t)items[i] < state->visible_count) {
                            size_t model_idx = state->visible_indices[items[i]];
                            wchar_t *copy = tt_wcsdup(state->models[model_idx]);
                            if (copy) state->selected[state->selected_count++] = copy;
                        }
                    }
                    free(items);
                    EndDialog(dialog, IDOK);
                    return TRUE;
                }
                case IDCANCEL:
                    EndDialog(dialog, IDCANCEL);
                    return TRUE;
            }
            break;
    }
    return FALSE;
}

static ProviderConfig *current_provider(SettingsDialogState *state) {
    if (!state || state->selected_provider < 0 ||
        (size_t)state->selected_provider >= state->working.provider_count) {
        return NULL;
    }
    return &state->working.providers[state->selected_provider];
}

static void set_status_text(HWND dialog, const wchar_t *text) {
    SetDlgItemTextW(dialog, IDC_TEST_STATUS, text ? text : L"");
}

static const wchar_t *const REASONING_EFFORT_OPTIONS[] = {
    L"(Default)",
    L"none",
    L"low",
    L"medium",
    L"high",
    L"xhigh",
    L"max"
};

static void format_model_list_label(const ModelConfig *model,
                                    wchar_t *buffer, size_t count) {
    if (!buffer || count == 0) return;
    if (!model || !model->id) {
        buffer[0] = L'\0';
        return;
    }
    if (model->reasoning_effort && model->reasoning_effort[0]) {
        _snwprintf_s(buffer, count, _TRUNCATE, L"%s (%s)",
                     model->id, model->reasoning_effort);
    } else {
        wcsncpy_s(buffer, count, model->id, _TRUNCATE);
    }
}

static int reasoning_effort_to_index(const wchar_t *effort) {
    size_t i;
    if (!effort || !effort[0]) return 0;
    for (i = 1; i < _countof(REASONING_EFFORT_OPTIONS); ++i) {
        if (_wcsicmp(effort, REASONING_EFFORT_OPTIONS[i]) == 0) {
            return (int)i;
        }
    }
    return 0;
}

static void sync_reasoning_effort_combo(HWND dialog,
                                        SettingsDialogState *state) {
    HWND combo = GetDlgItem(dialog, IDC_REASONING_EFFORT);
    const ProviderConfig *provider = current_provider(state);
    bool busy = state->async_mode != ASYNC_NONE;
    int sel = -1;
    bool has_model = false;
    if (!combo) return;
    if (provider && provider->model_count > 0) {
        sel = (int)SendDlgItemMessageW(dialog, IDC_MODEL_LIST,
                                       LB_GETCURSEL, 0, 0);
        has_model = sel >= 0 && (size_t)sel < provider->model_count;
    }
    {
        bool prev_syncing = state->syncing_fields;
        state->syncing_fields = true;
        SendMessageW(combo, CB_SETCURSEL,
                     (WPARAM)(has_model
                         ? reasoning_effort_to_index(
                               provider->models[sel].reasoning_effort)
                         : 0),
                     0);
        state->syncing_fields = prev_syncing;
    }
    EnableWindow(combo, !busy && has_model);
}

static void update_controls_enabled(HWND dialog, SettingsDialogState *state) {
    bool has_provider = current_provider(state) != NULL;
    bool busy = state->async_mode != ASYNC_NONE;
    EnableWindow(GetDlgItem(dialog, IDC_PROVIDER_LIST), !busy);
    EnableWindow(GetDlgItem(dialog, IDC_PROVIDER_ADD), !busy);
    EnableWindow(GetDlgItem(dialog, IDC_PROVIDER_DELETE), !busy && has_provider);
    EnableWindow(GetDlgItem(dialog, IDC_PROVIDER_NAME), !busy && has_provider);
    EnableWindow(GetDlgItem(dialog, IDC_ENDPOINT), !busy && has_provider);
    EnableWindow(GetDlgItem(dialog, IDC_APIKEY), !busy && has_provider);
    EnableWindow(GetDlgItem(dialog, IDC_SHOW_KEY), !busy && has_provider);
    EnableWindow(GetDlgItem(dialog, IDC_MODEL_LIST), !busy && has_provider);
    EnableWindow(GetDlgItem(dialog, IDC_MODEL_INPUT), !busy && has_provider);
    EnableWindow(GetDlgItem(dialog, IDC_MODEL_ADD), !busy && has_provider);
    EnableWindow(GetDlgItem(dialog, IDC_MODEL_DELETE), !busy && has_provider);
    EnableWindow(GetDlgItem(dialog, IDC_FETCH_MODELS),
                 has_provider && state->async_mode != ASYNC_TESTING);
    EnableWindow(GetDlgItem(dialog, IDC_TEST_CONNECTION),
                 has_provider && state->async_mode != ASYNC_FETCHING);
    EnableWindow(GetDlgItem(dialog, IDOK), !busy);
    SetDlgItemTextW(dialog, IDC_FETCH_MODELS,
                    state->async_mode == ASYNC_FETCHING ? L"Stop" : L"Fetch...");
    SetDlgItemTextW(dialog, IDC_TEST_CONNECTION,
                    state->async_mode == ASYNC_TESTING
                        ? L"Stop Test" : L"Test Connection");
    sync_reasoning_effort_combo(dialog, state);
}

static void refresh_model_list(HWND dialog, SettingsDialogState *state,
                               int select_index) {
    HWND list = GetDlgItem(dialog, IDC_MODEL_LIST);
    const ProviderConfig *provider = current_provider(state);
    size_t i;
    SendMessageW(list, LB_RESETCONTENT, 0, 0);
    if (!provider) {
        sync_reasoning_effort_combo(dialog, state);
        return;
    }
    for (i = 0; i < provider->model_count; ++i) {
        wchar_t label[320];
        format_model_list_label(&provider->models[i], label, _countof(label));
        SendMessageW(list, LB_ADDSTRING, 0, (LPARAM)label);
    }
    if (provider->model_count > 0) {
        if (select_index < 0) select_index = 0;
        if ((size_t)select_index >= provider->model_count) {
            select_index = (int)provider->model_count - 1;
        }
        SendMessageW(list, LB_SETCURSEL, (WPARAM)select_index, 0);
    }
    sync_reasoning_effort_combo(dialog, state);
}

static void load_selected_provider_fields(HWND dialog,
                                          SettingsDialogState *state) {
    const ProviderConfig *provider = current_provider(state);
    state->syncing_fields = true;
    SetDlgItemTextW(dialog, IDC_PROVIDER_NAME,
                    provider && provider->name ? provider->name : L"");
    SetDlgItemTextW(dialog, IDC_ENDPOINT,
                    provider && provider->endpoint ? provider->endpoint : L"");
    SetDlgItemTextW(dialog, IDC_APIKEY,
                    provider && provider->api_key ? provider->api_key : L"");
    SetDlgItemTextW(dialog, IDC_MODEL_INPUT, L"");
    refresh_model_list(dialog, state, 0);
    state->syncing_fields = false;
    update_controls_enabled(dialog, state);
}

static void sync_fields_to_provider(HWND dialog, SettingsDialogState *state) {
    ProviderConfig *provider = current_provider(state);
    wchar_t *name;
    wchar_t *endpoint;
    wchar_t *api_key;
    if (!provider || state->syncing_fields) return;
    name = tt_get_window_text(GetDlgItem(dialog, IDC_PROVIDER_NAME));
    endpoint = tt_get_window_text(GetDlgItem(dialog, IDC_ENDPOINT));
    api_key = tt_get_window_text(GetDlgItem(dialog, IDC_APIKEY));
    if (name) replace_wide(&provider->name, name);
    if (endpoint) replace_wide(&provider->endpoint, endpoint);
    if (api_key) replace_secret_wide(&provider->api_key, api_key);
}

static void refresh_provider_list(HWND dialog, SettingsDialogState *state,
                                  int select_index) {
    HWND list = GetDlgItem(dialog, IDC_PROVIDER_LIST);
    size_t i;
    SendMessageW(list, LB_RESETCONTENT, 0, 0);
    for (i = 0; i < state->working.provider_count; ++i) {
        SendMessageW(list, LB_ADDSTRING, 0,
                     (LPARAM)provider_display_name(&state->working.providers[i]));
    }
    if (state->working.provider_count == 0) {
        state->selected_provider = -1;
    } else {
        if (select_index < 0) select_index = 0;
        if ((size_t)select_index >= state->working.provider_count) {
            select_index = (int)state->working.provider_count - 1;
        }
        state->selected_provider = select_index;
        SendMessageW(list, LB_SETCURSEL, (WPARAM)select_index, 0);
    }
    load_selected_provider_fields(dialog, state);
}

static void update_selected_provider_list_label(HWND dialog,
                                                SettingsDialogState *state) {
    HWND list = GetDlgItem(dialog, IDC_PROVIDER_LIST);
    const ProviderConfig *provider = current_provider(state);
    if (!provider) return;
    SendMessageW(list, LB_DELETESTRING, (WPARAM)state->selected_provider, 0);
    SendMessageW(list, LB_INSERTSTRING, (WPARAM)state->selected_provider,
                 (LPARAM)provider_display_name(provider));
    SendMessageW(list, LB_SETCURSEL, (WPARAM)state->selected_provider, 0);
}

static void add_model_from_input(HWND dialog, SettingsDialogState *state) {
    ProviderConfig *provider = current_provider(state);
    wchar_t *text;
    if (!provider) return;
    text = tt_get_window_text(GetDlgItem(dialog, IDC_MODEL_INPUT));
    if (!text) return;
    tt_trim_wide_in_place(text);
    if (text[0]) {
        if (provider_add_model(provider, text)) {
            SetDlgItemTextW(dialog, IDC_MODEL_INPUT, L"");
            refresh_model_list(dialog, state, (int)provider->model_count - 1);
        }
    }
    free(text);
}

static void start_or_stop_test(HWND dialog, SettingsDialogState *state) {
    ProviderConfig *provider;
    wchar_t *endpoint = NULL;
    wchar_t *api_key = NULL;
    wchar_t *model = NULL;
    LlmEndpoint ep;
    int sel;
    if (state->async_mode == ASYNC_TESTING) {
        set_status_text(dialog, L"Stopping test...");
        llm_cancel(&state->client);
        return;
    }
    if (state->async_mode != ASYNC_NONE) return;
    sync_fields_to_provider(dialog, state);
    provider = current_provider(state);
    if (!provider) return;
    endpoint = tt_wcsdup(provider->endpoint ? provider->endpoint : L"");
    api_key = tt_wcsdup(provider->api_key ? provider->api_key : L"");
    if (endpoint) tt_trim_wide_in_place(endpoint);
    if (api_key) tt_trim_wide_in_place(api_key);
    sel = (int)SendDlgItemMessageW(dialog, IDC_MODEL_LIST, LB_GETCURSEL, 0, 0);
    if (sel >= 0 && (size_t)sel < provider->model_count) {
        model = tt_wcsdup(provider->models[sel].id);
    } else {
        model = tt_get_window_text(GetDlgItem(dialog, IDC_MODEL_INPUT));
        if (model) tt_trim_wide_in_place(model);
        if ((!model || !model[0]) && provider->model_count > 0) {
            free(model);
            sel = 0;
            model = tt_wcsdup(provider->models[0].id);
        }
    }
    if (!endpoint || !endpoint[0] || !api_key || !api_key[0] ||
        !model || !model[0]) {
        set_status_text(dialog,
                        L"Fill Endpoint, API key, and select/enter a model.");
        goto cleanup;
    }
    memset(&ep, 0, sizeof(ep));
    ep.provider_name = provider_display_name(provider);
    ep.endpoint = endpoint;
    ep.model = model;
    ep.api_key = api_key;
    if (sel >= 0 && (size_t)sel < provider->model_count) {
        ep.reasoning_effort = provider->models[sel].reasoning_effort;
    }
    state->test_content_bytes = 0;
    state->test_ttft_ms = 0.0;
    if (!llm_start(&state->client, dialog, &ep, TRANSLATION_EN_TERM, L"hello")) {
        set_status_text(dialog, L"Could not start connection test.");
        goto cleanup;
    }
    state->async_mode = ASYNC_TESTING;
    set_status_text(dialog, L"Connecting...");
    update_controls_enabled(dialog, state);
cleanup:
    free(endpoint);
    free(model);
    if (api_key) {
        SecureZeroMemory(api_key, (wcslen(api_key) + 1) * sizeof(wchar_t));
        free(api_key);
    }
}

static void start_or_stop_fetch(HWND dialog, SettingsDialogState *state) {
    ProviderConfig *provider;
    wchar_t *endpoint = NULL;
    wchar_t *api_key = NULL;
    if (state->async_mode == ASYNC_FETCHING) {
        set_status_text(dialog, L"Stopping model fetch...");
        llm_cancel(&state->client);
        return;
    }
    if (state->async_mode != ASYNC_NONE) return;
    sync_fields_to_provider(dialog, state);
    provider = current_provider(state);
    if (!provider) return;
    endpoint = tt_wcsdup(provider->endpoint ? provider->endpoint : L"");
    api_key = tt_wcsdup(provider->api_key ? provider->api_key : L"");
    if (endpoint) tt_trim_wide_in_place(endpoint);
    if (api_key) tt_trim_wide_in_place(api_key);
    if (!endpoint || !endpoint[0]) {
        set_status_text(dialog, L"Enter an Endpoint before fetching models.");
        goto cleanup;
    }
    if (!llm_fetch_models_start(&state->client, dialog, endpoint, api_key)) {
        set_status_text(dialog, L"Could not start /models request.");
        goto cleanup;
    }
    state->async_mode = ASYNC_FETCHING;
    set_status_text(dialog, L"Fetching /models...");
    update_controls_enabled(dialog, state);
cleanup:
    free(endpoint);
    if (api_key) {
        SecureZeroMemory(api_key, (wcslen(api_key) + 1) * sizeof(wchar_t));
        free(api_key);
    }
}

static bool validate_and_save(HWND dialog, SettingsDialogState *state) {
    size_t i;
    ProviderConfig *active_p = current_provider(state);
    sync_fields_to_provider(dialog, state);
    if (active_p && active_p->model_count == 0) {
        add_model_from_input(dialog, state);
    }
    if (state->working.provider_count == 0) {
        MessageBoxW(dialog, L"Add at least one provider.",
                    L"Tinta Translate", MB_OK | MB_ICONWARNING);
        return false;
    }
    for (i = 0; i < state->working.provider_count; ++i) {
        ProviderConfig *p = &state->working.providers[i];
        if (p->name) tt_trim_wide_in_place(p->name);
        if (p->endpoint) tt_trim_wide_in_place(p->endpoint);
        if (p->api_key) tt_trim_wide_in_place(p->api_key);
        if (!provider_is_complete(p)) {
            wchar_t message[256];
            refresh_provider_list(dialog, state, (int)i);
            _snwprintf_s(message, _countof(message), _TRUNCATE,
                L"Provider \"%s\" requires an Endpoint, API key, and at least one model.",
                provider_display_name(p));
            MessageBoxW(dialog, message, L"Tinta Translate",
                        MB_OK | MB_ICONWARNING);
            return false;
        }
    }
    {
        LlmEndpoint resolved;
        if (config_get_active(&state->working, &resolved)) {
            size_t pi;
            for (pi = 0; pi < state->working.provider_count; ++pi) {
                if (state->working.providers[pi].endpoint == resolved.endpoint &&
                    state->working.providers[pi].api_key == resolved.api_key) {
                    config_set_active(&state->working,
                                      state->working.providers[pi].id,
                                      resolved.model);
                    break;
                }
            }
        }
    }
    if (!config_save(&state->working)) {
        MessageBoxW(dialog, L"Could not save settings.",
                    L"Tinta Translate", MB_OK | MB_ICONERROR);
        return false;
    }
    config_free(state->target);
    *state->target = state->working;
    config_init(&state->working);
    return true;
}

static INT_PTR CALLBACK settings_proc(HWND dialog, UINT message,
                                      WPARAM wparam, LPARAM lparam) {
    SettingsDialogState *state =
        (SettingsDialogState *)GetWindowLongPtrW(dialog, DWLP_USER);
    switch (message) {
        case WM_INITDIALOG: {
            int initial_index = 0;
            size_t i;
            state = (SettingsDialogState *)lparam;
            SetWindowLongPtrW(dialog, DWLP_USER, (LONG_PTR)state);
            SendDlgItemMessageW(dialog, IDC_MODEL_INPUT, EM_SETCUEBANNER,
                                TRUE, (LPARAM)L"Model ID (e.g. deepseek-chat)");
            for (i = 0; i < _countof(REASONING_EFFORT_OPTIONS); ++i) {
                SendDlgItemMessageW(dialog, IDC_REASONING_EFFORT, CB_ADDSTRING,
                                    0, (LPARAM)REASONING_EFFORT_OPTIONS[i]);
            }
            SendDlgItemMessageW(dialog, IDC_REASONING_EFFORT, CB_SETCURSEL,
                                0, 0);
            if (state->working.provider_count == 0) {
                config_add_provider(&state->working, L"Default", L"", L"");
            }
            if (state->working.active_provider_id) {
                for (i = 0; i < state->working.provider_count; ++i) {
                    if (state->working.providers[i].id &&
                        wcscmp(state->working.providers[i].id,
                               state->working.active_provider_id) == 0) {
                        initial_index = (int)i;
                        break;
                    }
                }
            }
            refresh_provider_list(dialog, state, initial_index);
            return TRUE;
        }
        case WM_COMMAND:
            if (!state) break;
            switch (LOWORD(wparam)) {
                case IDC_PROVIDER_LIST:
                    if (HIWORD(wparam) == LBN_SELCHANGE) {
                        int sel = (int)SendDlgItemMessageW(
                            dialog, IDC_PROVIDER_LIST, LB_GETCURSEL, 0, 0);
                        if (sel != state->selected_provider) {
                            sync_fields_to_provider(dialog, state);
                            state->selected_provider = sel;
                            load_selected_provider_fields(dialog, state);
                            set_status_text(dialog, L"");
                        }
                    }
                    return TRUE;
                case IDC_PROVIDER_NAME:
                    if (HIWORD(wparam) == EN_CHANGE && !state->syncing_fields) {
                        sync_fields_to_provider(dialog, state);
                        update_selected_provider_list_label(dialog, state);
                    }
                    return TRUE;
                case IDC_ENDPOINT:
                case IDC_APIKEY:
                    if (HIWORD(wparam) == EN_CHANGE && !state->syncing_fields) {
                        sync_fields_to_provider(dialog, state);
                    }
                    return TRUE;
                case IDC_SHOW_KEY:
                    SendDlgItemMessageW(dialog, IDC_APIKEY, EM_SETPASSWORDCHAR,
                        IsDlgButtonChecked(dialog, IDC_SHOW_KEY) == BST_CHECKED
                            ? 0 : (WPARAM)L'\x25cf', 0);
                    InvalidateRect(GetDlgItem(dialog, IDC_APIKEY), NULL, TRUE);
                    return TRUE;
                case IDC_PROVIDER_ADD: {
                    wchar_t name[64];
                    sync_fields_to_provider(dialog, state);
                    _snwprintf_s(name, _countof(name), _TRUNCATE,
                                 L"Provider %zu",
                                 state->working.provider_count + 1);
                    if (config_add_provider(&state->working, name, L"", L"")) {
                        refresh_provider_list(
                            dialog, state,
                            (int)state->working.provider_count - 1);
                        set_status_text(dialog, L"");
                    }
                    return TRUE;
                }
                case IDC_PROVIDER_DELETE:
                    if (state->selected_provider >= 0) {
                        int next = state->selected_provider;
                        config_remove_provider(&state->working,
                                               (size_t)state->selected_provider);
                        if (next >= (int)state->working.provider_count) {
                            next = (int)state->working.provider_count - 1;
                        }
                        refresh_provider_list(dialog, state, next);
                        set_status_text(dialog, L"");
                    }
                    return TRUE;
                case IDC_MODEL_LIST:
                    if (HIWORD(wparam) == LBN_SELCHANGE) {
                        sync_reasoning_effort_combo(dialog, state);
                    }
                    return TRUE;
                case IDC_REASONING_EFFORT:
                    if (HIWORD(wparam) == CBN_SELCHANGE &&
                        !state->syncing_fields) {
                        ProviderConfig *provider = current_provider(state);
                        int model_sel = (int)SendDlgItemMessageW(
                            dialog, IDC_MODEL_LIST, LB_GETCURSEL, 0, 0);
                        int effort_sel = (int)SendDlgItemMessageW(
                            dialog, IDC_REASONING_EFFORT, CB_GETCURSEL, 0, 0);
                        if (provider && model_sel >= 0 &&
                            (size_t)model_sel < provider->model_count) {
                            const wchar_t *effort =
                                (effort_sel > 0 &&
                                 (size_t)effort_sel <
                                     _countof(REASONING_EFFORT_OPTIONS))
                                ? REASONING_EFFORT_OPTIONS[effort_sel] : NULL;
                            if (provider_set_model_reasoning_effort(
                                    provider, (size_t)model_sel, effort)) {
                                HWND list = GetDlgItem(dialog, IDC_MODEL_LIST);
                                wchar_t label[320];
                                format_model_list_label(
                                    &provider->models[model_sel],
                                    label, _countof(label));
                                SendMessageW(list, LB_DELETESTRING,
                                             (WPARAM)model_sel, 0);
                                SendMessageW(list, LB_INSERTSTRING,
                                             (WPARAM)model_sel, (LPARAM)label);
                                SendMessageW(list, LB_SETCURSEL,
                                             (WPARAM)model_sel, 0);
                            }
                        }
                    }
                    return TRUE;
                case IDC_MODEL_ADD:
                    add_model_from_input(dialog, state);
                    return TRUE;
                case IDC_MODEL_DELETE: {
                    ProviderConfig *provider = current_provider(state);
                    int sel = (int)SendDlgItemMessageW(
                        dialog, IDC_MODEL_LIST, LB_GETCURSEL, 0, 0);
                    if (provider && sel >= 0 &&
                        (size_t)sel < provider->model_count) {
                        provider_remove_model(provider, (size_t)sel);
                        refresh_model_list(dialog, state, sel);
                    }
                    return TRUE;
                }
                case IDC_FETCH_MODELS:
                    start_or_stop_fetch(dialog, state);
                    return TRUE;
                case IDC_TEST_CONNECTION:
                    start_or_stop_test(dialog, state);
                    return TRUE;
                case IDOK:
                    if (state->async_mode != ASYNC_NONE) return TRUE;
                    if (validate_and_save(dialog, state)) {
                        EndDialog(dialog, IDOK);
                    }
                    return TRUE;
                case IDCANCEL:
                    llm_destroy(&state->client);
                    state->async_mode = ASYNC_NONE;
                    EndDialog(dialog, IDCANCEL);
                    return TRUE;
            }
            break;
        case WM_APP_LLM_CHUNK: {
            LlmChunkMessage *chunk = (LlmChunkMessage *)lparam;
            if (state && state->async_mode == ASYNC_TESTING) {
                if (state->test_ttft_ms == 0.0) {
                    state->test_ttft_ms = chunk->elapsed_ms;
                }
                if (chunk->kind == LLM_CHUNK_CONTENT) {
                    state->test_content_bytes += chunk->length;
                }
                {
                    wchar_t status[128];
                    _snwprintf_s(status, _countof(status), _TRUNCATE,
                                 L"Connected (TTFT %.2fs)...",
                                 state->test_ttft_ms / 1000.0);
                    set_status_text(dialog, status);
                }
            }
            free(chunk->utf8);
            free(chunk);
            return TRUE;
        }
        case WM_APP_LLM_DONE: {
            LlmDoneMessage *done = (LlmDoneMessage *)lparam;
            if (state) {
                state->async_mode = ASYNC_NONE;
                llm_acknowledge(&state->client);
                if (done->success) {
                    wchar_t status[128];
                    _snwprintf_s(status, _countof(status), _TRUNCATE,
                                 L"Connection OK (TTFT %.2fs, %zu bytes).",
                                 done->stats.first_output_ms / 1000.0,
                                 state->test_content_bytes);
                    set_status_text(dialog, status);
                } else if (done->cancelled) {
                    set_status_text(dialog, L"Test cancelled.");
                } else {
                    set_status_text(dialog, done->error ? done->error
                                                        : L"Connection failed.");
                }
                update_controls_enabled(dialog, state);
            }
            free(done->error);
            free(done->full_utf8);
            free(done);
            return TRUE;
        }
        case WM_APP_LLM_MODELS_DONE: {
            LlmModelsMessage *done = (LlmModelsMessage *)lparam;
            if (state) {
                state->async_mode = ASYNC_NONE;
                llm_acknowledge(&state->client);
                update_controls_enabled(dialog, state);
                if (done->success) {
                    if (done->model_count == 0) {
                        set_status_text(dialog, L"No models returned by endpoint.");
                    } else {
                        ProviderConfig *provider = current_provider(state);
                        ModelPickerState picker;
                        memset(&picker, 0, sizeof(picker));
                        picker.models = done->models;
                        picker.model_count = done->model_count;
                        picker.provider = provider;
                        picker.visible_indices = (size_t *)calloc(
                            done->model_count, sizeof(*picker.visible_indices));
                        if (picker.visible_indices) {
                            wchar_t status[128];
                            if (DialogBoxParamW(
                                    GetModuleHandleW(NULL),
                                    MAKEINTRESOURCEW(IDD_MODEL_PICKER),
                                    dialog, model_picker_proc,
                                    (LPARAM)&picker) == IDOK && provider) {
                                size_t i;
                                size_t added = 0;
                                for (i = 0; i < picker.selected_count; ++i) {
                                    if (!provider_has_model(
                                            provider, picker.selected[i]) &&
                                        provider_add_model(
                                            provider, picker.selected[i])) {
                                        ++added;
                                    }
                                    free(picker.selected[i]);
                                }
                                free(picker.selected);
                                refresh_model_list(
                                    dialog, state,
                                    provider->model_count > 0
                                        ? (int)provider->model_count - 1 : 0);
                                _snwprintf_s(status, _countof(status), _TRUNCATE,
                                             L"Added %zu model(s) (fetched %zu).",
                                             added, done->model_count);
                                set_status_text(dialog, status);
                            } else {
                                size_t i;
                                for (i = 0; i < picker.selected_count; ++i) {
                                    free(picker.selected[i]);
                                }
                                free(picker.selected);
                                _snwprintf_s(status, _countof(status), _TRUNCATE,
                                             L"Fetched %zu model(s).",
                                             done->model_count);
                                set_status_text(dialog, status);
                            }
                            free(picker.visible_indices);
                        }
                    }
                } else if (done->cancelled) {
                    set_status_text(dialog, L"Fetch cancelled.");
                } else {
                    set_status_text(dialog, done->error ? done->error
                                                        : L"Could not fetch models.");
                }
            }
            llm_models_message_free(done);
            return TRUE;
        }
        case WM_DESTROY:
            if (state) {
                llm_destroy(&state->client);
                state->async_mode = ASYNC_NONE;
            }
            return FALSE;
    }
    return FALSE;
}

bool settings_show_dialog(HWND owner, AppConfig *config) {
    SettingsDialogState state;
    INT_PTR result;
    if (!config) return false;
    memset(&state, 0, sizeof(state));
    state.target = config;
    state.selected_provider = -1;
    config_init(&state.working);
    if (!config_clone(config, &state.working)) return false;
    llm_init(&state.client);
    result = DialogBoxParamW(GetModuleHandleW(NULL),
                             MAKEINTRESOURCEW(IDD_SETTINGS),
                             owner, settings_proc, (LPARAM)&state);
    llm_destroy(&state.client);
    config_free(&state.working);
    return result == IDOK;
}
