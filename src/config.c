#include "config.h"

#include "cJSON.h"
#include "util.h"

#include <dpapi.h>
#include <shlobj.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <wincrypt.h>

static const wchar_t REGISTRY_PATH[] = L"Software\\Tinta\\Translate";

static void free_secret(wchar_t *value) {
    if (!value) return;
    SecureZeroMemory(value, (wcslen(value) + 1) * sizeof(wchar_t));
    free(value);
}

static void model_config_free(ModelConfig *model) {
    if (!model) return;
    free(model->id);
    free(model->reasoning_effort);
    memset(model, 0, sizeof(*model));
}

static void provider_free(ProviderConfig *provider) {
    size_t i;
    if (!provider) return;
    free(provider->id);
    free(provider->name);
    free(provider->endpoint);
    free_secret(provider->api_key);
    for (i = 0; i < provider->model_count; ++i) {
        model_config_free(&provider->models[i]);
    }
    free(provider->models);
    memset(provider, 0, sizeof(*provider));
}

static wchar_t *generate_provider_id(void) {
    static LONG sequence = 0;
    FILETIME ft;
    LARGE_INTEGER counter;
    DWORD pid = GetCurrentProcessId();
    LONG seq = InterlockedIncrement(&sequence);
    wchar_t *id = (wchar_t *)calloc(33, sizeof(wchar_t));
    if (!id) return NULL;
    GetSystemTimeAsFileTime(&ft);
    QueryPerformanceCounter(&counter);
    _snwprintf_s(id, 33, _TRUNCATE, L"%08lx%08lx%08lx%08lx",
                 (unsigned long)ft.dwHighDateTime,
                 (unsigned long)ft.dwLowDateTime,
                 (unsigned long)(counter.LowPart ^ pid),
                 (unsigned long)seq);
    return id;
}

static wchar_t *derive_provider_name(const wchar_t *endpoint) {
    const wchar_t *start;
    const wchar_t *end;
    size_t len;
    wchar_t *name;
    if (!endpoint || !endpoint[0]) return tt_wcsdup(L"Default");
    start = wcsstr(endpoint, L"://");
    start = start ? start + 3 : endpoint;
    end = start;
    while (*end && *end != L'/' && *end != L':' && *end != L'?') ++end;
    len = (size_t)(end - start);
    if (len == 0) return tt_wcsdup(L"Default");
    name = (wchar_t *)calloc(len + 1, sizeof(wchar_t));
    if (!name) return NULL;
    memcpy(name, start, len * sizeof(wchar_t));
    return name;
}

static bool get_default_config_path(wchar_t *buffer, size_t count) {
    PWSTR local = NULL;
    wchar_t directory[MAX_PATH * 4];
    if (!buffer || count == 0) return false;
    if (FAILED(SHGetKnownFolderPath(&FOLDERID_LocalAppData, KF_FLAG_CREATE,
                                    NULL, &local)) || !local) {
        return false;
    }
    _snwprintf_s(directory, _countof(directory), _TRUNCATE,
                 L"%s\\TintaTranslate", local);
    CoTaskMemFree(local);
    CreateDirectoryW(directory, NULL);
    _snwprintf_s(buffer, count, _TRUNCATE, L"%s\\providers.json", directory);
    return true;
}

static char *protect_api_key_base64(const wchar_t *api_key) {
    DATA_BLOB input;
    DATA_BLOB output = {0};
    DWORD b64_len = 0;
    char *b64 = NULL;
    if (!api_key || !api_key[0]) return NULL;
    input.pbData = (BYTE *)api_key;
    input.cbData = (DWORD)((wcslen(api_key) + 1) * sizeof(wchar_t));
    if (!CryptProtectData(&input, L"Tinta Translate API key", NULL, NULL, NULL,
                          CRYPTPROTECT_UI_FORBIDDEN, &output)) {
        return NULL;
    }
    if (CryptBinaryToStringA(output.pbData, output.cbData,
                             CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF,
                             NULL, &b64_len) && b64_len > 0) {
        b64 = (char *)calloc(b64_len, 1);
        if (b64 && !CryptBinaryToStringA(
                output.pbData, output.cbData,
                CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, b64, &b64_len)) {
            free(b64);
            b64 = NULL;
        }
    }
    if (output.pbData) {
        SecureZeroMemory(output.pbData, output.cbData);
        LocalFree(output.pbData);
    }
    return b64;
}

