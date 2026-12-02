#include "llm.h"

#include "cJSON.h"
#include "util.h"

#include <process.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

typedef struct WorkerArgs {
    LlmClient *client;
    HWND notify;
    wchar_t *endpoint;
    wchar_t *model;
    wchar_t *api_key;
    wchar_t *reasoning_effort;
    wchar_t *input;
    TranslationMode mode;
} WorkerArgs;

typedef struct ByteBuffer {
    char *data;
    size_t length;
    size_t capacity;
} ByteBuffer;

typedef struct SseState {
    HWND window;
    ByteBuffer *complete;
    LARGE_INTEGER frequency;
    LARGE_INTEGER started;
    TranslationStats stats;
    bool first_output_seen;
    bool content_started;
    bool done;
} SseState;

static double elapsed_ms(const SseState *state) {
    LARGE_INTEGER now;
    if (!state->started.QuadPart || !state->frequency.QuadPart) return 0.0;
    QueryPerformanceCounter(&now);
    return (double)(now.QuadPart - state->started.QuadPart) * 1000.0 /
           (double)state->frequency.QuadPart;
}

static bool buffer_append(ByteBuffer *buffer, const char *data, size_t length) {
    char *grown;
    size_t needed;
    size_t capacity;
    if (length == 0) return true;
    if (SIZE_MAX - buffer->length <= length) return false;
    needed = buffer->length + length + 1;
    if (needed > buffer->capacity) {
        capacity = buffer->capacity ? buffer->capacity * 2 : 4096;
        while (capacity < needed) {
            if (capacity > SIZE_MAX / 2) {
                capacity = needed;
                break;
            }
            capacity *= 2;
        }
        grown = (char *)realloc(buffer->data, capacity);
        if (!grown) return false;
        buffer->data = grown;
        buffer->capacity = capacity;
    }
    memcpy(buffer->data + buffer->length, data, length);
    buffer->length += length;
    buffer->data[buffer->length] = '\0';
    return true;
}

static void free_worker_args(WorkerArgs *args) {
    if (!args) return;
    free(args->endpoint);
    free(args->model);
    if (args->api_key) {
        SecureZeroMemory(args->api_key,
            (wcslen(args->api_key) + 1) * sizeof(wchar_t));
    }
    free(args->api_key);
    free(args->reasoning_effort);
    free(args->input);
    free(args);
}

static wchar_t *error_message(const wchar_t *prefix, DWORD error) {
    wchar_t detail[256];
    wchar_t *result;
    size_t count;
    tt_format_system_error(error, detail, _countof(detail));
    count = wcslen(prefix) + wcslen(detail) + 4;
    result = (wchar_t *)calloc(count, sizeof(wchar_t));
    if (result) _snwprintf_s(result, count, _TRUNCATE, L"%s: %s", prefix, detail);
    return result;
}

static char *build_request_json(const WorkerArgs *args) {
    cJSON *root = NULL;
    cJSON *messages = NULL;
    cJSON *system = NULL;
    cJSON *user = NULL;
    cJSON *stream_options = NULL;
    char *model = NULL;
    char *effort = NULL;
    char *prompt = NULL;
    char *input = NULL;
    wchar_t *prompt_wide = NULL;
    char *result = NULL;
    model = tt_utf8_from_wide(args->model);
    if (args->reasoning_effort && args->reasoning_effort[0]) {
        effort = tt_utf8_from_wide(args->reasoning_effort);
        if (!effort) goto done;
    }
    prompt_wide = translation_build_system_prompt(args->mode);
    prompt = tt_utf8_from_wide(prompt_wide);
    input = tt_utf8_from_wide(args->input);
    if (!model || !prompt || !input) goto done;
    root = cJSON_CreateObject();
    messages = cJSON_CreateArray();
    system = cJSON_CreateObject();
    user = cJSON_CreateObject();
    stream_options = cJSON_CreateObject();
    if (!root || !messages || !system || !user || !stream_options) goto done;
    if (!cJSON_AddStringToObject(root, "model", model) ||
        (effort && !cJSON_AddStringToObject(root, "reasoning_effort", effort)) ||
        !cJSON_AddBoolToObject(root, "stream", 1) ||
        !cJSON_AddBoolToObject(stream_options, "include_usage", 1) ||
        !cJSON_AddStringToObject(system, "role", "system") ||
        !cJSON_AddStringToObject(system, "content", prompt) ||
        !cJSON_AddStringToObject(user, "role", "user") ||
        !cJSON_AddStringToObject(user, "content", input)) goto done;
    cJSON_AddItemToArray(messages, system);
    system = NULL;
    cJSON_AddItemToArray(messages, user);
    user = NULL;
    cJSON_AddItemToObject(root, "messages", messages);
    messages = NULL;
    cJSON_AddItemToObject(root, "stream_options", stream_options);
    stream_options = NULL;
    result = cJSON_PrintUnformatted(root);
done:
    cJSON_Delete(system);
    cJSON_Delete(user);
    cJSON_Delete(messages);
    cJSON_Delete(stream_options);
    cJSON_Delete(root);
    free(model);
    free(effort);
    free(prompt);
    free(input);
    free(prompt_wide);
    return result;
}

