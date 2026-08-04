#ifndef TINTA_TRANSLATE_STATS_H
#define TINTA_TRANSLATE_STATS_H

#include <stdbool.h>
#include <stdint.h>

typedef struct TranslationStats {
    bool has_usage;
    bool has_reasoning_tokens;
    bool has_first_output;
    bool has_first_content;
    bool has_finished;
    uint64_t prompt_tokens;
    uint64_t completion_tokens;
    uint64_t prompt_cache_hit_tokens;
    uint64_t prompt_cache_miss_tokens;
    uint64_t reasoning_tokens;
    double first_output_ms;
    double first_content_ms;
    double finished_ms;
} TranslationStats;

#endif