static wchar_t *unprotect_api_key_base64(const char *base64) {
    DWORD bin_len = 0;
    BYTE *encrypted = NULL;
    DATA_BLOB input;
    DATA_BLOB output = {0};
    wchar_t *result = NULL;
    if (!base64 || !base64[0]) return NULL;
    if (!CryptStringToBinaryA(base64, 0, CRYPT_STRING_BASE64,
                              NULL, &bin_len, NULL, NULL) || bin_len == 0) {
        return NULL;
    }
    encrypted = (BYTE *)malloc(bin_len);
    if (!encrypted) return NULL;
    if (!CryptStringToBinaryA(base64, 0, CRYPT_STRING_BASE64,
                              encrypted, &bin_len, NULL, NULL)) {
        free(encrypted);
        return NULL;
    }
    input.pbData = encrypted;
    input.cbData = bin_len;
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
    SecureZeroMemory(encrypted, bin_len);
    free(encrypted);
    return result;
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

static wchar_t *read_legacy_api_key(HKEY key) {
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

static bool migrate_legacy_registry(AppConfig *config) {
    HKEY key;
    wchar_t *endpoint = NULL;
    wchar_t *model = NULL;
    wchar_t *api_key = NULL;
    wchar_t *name = NULL;
    ProviderConfig *provider = NULL;
    bool ok = false;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, REGISTRY_PATH, 0, KEY_READ, &key) !=
        ERROR_SUCCESS) {
        return false;
    }
    endpoint = read_registry_string(key, L"Endpoint");
    model = read_registry_string(key, L"Model");
    api_key = read_legacy_api_key(key);
    RegCloseKey(key);
    if (endpoint && endpoint[0] && model && model[0] &&
        api_key && api_key[0]) {
        name = derive_provider_name(endpoint);
        provider = config_add_provider(config, name ? name : L"Default",
                                       endpoint, api_key);
        if (provider && provider_add_model(provider, model)) {
            config_set_active(config, provider->id, model);
            ok = true;
        }
    }
    free(name);
    free(endpoint);
    free(model);
    free_secret(api_key);
    return ok;
}

void config_init(AppConfig *config) {
    if (config) memset(config, 0, sizeof(*config));
}

void config_free(AppConfig *config) {
    size_t i;
    if (!config) return;
    for (i = 0; i < config->provider_count; ++i) {
        provider_free(&config->providers[i]);
    }
    free(config->providers);
    free(config->active_provider_id);
    free(config->active_model);
    memset(config, 0, sizeof(*config));
}

bool config_clone(const AppConfig *source, AppConfig *dest) {
    size_t i;
    size_t j;
    if (!source || !dest) return false;
    config_free(dest);
    if (source->active_provider_id) {
        dest->active_provider_id = tt_wcsdup(source->active_provider_id);
        if (!dest->active_provider_id) goto fail;
    }
    if (source->active_model) {
        dest->active_model = tt_wcsdup(source->active_model);
        if (!dest->active_model) goto fail;
    }
    if (source->provider_count > 0) {
        dest->providers = (ProviderConfig *)calloc(
            source->provider_count, sizeof(*dest->providers));
        if (!dest->providers) goto fail;
        dest->provider_count = source->provider_count;
        for (i = 0; i < source->provider_count; ++i) {
            const ProviderConfig *src = &source->providers[i];
            ProviderConfig *dst = &dest->providers[i];
            dst->id = tt_wcsdup(src->id ? src->id : L"");
            dst->name = tt_wcsdup(src->name ? src->name : L"");
            dst->endpoint = tt_wcsdup(src->endpoint ? src->endpoint : L"");
            dst->api_key = tt_wcsdup(src->api_key ? src->api_key : L"");
            if (!dst->id || !dst->name || !dst->endpoint || !dst->api_key)
                goto fail;
            if (src->model_count > 0) {
                dst->models = (ModelConfig *)calloc(src->model_count,
                                                    sizeof(*dst->models));
                if (!dst->models) goto fail;
                dst->model_count = src->model_count;
                for (j = 0; j < src->model_count; ++j) {
                    dst->models[j].id = tt_wcsdup(
                        src->models[j].id ? src->models[j].id : L"");
                    if (!dst->models[j].id) goto fail;
                    if (src->models[j].reasoning_effort &&
                        src->models[j].reasoning_effort[0]) {
                        dst->models[j].reasoning_effort =
                            tt_wcsdup(src->models[j].reasoning_effort);
                        if (!dst->models[j].reasoning_effort) goto fail;
                    }
                }
            }
        }
    }
    return true;
fail:
    config_free(dest);
    return false;
}