static bool post_delta(HWND window, enum LlmChunkKind kind,
                       const char *value, size_t length, double time_ms) {
    LlmChunkMessage *message;
    if (length == 0) return true;
    message = (LlmChunkMessage *)calloc(1, sizeof(*message));
    if (!message) return false;
    message->utf8 = (char *)malloc(length);
    if (!message->utf8) {
        free(message);
        return false;
    }
    memcpy(message->utf8, value, length);
    message->kind = kind;
    message->length = length;
    message->elapsed_ms = time_ms;
    if (!PostMessageW(window, WM_APP_LLM_CHUNK, 0, (LPARAM)message)) {
        free(message->utf8);
        free(message);
        return false;
    }
    return true;
}

static uint64_t json_uint64(const cJSON *object, const char *name) {
    cJSON *item = cJSON_GetObjectItemCaseSensitive(object, name);
    if (!cJSON_IsNumber(item) || item->valuedouble < 0.0) return 0;
    return (uint64_t)item->valuedouble;
}

static void parse_usage(const cJSON *root, TranslationStats *stats) {
    cJSON *usage = cJSON_GetObjectItemCaseSensitive(root, "usage");
    cJSON *details;
    cJSON *reasoning;
    if (!cJSON_IsObject(usage)) return;
    stats->has_usage = true;
    stats->prompt_tokens = json_uint64(usage, "prompt_tokens");
    stats->completion_tokens = json_uint64(usage, "completion_tokens");
    stats->prompt_cache_hit_tokens =
        json_uint64(usage, "prompt_cache_hit_tokens");
    stats->prompt_cache_miss_tokens =
        json_uint64(usage, "prompt_cache_miss_tokens");
    reasoning = cJSON_GetObjectItemCaseSensitive(usage, "reasoning_tokens");
    if (!cJSON_IsNumber(reasoning)) {
        details = cJSON_GetObjectItemCaseSensitive(
            usage, "completion_tokens_details");
        reasoning = cJSON_IsObject(details)
            ? cJSON_GetObjectItemCaseSensitive(details, "reasoning_tokens")
            : NULL;
    }
    if (cJSON_IsNumber(reasoning) && reasoning->valuedouble >= 0.0) {
        stats->has_reasoning_tokens = true;
        stats->reasoning_tokens = (uint64_t)reasoning->valuedouble;
    }
}

static bool post_sse_text(SseState *state, enum LlmChunkKind kind,
                          const cJSON *item) {
    size_t text_length;
    double time_ms;
    if (!cJSON_IsString(item) || !item->valuestring ||
        !item->valuestring[0]) return true;
    if (kind == LLM_CHUNK_REASONING && state->content_started) return true;
    time_ms = elapsed_ms(state);
    if (!state->first_output_seen) {
        state->first_output_seen = true;
        state->stats.has_first_output = true;
        state->stats.first_output_ms = time_ms;
    }
    if (kind == LLM_CHUNK_CONTENT && !state->content_started) {
        state->content_started = true;
        state->stats.has_first_content = true;
        state->stats.first_content_ms = time_ms;
    }
    text_length = strlen(item->valuestring);
    if (kind == LLM_CHUNK_CONTENT &&
        !buffer_append(state->complete, item->valuestring, text_length))
        return false;
    return post_delta(state->window, kind, item->valuestring,
                      text_length, time_ms);
}

