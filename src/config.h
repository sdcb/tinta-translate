#ifndef TINTA_TRANSLATE_CONFIG_H
#define TINTA_TRANSLATE_CONFIG_H

#include <stdbool.h>
#include <stddef.h>
#include <windows.h>

typedef struct LlmEndpoint {
    const wchar_t *provider_name;
    const wchar_t *endpoint;
    const wchar_t *model;
    const wchar_t *api_key;
    const wchar_t *reasoning_effort;
} LlmEndpoint;

typedef struct ModelConfig {
    wchar_t *id;
    wchar_t *reasoning_effort;
} ModelConfig;

typedef struct ProviderConfig {
    wchar_t *id;
    wchar_t *name;
    wchar_t *endpoint;
    wchar_t *api_key;
    ModelConfig *models;
    size_t model_count;
} ProviderConfig;

typedef struct AppConfig {
    ProviderConfig *providers;
    size_t provider_count;
    wchar_t *active_provider_id;
    wchar_t *active_model;
} AppConfig;

void config_init(AppConfig *config);
void config_free(AppConfig *config);
bool config_clone(const AppConfig *source, AppConfig *dest);

bool config_load(AppConfig *config);
bool config_save(const AppConfig *config);
bool config_load_file(AppConfig *config, const wchar_t *path);
bool config_save_file(const AppConfig *config, const wchar_t *path);

bool config_get_active(const AppConfig *config, LlmEndpoint *out);
bool config_is_complete(const AppConfig *config);
bool config_set_active(AppConfig *config, const wchar_t *provider_id,
                       const wchar_t *model);

ProviderConfig *config_add_provider(AppConfig *config, const wchar_t *name,
                                    const wchar_t *endpoint,
                                    const wchar_t *api_key);
bool config_remove_provider(AppConfig *config, size_t index);
bool provider_add_model(ProviderConfig *provider, const wchar_t *model);
bool provider_remove_model(ProviderConfig *provider, size_t index);
bool provider_set_model_reasoning_effort(ProviderConfig *provider,
                                         size_t index,
                                         const wchar_t *reasoning_effort);
bool provider_has_model(const ProviderConfig *provider, const wchar_t *model);
bool provider_is_complete(const ProviderConfig *provider);
const wchar_t *provider_display_name(const ProviderConfig *provider);

bool config_load_window_state(WINDOWPLACEMENT *placement,
                              int *left_width, int *input_height);
void config_save_window_state(const WINDOWPLACEMENT *placement,
                              int left_width, int input_height);

#endif