ProviderConfig *config_add_provider(AppConfig *config, const wchar_t *name,
                                    const wchar_t *endpoint,
                                    const wchar_t *api_key) {
    ProviderConfig *grown;
    ProviderConfig *provider;
    if (!config) return NULL;
    grown = (ProviderConfig *)realloc(
        config->providers, (config->provider_count + 1) * sizeof(*grown));
    if (!grown) return NULL;
    config->providers = grown;
    provider = &config->providers[config->provider_count];
    memset(provider, 0, sizeof(*provider));
    provider->id = generate_provider_id();
    provider->name = tt_wcsdup(name ? name : L"");
    provider->endpoint = tt_wcsdup(endpoint ? endpoint : L"");
    provider->api_key = tt_wcsdup(api_key ? api_key : L"");
    if (!provider->id || !provider->name || !provider->endpoint ||
        !provider->api_key) {
        provider_free(provider);
        return NULL;
    }
    ++config->provider_count;
    return provider;
}

bool config_remove_provider(AppConfig *config, size_t index) {
    if (!config || index >= config->provider_count) return false;
    provider_free(&config->providers[index]);
    if (index + 1 < config->provider_count) {
        memmove(&config->providers[index], &config->providers[index + 1],
                (config->provider_count - index - 1) *
                sizeof(*config->providers));
    }
    --config->provider_count;
    return true;
}

bool provider_has_model(const ProviderConfig *provider, const wchar_t *model) {
    size_t i;
    if (!provider || !model || !model[0]) return false;
    for (i = 0; i < provider->model_count; ++i) {
        if (provider->models[i].id &&
            _wcsicmp(provider->models[i].id, model) == 0) {
            return true;
        }
    }
    return false;
}

bool provider_add_model(ProviderConfig *provider, const wchar_t *model) {
    wchar_t *copy;
    ModelConfig *grown;
    if (!provider || !model) return false;
    copy = tt_wcsdup(model);
    if (!copy) return false;
    tt_trim_wide_in_place(copy);
    if (!copy[0]) {
        free(copy);
        return false;
    }
    if (provider_has_model(provider, copy)) {
        free(copy);
        return true;
    }
    grown = (ModelConfig *)realloc(
        provider->models, (provider->model_count + 1) * sizeof(*grown));
    if (!grown) {
        free(copy);
        return false;
    }
    provider->models = grown;
    memset(&provider->models[provider->model_count], 0,
           sizeof(provider->models[provider->model_count]));
    provider->models[provider->model_count++].id = copy;
    return true;
}

bool provider_remove_model(ProviderConfig *provider, size_t index) {
    if (!provider || index >= provider->model_count) return false;
    model_config_free(&provider->models[index]);
    if (index + 1 < provider->model_count) {
        memmove(&provider->models[index], &provider->models[index + 1],
                (provider->model_count - index - 1) *
                sizeof(*provider->models));
    }
    --provider->model_count;
    return true;
}

bool provider_set_model_reasoning_effort(ProviderConfig *provider,
                                         size_t index,
                                         const wchar_t *reasoning_effort) {
    wchar_t *copy = NULL;
    if (!provider || index >= provider->model_count) return false;
    if (reasoning_effort && reasoning_effort[0]) {
        copy = tt_wcsdup(reasoning_effort);
        if (!copy) return false;
        tt_trim_wide_in_place(copy);
        if (!copy[0]) {
            free(copy);
            copy = NULL;
        }
    }
    free(provider->models[index].reasoning_effort);
    provider->models[index].reasoning_effort = copy;
    return true;
}

bool provider_is_complete(const ProviderConfig *provider) {
    size_t i;
    if (!provider || !provider->endpoint || !provider->endpoint[0] ||
        !provider->api_key || !provider->api_key[0] ||
        provider->model_count == 0) {
        return false;
    }
    for (i = 0; i < provider->model_count; ++i) {
        if (provider->models[i].id && provider->models[i].id[0]) return true;
    }
    return false;
}

const wchar_t *provider_display_name(const ProviderConfig *provider) {
    if (!provider) return L"";
    if (provider->name && provider->name[0]) return provider->name;
    if (provider->endpoint && provider->endpoint[0]) return provider->endpoint;
    return L"Unnamed";
}

