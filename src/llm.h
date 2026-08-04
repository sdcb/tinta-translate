#ifndef TINTA_TRANSLATE_LLM_H
#define TINTA_TRANSLATE_LLM_H

#include "config.h"
#include "stats.h"
#include "translation.h"

#include <stdbool.h>
#include <stddef.h>
#include <windows.h>
#include <winhttp.h>

#define WM_APP_LLM_CHUNK (WM_APP + 10)
#define WM_APP_LLM_DONE  (WM_APP + 11)

typedef struct LlmChunkMessage {
    enum LlmChunkKind {
        LLM_CHUNK_REASONING = 1,
        LLM_CHUNK_CONTENT = 2
    } kind;
    char *utf8;
    size_t length;
    double elapsed_ms;
} LlmChunkMessage;

typedef struct LlmDoneMessage {
    bool success;
    bool cancelled;
    wchar_t *error;
    char *full_utf8;
    TranslationStats stats;
} LlmDoneMessage;

typedef struct LlmClient {
    CRITICAL_SECTION lock;
    HANDLE thread;
    HANDLE cancel_event;
    HINTERNET request;
    volatile LONG running;
} LlmClient;

void llm_init(LlmClient *client);
void llm_destroy(LlmClient *client);
bool llm_start(LlmClient *client, HWND notify_window,
               const AppConfig *config, TranslationMode mode,
               const wchar_t *input);
void llm_cancel(LlmClient *client);
void llm_acknowledge(LlmClient *client);
bool llm_is_running(const LlmClient *client);

#endif