static cJSON *json_nonempty_string(const cJSON *object, const char *name) {
    cJSON *item = cJSON_GetObjectItemCaseSensitive(object, name);
    return cJSON_IsString(item) && item->valuestring && item->valuestring[0]
        ? item
        : NULL;
}

static bool process_sse_data(const char *data, size_t length,
                             SseState *state) {
    cJSON *root;
    cJSON *choices;
    cJSON *choice;
    cJSON *delta;
    cJSON *content;
    cJSON *reasoning;
    while (length > 0 && (*data == ' ' || *data == '\t')) {
        ++data;
        --length;
    }
    if (length == 6 && memcmp(data, "[DONE]", 6) == 0) {
        state->done = true;
        return true;
    }
    root = cJSON_ParseWithLength(data, length);
    if (!root) return false;
    parse_usage(root, &state->stats);
    choices = cJSON_GetObjectItemCaseSensitive(root, "choices");
    choice = cJSON_IsArray(choices) ? cJSON_GetArrayItem(choices, 0) : NULL;
    delta = choice ? cJSON_GetObjectItemCaseSensitive(choice, "delta") : NULL;
    reasoning = delta ? json_nonempty_string(delta, "reasoning_content") : NULL;
    if (!reasoning && delta)
        reasoning = json_nonempty_string(delta, "reasoning");
    content = delta ? cJSON_GetObjectItemCaseSensitive(delta, "content") : NULL;
    if (!post_sse_text(state, LLM_CHUNK_REASONING, reasoning) ||
        !post_sse_text(state, LLM_CHUNK_CONTENT, content)) {
        cJSON_Delete(root);
        return false;
    }
    cJSON_Delete(root);
    return true;
}

static bool consume_sse(ByteBuffer *pending, SseState *state) {
    size_t start = 0;
    size_t i;
    for (i = 0; i < pending->length; ++i) {
        if (pending->data[i] == '\n') {
            size_t length = i - start;
            const char *line = pending->data + start;
            if (length > 0 && line[length - 1] == '\r') --length;
            if (length >= 5 && memcmp(line, "data:", 5) == 0) {
                if (!process_sse_data(line + 5, length - 5, state)) return false;
            }
            start = i + 1;
            if (state->done) break;
        }
    }
    if (start > 0) {
        memmove(pending->data, pending->data + start, pending->length - start);
        pending->length -= start;
        pending->data[pending->length] = '\0';
    }
    return true;
}

static wchar_t *http_error_from_body(DWORD status, const ByteBuffer *body) {
    wchar_t *message = NULL;
    cJSON *root = NULL;
    if (body->data && body->length) {
        root = cJSON_ParseWithLength(body->data, body->length);
        if (root) {
            cJSON *error = cJSON_GetObjectItemCaseSensitive(root, "error");
            cJSON *item = error
                ? cJSON_GetObjectItemCaseSensitive(error, "message") : NULL;
            if (cJSON_IsString(item)) message = tt_wide_from_utf8(item->valuestring);
        }
    }
    if (!message) {
        message = (wchar_t *)calloc(96, sizeof(wchar_t));
        if (message) _snwprintf_s(message, 96, _TRUNCATE,
                                   L"HTTP request failed with status %lu.", status);
    }
    cJSON_Delete(root);
    return message;
}

static bool read_all(HINTERNET request, ByteBuffer *body, HANDLE cancel_event) {
    for (;;) {
        DWORD available = 0;
        DWORD read = 0;
        char *temporary;
        if (WaitForSingleObject(cancel_event, 0) == WAIT_OBJECT_0) return false;
        if (!WinHttpQueryDataAvailable(request, &available)) return false;
        if (available == 0) return true;
        temporary = (char *)malloc(available);
        if (!temporary) return false;
        if (!WinHttpReadData(request, temporary, available, &read)) {
            free(temporary);
            return false;
        }
        if (!buffer_append(body, temporary, read)) {
            free(temporary);
            return false;
        }
        free(temporary);
    }
}

static void set_active_request(LlmClient *client, HINTERNET request) {
    EnterCriticalSection(&client->lock);
    client->request = request;
    LeaveCriticalSection(&client->lock);
}

