#include "config.h"
#include "llm.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

typedef struct SmokeState {
    LlmClient client;
    size_t reasoning_bytes;
    size_t content_bytes;
    bool success;
    bool expect_cancel;
    bool cancel_sent;
    TranslationStats stats;
} SmokeState;

static LRESULT CALLBACK smoke_proc(HWND window, UINT message,
                                   WPARAM wparam, LPARAM lparam) {
    SmokeState *state = (SmokeState *)GetWindowLongPtrW(window, GWLP_USERDATA);
    (void)wparam;
    if (message == WM_NCCREATE) {
        CREATESTRUCTW *create = (CREATESTRUCTW *)lparam;
        state = (SmokeState *)create->lpCreateParams;
        SetWindowLongPtrW(window, GWLP_USERDATA, (LONG_PTR)state);
        return TRUE;
    }
    if (message == WM_APP_LLM_CHUNK) {
        LlmChunkMessage *chunk = (LlmChunkMessage *)lparam;
        if (chunk->kind == LLM_CHUNK_REASONING)
            state->reasoning_bytes += chunk->length;
        else if (chunk->kind == LLM_CHUNK_CONTENT)
            state->content_bytes += chunk->length;
        free(chunk->utf8);
        free(chunk);
        if (state->expect_cancel && !state->cancel_sent) {
            state->cancel_sent = true;
            llm_cancel(&state->client);
        }
        return 0;
    }
    if (message == WM_APP_LLM_DONE) {
        LlmDoneMessage *done = (LlmDoneMessage *)lparam;
        state->success = state->expect_cancel
            ? done->cancelled
            : done->success && done->full_utf8 &&
              done->full_utf8[0] && state->content_bytes > 0 &&
              done->stats.has_usage && done->stats.has_first_output &&
              done->stats.has_first_content && done->stats.has_finished;
        state->stats = done->stats;
        if (!state->success && done->error)
            fwprintf(stderr, L"%s\n", done->error);
        free(done->error);
        free(done->full_utf8);
        free(done);
        llm_acknowledge(&state->client);
        PostQuitMessage(state->success ? 0 : 1);
        return 0;
    }
    return DefWindowProcW(window, message, wparam, lparam);
}

int wmain(int argc, wchar_t **argv) {
    const wchar_t *url = _wgetenv(L"TT_TEST_URL");
    const wchar_t *model = _wgetenv(L"TT_TEST_MODEL");
    const wchar_t *key = _wgetenv(L"TT_TEST_API_KEY");
    WNDCLASSW window_class;
    SmokeState state;
    LlmEndpoint endpoint;
    HWND window;
    MSG message;
    if (!url || !model || !key || !url[0] || !model[0] || !key[0]) {
        fwprintf(stderr, L"Test environment is incomplete.\n");
        return 2;
    }
    memset(&state, 0, sizeof(state));
    state.expect_cancel = _wgetenv(L"TT_TEST_CANCEL") != NULL;
    llm_init(&state.client);
    memset(&endpoint, 0, sizeof(endpoint));
    endpoint.provider_name = L"Smoke";
    endpoint.endpoint = url;
    endpoint.model = model;
    endpoint.api_key = key;
    memset(&window_class, 0, sizeof(window_class));
    window_class.lpfnWndProc = smoke_proc;
    window_class.hInstance = GetModuleHandleW(NULL);
    window_class.lpszClassName = L"TintaTranslateSmokeWindow";
    if (!RegisterClassW(&window_class)) return 2;
    window = CreateWindowExW(0, window_class.lpszClassName, L"", 0,
        0, 0, 0, 0, HWND_MESSAGE, NULL, window_class.hInstance, &state);
    {
        const wchar_t *input = argc > 1 ? argv[1] : L"hello";
        TranslationMode mode = translation_detect_mode(input);
        if (!window || !llm_start(&state.client, window, &endpoint,
                                  mode, input)) {
            llm_destroy(&state.client);
            return 2;
        }
    }
    while (GetMessageW(&message, NULL, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    llm_destroy(&state.client);
    if (state.success) {
        printf("%s API smoke test passed (reasoning %zu, content %zu bytes)\n",
               state.expect_cancel ? "cancellation" : "streaming",
               state.reasoning_bytes, state.content_bytes);
        if (!state.expect_cancel) {
            printf("usage prompt=%llu completion=%llu cache_hit=%llu "
                   "cache_miss=%llu first=%.1fms content=%.1fms "
                   "finished=%.1fms\n",
                   (unsigned long long)state.stats.prompt_tokens,
                   (unsigned long long)state.stats.completion_tokens,
                   (unsigned long long)state.stats.prompt_cache_hit_tokens,
                   (unsigned long long)state.stats.prompt_cache_miss_tokens,
                   state.stats.first_output_ms,
                   state.stats.first_content_ms,
                   state.stats.finished_ms);
        }
    }
    return (int)message.wParam;
}
