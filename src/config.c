#include "config.h"

#include "resource.h"
#include "util.h"

#include <dpapi.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

static const wchar_t REGISTRY_PATH[] = L"Software\\Tinta\\Translate";

const wchar_t TT_DEFAULT_PROMPT[] =
    L"You are a precise English-Chinese translator. Classify the user's input "
    L"and follow exactly one rule:\r\n"
    L"1. A Chinese sentence or paragraph: output only its natural English "
    L"translation. Preserve paragraphs, lists, emphasis, links, and other "
    L"Markdown structure. Do not add a preface, notes, or commentary.\r\n"
    L"2. An English sentence or paragraph: output only its natural Simplified "
    L"Chinese translation, preserving Markdown structure. Do not add a preface, "
    L"notes, or commentary.\r\n"
    L"3. A Chinese word or short expression: return Markdown containing its "
    L"common English translations with parts of speech, followed by exactly "
    L"five natural English example sentences. Put the Simplified Chinese "
    L"translation immediately below each example.\r\n"
    L"4. An English word or short expression: return Markdown containing its "
    L"common Simplified Chinese meanings with parts of speech, followed by "
    L"exactly five natural English example sentences. Put the Simplified "
    L"Chinese translation immediately below each example.\r\n"
    L"Prefer common contemporary usage and concise Markdown.";

static void replace_string(wchar_t **target, wchar_t *value) {
    free(*target);
    *target = value;
}

static void replace_secret(wchar_t **target, wchar_t *value) {
    if (*target) {
        SecureZeroMemory(*target, (wcslen(*target) + 1) * sizeof(wchar_t));
    }
    free(*target);
    *target = value;
}

void config_init(AppConfig *config) {
    if (config) memset(config, 0, sizeof(*config));
}

void config_free(AppConfig *config) {
    if (!config) return;
    free(config->endpoint);
    free(config->model);
    if (config->api_key) SecureZeroMemory(config->api_key,
                                           (wcslen(config->api_key) + 1) *
                                           sizeof(wchar_t));
    free(config->api_key);
    free(config->prompt);
    memset(config, 0, sizeof(*config));
}

static wchar_t *read_registry_string(HKEY key, const wchar_t *name) {
    DWORD bytes = 0;
    DWORD type = 0;
    wchar_t *value;
    if (RegGetValueW(key, NULL, name, RRF_RT_REG_SZ, &type, NULL, &bytes) !=
        ERROR_SUCCESS || bytes < sizeof(wchar_t)) return NULL;
    value = (wchar_t *)calloc(1, (size_t)bytes + sizeof(wchar_t));
    if (!value) return NULL;
    if (RegGetValueW(key, NULL, name, RRF_RT_REG_SZ, &type, value, &bytes) !=
        ERROR_SUCCESS) {
        free(value);
        return NULL;
    }
    return value;
}

static wchar_t *read_api_key(HKEY key) {
    DWORD bytes = 0;
    DWORD type = 0;
    BYTE *encrypted;
    DATA_BLOB input;
    DATA_BLOB output = {0};
    wchar_t *result = NULL;
    if (RegGetValueW(key, NULL, L"ApiKey", RRF_RT_REG_BINARY, &type,
                     NULL, &bytes) != ERROR_SUCCESS || bytes == 0) return NULL;
    encrypted = (BYTE *)malloc(bytes);
    if (!encrypted) return NULL;
    if (RegGetValueW(key, NULL, L"ApiKey", RRF_RT_REG_BINARY, &type,
                     encrypted, &bytes) != ERROR_SUCCESS) {
        free(encrypted);
        return NULL;
    }
    input.pbData = encrypted;
    input.cbData = bytes;
    if (CryptUnprotectData(&input, NULL, NULL, NULL, NULL,
                           CRYPTPROTECT_UI_FORBIDDEN, &output) &&
        output.cbData >= sizeof(wchar_t) &&
        output.cbData % sizeof(wchar_t) == 0) {
        result = (wchar_t *)calloc(1, (size_t)output.cbData + sizeof(wchar_t));
        if (result) memcpy(result, output.pbData, output.cbData);
    }
    if (output.pbData) {
        SecureZeroMemory(output.pbData, output.cbData);
        LocalFree(output.pbData);
    }
    SecureZeroMemory(encrypted, bytes);
    free(encrypted);
    return result;
}