static void close_active_request(LlmClient *client, HINTERNET request) {
    EnterCriticalSection(&client->lock);
    if (client->request == request) {
        client->request = NULL;
        WinHttpCloseHandle(request);
    }
    LeaveCriticalSection(&client->lock);
}

static unsigned __stdcall worker_main(void *parameter) {
    WorkerArgs *args = (WorkerArgs *)parameter;
    LlmClient *client = args->client;
    HINTERNET session = NULL;
    HINTERNET connection = NULL;
    HINTERNET request = NULL;
    URL_COMPONENTS parts;
    wchar_t *path = NULL;
    wchar_t *authorization = NULL;
    char *json = NULL;
    ByteBuffer pending = {0};
    ByteBuffer complete = {0};
    ByteBuffer error_body = {0};
    SseState sse;
    LlmDoneMessage *done_message = NULL;
    wchar_t *error = NULL;
    bool stream_done = false;
    bool success = false;
    bool cancelled = false;
    DWORD status = 0;
    DWORD status_size = sizeof(status);

    memset(&sse, 0, sizeof(sse));
    sse.window = args->notify;
    sse.complete = &complete;
    QueryPerformanceFrequency(&sse.frequency);
    memset(&parts, 0, sizeof(parts));
    parts.dwStructSize = sizeof(parts);
    parts.dwSchemeLength = (DWORD)-1;
    parts.dwHostNameLength = (DWORD)-1;
    parts.dwUrlPathLength = (DWORD)-1;
    parts.dwExtraInfoLength = (DWORD)-1;
    if (!WinHttpCrackUrl(args->endpoint, 0, 0, &parts)) {
        error = error_message(L"Invalid endpoint", GetLastError());
        goto done;
    }
    {
        size_t path_length = parts.dwUrlPathLength + parts.dwExtraInfoLength;
        path = (wchar_t *)calloc(path_length + 1, sizeof(wchar_t));
        if (!path) goto memory_error;
        if (parts.dwUrlPathLength)
            memcpy(path, parts.lpszUrlPath,
                   parts.dwUrlPathLength * sizeof(wchar_t));
        if (parts.dwExtraInfoLength)
            memcpy(path + parts.dwUrlPathLength, parts.lpszExtraInfo,
                   parts.dwExtraInfoLength * sizeof(wchar_t));
        if (!path[0]) wcscpy_s(path, path_length + 1, L"/");
    }
    session = WinHttpOpen(L"Tinta Translate/1.0",
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) {
        error = error_message(L"Could not initialize HTTP", GetLastError());
        goto done;
    }
    WinHttpSetTimeouts(session, 15000, 15000, 30000, 120000);
    {
        wchar_t *host = (wchar_t *)calloc(parts.dwHostNameLength + 1,
                                          sizeof(wchar_t));
        if (!host) goto memory_error;
        memcpy(host, parts.lpszHostName,
               parts.dwHostNameLength * sizeof(wchar_t));
        connection = WinHttpConnect(session, host, parts.nPort, 0);
        free(host);
    }
    if (!connection) {
        error = error_message(L"Could not connect", GetLastError());
        goto done;
    }
    request = WinHttpOpenRequest(connection, L"POST", path, NULL,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
        parts.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0);
    if (!request) {
        error = error_message(L"Could not create request", GetLastError());
        goto done;
    }
    set_active_request(client, request);
    {
        size_t count = wcslen(args->api_key) + 32;
        authorization = (wchar_t *)calloc(count, sizeof(wchar_t));
        if (!authorization) goto memory_error;
        _snwprintf_s(authorization, count, _TRUNCATE,
                     L"Authorization: Bearer %s", args->api_key);
    }
    json = build_request_json(args);
    if (!json || strlen(json) > MAXDWORD) goto memory_error;
    QueryPerformanceCounter(&sse.started);
    if (!WinHttpAddRequestHeaders(request, authorization, (DWORD)-1L,
                                   WINHTTP_ADDREQ_FLAG_ADD |
                                   WINHTTP_ADDREQ_FLAG_REPLACE) ||
        !WinHttpAddRequestHeaders(request, L"Content-Type: application/json",
                                   (DWORD)-1L, WINHTTP_ADDREQ_FLAG_ADD |
                                   WINHTTP_ADDREQ_FLAG_REPLACE) ||
        !WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                            json, (DWORD)strlen(json), (DWORD)strlen(json), 0) ||
        !WinHttpReceiveResponse(request, NULL)) {
        if (WaitForSingleObject(client->cancel_event, 0) == WAIT_OBJECT_0)
            cancelled = true;
        else
            error = error_message(L"Request failed", GetLastError());
        goto done;
    }
    if (!WinHttpQueryHeaders(request,
        WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
        WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_size,
        WINHTTP_NO_HEADER_INDEX)) {
        error = error_message(L"Could not read HTTP status", GetLastError());
        goto done;
    }
    if (status < 200 || status >= 300) {
        read_all(request, &error_body, client->cancel_event);
        error = http_error_from_body(status, &error_body);
        goto done;
    }
    while (!stream_done) {
        DWORD available = 0;
        DWORD read = 0;
        char *temporary;
        if (WaitForSingleObject(client->cancel_event, 0) == WAIT_OBJECT_0) {
            cancelled = true;
            break;
        }
        if (!WinHttpQueryDataAvailable(request, &available)) {
            if (WaitForSingleObject(client->cancel_event, 0) == WAIT_OBJECT_0)
                cancelled = true;
            else
                error = error_message(L"Stream read failed", GetLastError());
            break;
        }
        if (available == 0) break;
        temporary = (char *)malloc(available);
        if (!temporary) goto memory_error;
        if (!WinHttpReadData(request, temporary, available, &read)) {
            free(temporary);
            if (WaitForSingleObject(client->cancel_event, 0) == WAIT_OBJECT_0)
                cancelled = true;
            else
                error = error_message(L"Stream read failed", GetLastError());
            break;
        }
        if (!buffer_append(&pending, temporary, read) ||
            !consume_sse(&pending, &sse)) {
            free(temporary);
            error = tt_wcsdup(L"Invalid or unsupported SSE response.");
            break;
        }
        stream_done = sse.done;
        free(temporary);
    }
    if (!cancelled && !error) {
        if (!stream_done) error = tt_wcsdup(L"The stream ended before [DONE].");
        else if (!sse.content_started || complete.length == 0)
            error = tt_wcsdup(L"The response did not contain final content.");
        else success = true;
    }
    goto done;