bool config_set_active(AppConfig *config, const wchar_t *provider_id,
                       const wchar_t *model) {
    wchar_t *pid = NULL;
    wchar_t *m = NULL;
    if (!config) return false;
    if (provider_id && provider_id[0]) {
        pid = tt_wcsdup(provider_id);
        if (!pid) return false;
    }
    if (model && model[0]) {
        m = tt_wcsdup(model);
        if (!m) {
            free(pid);
            return false;
        }
    }
    free(config->active_provider_id);
    free(config->active_model);
    config->active_provider_id = pid;
    config->active_model = m;
    return true;
}

bool config_get_active(const AppConfig *config, LlmEndpoint *out) {
    size_t i;
    size_t j;
    const ProviderConfig *selected = NULL;
    const ModelConfig *selected_model = NULL;
    if (!config) return false;
    if (config->active_provider_id && config->active_provider_id[0]) {
        for (i = 0; i < config->provider_count; ++i) {
            const ProviderConfig *p = &config->providers[i];
            if (p->id && wcscmp(p->id, config->active_provider_id) == 0 &&
                provider_is_complete(p)) {
                selected = p;
                break;
            }
        }
    }
    if (selected && config->active_model && config->active_model[0]) {
        for (j = 0; j < selected->model_count; ++j) {
            if (selected->models[j].id &&
                wcscmp(selected->models[j].id, config->active_model) == 0) {
                selected_model = &selected->models[j];
                break;
            }
        }
    }
    if (selected && !selected_model) {
        for (j = 0; j < selected->model_count; ++j) {
            if (selected->models[j].id && selected->models[j].id[0]) {
                selected_model = &selected->models[j];
                break;
            }
        }
    }
    if (!selected) {
        for (i = 0; i < config->provider_count; ++i) {
            const ProviderConfig *p = &config->providers[i];
            if (!provider_is_complete(p)) continue;
            for (j = 0; j < p->model_count; ++j) {
                if (p->models[j].id && p->models[j].id[0]) {
                    selected = p;
                    selected_model = &p->models[j];
                    break;
                }
            }
            if (selected) break;
        }
    }
    if (!selected || !selected_model || !selected_model->id) return false;
    if (out) {
        out->provider_name = provider_display_name(selected);
        out->endpoint = selected->endpoint;
        out->model = selected_model->id;
        out->api_key = selected->api_key;
        out->reasoning_effort = selected_model->reasoning_effort;
    }
    return true;
}

bool config_is_complete(const AppConfig *config) {
    return config_get_active(config, NULL);
}

static char *read_entire_file(const wchar_t *path, size_t *out_length) {
    FILE *file = NULL;
    long size;
    char *buffer;
    size_t read_bytes;
    if (_wfopen_s(&file, path, L"rb") != 0 || !file) return NULL;
    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        return NULL;
    }
    size = ftell(file);
    if (size < 0 || fseek(file, 0, SEEK_SET) != 0) {
        fclose(file);
        return NULL;
    }
    buffer = (char *)malloc((size_t)size + 1);
    if (!buffer) {
        fclose(file);
        return NULL;
    }
    read_bytes = size > 0 ? fread(buffer, 1, (size_t)size, file) : 0;
    fclose(file);
    buffer[read_bytes] = '\0';
    if (out_length) *out_length = read_bytes;
    return buffer;
}