bool config_load(AppConfig *config) {
    HKEY key;
    if (!config) return false;
    config_free(config);
    if (RegOpenKeyExW(HKEY_CURRENT_USER, REGISTRY_PATH, 0, KEY_READ, &key) !=
        ERROR_SUCCESS) {
        config->prompt = tt_wcsdup(TT_DEFAULT_PROMPT);
        return false;
    }
    config->endpoint = read_registry_string(key, L"Endpoint");
    config->model = read_registry_string(key, L"Model");
    config->api_key = read_api_key(key);
    config->prompt = read_registry_string(key, L"Prompt");
    RegCloseKey(key);
    if (!config->prompt) config->prompt = tt_wcsdup(TT_DEFAULT_PROMPT);
    return config_is_complete(config);
}

bool config_save(const AppConfig *config) {
    HKEY key;
    DWORD disposition;
    DATA_BLOB input;
    DATA_BLOB output = {0};
    LONG status;
    bool ok = false;
    if (!config_is_complete(config)) return false;
    status = RegCreateKeyExW(HKEY_CURRENT_USER, REGISTRY_PATH, 0, NULL, 0,
                             KEY_WRITE, NULL, &key, &disposition);
    (void)disposition;
    if (status != ERROR_SUCCESS) return false;
    if (RegSetValueExW(key, L"Endpoint", 0, REG_SZ,
        (const BYTE *)config->endpoint,
        (DWORD)((wcslen(config->endpoint) + 1) * sizeof(wchar_t))) != ERROR_SUCCESS)
        goto done;
    if (RegSetValueExW(key, L"Model", 0, REG_SZ,
        (const BYTE *)config->model,
        (DWORD)((wcslen(config->model) + 1) * sizeof(wchar_t))) != ERROR_SUCCESS)
        goto done;
    if (RegSetValueExW(key, L"Prompt", 0, REG_SZ,
        (const BYTE *)config->prompt,
        (DWORD)((wcslen(config->prompt) + 1) * sizeof(wchar_t))) != ERROR_SUCCESS)
        goto done;
    input.pbData = (BYTE *)config->api_key;
    input.cbData = (DWORD)((wcslen(config->api_key) + 1) * sizeof(wchar_t));
    if (!CryptProtectData(&input, L"Tinta Translate API key", NULL, NULL, NULL,
                          CRYPTPROTECT_UI_FORBIDDEN, &output)) goto done;
    if (RegSetValueExW(key, L"ApiKey", 0, REG_BINARY, output.pbData,
                       output.cbData) != ERROR_SUCCESS) goto done;
    ok = true;
done:
    if (output.pbData) {
        SecureZeroMemory(output.pbData, output.cbData);
        LocalFree(output.pbData);
    }
    RegCloseKey(key);
    return ok;
}

bool config_is_complete(const AppConfig *config) {
    return config && config->endpoint && config->endpoint[0] &&
           config->model && config->model[0] &&
           config->api_key && config->api_key[0] &&
           config->prompt && config->prompt[0];
}