memory_error:
    error = tt_wcsdup(L"Not enough memory to complete the request.");
done:
    if (sse.started.QuadPart) {
        sse.stats.has_finished = true;
        sse.stats.finished_ms = elapsed_ms(&sse);
    }
    if (request) close_active_request(client, request);
    if (connection) WinHttpCloseHandle(connection);
    if (session) WinHttpCloseHandle(session);
    done_message = (LlmDoneMessage *)calloc(1, sizeof(*done_message));
    if (done_message) {
        done_message->success = success;
        done_message->cancelled = cancelled;
        done_message->error = error;
        error = NULL;
        done_message->full_utf8 = complete.data;
        done_message->stats = sse.stats;
        complete.data = NULL;
    }
    free(error);
    free(path);
    if (authorization) {
        SecureZeroMemory(authorization,
            (wcslen(authorization) + 1) * sizeof(wchar_t));
    }
    free(authorization);
    cJSON_free(json);
    free(pending.data);
    free(complete.data);
    free(error_body.data);
    {
        HWND notify = args->notify;
        free_worker_args(args);
        InterlockedExchange(&client->running, 0);
        if (done_message && !PostMessageW(notify, WM_APP_LLM_DONE, 0,
                                           (LPARAM)done_message)) {
            free(done_message->error);
            free(done_message->full_utf8);
            free(done_message);
        }
    }
    return 0;
}

void llm_init(LlmClient *client) {
    memset(client, 0, sizeof(*client));
    InitializeCriticalSection(&client->lock);
}

void llm_destroy(LlmClient *client) {
    if (!client) return;
    llm_cancel(client);
    if (client->thread) {
        WaitForSingleObject(client->thread, INFINITE);
        CloseHandle(client->thread);
    }
    if (client->cancel_event) CloseHandle(client->cancel_event);
    DeleteCriticalSection(&client->lock);
    memset(client, 0, sizeof(*client));
}

