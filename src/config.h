#ifndef TINTA_TRANSLATE_CONFIG_H
#define TINTA_TRANSLATE_CONFIG_H

#include <stdbool.h>
#include <windows.h>

typedef struct AppConfig {
    wchar_t *endpoint;
    wchar_t *model;
    wchar_t *api_key;
    wchar_t *prompt;
} AppConfig;

extern const wchar_t TT_DEFAULT_PROMPT[];

void config_init(AppConfig *config);
void config_free(AppConfig *config);
bool config_load(AppConfig *config);
bool config_save(const AppConfig *config);
bool config_is_complete(const AppConfig *config);
bool config_show_dialog(HWND owner, AppConfig *config);

bool config_load_window_state(WINDOWPLACEMENT *placement,
                              int *left_width, int *input_height);
void config_save_window_state(const WINDOWPLACEMENT *placement,
                              int left_width, int input_height);

#endif