bool config_load_file(AppConfig *config, const wchar_t *path) {
    char *json_text;
    size_t json_len = 0;
    cJSON *root = NULL;
    cJSON *providers = NULL;
    cJSON *active_pid = NULL;
    cJSON *active_model = NULL;
    cJSON *item = NULL;
    if (!config || !path || !path[0]) return false;
    config_free(config);
    json_text = read_entire_file(path, &json_len);
    if (!json_text) return false;
    root = cJSON_ParseWithLength(json_text, json_len);
    free(json_text);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return false;
    }
    active_pid = cJSON_GetObjectItemCaseSensitive(root, "active_provider_id");
    active_model = cJSON_GetObjectItemCaseSensitive(root, "active_model");
    if (cJSON_IsString(active_pid) && active_pid->valuestring) {
        config->active_provider_id = tt_wide_from_utf8(active_pid->valuestring);
    }
    if (cJSON_IsString(active_model) && active_model->valuestring) {
        config->active_model = tt_wide_from_utf8(active_model->valuestring);
    }
    providers = cJSON_GetObjectItemCaseSensitive(root, "providers");
    if (cJSON_IsArray(providers)) {
        cJSON_ArrayForEach(item, providers) {
            cJSON *id_json;
            cJSON *name_json;
            cJSON *endpoint_json;
            cJSON *key_json;
            cJSON *models_json;
            cJSON *model_item;
            wchar_t *id_w = NULL;
            wchar_t *name_w = NULL;
            wchar_t *endpoint_w = NULL;
            wchar_t *key_w = NULL;
            ProviderConfig *provider;
            if (!cJSON_IsObject(item)) continue;
            id_json = cJSON_GetObjectItemCaseSensitive(item, "id");
            name_json = cJSON_GetObjectItemCaseSensitive(item, "name");
            endpoint_json = cJSON_GetObjectItemCaseSensitive(item, "endpoint");
            key_json = cJSON_GetObjectItemCaseSensitive(item,
                                                        "protected_api_key");
            models_json = cJSON_GetObjectItemCaseSensitive(item, "models");
            if (cJSON_IsString(id_json) && id_json->valuestring &&
                id_json->valuestring[0]) {
                id_w = tt_wide_from_utf8(id_json->valuestring);
            }
            if (cJSON_IsString(name_json) && name_json->valuestring) {
                name_w = tt_wide_from_utf8(name_json->valuestring);
            }
            if (cJSON_IsString(endpoint_json) && endpoint_json->valuestring) {
                endpoint_w = tt_wide_from_utf8(endpoint_json->valuestring);
            }
            if (cJSON_IsString(key_json) && key_json->valuestring) {
                key_w = unprotect_api_key_base64(key_json->valuestring);
            }
            provider = config_add_provider(config, name_w, endpoint_w, key_w);
            if (provider && id_w) {
                free(provider->id);
                provider->id = id_w;
                id_w = NULL;
            }
            free(id_w);
            free(name_w);
            free(endpoint_w);
            free_secret(key_w);
            if (provider && cJSON_IsArray(models_json)) {
                cJSON_ArrayForEach(model_item, models_json) {
                    if (cJSON_IsString(model_item) &&
                        model_item->valuestring &&
                        model_item->valuestring[0]) {
                        wchar_t *m = tt_wide_from_utf8(model_item->valuestring);
                        if (m) {
                            provider_add_model(provider, m);
                            free(m);
                        }
                    } else if (cJSON_IsObject(model_item)) {
                        cJSON *mid = cJSON_GetObjectItemCaseSensitive(
                            model_item, "id");
                        cJSON *effort = cJSON_GetObjectItemCaseSensitive(
                            model_item, "reasoning_effort");
                        if (cJSON_IsString(mid) && mid->valuestring &&
                            mid->valuestring[0]) {
                            wchar_t *m = tt_wide_from_utf8(mid->valuestring);
                            wchar_t *e = (cJSON_IsString(effort) &&
                                          effort->valuestring &&
                                          effort->valuestring[0])
                                ? tt_wide_from_utf8(effort->valuestring) : NULL;
                            if (m) {
                                size_t before = provider->model_count;
                                if (provider_add_model(provider, m) && e &&
                                    provider->model_count > before) {
                                    provider_set_model_reasoning_effort(
                                        provider, provider->model_count - 1, e);
                                }
                                free(m);
                            }
                            free(e);
                        }
                    }
                }
            }
        }
    }
    cJSON_Delete(root);
    return config_is_complete(config);
}