bool llm_start(LlmClient *client, HWND notify_window,
               const LlmEndpoint *endpoint, TranslationMode mode,
               const wchar_t *input) {
    WorkerArgs *args;
    uintptr_t thread;
    if (!client || !notify_window || !endpoint ||
        !endpoint->endpoint || !endpoint->endpoint[0] ||
        !endpoint->model || !endpoint->model[0] ||
        !endpoint->api_key || !endpoint->api_key[0] ||
        !input || !input[0]) return false;
    if (InterlockedCompareExchange(&client->running, 0, 0) != 0) return false;
    llm_acknowledge(client);
    if (InterlockedCompareExchange(&client->running, 1, 0) != 0) return false;
    client->cancel_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!client->cancel_event) {
        InterlockedExchange(&client->running, 0);
        return false;
    }
    args = (WorkerArgs *)calloc(1, sizeof(*args));
    if (!args) goto failed;
    args->client = client;
    args->notify = notify_window;
    args->endpoint = tt_normalize_endpoint(endpoint->endpoint);
    args->model = tt_wcsdup(endpoint->model);
    args->api_key = tt_wcsdup(endpoint->api_key);
    if (endpoint->reasoning_effort && endpoint->reasoning_effort[0]) {
        args->reasoning_effort = tt_wcsdup(endpoint->reasoning_effort);
        if (!args->reasoning_effort) {
            free_worker_args(args);
            goto failed;
        }
    }
    args->input = tt_wcsdup(input);
    args->mode = mode;
    if (!args->endpoint || !args->model || !args->api_key || !args->input) {
        free_worker_args(args);
        goto failed;
    }
    thread = _beginthreadex(NULL, 0, worker_main, args, 0, NULL);
    if (!thread) {
        free_worker_args(args);
        goto failed;
    }
    client->thread = (HANDLE)thread;
    return true;
failed:
    CloseHandle(client->cancel_event);
    client->cancel_event = NULL;
    InterlockedExchange(&client->running, 0);
    return false;
}

typedef struct ModelsWorkerArgs {
    LlmClient *client;
    HWND notify;
    wchar_t *endpoint;
    wchar_t *api_key;
} ModelsWorkerArgs;

static void free_models_worker_args(ModelsWorkerArgs *args) {
    if (!args) return;
    free(args->endpoint);
    if (args->api_key) {
        SecureZeroMemory(args->api_key,
                         (wcslen(args->api_key) + 1) * sizeof(wchar_t));
    }
    free(args->api_key);
    free(args);
}

static int compare_wide_strings(const void *a, const void *b) {
    const wchar_t *lhs = *(const wchar_t *const *)a;
    const wchar_t *rhs = *(const wchar_t *const *)b;
    return _wcsicmp(lhs, rhs);
}

void llm_models_message_free(LlmModelsMessage *message) {
    size_t i;
    if (!message) return;
    free(message->error);
    for (i = 0; i < message->model_count; ++i) free(message->models[i]);
    free(message->models);
    free(message);
}