static INT_PTR CALLBACK settings_proc(HWND dialog, UINT message,
                                      WPARAM wparam, LPARAM lparam) {
    AppConfig *config = (AppConfig *)GetWindowLongPtrW(dialog, DWLP_USER);
    switch (message) {
        case WM_INITDIALOG:
            config = (AppConfig *)lparam;
            SetWindowLongPtrW(dialog, DWLP_USER, (LONG_PTR)config);
            SetDlgItemTextW(dialog, IDC_ENDPOINT,
                            config->endpoint ? config->endpoint : L"");
            SetDlgItemTextW(dialog, IDC_MODEL,
                            config->model ? config->model : L"");
            SetDlgItemTextW(dialog, IDC_APIKEY,
                            config->api_key ? config->api_key : L"");
            SetDlgItemTextW(dialog, IDC_PROMPT,
                            config->prompt ? config->prompt : TT_DEFAULT_PROMPT);
            return TRUE;
        case WM_COMMAND:
            switch (LOWORD(wparam)) {
                case IDC_SHOW_KEY:
                    SendDlgItemMessageW(dialog, IDC_APIKEY, EM_SETPASSWORDCHAR,
                        IsDlgButtonChecked(dialog, IDC_SHOW_KEY) == BST_CHECKED
                            ? 0 : (WPARAM)L'\x25cf', 0);
                    InvalidateRect(GetDlgItem(dialog, IDC_APIKEY), NULL, TRUE);
                    return TRUE;
                case IDC_RESET_PROMPT:
                    SetDlgItemTextW(dialog, IDC_PROMPT, TT_DEFAULT_PROMPT);
                    return TRUE;
                case IDOK: {
                    wchar_t *endpoint = tt_get_window_text(
                        GetDlgItem(dialog, IDC_ENDPOINT));
                    wchar_t *model = tt_get_window_text(
                        GetDlgItem(dialog, IDC_MODEL));
                    wchar_t *api_key = tt_get_window_text(
                        GetDlgItem(dialog, IDC_APIKEY));
                    wchar_t *prompt = tt_get_window_text(
                        GetDlgItem(dialog, IDC_PROMPT));
                    wchar_t *normalized;
                    if (!endpoint || !model || !api_key || !prompt) goto invalid;
                    tt_trim_wide_in_place(endpoint);
                    tt_trim_wide_in_place(model);
                    tt_trim_wide_in_place(api_key);
                    tt_trim_wide_in_place(prompt);
                    normalized = tt_normalize_endpoint(endpoint);
                    free(endpoint);
                    endpoint = normalized;
                    if (!endpoint || !endpoint[0] || !model[0] ||
                        !api_key[0] || !prompt[0]) goto invalid;
                    {
                        AppConfig candidate = {endpoint, model, api_key, prompt};
                        if (!config_save(&candidate)) {
                            MessageBoxW(dialog, L"Could not save settings.",
                                        L"Tinta Translate", MB_OK | MB_ICONERROR);
                            goto keep_values;
                        }
                    }
                    replace_string(&config->endpoint, endpoint);
                    replace_string(&config->model, model);
                    replace_secret(&config->api_key, api_key);
                    replace_string(&config->prompt, prompt);
                    EndDialog(dialog, IDOK);
                    return TRUE;
invalid:
                    MessageBoxW(dialog, L"All settings are required.",
                                L"Tinta Translate", MB_OK | MB_ICONWARNING);
keep_values:
                    free(endpoint);
                    free(model);
                    if (api_key) {
                        SecureZeroMemory(api_key,
                            (wcslen(api_key) + 1) * sizeof(wchar_t));
                    }
                    free(api_key);
                    free(prompt);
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

bool config_show_dialog(HWND owner, AppConfig *config) {
    return DialogBoxParamW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(IDD_SETTINGS),
                           owner, settings_proc, (LPARAM)config) == IDOK;
}

bool config_load_window_state(WINDOWPLACEMENT *placement,
                              int *left_width, int *input_height) {
    HKEY key;
    DWORD size;
    DWORD type;
    DWORD value;
    bool found = false;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, REGISTRY_PATH, 0, KEY_READ, &key) !=
        ERROR_SUCCESS) return false;
    if (placement) {
        size = sizeof(*placement);
        placement->length = sizeof(*placement);
        if (RegGetValueW(key, NULL, L"WindowPlacement", RRF_RT_REG_BINARY,
                         &type, placement, &size) == ERROR_SUCCESS &&
            size == sizeof(*placement)) found = true;
    }
    size = sizeof(value);
    if (left_width && RegGetValueW(key, NULL, L"LeftWidth", RRF_RT_REG_DWORD,
        &type, &value, &size) == ERROR_SUCCESS) *left_width = (int)value;
    size = sizeof(value);
    if (input_height && RegGetValueW(key, NULL, L"InputHeight", RRF_RT_REG_DWORD,
        &type, &value, &size) == ERROR_SUCCESS) *input_height = (int)value;
    RegCloseKey(key);
    return found;
}

void config_save_window_state(const WINDOWPLACEMENT *placement,
                              int left_width, int input_height) {
    HKEY key;
    DWORD disposition;
    DWORD value;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, REGISTRY_PATH, 0, NULL, 0,
                        KEY_WRITE, NULL, &key, &disposition) != ERROR_SUCCESS)
        return;
    (void)disposition;
    if (placement) RegSetValueExW(key, L"WindowPlacement", 0, REG_BINARY,
        (const BYTE *)placement, sizeof(*placement));
    value = (DWORD)left_width;
    RegSetValueExW(key, L"LeftWidth", 0, REG_DWORD,
                   (const BYTE *)&value, sizeof(value));
    value = (DWORD)input_height;
    RegSetValueExW(key, L"InputHeight", 0, REG_DWORD,
                   (const BYTE *)&value, sizeof(value));
    RegCloseKey(key);
}