bool config_save_file(const AppConfig *config, const wchar_t *path) {
    cJSON *root = NULL;
    cJSON *providers = NULL;
    char *json_text = NULL;
    wchar_t *temp_path = NULL;
    FILE *file = NULL;
    size_t i;
    size_t j;
    bool ok = false;
    if (!config || !path || !path[0]) return false;
    root = cJSON_CreateObject();
    providers = cJSON_CreateArray();
    if (!root || !providers) goto done;
    if (config->active_provider_id && config->active_provider_id[0]) {
        char *pid = tt_utf8_from_wide(config->active_provider_id);
        if (!pid || !cJSON_AddStringToObject(root, "active_provider_id", pid)) {
            free(pid);
            goto done;
        }
        free(pid);
    }
    if (config->active_model && config->active_model[0]) {
        char *m = tt_utf8_from_wide(config->active_model);
        if (!m || !cJSON_AddStringToObject(root, "active_model", m)) {
            free(m);
            goto done;
        }
        free(m);
    }
    for (i = 0; i < config->provider_count; ++i) {
        const ProviderConfig *p = &config->providers[i];
        cJSON *obj = cJSON_CreateObject();
        cJSON *models = cJSON_CreateArray();
        char *id_u = NULL;
        char *name_u = NULL;
        char *endpoint_u = NULL;
        char *key_b64 = NULL;
        bool added = false;
        if (!obj || !models) {
            cJSON_Delete(obj);
            cJSON_Delete(models);
            goto done;
        }
        id_u = tt_utf8_from_wide(p->id ? p->id : L"");
        name_u = tt_utf8_from_wide(p->name ? p->name : L"");
        endpoint_u = tt_utf8_from_wide(p->endpoint ? p->endpoint : L"");
        if (p->api_key && p->api_key[0]) {
            key_b64 = protect_api_key_base64(p->api_key);
            if (!key_b64) {
                free(id_u);
                free(name_u);
                free(endpoint_u);
                cJSON_Delete(obj);
                cJSON_Delete(models);
                goto done;
            }
        }
        added = id_u && name_u && endpoint_u &&
                cJSON_AddStringToObject(obj, "id", id_u) != NULL &&
                cJSON_AddStringToObject(obj, "name", name_u) != NULL &&
                cJSON_AddStringToObject(obj, "endpoint", endpoint_u) != NULL &&
                (!key_b64 || cJSON_AddStringToObject(
                    obj, "protected_api_key", key_b64) != NULL);
        free(id_u);
        free(name_u);
        free(endpoint_u);
        free(key_b64);
        if (!added) {
            cJSON_Delete(obj);
            cJSON_Delete(models);
            goto done;
        }
        for (j = 0; j < p->model_count; ++j) {
            char *model_u = tt_utf8_from_wide(p->models[j].id);
            cJSON *entry = NULL;
            if (!model_u) {
                cJSON_Delete(obj);
                cJSON_Delete(models);
                goto done;
            }
            if (p->models[j].reasoning_effort &&
                p->models[j].reasoning_effort[0]) {
                char *effort_u =
                    tt_utf8_from_wide(p->models[j].reasoning_effort);
                entry = cJSON_CreateObject();
                if (!effort_u || !entry ||
                    !cJSON_AddStringToObject(entry, "id", model_u) ||
                    !cJSON_AddStringToObject(
                        entry, "reasoning_effort", effort_u)) {
                    free(model_u);
                    free(effort_u);
                    cJSON_Delete(entry);
                    cJSON_Delete(obj);
                    cJSON_Delete(models);
                    goto done;
                }
                free(effort_u);
            } else {
                entry = cJSON_CreateString(model_u);
            }
            free(model_u);
            if (!entry) {
                cJSON_Delete(obj);
                cJSON_Delete(models);
                goto done;
            }
            cJSON_AddItemToArray(models, entry);
        }
        cJSON_AddItemToObject(obj, "models", models);
        cJSON_AddItemToArray(providers, obj);
    }
    cJSON_AddItemToObject(root, "providers", providers);
    providers = NULL;
    json_text = cJSON_Print(root);
    if (!json_text) goto done;
    {
        size_t temp_len = wcslen(path) + 8;
        temp_path = (wchar_t *)calloc(temp_len, sizeof(wchar_t));
        if (!temp_path) goto done;
        _snwprintf_s(temp_path, temp_len, _TRUNCATE, L"%s.tmp", path);
    }
    if (_wfopen_s(&file, temp_path, L"wb") != 0 || !file) goto done;
    {
        size_t len = strlen(json_text);
        if (fwrite(json_text, 1, len, file) != len) {
            fclose(file);
            file = NULL;
            DeleteFileW(temp_path);
            goto done;
        }
    }
    fclose(file);
    file = NULL;
    if (!MoveFileExW(temp_path, path, MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(temp_path);
        goto done;
    }
    ok = true;
done:
    if (file) fclose(file);
    free(temp_path);
    cJSON_free(json_text);
    cJSON_Delete(providers);
    cJSON_Delete(root);
    return ok;
}

bool config_load(AppConfig *config) {
    wchar_t path[MAX_PATH * 4];
    if (!config) return false;
    config_free(config);
    if (!get_default_config_path(path, _countof(path))) return false;
    if (GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES) {
        return config_load_file(config, path);
    }
    if (migrate_legacy_registry(config)) {
        config_save_file(config, path);
        return config_is_complete(config);
    }
    return false;
}

bool config_save(const AppConfig *config) {
    wchar_t path[MAX_PATH * 4];
    if (!config || !get_default_config_path(path, _countof(path))) return false;
    return config_save_file(config, path);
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