static unsigned __stdcall models_worker_main(void *parameter) {
    ModelsWorkerArgs *args = (ModelsWorkerArgs *)parameter;
    LlmClient *client = args->client;
    HINTERNET session = NULL;
    HINTERNET connection = NULL;
    HINTERNET request = NULL;
    URL_COMPONENTS parts;
    wchar_t *path = NULL;
    wchar_t *authorization = NULL;
    ByteBuffer body = {0};
    LlmModelsMessage *done_message = NULL;
    wchar_t *error = NULL;
    wchar_t **models = NULL;
    size_t model_count = 0;
    bool success = false;
    bool cancelled = false;
    DWORD status = 0;
    DWORD status_size = sizeof(status);

    memset(&parts, 0, sizeof(parts));
    parts.dwStructSize = sizeof(parts);
    parts.dwSchemeLength = (DWORD)-1;
    parts.dwHostNameLength = (DWORD)-1;
    parts.dwUrlPathLength = (DWORD)-1;
    parts.dwExtraInfoLength = (DWORD)-1;
    if (!WinHttpCrackUrl(args->endpoint, 0, 0, &parts)) {
        error = error_message(L"Invalid endpoint", GetLastError());
        goto done;
    }
    {
        size_t path_length = parts.dwUrlPathLength + parts.dwExtraInfoLength;
        path = (wchar_t *)calloc(path_length + 1, sizeof(wchar_t));
        if (!path) goto memory_error;
        if (parts.dwUrlPathLength)
            memcpy(path, parts.lpszUrlPath,
                   parts.dwUrlPathLength * sizeof(wchar_t));
        if (parts.dwExtraInfoLength)
            memcpy(path + parts.dwUrlPathLength, parts.lpszExtraInfo,
                   parts.dwExtraInfoLength * sizeof(wchar_t));
        if (!path[0]) wcscpy_s(path, path_length + 1, L"/");
    }
    session = WinHttpOpen(L"Tinta Translate/1.0",
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) {
        error = error_message(L"Could not initialize HTTP", GetLastError());
        goto done;
    }
    WinHttpSetTimeouts(session, 15000, 15000, 30000, 30000);
    {
        wchar_t *host = (wchar_t *)calloc(parts.dwHostNameLength + 1,
                                          sizeof(wchar_t));
        if (!host) goto memory_error;
        memcpy(host, parts.lpszHostName,
               parts.dwHostNameLength * sizeof(wchar_t));
        connection = WinHttpConnect(session, host, parts.nPort, 0);
        free(host);
    }
    if (!connection) {
        error = error_message(L"Could not connect", GetLastError());
        goto done;
    }
    request = WinHttpOpenRequest(connection, L"GET", path, NULL,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
        parts.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0);
    if (!request) {
        error = error_message(L"Could not create request", GetLastError());
        goto done;
    }
    set_active_request(client, request);
    if (args->api_key && args->api_key[0]) {
        size_t count = wcslen(args->api_key) + 32;
        authorization = (wchar_t *)calloc(count, sizeof(wchar_t));
        if (!authorization) goto memory_error;
        _snwprintf_s(authorization, count, _TRUNCATE,
                     L"Authorization: Bearer %s", args->api_key);
        if (!WinHttpAddRequestHeaders(request, authorization, (DWORD)-1L,
                                      WINHTTP_ADDREQ_FLAG_ADD |
                                      WINHTTP_ADDREQ_FLAG_REPLACE)) {
            error = error_message(L"Could not add auth header", GetLastError());
            goto done;
        }
    }
    if (!WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                            WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(request, NULL)) {
        if (WaitForSingleObject(client->cancel_event, 0) == WAIT_OBJECT_0)
            cancelled = true;
        else
            error = error_message(L"Request failed", GetLastError());
        goto done;
    }
    if (!WinHttpQueryHeaders(request,
        WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
        WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_size,
        WINHTTP_NO_HEADER_INDEX)) {
        error = error_message(L"Could not read HTTP status", GetLastError());
        goto done;
    }
    if (!read_all(request, &body, client->cancel_event)) {
        if (WaitForSingleObject(client->cancel_event, 0) == WAIT_OBJECT_0)
            cancelled = true;
        else
            error = error_message(L"Could not read response", GetLastError());
        goto done;
    }
    if (status < 200 || status >= 300) {
        error = http_error_from_body(status, &body);
        goto done;
    }
    {
        cJSON *root = body.data ? cJSON_ParseWithLength(body.data, body.length)
                                : NULL;
        cJSON *data = root ? cJSON_GetObjectItemCaseSensitive(root, "data")
                           : NULL;
        cJSON *item = NULL;
        size_t capacity = 0;
        if (!cJSON_IsArray(data)) {
            cJSON_Delete(root);
            error = tt_wcsdup(L"Invalid /models response (missing data array).");
            goto done;
        }
        cJSON_ArrayForEach(item, data) {
            cJSON *id_json = cJSON_IsObject(item)
                ? cJSON_GetObjectItemCaseSensitive(item, "id") : NULL;
            wchar_t *id_w;
            bool duplicate = false;
            size_t i;
            if (!cJSON_IsString(id_json) || !id_json->valuestring ||
                !id_json->valuestring[0]) continue;
            id_w = tt_wide_from_utf8(id_json->valuestring);
            if (!id_w) continue;
            tt_trim_wide_in_place(id_w);
            if (!id_w[0]) {
                free(id_w);
                continue;
            }
            for (i = 0; i < model_count; ++i) {
                if (_wcsicmp(models[i], id_w) == 0) {
                    duplicate = true;
                    break;
                }
            }
            if (duplicate) {
                free(id_w);
                continue;
            }
            if (model_count >= capacity) {
                size_t next = capacity ? capacity * 2 : 32;
                wchar_t **grown = (wchar_t **)realloc(
                    models, next * sizeof(*grown));
                if (!grown) {
                    free(id_w);
                    cJSON_Delete(root);
                    goto memory_error;
                }
                models = grown;
                capacity = next;
            }
            models[model_count++] = id_w;
        }
        cJSON_Delete(root);
        if (model_count > 1) {
            qsort(models, model_count, sizeof(*models), compare_wide_strings);
        }
        success = true;
    }
    goto done;
memory_error:
    error = tt_wcsdup(L"Not enough memory to fetch models.");
done:
    if (request) close_active_request(client, request);
    if (connection) WinHttpCloseHandle(connection);
    if (session) WinHttpCloseHandle(session);
    done_message = (LlmModelsMessage *)calloc(1, sizeof(*done_message));
    if (done_message) {
        done_message->success = success;
        done_message->cancelled = cancelled;
        done_message->error = error;
        error = NULL;
        done_message->models = models;
        done_message->model_count = model_count;
        models = NULL;
        model_count = 0;
    }
    {
        size_t i;
        for (i = 0; i < model_count; ++i) free(models[i]);
        free(models);
    }
    free(error);
    free(path);
    if (authorization) {
        SecureZeroMemory(authorization,
            (wcslen(authorization) + 1) * sizeof(wchar_t));
    }
    free(authorization);
    free(body.data);
    {
        HWND notify = args->notify;
        free_models_worker_args(args);
        InterlockedExchange(&client->running, 0);
        if (done_message && !PostMessageW(notify, WM_APP_LLM_MODELS_DONE, 0,
                                          (LPARAM)done_message)) {
            llm_models_message_free(done_message);
        }
    }
    return 0;
}

