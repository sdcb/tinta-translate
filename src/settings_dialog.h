#ifndef TINTA_TRANSLATE_SETTINGS_DIALOG_H
#define TINTA_TRANSLATE_SETTINGS_DIALOG_H

#include "config.h"

#include <stdbool.h>
#include <windows.h>

bool settings_show_dialog(HWND owner, AppConfig *config);

#endif