bool llm_fetch_models_start(LlmClient *client, HWND notify_window,
                            const wchar_t *endpoint, const wchar_t *api_key) {
    ModelsWorkerArgs *args;
    uintptr_t thread;
    if (!client || !notify_window || !endpoint || !endpoint[0]) return false;
    if (InterlockedCompareExchange(&client->running, 0, 0) != 0) return false;
    llm_acknowledge(client);
    if (InterlockedCompareExchange(&client->running, 1, 0) != 0) return false;
    client->cancel_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!client->cancel_event) {
        InterlockedExchange(&client->running, 0);
        return false;
    }
    args = (ModelsWorkerArgs *)calloc(1, sizeof(*args));
    if (!args) goto failed;
    args->client = client;
    args->notify = notify_window;
    args->endpoint = tt_models_endpoint(endpoint);
    args->api_key = tt_wcsdup(api_key ? api_key : L"");
    if (!args->endpoint || !args->api_key) {
        free_models_worker_args(args);
        goto failed;
    }
    thread = _beginthreadex(NULL, 0, models_worker_main, args, 0, NULL);
    if (!thread) {
        free_models_worker_args(args);
        goto failed;
    }
    client->thread = (HANDLE)thread;
    return true;
failed:
    CloseHandle(client->cancel_event);
    client->cancel_event = NULL;
    InterlockedExchange(&client->running, 0);
    return false;
}

void llm_cancel(LlmClient *client) {
    HINTERNET request;
    if (!client || !client->cancel_event) return;
    SetEvent(client->cancel_event);
    EnterCriticalSection(&client->lock);
    request = client->request;
    client->request = NULL;
    if (request) WinHttpCloseHandle(request);
    LeaveCriticalSection(&client->lock);
}

void llm_acknowledge(LlmClient *client) {
    if (!client || InterlockedCompareExchange(&client->running, 0, 0) != 0)
        return;
    if (client->thread) {
        WaitForSingleObject(client->thread, INFINITE);
        CloseHandle(client->thread);
        client->thread = NULL;
    }
    if (client->cancel_event) {
        CloseHandle(client->cancel_event);
        client->cancel_event = NULL;
    }
}

bool llm_is_running(const LlmClient *client) {
    return client && InterlockedCompareExchange(
        (volatile LONG *)&client->running, 0, 0) != 0;
}
