#include "app.h"
#include "features.h"
#if TINTA_ENABLE_SYNTAX
#include "syntax.h"
#endif
#if TINTA_ENABLE_SVG
#include "svg.h"
#include <shlwapi.h>
#endif
#if TINTA_ENABLE_MATH
#include "math_layout.h"
#include "tinta_math.h"
#endif

#include <ctype.h>
#include <commdlg.h>
#include <stddef.h>
#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <urlmon.h>
#include <wctype.h>

typedef struct InlineState {
    float left;
    float right;
    float x;
    float y;
    float line_height;
    float base_line_height;
    float line_ascent;
    float line_descent;
    size_t line_run_start;
    size_t line_rect_start;
    size_t line_line_start;
    bool allow_inline_images;
} InlineState;

typedef struct LayoutSnapshot {
    size_t text_runs;
    size_t rects;
    size_t lines;
    size_t paths;
    size_t path_points;
    size_t bitmaps;
    size_t svgs;
    size_t headings;
    size_t code_blocks;
    size_t mermaid_blocks;
    size_t svg_blocks;
    size_t details_blocks;
    size_t horizontal_regions;
    size_t doc_text;
    float content_width;
} LayoutSnapshot;

typedef struct TintaLineBreakAnalysis {
    IDWriteTextAnalysisSource source;
    IDWriteTextAnalysisSink sink;
    TintaIDWriteTextAnalysisSourceVtbl source_vtbl;
    TintaIDWriteTextAnalysisSinkVtbl sink_vtbl;
    const wchar_t *text;
    UINT32 length;
    TintaDWriteLineBreakpoint *breakpoints;
} TintaLineBreakAnalysis;

typedef struct InlineStyle {
    IDWriteTextFormat *format;
    uint32_t color;
    const char *url;
    bool underline;
    bool strikethrough;
    bool highlight;
    int script;
    bool bold;
    bool italic;
    bool fixed_size;
} InlineStyle;

static float maxf(float a, float b) { return a > b ? a : b; }
static float minf(float a, float b) { return a < b ? a : b; }
static float scale(const TintaApp *app, float value) { return value * app->dpi_scale * app->zoom; }
static float ui_scale(const TintaApp *app, float value) { return value * app->dpi_scale; }

static IDWriteTextFormat *inline_emphasis_format(
        TintaApp *app, IDWriteTextFormat *base, bool bold, bool italic) {
    if (bold && italic)
        return app->bold_italic_format ? app->bold_italic_format : app->bold_format;
    if (bold) return app->bold_format ? app->bold_format : base;
    if (italic) return app->italic_format ? app->italic_format : base;
    return base;
}

static IDWriteTextFormat *inline_code_format(
        TintaApp *app, bool bold, bool italic) {
    if (bold && italic && app->code_bold_italic_format)
        return app->code_bold_italic_format;
    if (bold && app->code_bold_format) return app->code_bold_format;
    if (italic && app->code_italic_format) return app->code_italic_format;
    return app->code_format;
}

static IDWriteTextFormat *inline_small_format(
        TintaApp *app, bool bold, bool italic) {
    if (bold && italic && app->small_bold_italic_format)
        return app->small_bold_italic_format;
    if (bold && app->small_bold_format) return app->small_bold_format;
    if (italic && app->small_italic_format) return app->small_italic_format;
    return app->small_format;
}

static IDWriteTextFormat *inline_small_code_format(
        TintaApp *app, bool bold, bool italic) {
    if (bold && italic && app->small_code_bold_italic_format)
        return app->small_code_bold_italic_format;
    if (bold && app->small_code_bold_format) return app->small_code_bold_format;
    if (italic && app->small_code_italic_format) return app->small_code_italic_format;
    return app->small_code_format ? app->small_code_format : app->small_format;
}
static float code_header_height(const TintaApp *app) { return scale(app, 32); }
static RECT fit_button_rect(const TintaApp *app, float left, float top,
                            float right);
static float viewport_x(const TintaApp *app) { (void)app; return 0; }
static float viewport_width(const TintaApp *app) {
    return (float)app->width;
}

static TintaHorizontalRegion *horizontal_region(TintaApp *app, size_t index) {
    if (!app || index == SIZE_MAX || index >= app->horizontal_regions.len)
        return NULL;
    return TINTA_VEC_PTR(TintaHorizontalRegion, app->horizontal_regions, index);
}

static const TintaHorizontalRegion *horizontal_region_const(
    const TintaApp *app, size_t index) {
    if (!app || index == SIZE_MAX || index >= app->horizontal_regions.len)
        return NULL;
    return TINTA_VEC_PTR(TintaHorizontalRegion, app->horizontal_regions, index);
}

static float horizontal_region_offset(const TintaHorizontalRegion *region) {
    return region && region->overflow ?
        (float)region->viewport.left - region->content_left - region->scroll_x :
        0;
}

static float horizontal_region_total_offset(const TintaApp *app,
                                             size_t index) {
    float offset = 0;
    const TintaHorizontalRegion *region = horizontal_region_const(app, index);
    while (region) {
        offset += horizontal_region_offset(region);
        region = horizontal_region_const(app, region->parent_region);
    }
    return offset;
}

static bool horizontal_region_point_visible(const TintaApp *app, size_t index,
                                            float x, float y) {
    const TintaHorizontalRegion *region = horizontal_region_const(app, index);
    while (region) {
        if (x < region->viewport.left || x > region->viewport.right ||
            y < region->viewport.top || y > region->viewport.bottom)
            return false;
        region = horizontal_region_const(app, region->parent_region);
    }
    return true;
}

static float collapse_eased(float progress) {
    progress = minf(maxf(progress, 0), 1);
    return progress * progress * (3.0f - 2.0f * progress);
}

static size_t collapse_state_index(
        TintaApp *app, TintaHorizontalRegionKind kind,
        size_t source_offset, size_t ordinal, bool create,
        bool default_expanded) {
    size_t i;
    for (i = 0; i < app->block_collapse_states.len; i++) {
        TintaBlockCollapseState *state = TINTA_VEC_PTR(
            TintaBlockCollapseState, app->block_collapse_states, i);
        if (state->kind == kind && state->source_offset == source_offset &&
            state->ordinal == ordinal)
            return i;
    }
    if (create) {
        TintaBlockCollapseState state;
        memset(&state, 0, sizeof(state));
        state.kind = kind;
        state.source_offset = source_offset;
        state.ordinal = ordinal;
        state.progress = default_expanded ? 1.0f : 0.0f;
        state.target = state.progress;
        if (tinta_vec_push(&app->block_collapse_states, &state))
            return app->block_collapse_states.len - 1;
    }
    return SIZE_MAX;
}

static TintaBlockCollapseState *collapse_state(
        TintaApp *app, size_t index) {
    if (!app || index == SIZE_MAX || index >= app->block_collapse_states.len)
        return NULL;
    return TINTA_VEC_PTR(TintaBlockCollapseState,
                         app->block_collapse_states, index);
}

static const TintaBlockCollapseState *collapse_state_const(
        const TintaApp *app, size_t index) {
    if (!app || index == SIZE_MAX || index >= app->block_collapse_states.len)
        return NULL;
    return TINTA_VEC_PTR(TintaBlockCollapseState,
                         app->block_collapse_states, index);
}

static void track_horizontal_extent(TintaApp *app, float left, float right) {
    size_t index = app->active_horizontal_region;
    TintaHorizontalRegion *region = horizontal_region(app, index);
    while (region && region->kind == TINTA_HORIZONTAL_DETAILS) {
        index = region->parent_region;
        region = horizontal_region(app, index);
    }
    if (region) {
        region->content_left = minf(region->content_left, left);
        region->content_right = maxf(region->content_right, right);
    } else {
        app->content_width = maxf(app->content_width, right);
    }
}

static void save_horizontal_region_states(TintaApp *app) {
    size_t i;
    if (!app || !app->horizontal_regions.len) return;
    tinta_vec_clear(&app->horizontal_scroll_states);
    for (i = 0; i < app->horizontal_regions.len; i++) {
        const TintaHorizontalRegion *region = TINTA_VEC_PTR(
            TintaHorizontalRegion, app->horizontal_regions, i);
        TintaHorizontalScrollState state;
        state.kind = region->kind;
        state.source_offset = region->source_offset;
        state.ordinal = region->ordinal;
        state.scroll_dip = region->scroll_x /
            (region->scale_factor > 0 ? region->scale_factor : 1);
        tinta_vec_push(&app->horizontal_scroll_states, &state);
    }
}

void tinta_horizontal_region_clear_states(TintaApp *app) {
    if (!app) return;
    tinta_vec_clear(&app->horizontal_scroll_states);
    tinta_vec_clear(&app->block_collapse_states);
    tinta_vec_clear(&app->horizontal_regions);
#if TINTA_ENABLE_MATH
    app->math_ast_nodes_used = 0;
#endif
    app->active_horizontal_region = SIZE_MAX;
    app->hovered_horizontal_region = -1;
    app->dragging_horizontal_region = -1;
    app->block_animation_tick = 0;
    if (app->hwnd) KillTimer(app->hwnd, TINTA_TIMER_BLOCK_ANIMATION);
}

static size_t begin_horizontal_region(TintaApp *app,
                                      TintaHorizontalRegionKind kind,
                                      size_t source_offset, RECT viewport,
                                      bool default_expanded) {
    TintaHorizontalRegion region;
    size_t i;
    float scale_factor = app->dpi_scale * app->zoom;
    memset(&region, 0, sizeof(region));
    region.kind = kind;
    region.source_offset = source_offset;
    region.parent_region = app->active_horizontal_region;
    region.viewport = viewport;
    region.scale_factor = scale_factor > 0 ? scale_factor : 1;
    region.collapse_state = SIZE_MAX;
    region.expansion = 1.0f;
    region.content_left = FLT_MAX;
    region.content_right = -FLT_MAX;
    for (i = 0; i < app->horizontal_regions.len; i++) {
        const TintaHorizontalRegion *other = TINTA_VEC_PTR(
            TintaHorizontalRegion, app->horizontal_regions, i);
        if (other->kind == kind && other->source_offset == source_offset)
            region.ordinal++;
    }
    for (i = 0; i < app->horizontal_scroll_states.len; i++) {
        const TintaHorizontalScrollState *state = TINTA_VEC_PTR(
            TintaHorizontalScrollState, app->horizontal_scroll_states, i);
        if (state->kind == kind && state->source_offset == source_offset &&
            state->ordinal == region.ordinal) {
            region.scroll_x = state->scroll_dip * scale_factor;
            break;
        }
    }
    region.collapse_state = collapse_state_index(
        app, kind, source_offset, region.ordinal, true, default_expanded);
    {
        const TintaBlockCollapseState *state = collapse_state_const(
            app, region.collapse_state);
        if (state) region.expansion = collapse_eased(state->progress);
    }
    if (!tinta_vec_push(&app->horizontal_regions, &region)) return SIZE_MAX;
    app->active_horizontal_region = app->horizontal_regions.len - 1;
    app->content_width = maxf(app->content_width, (float)viewport.right);
    return app->active_horizontal_region;
}

bool tinta_block_animation_active(const TintaApp *app) {
    size_t i;
    if (!app) return false;
    for (i = 0; i < app->block_collapse_states.len; i++) {
        const TintaBlockCollapseState *state = TINTA_VEC_PTR(
            TintaBlockCollapseState, app->block_collapse_states, i);
        if (state->animating) return true;
    }
    return false;
}

bool tinta_block_animation_tick(TintaApp *app, ULONGLONG now) {
    size_t i;
    float delta;
    bool changed = false;
    if (!app || !tinta_block_animation_active(app)) return false;
    if (!app->block_animation_tick) app->block_animation_tick = now;
    delta = (float)(now - app->block_animation_tick) / 180.0f;
    app->block_animation_tick = now;
    delta = minf(maxf(delta, 0), 0.28f);
    for (i = 0; i < app->block_collapse_states.len; i++) {
        TintaBlockCollapseState *state = TINTA_VEC_PTR(
            TintaBlockCollapseState, app->block_collapse_states, i);
        if (!state->animating) continue;
        if (state->target > state->progress) {
            state->progress = minf(state->target, state->progress + delta);
        } else {
            state->progress = maxf(state->target, state->progress - delta);
        }
        if (fabsf(state->progress - state->target) < 0.0001f) {
            state->progress = state->target;
            state->animating = false;
        }
        changed = true;
    }
    if (changed) app->layout_dirty = true;
    return changed;
}

bool tinta_expand_run_block(TintaApp *app, const TintaTextRun *run) {
    TintaHorizontalRegion *region;
    bool changed = false;
    if (!app || !run) return false;
    region = horizontal_region(app, run->horizontal_region);
    while (region) {
        TintaBlockCollapseState *state = collapse_state(
            app, region->collapse_state);
        if (state && (state->target < 1.0f || state->progress < 1.0f)) {
            state->target = 1.0f;
            state->progress = 1.0f;
            state->animating = false;
            changed = true;
        }
        region = horizontal_region(app, region->parent_region);
    }
    if (changed) app->layout_dirty = true;
    return changed;
}

bool tinta_run_is_visually_exposed(const TintaApp *app,
                                   const TintaTextRun *run) {
    const TintaHorizontalRegion *region;
    if (!app || !run) return false;
    region = horizontal_region_const(app, run->horizontal_region);
    while (region) {
        if (region->viewport.bottom <= region->viewport.top ||
            run->y + run->height <= region->viewport.top ||
            run->y >= region->viewport.bottom) return false;
        region = horizontal_region_const(app, region->parent_region);
    }
    return true;
}

static void finish_horizontal_region(TintaApp *app, size_t index) {
    TintaHorizontalRegion *region = horizontal_region(app, index);
    float viewport_size;
    float content_size;
    float maximum;
    if (!region) return;
    app->active_horizontal_region = region->parent_region;
    if (region->content_left == FLT_MAX) {
        region->content_left = (float)region->viewport.left;
        region->content_right = (float)region->viewport.right;
    }
    viewport_size = maxf(1, (float)(region->viewport.right -
                                   region->viewport.left));
    content_size = maxf(0, region->content_right - region->content_left);
    region->overflow = region->kind != TINTA_HORIZONTAL_DETAILS &&
        content_size > viewport_size + 0.5f;
    maximum = maxf(0, content_size - viewport_size);
    region->scroll_x = minf(maxf(region->scroll_x, 0), maximum);
}

static uint64_t performance_time_us(void) {
    LARGE_INTEGER counter;
    static LONGLONG frequency;
    if (!frequency) {
        LARGE_INTEGER value;
        QueryPerformanceFrequency(&value);
        frequency = value.QuadPart;
    }
    QueryPerformanceCounter(&counter);
    return frequency > 0 ?
        (uint64_t)(counter.QuadPart * 1000000ULL / frequency) : 0;
}

bool tinta_vertical_scrollbar_geometry(const TintaApp *app,
                                       TintaScrollbarGeometry *geometry) {
    float visible = viewport_width(app);
    float scrollbar_size = ui_scale(app, 14);
    bool horizontal = app->content_width > visible;
    float track_length;
    float thumb_length;
    float maximum;
    if (!geometry || app->height <= 0 || app->content_height <= app->height)
        return false;
    track_length = app->height - (horizontal ? scrollbar_size : 0);
    if (track_length <= 0) return false;
    maximum = app->content_height - app->height;
    thumb_length = maxf(ui_scale(app, 30),
        track_length / app->content_height * track_length);
    thumb_length = minf(thumb_length, track_length);
    geometry->left = app->width - scrollbar_size;
    geometry->right = (float)app->width;
    geometry->top = maximum > 0 ? app->scroll_y / maximum *
        (track_length - thumb_length) : 0;
    geometry->bottom = geometry->top + thumb_length;
    geometry->track_length = track_length;
    geometry->maximum_scroll = maximum;
    return true;
}

bool tinta_horizontal_scrollbar_geometry(const TintaApp *app,
                                         TintaScrollbarGeometry *geometry) {
    float visible = viewport_width(app);
    float left_edge = viewport_x(app);
    float scrollbar_size = ui_scale(app, 14);
    bool vertical = app->content_height > app->height;
    float track_length;
    float thumb_length;
    float maximum;
    if (!geometry || visible <= 0 || app->content_width <= visible)
        return false;
    track_length = visible - (vertical ? scrollbar_size : 0);
    if (track_length <= 0) return false;
    maximum = app->content_width - visible;
    thumb_length = maxf(ui_scale(app, 30),
        track_length / app->content_width * track_length);
    thumb_length = minf(thumb_length, track_length);
    geometry->left = left_edge + (maximum > 0 ? app->scroll_x / maximum *
        (track_length - thumb_length) : 0);
    geometry->right = geometry->left + thumb_length;
    geometry->top = app->height - scrollbar_size;
    geometry->bottom = (float)app->height;
    geometry->track_length = track_length;
    geometry->maximum_scroll = maximum;
    return true;
}

static bool horizontal_region_scrollbar_geometry(
    const TintaApp *app, size_t index, TintaScrollbarGeometry *geometry) {
    const TintaHorizontalRegion *region = horizontal_region_const(app, index);
    float visible;
    float content;
    float track_left;
    float thumb_length;
    float travel;
    if (!geometry || !region || !region->overflow || region->expansion < 0.999f)
        return false;
    visible = (float)(region->viewport.right - region->viewport.left);
    content = region->content_right - region->content_left;
    if (visible <= 0 || content <= visible) return false;
    track_left = viewport_x(app) - app->scroll_x + region->viewport.left;
    thumb_length = maxf(ui_scale(app, 30), visible / content * visible);
    thumb_length = minf(thumb_length, visible);
    travel = visible - thumb_length;
    geometry->maximum_scroll = content - visible;
    geometry->left = track_left + (geometry->maximum_scroll > 0 ?
        region->scroll_x / geometry->maximum_scroll * travel : 0);
    geometry->right = geometry->left + thumb_length;
    geometry->top = region->viewport.bottom - app->scroll_y;
    geometry->bottom = geometry->top + ui_scale(app, 14);
    geometry->track_length = visible;
    return true;
}

static int horizontal_region_at(const TintaApp *app, int x, int y,
                                bool scrollbar_only) {
    size_t i;
    float document_x = x - viewport_x(app) + app->scroll_x;
    float document_y = y + app->scroll_y;
    for (i = app->horizontal_regions.len; i > 0; i--) {
        const TintaHorizontalRegion *region = TINTA_VEC_PTR(
            TintaHorizontalRegion, app->horizontal_regions, i - 1);
        if (!region->overflow || region->expansion <= 0.001f) continue;
        if (scrollbar_only) {
            TintaScrollbarGeometry geometry;
            float track_left = viewport_x(app) - app->scroll_x +
                               region->viewport.left;
            if (horizontal_region_scrollbar_geometry(app, i - 1, &geometry) &&
                x >= track_left && x <= track_left + geometry.track_length &&
                y >= geometry.top && y <= geometry.bottom)
                return (int)(i - 1);
        } else if (document_x >= region->viewport.left &&
                   document_x <= region->viewport.right &&
                   document_y >= region->viewport.top &&
                   document_y <= region->viewport.bottom + ui_scale(app, 14)) {
            return (int)(i - 1);
        }
    }
    return -1;
}

static void set_scroll_y(TintaApp *app, float value) {
    float maximum = maxf(0, app->content_height - app->height);
    app->scroll_y = minf(maxf(value, 0), maximum);
    InvalidateRect(app->hwnd, NULL, FALSE);
}

bool tinta_scrollbar_update_hover(TintaApp *app, int x, int y) {
    TintaScrollbarGeometry vertical;
    TintaScrollbarGeometry horizontal;
    bool old_vertical = app->scrollbar_hovered;
    bool old_horizontal = app->h_scrollbar_hovered;
    int old_region = app->hovered_horizontal_region;
    app->hovered_horizontal_region = horizontal_region_at(app, x, y, true);
    app->scrollbar_hovered = tinta_vertical_scrollbar_geometry(app, &vertical) &&
        x >= vertical.left && x <= vertical.right &&
        y >= 0 && y <= vertical.track_length;
    app->h_scrollbar_hovered = tinta_horizontal_scrollbar_geometry(app, &horizontal) &&
        x >= viewport_x(app) && x <= viewport_x(app) + horizontal.track_length &&
        y >= horizontal.top && y <= horizontal.bottom;
    return old_vertical != app->scrollbar_hovered ||
        old_horizontal != app->h_scrollbar_hovered ||
        old_region != app->hovered_horizontal_region;
}

bool tinta_scrollbar_begin_drag(TintaApp *app, int x, int y) {
    TintaScrollbarGeometry geometry;
    tinta_scrollbar_update_hover(app, x, y);
    if (app->hovered_horizontal_region >= 0 &&
        horizontal_region_scrollbar_geometry(
            app, (size_t)app->hovered_horizontal_region, &geometry)) {
        TintaHorizontalRegion *region = horizontal_region(
            app, (size_t)app->hovered_horizontal_region);
        float track_left = viewport_x(app) - app->scroll_x +
                           region->viewport.left;
        float thumb_length = geometry.right - geometry.left;
        float travel = geometry.track_length - thumb_length;
        float local_x = x - track_left;
        float thumb_position = geometry.left - track_left;
        if ((x < geometry.left || x > geometry.right) && travel > 0) {
            thumb_position = minf(maxf(local_x - thumb_length * 0.5f, 0),
                                  travel);
            region->scroll_x = thumb_position / travel *
                               geometry.maximum_scroll;
            InvalidateRect(app->hwnd, NULL, FALSE);
        }
        app->dragging_horizontal_region = app->hovered_horizontal_region;
        app->horizontal_region_drag_start_x = (float)x;
        app->horizontal_region_drag_start_scroll = region->scroll_x;
        return true;
    }
    if (app->scrollbar_hovered &&
        tinta_vertical_scrollbar_geometry(app, &geometry)) {
        float thumb_length = geometry.bottom - geometry.top;
        float travel = geometry.track_length - thumb_length;
        if ((y < geometry.top || y > geometry.bottom) && travel > 0) {
            float thumb_position = minf(maxf(y - thumb_length * 0.5f, 0), travel);
            set_scroll_y(app, thumb_position / travel * geometry.maximum_scroll);
        }
        app->scrollbar_dragging = true;
        app->scrollbar_drag_start_y = (float)y;
        app->scrollbar_drag_start_scroll = app->scroll_y;
        return true;
    }
    if (app->h_scrollbar_hovered &&
        tinta_horizontal_scrollbar_geometry(app, &geometry)) {
        float thumb_length = geometry.right - geometry.left;
        float travel = geometry.track_length - thumb_length;
        float local_x = x - viewport_x(app);
        float thumb_position = geometry.left - viewport_x(app);
        if ((local_x < thumb_position || local_x > thumb_position + thumb_length) &&
            travel > 0) {
            thumb_position = minf(maxf(local_x - thumb_length * 0.5f, 0), travel);
            app->scroll_x = thumb_position / travel * geometry.maximum_scroll;
            InvalidateRect(app->hwnd, NULL, FALSE);
        }
        app->h_scrollbar_dragging = true;
        app->h_scrollbar_drag_start_x = (float)x;
        app->h_scrollbar_drag_start_scroll = app->scroll_x;
        return true;
    }
    return false;
}

bool tinta_scrollbar_drag(TintaApp *app, int x, int y) {
    TintaScrollbarGeometry geometry;
    app->mouse_x = x;
    app->mouse_y = y;
    if (app->dragging_horizontal_region >= 0 &&
        horizontal_region_scrollbar_geometry(
            app, (size_t)app->dragging_horizontal_region, &geometry)) {
        TintaHorizontalRegion *region = horizontal_region(
            app, (size_t)app->dragging_horizontal_region);
        float travel = geometry.track_length -
                       (geometry.right - geometry.left);
        if (region && travel > 0) {
            region->scroll_x = app->horizontal_region_drag_start_scroll +
                (x - app->horizontal_region_drag_start_x) / travel *
                geometry.maximum_scroll;
            region->scroll_x = minf(maxf(region->scroll_x, 0),
                                    geometry.maximum_scroll);
            InvalidateRect(app->hwnd, NULL, FALSE);
        }
        return true;
    }
    if (app->scrollbar_dragging &&
        tinta_vertical_scrollbar_geometry(app, &geometry)) {
        float travel = geometry.track_length - (geometry.bottom - geometry.top);
        if (travel > 0)
            set_scroll_y(app, app->scrollbar_drag_start_scroll +
                (y - app->scrollbar_drag_start_y) / travel * geometry.maximum_scroll);
        return true;
    }
    if (app->h_scrollbar_dragging &&
        tinta_horizontal_scrollbar_geometry(app, &geometry)) {
        float travel = geometry.track_length - (geometry.right - geometry.left);
        if (travel > 0) {
            app->scroll_x = app->h_scrollbar_drag_start_scroll +
                (x - app->h_scrollbar_drag_start_x) / travel * geometry.maximum_scroll;
            app->scroll_x = minf(maxf(app->scroll_x, 0), geometry.maximum_scroll);
            InvalidateRect(app->hwnd, NULL, FALSE);
        }
        return true;
    }
    return false;
}

bool tinta_scrollbar_end_drag(TintaApp *app, int x, int y) {
    bool was_dragging = app->scrollbar_dragging || app->h_scrollbar_dragging ||
                        app->dragging_horizontal_region >= 0;
    app->scrollbar_dragging = false;
    app->h_scrollbar_dragging = false;
    app->dragging_horizontal_region = -1;
    tinta_scrollbar_update_hover(app, x, y);
    if (was_dragging) InvalidateRect(app->hwnd, NULL, FALSE);
    return was_dragging;
}

bool tinta_horizontal_region_scroll_at(TintaApp *app, int x, int y,
                                       float amount) {
    int index = horizontal_region_at(app, x, y, false);
    TintaHorizontalRegion *region;
    float maximum;
    if (index < 0) return false;
    region = horizontal_region(app, (size_t)index);
    if (!region) return false;
    maximum = maxf(0, region->content_right - region->content_left -
        (region->viewport.right - region->viewport.left));
    region->scroll_x = minf(maxf(region->scroll_x + amount, 0), maximum);
    InvalidateRect(app->hwnd, NULL, FALSE);
    return true;
}

bool tinta_horizontal_region_scroll_run_into_view(TintaApp *app,
                                                   const TintaTextRun *run) {
    TintaHorizontalRegion *region;
    float visible;
    float maximum;
    float run_left;
    float run_right;
    if (!app || !run) return false;
    region = horizontal_region(app, run->horizontal_region);
    if (!region || !region->overflow) return false;
    visible = (float)(region->viewport.right - region->viewport.left);
    maximum = maxf(0, region->content_right - region->content_left - visible);
    run_left = run->x - region->content_left;
    run_right = run_left + run->width;
    if (run_left < region->scroll_x)
        region->scroll_x = run_left;
    else if (run_right > region->scroll_x + visible)
        region->scroll_x = run_right - visible;
    region->scroll_x = minf(maxf(region->scroll_x, 0), maximum);
    return true;
}

static float format_line_height(IDWriteTextFormat *format) {
    return format ? format->lpVtbl->GetFontSize(format) * 1.7f : 0.0f;
}

void tinta_layout_clear(TintaApp *app) {
    size_t i;
    save_horizontal_region_states(app);
    for (i = 0; i < app->text_runs.len; i++) {
        TintaTextRun *run = TINTA_VEC_PTR(TintaTextRun, app->text_runs, i);
        if (run->layout) run->layout->lpVtbl->Release(run->layout);
        free(run->text); free(run->url);
    }
    for (i = 0; i < app->headings.len; i++) {
        TintaHeading *heading = TINTA_VEC_PTR(TintaHeading, app->headings, i);
        free(heading->text);
        free(heading->slug);
    }
    for (i = 0; i < app->code_blocks.len; i++) {
        TintaCodeBlock *block = TINTA_VEC_PTR(TintaCodeBlock, app->code_blocks, i);
        free(block->text);
        free(block->language);
    }
    for (i = 0; i < app->mermaid_blocks.len; i++) {
        TintaMermaidBlock *block = TINTA_VEC_PTR(
            TintaMermaidBlock, app->mermaid_blocks, i);
        free(block->text);
    }
    tinta_vec_clear(&app->text_runs); tinta_vec_clear(&app->rects);
    tinta_vec_clear(&app->lines); tinta_vec_clear(&app->headings);
    tinta_vec_clear(&app->paths); tinta_vec_clear(&app->path_points);
    tinta_vec_clear(&app->scroll_anchors);
    tinta_vec_clear(&app->hit_entries);
    app->hit_index_dirty = true;
    tinta_vec_clear(&app->bitmaps); tinta_vec_clear(&app->svgs);
    tinta_vec_clear(&app->code_blocks); tinta_vec_clear(&app->mermaid_blocks);
    tinta_vec_clear(&app->svg_blocks); tinta_vec_clear(&app->details_blocks);
    tinta_str16_clear(&app->doc_text);
    tinta_vec_clear(&app->horizontal_regions);
    for (i = 0; i < app->fit_states.len; i++) {
        TintaFitState *state = TINTA_VEC_PTR(TintaFitState, app->fit_states, i);
        state->candidate = false;
        memset(&state->button, 0, sizeof(state->button));
    }
    app->active_horizontal_region = SIZE_MAX;
    app->hovered_horizontal_region = -1;
    app->dragging_horizontal_region = -1;
    app->hovered_code_block = -1;
    app->hovered_mermaid_block = -1;
    app->hovered_svg_block = -1;
    app->notice_kind = TINTA_NOTICE_NONE;
    app->notice_code_block = -1;
    app->notice_mermaid_block = -1;
    app->notice_svg_block = -1;
    if (app->hwnd) KillTimer(app->hwnd, TINTA_TIMER_NOTIFICATION);
}

static void capture_scroll_anchor(TintaApp *app) {
    size_t i;
    const TintaScrollAnchor *chosen = NULL;
    if (!app || app->scroll_anchor_pending || app->scroll_y <= 0)
        return;
    for (i = 0; i < app->scroll_anchors.len; i++) {
        const TintaScrollAnchor *anchor = TINTA_VEC_PTR(
            TintaScrollAnchor, app->scroll_anchors, i);
        if (anchor->rendered_y > app->scroll_y) break;
        chosen = anchor;
    }
    if (chosen) {
        app->scroll_anchor_pending = true;
        app->pending_scroll_source_offset = chosen->source_offset;
        app->pending_scroll_delta = app->scroll_y - chosen->rendered_y;
    }
}

static void restore_scroll_anchor(TintaApp *app, bool layout_complete) {
    size_t i;
    const TintaScrollAnchor *chosen = NULL;
    if (!app || !app->scroll_anchor_pending) return;
    for (i = 0; i < app->scroll_anchors.len; i++) {
        const TintaScrollAnchor *anchor = TINTA_VEC_PTR(
            TintaScrollAnchor, app->scroll_anchors, i);
        if (anchor->source_offset > app->pending_scroll_source_offset) break;
        chosen = anchor;
    }
    if (chosen && (layout_complete ||
        app->scroll_anchors.len &&
        TINTA_VEC_AT(TintaScrollAnchor, app->scroll_anchors,
                     app->scroll_anchors.len - 1).source_offset >=
            app->pending_scroll_source_offset)) {
        app->scroll_y = maxf(0, chosen->rendered_y +
                                  app->pending_scroll_delta);
        app->scroll_anchor_pending = false;
    } else if (layout_complete) {
        app->scroll_anchor_pending = false;
    }
}

static HRESULT STDMETHODCALLTYPE line_break_query_interface(
        IDWriteTextAnalysisSource *self, REFIID iid, void **object) {
    TintaLineBreakAnalysis *analysis = (TintaLineBreakAnalysis *)self;
    if (!object) return E_POINTER;
    if (IsEqualIID(iid, &TINTA_IID_IUNKNOWN) ||
        IsEqualIID(iid, &TINTA_IID_IDWRITE_TEXT_ANALYSIS_SOURCE)) {
        *object = &analysis->source;
        return S_OK;
    }
    if (IsEqualIID(iid, &TINTA_IID_IDWRITE_TEXT_ANALYSIS_SINK)) {
        *object = &analysis->sink;
        return S_OK;
    }
    *object = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE line_break_add_ref(IDWriteTextAnalysisSource *self) {
    (void)self;
    return 2;
}

static ULONG STDMETHODCALLTYPE line_break_release(IDWriteTextAnalysisSource *self) {
    (void)self;
    return 1;
}

static HRESULT STDMETHODCALLTYPE line_break_text_at(
        IDWriteTextAnalysisSource *self, UINT32 position,
        const WCHAR **text, UINT32 *text_length) {
    TintaLineBreakAnalysis *analysis = (TintaLineBreakAnalysis *)self;
    if (position >= analysis->length) {
        *text = NULL;
        *text_length = 0;
        return S_OK;
    }
    *text = analysis->text + position;
    *text_length = analysis->length - position;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE line_break_text_before(
        IDWriteTextAnalysisSource *self, UINT32 position,
        const WCHAR **text, UINT32 *text_length) {
    TintaLineBreakAnalysis *analysis = (TintaLineBreakAnalysis *)self;
    if (position == 0 || position > analysis->length) {
        *text = NULL;
        *text_length = 0;
        return S_OK;
    }
    *text = analysis->text;
    *text_length = position;
    return S_OK;
}

static TintaDWriteReadingDirection STDMETHODCALLTYPE line_break_direction(
        IDWriteTextAnalysisSource *self) {
    (void)self;
    return TINTA_DWRITE_READING_DIRECTION_LEFT_TO_RIGHT;
}

static HRESULT STDMETHODCALLTYPE line_break_locale(
        IDWriteTextAnalysisSource *self, UINT32 position, UINT32 *text_length,
        const WCHAR **locale_name) {
    TintaLineBreakAnalysis *analysis = (TintaLineBreakAnalysis *)self;
    (void)position;
    *locale_name = L"en-us";
    *text_length = analysis->length - position;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE line_break_number_sub(
        IDWriteTextAnalysisSource *self, UINT32 position, UINT32 *text_length,
        void **substitution) {
    TintaLineBreakAnalysis *analysis = (TintaLineBreakAnalysis *)self;
    (void)position;
    *substitution = NULL;
    *text_length = analysis->length - position;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE line_break_sink_query_interface(
        IDWriteTextAnalysisSink *self, REFIID iid, void **object) {
    TintaLineBreakAnalysis *analysis =
        (TintaLineBreakAnalysis *)((char *)self -
            offsetof(TintaLineBreakAnalysis, sink));
    return line_break_query_interface(&analysis->source, iid, object);
}

static ULONG STDMETHODCALLTYPE line_break_sink_add_ref(
        IDWriteTextAnalysisSink *self) {
    (void)self;
    return 2;
}

static ULONG STDMETHODCALLTYPE line_break_sink_release(
        IDWriteTextAnalysisSink *self) {
    (void)self;
    return 1;
}

static HRESULT STDMETHODCALLTYPE line_break_set_script(
        IDWriteTextAnalysisSink *self, UINT32 position, UINT32 length,
        const void *analysis) {
    (void)self; (void)position; (void)length; (void)analysis;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE line_break_set_breakpoints(
        IDWriteTextAnalysisSink *self, UINT32 position, UINT32 length,
        const TintaDWriteLineBreakpoint *breakpoints) {
    TintaLineBreakAnalysis *analysis =
        (TintaLineBreakAnalysis *)((char *)self -
            offsetof(TintaLineBreakAnalysis, sink));
    UINT32 i;
    if (!analysis->breakpoints) return S_OK;
    for (i = 0; i < length && position + i < analysis->length; i++)
        analysis->breakpoints[position + i] = breakpoints[i];
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE line_break_set_bidi(
        IDWriteTextAnalysisSink *self, UINT32 a, UINT32 b, UINT8 c, UINT8 d) {
    (void)self; (void)a; (void)b; (void)c; (void)d;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE line_break_set_number(
        IDWriteTextAnalysisSink *self, UINT32 a, UINT32 b, void *c) {
    (void)self; (void)a; (void)b; (void)c;
    return S_OK;
}

static bool analyze_break_opportunities(TintaApp *app, const wchar_t *text,
                                        size_t length, bool *can_break) {
    TintaLineBreakAnalysis analysis;
    TintaDWriteLineBreakpoint *breakpoints = NULL;
    size_t i;
    bool simple = true;
    size_t token_len = 0;
    if (!can_break) return false;
    memset(can_break, 0, (length + 1) * sizeof(*can_break));
    if (!length) return true;
    can_break[length] = true;
    for (i = 0; i < length; i++) {
        if (text[i] >= 0x80) { simple = false; break; }
        if (text[i] == L' ') token_len = 0;
        else if (++token_len > 60) { simple = false; break; }
    }
    if (simple) {
        for (i = 1; i < length; i++)
            if (text[i - 1] == L' ') can_break[i] = true;
        return true;
    }
    if (!app->text_analyzer) {
        for (i = 1; i < length; i++)
            if (text[i - 1] == L' ') can_break[i] = true;
        return true;
    }
    breakpoints = (TintaDWriteLineBreakpoint *)calloc(
        length, sizeof(*breakpoints));
    if (!breakpoints) return false;
    memset(&analysis, 0, sizeof(analysis));
    analysis.source.lpVtbl = &analysis.source_vtbl;
    analysis.sink.lpVtbl = &analysis.sink_vtbl;
    analysis.source_vtbl.QueryInterface = line_break_query_interface;
    analysis.source_vtbl.AddRef = line_break_add_ref;
    analysis.source_vtbl.Release = line_break_release;
    analysis.source_vtbl.GetTextAtPosition = line_break_text_at;
    analysis.source_vtbl.GetTextBeforePosition = line_break_text_before;
    analysis.source_vtbl.GetParagraphReadingDirection = line_break_direction;
    analysis.source_vtbl.GetLocaleName = line_break_locale;
    analysis.source_vtbl.GetNumberSubstitution = line_break_number_sub;
    analysis.sink_vtbl.QueryInterface = line_break_sink_query_interface;
    analysis.sink_vtbl.AddRef = line_break_sink_add_ref;
    analysis.sink_vtbl.Release = line_break_sink_release;
    analysis.sink_vtbl.SetScriptAnalysis = line_break_set_script;
    analysis.sink_vtbl.SetLineBreakpoints = line_break_set_breakpoints;
    analysis.sink_vtbl.SetBidiLevel = line_break_set_bidi;
    analysis.sink_vtbl.SetNumberSubstitution = line_break_set_number;
    analysis.text = text;
    analysis.length = (UINT32)length;
    analysis.breakpoints = breakpoints;
    if (SUCCEEDED(app->text_analyzer->lpVtbl->AnalyzeLineBreakpoints(
            app->text_analyzer, &analysis.source,
            0, (UINT32)length, &analysis.sink))) {
        for (i = 1; i < length; i++) {
            UINT8 after = breakpoints[i - 1].breakConditionAfter;
            can_break[i] =
                after == TINTA_DWRITE_BREAK_CONDITION_CAN_BREAK ||
                after == TINTA_DWRITE_BREAK_CONDITION_MUST_BREAK;
        }
    } else {
        for (i = 1; i < length; i++)
            if (text[i - 1] == L' ') can_break[i] = true;
    }
    free(breakpoints);
    return true;
}

static uint32_t theme_inline_code_color(const TintaTheme *theme) {
    return theme->inline_code ? theme->inline_code : theme->code;
}

static TintaFitState *fit_state(TintaApp *app, TintaHorizontalRegionKind kind,
                                size_t source_offset, size_t ordinal,
                                bool create) {
    size_t i;
    for (i = 0; i < app->fit_states.len; i++) {
        TintaFitState *state = TINTA_VEC_PTR(TintaFitState, app->fit_states, i);
        if (state->kind == kind && state->source_offset == source_offset &&
            state->ordinal == ordinal)
            return state;
    }
    if (create) {
        TintaFitState state;
        memset(&state, 0, sizeof(state));
        state.kind = kind;
        state.source_offset = source_offset;
        state.ordinal = ordinal;
        if (tinta_vec_push(&app->fit_states, &state))
            return TINTA_VEC_PTR(TintaFitState, app->fit_states,
                                 app->fit_states.len - 1);
    }
    return NULL;
}

static LayoutSnapshot take_snapshot(const TintaApp *app) {
    LayoutSnapshot snap;
    memset(&snap, 0, sizeof(snap));
    snap.text_runs = app->text_runs.len;
    snap.rects = app->rects.len;
    snap.lines = app->lines.len;
    snap.paths = app->paths.len;
    snap.path_points = app->path_points.len;
    snap.bitmaps = app->bitmaps.len;
    snap.svgs = app->svgs.len;
    snap.headings = app->headings.len;
    snap.code_blocks = app->code_blocks.len;
    snap.mermaid_blocks = app->mermaid_blocks.len;
    snap.svg_blocks = app->svg_blocks.len;
    snap.details_blocks = app->details_blocks.len;
    snap.horizontal_regions = app->horizontal_regions.len;
    snap.doc_text = app->doc_text.len;
    snap.content_width = app->content_width;
    return snap;
}

static void rollback_to(TintaApp *app, const LayoutSnapshot *snap) {
    size_t i;
    for (i = snap->text_runs; i < app->text_runs.len; i++) {
        TintaTextRun *run = TINTA_VEC_PTR(TintaTextRun, app->text_runs, i);
        if (run->layout) run->layout->lpVtbl->Release(run->layout);
        free(run->text);
        free(run->url);
    }
    for (i = snap->headings; i < app->headings.len; i++) {
        TintaHeading *heading = TINTA_VEC_PTR(TintaHeading, app->headings, i);
        free(heading->text);
        free(heading->slug);
    }
    for (i = snap->code_blocks; i < app->code_blocks.len; i++) {
        TintaCodeBlock *block = TINTA_VEC_PTR(TintaCodeBlock, app->code_blocks, i);
        free(block->text);
        free(block->language);
    }
    for (i = snap->mermaid_blocks; i < app->mermaid_blocks.len; i++) {
        TintaMermaidBlock *block = TINTA_VEC_PTR(
            TintaMermaidBlock, app->mermaid_blocks, i);
        free(block->text);
    }
    app->text_runs.len = snap->text_runs;
    app->rects.len = snap->rects;
    app->lines.len = snap->lines;
    app->paths.len = snap->paths;
    app->path_points.len = snap->path_points;
    app->bitmaps.len = snap->bitmaps;
    app->svgs.len = snap->svgs;
    app->headings.len = snap->headings;
    app->code_blocks.len = snap->code_blocks;
    app->mermaid_blocks.len = snap->mermaid_blocks;
    app->svg_blocks.len = snap->svg_blocks;
    app->details_blocks.len = snap->details_blocks;
    app->horizontal_regions.len = snap->horizontal_regions;
    app->doc_text.len = snap->doc_text;
    if (app->doc_text.data) app->doc_text.data[app->doc_text.len] = 0;
    app->content_width = snap->content_width;
    app->hit_index_dirty = true;
}

static void apply_font_fallback(TintaApp *app, IDWriteTextLayout *layout) {
    if (app->font_fallback) {
        IDWriteTextLayout2 *layout2 = NULL;
        if (SUCCEEDED(layout->lpVtbl->QueryInterface(
                layout, &TINTA_IID_IDWRITE_TEXT_LAYOUT2, (void **)&layout2))) {
            layout2->lpVtbl->SetFontFallback(layout2, app->font_fallback);
            layout2->lpVtbl->Release(layout2);
        }
    }
}

static bool create_text_layout(TintaApp *app, IDWriteTextFormat *format,
                               const wchar_t *text, size_t length, float max_width,
                               IDWriteTextLayout **layout,
                               TintaDWriteTextMetrics *metrics) {
    HRESULT hr;
    if (length > UINT32_MAX) return false;
    *layout = NULL;
    hr = app->dwrite_factory->lpVtbl->CreateTextLayout(
        app->dwrite_factory, text, (UINT32)length, format, max_width, 100000.0f,
        layout);
    if (FAILED(hr) || !*layout) return false;
    apply_font_fallback(app, *layout);
    memset(metrics, 0, sizeof(*metrics));
    hr = (*layout)->lpVtbl->GetMetrics(*layout, metrics);
    if (FAILED(hr)) {
        (*layout)->lpVtbl->Release(*layout);
        *layout = NULL;
        return false;
    }
    return true;
}

static SIZE measure(TintaApp *app, IDWriteTextFormat *format,
                    const wchar_t *text, size_t length) {
    SIZE size = {0, 0};
    IDWriteTextLayout *layout = NULL;
    TintaDWriteTextMetrics metrics;
    if (create_text_layout(app, format, text ? text : L"", length,
                           100000.0f, &layout, &metrics)) {
        size.cx = (LONG)ceilf(metrics.widthIncludingTrailingWhitespace);
        size.cy = (LONG)ceilf(metrics.height);
        layout->lpVtbl->Release(layout);
    }
    return size;
}

static SIZE measure_wrapped(TintaApp *app, IDWriteTextFormat *format,
                            const wchar_t *text, size_t length,
                            float max_width) {
    SIZE size = {0, 0};
    IDWriteTextLayout *layout = NULL;
    TintaDWriteTextMetrics metrics;
    if (create_text_layout(app, format, text ? text : L"", length,
                           maxf(1, max_width), &layout, &metrics)) {
        layout->lpVtbl->SetWordWrapping(layout, TINTA_DWRITE_WORD_WRAPPING_WRAP);
        layout->lpVtbl->GetMetrics(layout, &metrics);
        size.cx = (LONG)ceilf(metrics.widthIncludingTrailingWhitespace);
        size.cy = (LONG)ceilf(metrics.height);
        layout->lpVtbl->Release(layout);
    }
    return size;
}

static bool append_run_sized_ex(TintaApp *app, const wchar_t *text, size_t length,
                                IDWriteTextFormat *format, uint32_t color,
                                float x, float y, float max_width,
                                bool wrap, const char *url, bool append_document,
                                TintaTextRun **created) {
    TintaTextRun run;
    TintaDWriteTextMetrics metrics;
    size_t old_document_length = app->doc_text.len;
    memset(&run, 0, sizeof(run));
    run.text = tinta_wcsdup_n(text, length);
    run.url = tinta_str8_dup(url ? url : "", url ? strlen(url) : 0);
    if (!run.text || !run.url) { free(run.text); free(run.url); return false; }
    if (!create_text_layout(app, format, run.text, length, max_width,
                            &run.layout, &metrics)) {
        free(run.text); free(run.url); return false;
    }
    if (wrap) {
        run.layout->lpVtbl->SetWordWrapping(
            run.layout, TINTA_DWRITE_WORD_WRAPPING_WRAP);
        if (FAILED(run.layout->lpVtbl->GetMetrics(run.layout, &metrics))) {
            run.layout->lpVtbl->Release(run.layout);
            free(run.text);
            free(run.url);
            return false;
        }
    }
    run.text_length = length; run.color = color; run.opacity = 1.0f;
    run.x = x; run.y = y;
    run.width = metrics.widthIncludingTrailingWhitespace;
    run.height = metrics.height;
    run.doc_start = app->doc_text.len; run.doc_length = append_document ? length : 0;
    run.horizontal_region = app->active_horizontal_region;
    if ((append_document && !tinta_str16_append(&app->doc_text, text, length)) ||
        !tinta_vec_push(&app->text_runs, &run)) {
        if (append_document) {
            app->doc_text.len = old_document_length;
            if (app->doc_text.data) app->doc_text.data[old_document_length] = 0;
        }
        run.layout->lpVtbl->Release(run.layout);
        free(run.text); free(run.url); return false;
    }
    track_horizontal_extent(app, x, x + run.width);
    app->hit_index_dirty = true;
    if (created) *created = TINTA_VEC_PTR(TintaTextRun, app->text_runs, app->text_runs.len - 1);
    return true;
}

static bool append_run_ex(TintaApp *app, const wchar_t *text, size_t length,
                          IDWriteTextFormat *format, uint32_t color, float x, float y,
                          const char *url, bool append_document,
                          TintaTextRun **created) {
    return append_run_sized_ex(app, text, length, format, color, x, y,
                               100000.0f, false, url, append_document, created);
}

static bool append_run(TintaApp *app, const wchar_t *text, size_t length,
                       IDWriteTextFormat *format, uint32_t color, float x, float y,
                       const char *url, TintaTextRun **created) {
    return append_run_ex(app, text, length, format, color, x, y, url, true, created);
}

#if TINTA_ENABLE_MERMAID
static bool append_run_width(TintaApp *app, const wchar_t *text, size_t length,
                             IDWriteTextFormat *format, uint32_t color,
                             float x, float y, float max_width,
                             TintaTextRun **created) {
    return append_run_sized_ex(app, text, length, format, color, x, y,
                               max_width, true, NULL, true, created);
}

static bool append_centered_run_width(
        TintaApp *app, const wchar_t *text, size_t length,
        IDWriteTextFormat *format, uint32_t color,
        float x, float y, float max_width, TintaTextRun **created) {
    TintaTextRun *run = NULL;
    if (!append_run_width(app, text, length, format, color,
                          x, y, max_width, &run))
        return false;
    run->layout->lpVtbl->SetTextAlignment(
        run->layout, TINTA_DWRITE_TEXT_ALIGNMENT_CENTER);
    run->width = max_width;
    track_horizontal_extent(app, x, x + max_width);
    if (created) *created = run;
    return true;
}
#endif

static bool add_rect(TintaApp *app, float left, float top, float right, float bottom,
                     uint32_t color, float radius, bool outline, float stroke) {
    TintaDrawRect item;
    item.rect.left = (LONG)left; item.rect.top = (LONG)top;
    item.rect.right = (LONG)right; item.rect.bottom = (LONG)bottom;
    item.color = color; item.opacity = 1.0f; item.radius = radius;
    item.outline = outline; item.stroke = stroke; item.shape = 0;
    item.layer = 0;
    item.horizontal_region = app->active_horizontal_region;
    track_horizontal_extent(app, left, right);
    return tinta_vec_push(&app->rects, &item) != NULL;
}

static bool add_rect_alpha(TintaApp *app, float left, float top,
                           float right, float bottom, uint32_t color,
                           float opacity, float radius, bool outline,
                           float stroke) {
    TintaDrawRect *item;
    if (!add_rect(app, left, top, right, bottom, color, radius,
                  outline, stroke)) return false;
    item = TINTA_VEC_PTR(TintaDrawRect, app->rects, app->rects.len - 1);
    item->opacity = opacity;
    return true;
}

#if TINTA_ENABLE_MERMAID
static bool add_shape(TintaApp *app, float left, float top, float right, float bottom,
                      uint32_t color, float opacity, TintaDrawShape shape,
                      bool outline, float stroke) {
    TintaDrawRect item;
    item.rect.left=(LONG)left; item.rect.top=(LONG)top; item.rect.right=(LONG)right; item.rect.bottom=(LONG)bottom;
    item.color=color; item.opacity=opacity;
    item.radius=shape==TINTA_DRAW_SHAPE_STADIUM?(bottom-top)*.5f:scale(app,6);
    item.outline=outline; item.stroke=stroke; item.shape=shape;
    item.layer = 2;
    item.horizontal_region = app->active_horizontal_region;
    track_horizontal_extent(app, left, right);
    return tinta_vec_push(&app->rects,&item)!=NULL;
}
#endif

static bool add_line(TintaApp *app, float x1, float y1, float x2, float y2,
                     uint32_t color, float stroke) {
    TintaDrawLine item;
    item.a.x = (LONG)x1; item.a.y = (LONG)y1; item.b.x = (LONG)x2; item.b.y = (LONG)y2;
    item.color = color; item.stroke = stroke; item.opacity = 1.0f; item.dashed = false;
    item.layer = 0;
    item.horizontal_region = app->active_horizontal_region;
    track_horizontal_extent(app, minf(x1, x2), maxf(x1, x2));
    return tinta_vec_push(&app->lines, &item) != NULL;
}

#if TINTA_ENABLE_MERMAID
static void set_recent_rect_layer(TintaApp *app, size_t count,
                                  unsigned char layer) {
    size_t start = count < app->rects.len ? app->rects.len - count : 0;
    size_t i;
    for (i = start; i < app->rects.len; i++)
        TINTA_VEC_AT(TintaDrawRect, app->rects, i).layer = layer;
}

static void set_recent_line_layer(TintaApp *app, size_t count,
                                  unsigned char layer) {
    size_t start = count < app->lines.len ? app->lines.len - count : 0;
    size_t i;
    for (i = start; i < app->lines.len; i++)
        TINTA_VEC_AT(TintaDrawLine, app->lines, i).layer = layer;
}

static bool add_connector_path(TintaApp *app, const D2D1_POINT_2F *points,
                               size_t count, uint32_t color, float stroke,
                               bool dashed) {
    TintaDrawPath item;
    size_t old_length = app->path_points.len;
    size_t i;
    float left;
    float right;
    if (!points || count < 4 || ((count - 1) % 3) != 0) return false;
    left = right = points[0].x;
    for (i = 0; i < count; i++) {
        left = minf(left, points[i].x);
        right = maxf(right, points[i].x);
        if (!tinta_vec_push(&app->path_points, &points[i])) {
            app->path_points.len = old_length;
            return false;
        }
    }
    item.point_offset = old_length;
    item.point_count = count;
    item.color = color;
    item.stroke = stroke;
    item.opacity = 1.0f;
    item.dashed = dashed;
    item.filled = false;
    item.closed = false;
    item.slice = false;
    item.cx = item.cy = item.radius = item.a0 = item.a1 = 0;
    item.layer = 1;
    item.horizontal_region = app->active_horizontal_region;
    if (!tinta_vec_push(&app->paths, &item)) {
        app->path_points.len = old_length;
        return false;
    }
    track_horizontal_extent(app, left, right);
    return true;
}
#endif


static bool add_line_alpha(TintaApp *app, float x1, float y1, float x2, float y2,
                           uint32_t color, float stroke, float opacity) {
    TintaDrawLine item;
    item.a.x = (LONG)x1; item.a.y = (LONG)y1;
    item.b.x = (LONG)x2; item.b.y = (LONG)y2;
    item.color = color; item.stroke = stroke; item.opacity = opacity; item.dashed = false;
    item.layer = 0;
    item.horizontal_region = app->active_horizontal_region;
    track_horizontal_extent(app, minf(x1, x2), maxf(x1, x2));
    return tinta_vec_push(&app->lines, &item) != NULL;
}

static bool flatten(const TintaElement *element, TintaStr8 *output) {
    size_t i;
    if (element->type == TINTA_ELEMENT_TEXT) return tinta_str8_append(output, element->text, strlen(element->text));
    if ((element->type == TINTA_ELEMENT_MATH_INLINE ||
         element->type == TINTA_ELEMENT_MATH_DISPLAY) && element->raw)
        return tinta_str8_append(output, element->raw, strlen(element->raw));
    if (element->type == TINTA_ELEMENT_MERMAID_DIAGRAM && element->text && element->text[0])
        return tinta_str8_append(output, element->text, strlen(element->text));
    if (element->type == TINTA_ELEMENT_SOFT_BREAK) return tinta_str8_append_char(output, ' ');
    if (element->type == TINTA_ELEMENT_HARD_BREAK) return tinta_str8_append_char(output, '\n');
    for (i = 0; i < element->child_count; i++) if (!flatten(element->children[i], output)) return false;
    return true;
}

static bool flatten_ruby(const TintaElement *element, TintaStr8 *base,
                         TintaStr8 *annotation) {
    size_t i;
    if (element->type == TINTA_ELEMENT_RUBY_TEXT)
        return flatten(element, annotation);
    if (element->type == TINTA_ELEMENT_TEXT)
        return tinta_str8_append(base, element->text, strlen(element->text));
    for (i = 0; i < element->child_count; i++)
        if (!flatten_ruby(element->children[i], base, annotation)) return false;
    return true;
}

static bool text_clusters(TintaApp *app, IDWriteTextFormat *format,
                          const wchar_t *text, size_t length,
                          TintaDWriteClusterMetrics **clusters,
                          UINT32 *count) {
    IDWriteTextLayout *layout = NULL;
    TintaDWriteTextMetrics text_metrics;
    *clusters = NULL;
    *count = 0;
    if (!create_text_layout(app, format, text, length, 100000.0f,
                            &layout, &text_metrics)) return false;
    layout->lpVtbl->GetClusterMetrics(layout, NULL, 0, count);
    if (!*count) {
        layout->lpVtbl->Release(layout);
        return true;
    }
    *clusters = (TintaDWriteClusterMetrics *)calloc(*count,
                                                    sizeof(**clusters));
    if (!*clusters || FAILED(layout->lpVtbl->GetClusterMetrics(
            layout, *clusters, *count, count))) {
        free(*clusters);
        *clusters = NULL;
        *count = 0;
        layout->lpVtbl->Release(layout);
        return false;
    }
    layout->lpVtbl->Release(layout);
    return true;
}

static void inline_reset_line(TintaApp *app, InlineState *state) {
    state->line_height = state->base_line_height;
    state->line_ascent = state->base_line_height * 0.78f;
    state->line_descent = state->base_line_height - state->line_ascent;
    state->line_run_start = app->text_runs.len;
    state->line_rect_start = app->rects.len;
    state->line_line_start = app->lines.len;
}

static void inline_begin(TintaApp *app, InlineState *state) {
    inline_reset_line(app, state);
}

static void inline_next_line(TintaApp *app, InlineState *state) {
    state->x = state->left;
    state->y += state->line_height;
    inline_reset_line(app, state);
}

static void inline_shift_current_line(TintaApp *app,
                                      const InlineState *state,
                                      float amount) {
    size_t i;
    if (amount <= 0) return;
    for (i = state->line_run_start; i < app->text_runs.len; i++)
        TINTA_VEC_AT(TintaTextRun, app->text_runs, i).y += amount;
    for (i = state->line_rect_start; i < app->rects.len; i++) {
        TintaDrawRect *rect = TINTA_VEC_PTR(TintaDrawRect, app->rects, i);
        rect->rect.top += (LONG)ceilf(amount);
        rect->rect.bottom += (LONG)ceilf(amount);
    }
    for (i = state->line_line_start; i < app->lines.len; i++) {
        TintaDrawLine *line = TINTA_VEC_PTR(TintaDrawLine, app->lines, i);
        line->a.y += (LONG)ceilf(amount);
        line->b.y += (LONG)ceilf(amount);
    }
    app->hit_index_dirty = true;
}

static bool add_wrapped(TintaApp *app, InlineState *state, const wchar_t *text,
                        size_t length, const InlineStyle *style) {
    size_t position = 0;
    while (position < length) {
        size_t newline = position;
        size_t line_position;
        UINT32 cluster_index = 0;
        UINT32 cluster_count = 0;
        TintaDWriteClusterMetrics *clusters = NULL;
        while (newline < length && text[newline] != L'\n') newline++;
        if (newline == position) {
            const wchar_t nl = L'\n';
            if (!tinta_str16_append(&app->doc_text, &nl, 1)) return false;
            inline_next_line(app, state); position++; continue;
        }
        if (!text_clusters(app, style->format, text + position,
                           newline - position, &clusters, &cluster_count))
            return false;
        {
            bool *can_break = (bool *)calloc(newline - position + 1,
                                             sizeof(*can_break));
            size_t cluster_char = 0;
            UINT32 mark;
            if (can_break &&
                analyze_break_opportunities(app, text + position,
                                            newline - position, can_break)) {
                for (mark = 0; mark < cluster_count; mark++) {
                    cluster_char += clusters[mark].length;
                    if (cluster_char < newline - position &&
                        can_break[cluster_char])
                        clusters[mark].canWrapLineAfter = 1;
                }
            }
            free(can_break);
        }
        line_position = position;
        while (cluster_index < cluster_count) {
            UINT32 scan = cluster_index;
            UINT32 natural_break = cluster_index;
            size_t use = 0;
            float width = 0;
            float max_width = maxf(1, state->right - state->x);
            TintaTextRun *run = NULL;
            float offset = style->script < 0 ? -state->base_line_height * 0.18f :
                           style->script > 0 ? state->base_line_height * 0.28f : 0;
            while (scan < cluster_count &&
                   width + clusters[scan].width <= max_width) {
                width += clusters[scan].width;
                if (clusters[scan].canWrapLineAfter) natural_break = scan + 1;
                scan++;
            }
            if (scan == cluster_index && state->x > state->left) {
                inline_next_line(app, state);
                continue;
            }
            if (scan == cluster_index) scan++;
            if (scan < cluster_count && natural_break > cluster_index)
                scan = natural_break;
            {
                UINT32 index;
                for (index = cluster_index; index < scan; index++)
                    use += clusters[index].length;
            }
            if (!append_run(app, text + line_position, use,
                            style->format, style->color, state->x,
                            state->y + offset, style->url, &run)) {
                free(clusters);
                return false;
            }
            run->underline = style->underline;
            run->strikethrough = style->strikethrough;
            if (style->highlight)
                add_rect(app, run->x - scale(app, 1), run->y,
                         run->x + run->width + scale(app, 1), run->y + run->height,
                         app->theme->dark ? 0x665A18 : 0xFFF0A6,
                         scale(app, 2), false, 0);
            state->line_height = maxf(state->line_height, run->height + fabsf(offset));
            line_position += use;
            cluster_index = scan;
            if (cluster_index < cluster_count) {
                while (cluster_index < cluster_count &&
                       clusters[cluster_index].isWhitespace) {
                    line_position += clusters[cluster_index].length;
                    cluster_index++;
                }
                inline_next_line(app, state);
            } else state->x += run->width;
        }
        free(clusters);
        position = newline;
        if (position < length && text[position] == L'\n') {
            const wchar_t nl = L'\n';
            if (!tinta_str16_append(&app->doc_text, &nl, 1)) return false;
            inline_next_line(app, state);
            position++;
        }
    }
    return true;
}

#if TINTA_ENABLE_MATH
static bool math_font_available(void) {
    return true;
}

static IDWriteTextFormat *create_math_format(
        TintaApp *app, float font_size, TintaMathTextStyle style) {
    const wchar_t *family = app->theme->font_family;
    TintaDWriteFontWeight weight = TINTA_DWRITE_FONT_WEIGHT_NORMAL;
    TintaDWriteFontStyle font_style = TINTA_DWRITE_FONT_STYLE_NORMAL;
    IDWriteTextFormat *format = NULL;
    if (style == TINTA_MATH_STYLE_MONO)
        family = app->theme->code_font_family;
    else if (style == TINTA_MATH_STYLE_SYMBOL)
        family = L"Cambria Math";
    if (style == TINTA_MATH_STYLE_BOLD)
        weight = TINTA_DWRITE_FONT_WEIGHT_SEMI_BOLD;
    if (style == TINTA_MATH_STYLE_ITALIC)
        font_style = TINTA_DWRITE_FONT_STYLE_ITALIC;
    if (FAILED(app->dwrite_factory->lpVtbl->CreateTextFormat(
            app->dwrite_factory, family, NULL, weight, font_style,
            TINTA_DWRITE_FONT_STRETCH_NORMAL, font_size, L"en-us", &format)) ||
        !format) return NULL;
    format->lpVtbl->SetParagraphAlignment(
        format, TINTA_DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    format->lpVtbl->SetWordWrapping(
        format, TINTA_DWRITE_WORD_WRAPPING_NO_WRAP);
    return format;
}

static bool measure_math_text(void *opaque, const char *utf8, size_t length,
                              float font_size, TintaMathTextStyle style,
                              TintaMathGlyphMetrics *result) {
    TintaApp *app = (TintaApp *)opaque;
    TintaStr16 wide = {0};
    IDWriteTextFormat *format = NULL;
    IDWriteTextLayout *layout = NULL;
    TintaDWriteTextMetrics metrics = {0};
    TintaDWriteLineMetrics line_metrics = {0};
    UINT32 actual_line_count = 0;
    bool ok = tinta_utf8_to_utf16(utf8, length, &wide);
    if (ok) format = create_math_format(app, font_size, style);
    if (ok && format)
        ok = create_text_layout(app, format, wide.data, wide.len,
                                100000.0f, &layout, &metrics);
    if (ok) {
        result->width = metrics.widthIncludingTrailingWhitespace;
        if (layout &&
            SUCCEEDED(layout->lpVtbl->GetLineMetrics(
                layout, &line_metrics, 1, &actual_line_count)) &&
            actual_line_count > 0 && line_metrics.height > 0 &&
            line_metrics.baseline > 0) {
            result->ascent = line_metrics.baseline;
            result->descent = maxf(0, line_metrics.height -
                                      line_metrics.baseline);
        } else {
            result->ascent = metrics.height * 0.78f;
            result->descent = metrics.height - result->ascent;
        }
    }
    if (layout) layout->lpVtbl->Release(layout);
    if (format) format->lpVtbl->Release(format);
    tinta_str16_destroy(&wide);
    return ok;
}

static TintaMathCacheEntry *math_cache_entry(
        TintaApp *app, const TintaElement *element,
        float font_size, bool display) {
    enum { TINTA_MATH_CACHE_LIMIT = 128 };
    TintaMathCacheEntry entry;
    TintaMathCacheEntry *cached = NULL;
    size_t i;
    for (i = 0; i < app->math_cache.len; i++) {
        TintaMathCacheEntry *candidate = TINTA_VEC_PTR(
            TintaMathCacheEntry, app->math_cache, i);
        if (candidate->element == element) {
            cached = candidate;
            break;
        }
    }
    if (!cached) {
        if (app->math_cache.len >= TINTA_MATH_CACHE_LIMIT) {
            TintaMathCacheEntry *oldest = TINTA_VEC_PTR(
                TintaMathCacheEntry, app->math_cache, 0);
            tinta_math_node_destroy(oldest->parsed.root);
            tinta_math_layout_destroy(&oldest->layout);
            memmove(app->math_cache.data,
                    (unsigned char *)app->math_cache.data +
                        sizeof(TintaMathCacheEntry),
                    (app->math_cache.len - 1) * sizeof(TintaMathCacheEntry));
            app->math_cache.len--;
        }
        memset(&entry, 0, sizeof(entry));
        entry.element = element;
        entry.parsed = tinta_math_parse(
            element->text, strlen(element->text),
            app->max_ast_nodes, app->max_ast_depth);
        if (!tinta_vec_push(&app->math_cache, &entry)) {
            tinta_math_node_destroy(entry.parsed.root);
            return NULL;
        }
        cached = TINTA_VEC_PTR(TintaMathCacheEntry, app->math_cache,
                               app->math_cache.len - 1);
    }
    if (!cached->parsed.success) return cached;
    if (!cached->layout_ready ||
        fabsf(cached->font_size - font_size) > 0.01f ||
        cached->theme_index != app->theme_index ||
        cached->display != display) {
        tinta_math_layout_destroy(&cached->layout);
        cached->font_size = font_size;
        cached->theme_index = app->theme_index;
        cached->display = display;
        cached->layout_ready = tinta_math_layout_build(
            cached->parsed.root, font_size, display,
            measure_math_text, app, &cached->layout);
    }
    return cached;
}

static bool append_math_anchor(TintaApp *app, const wchar_t *text,
                               size_t length, float x, float y,
                               float width, float height,
                               TintaTextRun **created) {
    TintaTextRun run;
    TintaDWriteTextMetrics metrics;
    size_t old_document_length = app->doc_text.len;
    memset(&run, 0, sizeof(run));
    run.text = tinta_wcsdup_n(text, length);
    run.url = tinta_str8_dup("", 0);
    if (!run.text || !run.url ||
        !create_text_layout(app, app->body_format, run.text, length,
                            100000.0f, &run.layout, &metrics)) {
        free(run.text); free(run.url);
        return false;
    }
    run.text_length = length;
    run.color = app->theme->text;
    run.opacity = 1.0f;
    run.x = x; run.y = y; run.width = width; run.height = height;
    run.doc_start = app->doc_text.len; run.doc_length = length;
    run.horizontal_region = app->active_horizontal_region;
    run.atomic = true;
    run.hidden = true;
    if (!tinta_str16_append(&app->doc_text, text, length) ||
        !tinta_vec_push(&app->text_runs, &run)) {
        app->doc_text.len = old_document_length;
        if (app->doc_text.data) app->doc_text.data[old_document_length] = 0;
        run.layout->lpVtbl->Release(run.layout);
        free(run.text); free(run.url);
        return false;
    }
    app->hit_index_dirty = true;
    if (created) *created = TINTA_VEC_PTR(
        TintaTextRun, app->text_runs, app->text_runs.len - 1);
    return true;
}

static bool emit_math_layout(TintaApp *app, const TintaMathLayout *layout,
                             const char *raw, float x, float top,
                             const InlineStyle *style) {
    TintaStr16 raw_wide = {0};
    TintaTextRun *anchor = NULL;
    size_t i;
    float baseline = top + layout->ascent;
    uint32_t color = style && style->url ? style->color : app->theme->text;
    const char *url = style ? style->url : NULL;
    if (style && style->highlight &&
        !add_rect(app, x - scale(app, 1), top,
                  x + layout->width + scale(app, 1),
                  top + layout->ascent + layout->descent,
                  app->theme->dark ? 0x665A18 : 0xFFF0A6,
                  scale(app, 2), false, 0))
        return false;
    if (!tinta_utf8_to_utf16(raw, strlen(raw), &raw_wide) ||
        !append_math_anchor(app, raw_wide.data, raw_wide.len, x, top,
                            layout->width,
                            layout->ascent + layout->descent, &anchor)) {
        tinta_str16_destroy(&raw_wide);
        return false;
    }
    if (anchor && url) {
        free(anchor->url);
        anchor->url = tinta_str8_dup(url, strlen(url));
        if (!anchor->url) {
            tinta_str16_destroy(&raw_wide);
            return false;
        }
        anchor->underline = style->underline;
    }
    tinta_str16_destroy(&raw_wide);
    for (i = 0; i < layout->primitive_count; i++) {
        const TintaMathPrimitive *primitive = &layout->primitives[i];
        if (primitive->type == TINTA_MATH_PRIMITIVE_RULE) {
            if (!add_line(app, x + primitive->x,
                          baseline + primitive->baseline,
                          x + primitive->x2, baseline + primitive->y2,
                          color,
                          maxf(1.0f, primitive->thickness))) return false;
        } else {
            TintaStr16 wide = {0};
            TintaMathGlyphMetrics glyph = {0};
            IDWriteTextFormat *format = NULL;
            TintaTextRun *run = NULL;
            bool ok = tinta_utf8_to_utf16(
                primitive->text, primitive->text_length, &wide) &&
                measure_math_text(app, primitive->text,
                    primitive->text_length, primitive->font_size,
                    primitive->style, &glyph);
            if (ok) format = create_math_format(
                app, primitive->font_size, primitive->style);
            if (ok && format)
                ok = append_run_ex(app, wide.data, wide.len, format,
                    color, x + primitive->x,
                    baseline + primitive->baseline - glyph.ascent,
                    url, false, &run);
            if (run) {
                run->decorative = true;
                if (style) {
                    run->underline = style->underline;
                    run->strikethrough = style->strikethrough;
                }
            }
            if (format) format->lpVtbl->Release(format);
            tinta_str16_destroy(&wide);
            if (!ok) return false;
        }
    }
    if (style && style->strikethrough &&
        !add_line(app, x, top + layout->ascent * 0.55f,
                  x + layout->width, top + layout->ascent * 0.55f,
                  color, maxf(1.0f, scale(app, 1))))
        return false;
    return true;
}

static bool math_layout_can_use(TintaApp *app, TintaMathCacheEntry *cached) {
    size_t remaining;
    if (!cached || !cached->parsed.success || !cached->layout_ready)
        return false;
    remaining = app->max_ast_nodes > app->ast_node_count +
                    app->math_ast_nodes_used ?
        app->max_ast_nodes - app->ast_node_count -
            app->math_ast_nodes_used : 0;
    if (cached->parsed.node_count > remaining) return false;
    app->math_ast_nodes_used += cached->parsed.node_count;
    return true;
}

static bool layout_math_block_native(TintaApp *app, const TintaElement *element,
                                     float *y, float left, float right) {
    TintaMathCacheEntry *cached;
    const TintaMathLayout *layout;
    float font_size = format_line_height(app->body_format) / 1.7f * 1.06f;
    float top_gap = ui_scale(app, 6);
    float bottom_gap = ui_scale(app, 14);
    float x;
    float top;
    size_t region_index = SIZE_MAX;
    RECT viewport;
    bool ok = false;
    if (!math_font_available()) return false;
    cached = math_cache_entry(app, element, font_size, true);
    if (!math_layout_can_use(app, cached)) return false;
    layout = &cached->layout;
    *y += top_gap;
    viewport.left = (LONG)left;
    viewport.right = (LONG)right;
    viewport.top = (LONG)*y;
    viewport.bottom = (LONG)ceilf(*y + layout->ascent + layout->descent);
    region_index = begin_horizontal_region(
        app, TINTA_HORIZONTAL_MATH, element->source_offset, viewport, true);
    if (region_index == SIZE_MAX) goto done;
    x = layout->width <= right - left ?
        left + (right - left - layout->width) * 0.5f : left;
    top = *y;
    ok = emit_math_layout(app, layout, element->raw, x, top, NULL);
    if (!ok) goto done;
    finish_horizontal_region(app, region_index);
    {
        TintaHorizontalRegion *region = horizontal_region(app, region_index);
        *y += layout->ascent + layout->descent + bottom_gap +
              (region && region->overflow ? ui_scale(app, 14) : 0);
    }
done:
    if (!ok && region_index != SIZE_MAX &&
        app->active_horizontal_region == region_index)
        finish_horizontal_region(app, region_index);
    return ok;
}

static bool layout_math_native(TintaApp *app, const TintaElement *element,
                               InlineState *state, const InlineStyle *style,
                               bool display) {
    TintaMathCacheEntry *cached;
    const TintaMathLayout *layout;
    float font_size = state->base_line_height / 1.7f;
    float x;
    float top;
    size_t region_index = SIZE_MAX;
    RECT viewport;
    bool ok = false;
    if (!math_font_available()) return false;
    if (display) font_size *= 1.06f;
    cached = math_cache_entry(app, element, font_size, display);
    if (!math_layout_can_use(app, cached)) return false;
    layout = &cached->layout;
    if (!display && state->x + layout->width > state->right &&
        state->x > state->left) inline_next_line(app, state);
    if (display) {
        if (state->x > state->left) {
            if (!tinta_str16_append(&app->doc_text, L"\n", 1)) {
                ok = false;
                goto done;
            }
            inline_next_line(app, state);
        }
        state->y += ui_scale(app, 6);
        viewport.left = (LONG)state->left;
        viewport.right = (LONG)state->right;
        viewport.top = (LONG)state->y;
        viewport.bottom = (LONG)ceilf(
            state->y + layout->ascent + layout->descent);
        region_index = begin_horizontal_region(
            app, TINTA_HORIZONTAL_MATH, element->source_offset,
            viewport, true);
        if (region_index == SIZE_MAX) { ok = false; goto done; }
        x = layout->width <= state->right - state->left ?
            state->left + (state->right - state->left - layout->width) * 0.5f :
            state->left;
        top = state->y;
    } else {
        float extra_ascent = layout->ascent - state->line_ascent;
        if (extra_ascent > 0) {
            inline_shift_current_line(app, state, extra_ascent);
            state->line_ascent = layout->ascent;
        }
        state->line_descent = maxf(state->line_descent, layout->descent);
        state->line_height = state->line_ascent + state->line_descent;
        x = state->x;
        top = state->y + state->line_ascent - layout->ascent;
    }
    ok = emit_math_layout(app, layout, element->raw, x, top, style);
    if (!ok) goto done;
    if (display) {
        TintaHorizontalRegion *region;
        finish_horizontal_region(app, region_index);
        region = horizontal_region(app, region_index);
        state->y += layout->ascent + layout->descent +
                    ui_scale(app, 14) +
                    (region && region->overflow ? ui_scale(app, 14) : 0);
        state->x = state->left;
        inline_reset_line(app, state);
        state->line_height = 0;
        if (!tinta_str16_append(&app->doc_text, L"\n", 1)) ok = false;
    } else {
        state->x += layout->width;
    }
done:
    if (!ok && region_index != SIZE_MAX &&
        app->active_horizontal_region == region_index)
        finish_horizontal_region(app, region_index);
    return ok;
}
#endif

static bool layout_math_fallback(TintaApp *app, const TintaElement *element,
                                 InlineState *state, InlineStyle *style,
                                 bool display) {
    TintaStr16 wide = {0};
    bool ok;
    if (display && state->x > state->left) {
        if (!tinta_str16_append(&app->doc_text, L"\n", 1)) return false;
        inline_next_line(app, state);
    }
    ok = tinta_utf8_to_utf16(element->raw, strlen(element->raw), &wide) &&
         add_wrapped(app, state, wide.data, wide.len, style);
    tinta_str16_destroy(&wide);
    if (ok && display) {
        if (!tinta_str16_append(&app->doc_text, L"\n", 1)) return false;
        inline_next_line(app, state);
        state->line_height = 0;
    }
    return ok;
}

static bool layout_image(TintaApp *app, const TintaElement *element,
                         float *y, float left, float right);
#if TINTA_ENABLE_SVG
static bool layout_svg_block(TintaApp *app, const TintaElement *element,
                             float *y, float left, float right);
#endif

static bool layout_inline(TintaApp *app, const TintaElement *element, InlineState *state,
                          InlineStyle style) {
    size_t i;
    if (element->type == TINTA_ELEMENT_STRONG) {
        style.bold = true;
        if (style.fixed_size)
            style.format = inline_small_format(app, style.bold, style.italic);
        else
            style.format = inline_emphasis_format(
                app, style.format, style.bold, style.italic);
    }
    if (element->type == TINTA_ELEMENT_EMPHASIS) {
        style.italic = true;
        if (style.fixed_size)
            style.format = inline_small_format(app, style.bold, style.italic);
        else
            style.format = inline_emphasis_format(
                app, style.format, style.bold, style.italic);
    }
    if (element->type == TINTA_ELEMENT_LINK) {
        style.color = app->theme->link;
        style.url = element->url;
        style.underline = true;
    }
    if (element->type == TINTA_ELEMENT_HIGHLIGHT) style.highlight = true;
    if (element->type == TINTA_ELEMENT_STRIKETHROUGH) style.strikethrough = true;
    if (element->type == TINTA_ELEMENT_SUPERSCRIPT) {
        style.format = inline_small_format(app, style.bold, style.italic);
        style.script = -1;
        style.fixed_size = true;
    }
    if (element->type == TINTA_ELEMENT_SUBSCRIPT) {
        style.format = inline_small_format(app, style.bold, style.italic);
        style.script = 1;
        style.fixed_size = true;
    }
    if (element->type == TINTA_ELEMENT_RUBY) {
        TintaStr8 base8 = {0}, annotation8 = {0};
        TintaStr16 base16 = {0}, annotation16 = {0};
        SIZE base_size, annotation_size, space_size;
        float width, annotation_x, base_x, annotation_y;
        TintaTextRun *base_run = NULL;
        bool ok = flatten_ruby(element, &base8, &annotation8) &&
            tinta_utf8_to_utf16(base8.data, base8.len, &base16) &&
            tinta_utf8_to_utf16(annotation8.data, annotation8.len, &annotation16);
        if (!ok) goto ruby_done;
        base_size = measure(app, style.format, base16.data, base16.len);
        annotation_size = measure(app, app->small_format,
                                  annotation16.data, annotation16.len);
        space_size = measure(app, style.format, L" ", 1);
        width = (float)max(base_size.cx, annotation_size.cx);
        if (state->x + width > state->right && state->x > state->left) {
            inline_next_line(app, state);
        }
        if (state->x > state->left) {
            inline_next_line(app, state);
        }
        annotation_y = state->y;
        annotation_x = state->x + (width - annotation_size.cx) * 0.5f;
        base_x = state->x + (width - base_size.cx) * 0.5f;
        if (annotation16.len && !append_run_ex(
                app, annotation16.data, annotation16.len, app->small_format,
                app->theme->syntax_comment, annotation_x, annotation_y,
                NULL, false, NULL)) {
            ok = false;
            goto ruby_done;
        }
        state->y += annotation_size.cy;
        if (!append_run(app, base16.data, base16.len, style.format, style.color,
                        base_x, state->y, style.url, &base_run)) {
            ok = false;
            goto ruby_done;
        }
        base_run->underline = style.underline;
        base_run->strikethrough = style.strikethrough;
        state->line_height = maxf(state->base_line_height, (float)base_size.cy);
        state->x += width + space_size.cx;
ruby_done:
        tinta_str8_destroy(&base8); tinta_str8_destroy(&annotation8);
        tinta_str16_destroy(&base16); tinta_str16_destroy(&annotation16);
        return ok;
    }
    if (element->type == TINTA_ELEMENT_IMAGE) {
        if (state->allow_inline_images) {
            float image_y = state->y;
            float image_left = state->x;
            float before_width = app->content_width;
            size_t bitmap_start = app->bitmaps.len;
            size_t svg_start = app->svgs.len;
            if (state->x > state->left && state->x + scale(app, 48) > state->right)
                inline_next_line(app, state);
            image_y = state->y;
            image_left = state->x;
            if (!layout_image(app, element, &image_y, image_left, state->right))
                return false;
            {
                float image_right = image_left;
                float image_bottom = image_y;
                if (app->bitmaps.len > bitmap_start) {
                    TintaDrawBitmap *item = TINTA_VEC_PTR(
                        TintaDrawBitmap, app->bitmaps, app->bitmaps.len - 1);
                    image_right = (float)item->rect.right;
                    image_bottom = (float)item->rect.bottom;
                } else if (app->svgs.len > svg_start) {
                    TintaDrawSvg *item = TINTA_VEC_PTR(
                        TintaDrawSvg, app->svgs, app->svgs.len - 1);
                    image_right = (float)item->rect.right;
                    image_bottom = (float)item->rect.bottom;
                }
                state->line_height = maxf(state->line_height,
                                          image_bottom - state->y);
                state->x = image_right + scale(app, 6);
                app->content_width = maxf(before_width, image_right);
            }
            return true;
        }
        state->x = state->left;
        if (!layout_image(app, element, &state->y, state->left, state->right)) return false;
        inline_reset_line(app, state);
        return true;
    }
    if (element->type == TINTA_ELEMENT_MATH_INLINE ||
        element->type == TINTA_ELEMENT_MATH_DISPLAY) {
        bool display = element->type == TINTA_ELEMENT_MATH_DISPLAY;
#if TINTA_ENABLE_MATH
        if (layout_math_native(app, element, state, &style, display)) return true;
#endif
        return layout_math_fallback(app, element, state, &style, display);
    }
    if (element->type == TINTA_ELEMENT_CODE) {
        TintaStr8 utf8 = {0};
        TintaStr16 wide = {0};
        IDWriteTextFormat *format = style.fixed_size ?
            inline_small_code_format(app, style.bold, style.italic) :
            inline_code_format(app, style.bold, style.italic);
        SIZE code_size;
        float vertical_offset;
        TintaTextRun *code_run = NULL;
        bool result;
        if (!flatten(element, &utf8) ||
            !tinta_utf8_to_utf16(utf8.data, utf8.len, &wide)) {
            tinta_str8_destroy(&utf8); tinta_str16_destroy(&wide); return false;
        }
        code_size = measure(app, format, wide.data, wide.len);
        if (state->x + code_size.cx > state->right && state->x > state->left) {
            inline_next_line(app, state);
        }
        add_rect(app, state->x - scale(app, 2), state->y,
                 state->x + code_size.cx + scale(app, 4),
                 state->y + state->base_line_height,
                 app->theme->code_background, scale(app, 2), false, 0);
        vertical_offset = (state->base_line_height -
                           format->lpVtbl->GetFontSize(format) * 1.2f) * 0.5f;
        result = append_run(app, wide.data, wide.len, format,
                            style.url && style.url[0] ? style.color :
                                theme_inline_code_color(app->theme),
                            state->x, state->y + maxf(0, vertical_offset),
                            style.url, &code_run);
        if (result) {
            code_run->underline = style.underline;
            code_run->strikethrough = style.strikethrough;
            state->x += code_size.cx + scale(app, 4);
        }
        tinta_str8_destroy(&utf8); tinta_str16_destroy(&wide);
        return result;
    }
    if (element->type == TINTA_ELEMENT_SOFT_BREAK) {
        wchar_t space = L' ';
        return add_wrapped(app, state, &space, 1, &style);
    }
    if (element->type == TINTA_ELEMENT_HARD_BREAK) {
        wchar_t newline = L'\n';
        return add_wrapped(app, state, &newline, 1, &style);
    }
    if (element->type == TINTA_ELEMENT_TEXT) {
        TintaStr16 wide = {0};
        bool result = tinta_utf8_to_utf16(element->text, strlen(element->text), &wide) &&
                      add_wrapped(app, state, wide.data, wide.len, &style);
        tinta_str16_destroy(&wide); return result;
    }
    for (i = 0; i < element->child_count; i++)
        if (!layout_inline(app, element->children[i], state, style)) return false;
    return true;
}

static bool layout_element(TintaApp *, const TintaElement *, float *, float, float);

static bool layout_children(TintaApp *app, const TintaElement *element,
                            float *y, float left, float right) {
    size_t i;
    for (i = 0; i < element->child_count; i++)
        if (!layout_element(app, element->children[i], y, left, right)) return false;
    return true;
}

static bool layout_paragraph(TintaApp *app, const TintaElement *element,
                             float *y, float left, float right) {
#if TINTA_ENABLE_SVG
    if (element->child_count == 1 &&
        element->children[0]->type == TINTA_ELEMENT_IMAGE) {
        const TintaElement *image = element->children[0];
        size_t resource_index = 0;
        bool ready = false;
        bool svg = tinta_svg_uri_candidate(image->url);
        if (!svg && tinta_image_resource_get(
                app, image->url, &resource_index, &ready) &&
            resource_index < app->image_resources.len) {
            const TintaImageResource *resource = TINTA_VEC_PTR(
                TintaImageResource, app->image_resources, resource_index);
            svg = resource->svg;
        }
        if (svg) return layout_svg_block(app, image, y, left, right);
    }
#endif
#if TINTA_ENABLE_MATH
    if (element->child_count == 1 &&
        element->children[0]->type == TINTA_ELEMENT_MATH_DISPLAY &&
        layout_math_block_native(app, element->children[0], y, left, right))
        return tinta_str16_append(&app->doc_text, L"\n\n", 2);
#endif
    float line_height = format_line_height(app->body_format);
    InlineState state = {left, right, left, *y, line_height, line_height};
    InlineStyle style = {
        .format = app->body_format,
        .color = app->theme->text
    };
    size_t i;
    inline_begin(app, &state);
    for (i = 0; i < element->child_count; i++)
        if (!layout_inline(app, element->children[i], &state, style)) return false;
    *y = state.y + state.line_height + scale(app, 14);
    return tinta_str16_append(&app->doc_text, L"\n\n", 2);
}

static wchar_t *heading_slug(TintaApp *app, const wchar_t *text, size_t length) {
    wchar_t *base;
    wchar_t *result;
    size_t i, out = 0, suffix = 0;
    bool pending_dash = false;
    base = (wchar_t *)calloc(length + 2, sizeof(*base));
    if (!base) return NULL;
    for (i = 0; i < length; i++) {
        wchar_t c = text[i];
        if (iswspace(c) || c == L'-') {
            if (out) pending_dash = true;
            continue;
        }
        if ((c < 128 && !iswalnum(c)) || (c >= 128 && iswpunct(c))) continue;
        if (pending_dash && out) base[out++] = L'-';
        pending_dash = false;
        base[out++] = towlower(c);
    }
    if (!out) base[out++] = L's';
    base[out] = 0;
    result = tinta_wcsdup_n(base, out);
    if (!result) { free(base); return NULL; }
    for (;;) {
        bool duplicate = false;
        for (i = 0; i < app->headings.len; i++) {
            TintaHeading *heading = TINTA_VEC_PTR(TintaHeading, app->headings, i);
            if (heading->slug && !wcscmp(heading->slug, result)) {
                duplicate = true;
                break;
            }
        }
        if (!duplicate) break;
        free(result);
        suffix++;
        {
            wchar_t number[32];
            size_t number_length;
            _snwprintf_s(number, 32, _TRUNCATE, L"-%zu", suffix);
            number_length = wcslen(number);
            result = (wchar_t *)malloc((out + number_length + 1) * sizeof(*result));
            if (!result) { free(base); return NULL; }
            memcpy(result, base, out * sizeof(*result));
            memcpy(result + out, number, (number_length + 1) * sizeof(*result));
        }
    }
    free(base);
    return result;
}

static bool layout_heading(TintaApp *app, const TintaElement *element,
                           float *y, float left, float right) {
    TintaStr8 utf8 = {0}; TintaStr16 wide = {0}; TintaHeading heading;
    InlineState state;
    int level = element->level < 1 ? 1 : element->level > 6 ? 6 : element->level;
    bool ok = flatten(element, &utf8) && tinta_utf8_to_utf16(utf8.data, utf8.len, &wide);
    if (ok) {
        float line_height;
        heading.doc_start = app->doc_text.len;
        *y += scale(app, level == 1 ? 16.0f : 20.0f);
        line_height = format_line_height(app->heading_formats[level - 1]);
        state.left = state.x = left; state.right = right; state.y = *y;
        state.line_height = line_height; state.base_line_height = line_height;
        inline_begin(app, &state);
        {
            InlineStyle style = {
                .format = app->heading_formats[level - 1],
                .color = app->theme->heading
            };
            size_t child;
            for (child = 0; ok && child < element->child_count; child++)
                ok = layout_inline(app, element->children[child],
                                   &state, style);
        }
        *y = state.y + state.line_height;
        heading.text = tinta_wcsdup_n(wide.data, wide.len);
        heading.slug = heading_slug(app, wide.data, wide.len);
        heading.level = level; heading.y = state.y;
        heading.doc_length = app->doc_text.len - heading.doc_start;
        if (!heading.text || !heading.slug || !tinta_vec_push(&app->headings, &heading)) {
            free(heading.text); free(heading.slug); ok = false;
        }
        if (level <= 2 && app->heading_rules_enabled) {
            float stroke = scale(app, level == 1 ? 2.0f : 1.0f);
            *y += scale(app, 6);
            add_line_alpha(app, left, *y, right, *y, app->theme->heading,
                           stroke, 0.3f);
            *y += stroke;
        }
        *y += scale(app, 12);
        if (!tinta_str16_append(&app->doc_text, L"\n\n", 2)) ok = false;
    }
    tinta_str8_destroy(&utf8); tinta_str16_destroy(&wide); return ok;
}

static bool layout_code(TintaApp *app, const TintaElement *element,
                        float *y, float left, float right) {
    TintaStr8 utf8 = {0}; TintaStr16 wide = {0};
    TintaStr16 language_label = {0};
    const char *language_utf8 = element->language && element->language[0] ?
        element->language : "Plain text";
    float top = *y, line_height = scale(app, 20), padding = scale(app, 12);
    float header_height = code_header_height(app);
    float block_right = left + maxf(right - left, scale(app, 240));
    bool ok = flatten(element, &utf8) &&
              tinta_utf8_to_utf16(utf8.data, utf8.len, &wide) &&
              tinta_utf8_to_utf16(language_utf8, strlen(language_utf8),
                                  &language_label);
    if (ok) {
        size_t line_start=0, line_count=1, rect_index, block_index;
        size_t region_index;
        size_t display_length = wide.len;
        float line_y=top+header_height+padding;
        float block_height;
#if TINTA_ENABLE_SYNTAX
        int language=tinta_syntax_language(element->language);
        bool block=false;
        TintaVec tokens;
        tinta_vec_init(&tokens,sizeof(TintaSyntaxToken));
#endif
        size_t scan;
        if (display_length && wide.data[display_length - 1] == L'\n') {
            display_length--;
            if (display_length && wide.data[display_length - 1] == L'\r')
                display_length--;
        }
        for (scan = 0; scan < display_length; scan++)
            if (wide.data[scan] == L'\n') line_count++;
        block_height = header_height + line_count * line_height + padding * 2;
        rect_index = app->rects.len;
        if (!add_rect(app, left, top, block_right, top + block_height,
                      app->theme->code_background, 0, false, 0)) ok = false;
        {
            TintaCodeBlock command;
            command.rect.left = (LONG)left;
            command.rect.top = (LONG)top;
            command.rect.right = (LONG)block_right;
            command.rect.bottom = (LONG)(top + block_height);
            command.text = tinta_wcsdup_n(wide.data, wide.len);
            command.language = tinta_wcsdup_n(
                language_label.data, language_label.len);
            command.horizontal_region = SIZE_MAX;
            command.collapse_state = SIZE_MAX;
            command.expansion = 1.0f;
            block_index = app->code_blocks.len;
            if (!command.text || !command.language ||
                !tinta_vec_push(&app->code_blocks, &command)) {
                free(command.text);
                free(command.language);
                ok = false;
            }
        }
        {
            RECT viewport = {
                (LONG)(left + padding),
                (LONG)(top + header_height),
                (LONG)(block_right - padding),
                (LONG)(top + block_height)
            };
        region_index = begin_horizontal_region(
            app, TINTA_HORIZONTAL_CODE, element->source_offset, viewport,
            true);
            if (region_index == SIZE_MAX) ok = false;
            else if (block_index < app->code_blocks.len) {
                TintaHorizontalRegion *region = horizontal_region(
                    app, region_index);
                TintaCodeBlock *command = TINTA_VEC_PTR(
                    TintaCodeBlock, app->code_blocks, block_index);
                command->horizontal_region = region_index;
                if (region) {
                    command->collapse_state = region->collapse_state;
                    command->expansion = region->expansion;
                }
            }
        }
        while (ok && line_start <= display_length) {
            size_t line_end = line_start;
            float x = left + padding;
            while (line_end < display_length && wide.data[line_end] != L'\n')
                line_end++;
#if TINTA_ENABLE_SYNTAX
            size_t token_index;
            if (!tinta_syntax_tokenize(wide.data + line_start,
                                       line_end - line_start, language,
                                       &block, &tokens)) {
                ok = false;
                break;
            }
            for (token_index = 0; token_index < tokens.len; token_index++) {
                TintaSyntaxToken token = TINTA_VEC_AT(
                    TintaSyntaxToken, tokens, token_index);
                TintaTextRun *run = NULL;
                uint32_t color = app->theme->code;
                switch (token.type) {
                    case TINTA_SYNTAX_KEYWORD: color = app->theme->syntax_keyword; break;
                    case TINTA_SYNTAX_STRING: color = app->theme->syntax_string; break;
                    case TINTA_SYNTAX_COMMENT: color = app->theme->syntax_comment; break;
                    case TINTA_SYNTAX_NUMBER: color = app->theme->syntax_number; break;
                    case TINTA_SYNTAX_FUNCTION: color = app->theme->syntax_function; break;
                    case TINTA_SYNTAX_TYPE: color = app->theme->syntax_type; break;
                    case TINTA_SYNTAX_CONTROL: color = app->theme->syntax_control; break;
                    case TINTA_SYNTAX_OPERATOR: color = app->theme->accent; break;
                    default: break;
                }
                if (!append_run(app, wide.data + line_start + token.start,
                                token.length, app->code_format, color, x,
                                line_y, NULL, &run)) {
                    ok = false;
                    break;
                }
                x += run->width;
            }
#else
            {
                TintaTextRun *run = NULL;
                if (!append_run(app, wide.data + line_start,
                                line_end - line_start, app->code_format,
                                app->theme->code, x, line_y, NULL, &run)) {
                    ok = false;
                    break;
                }
                x += run->width;
            }
#endif
            if (!ok) break;
            line_y += line_height;
            if (line_end == display_length) break;
            if (!tinta_str16_append(&app->doc_text, L"\n", 1)) {
                ok = false;
                break;
            }
            line_start = line_end + 1;
        }
#if TINTA_ENABLE_SYNTAX
        tinta_vec_destroy(&tokens);
#endif
        finish_horizontal_region(app, region_index);
        if (ok && region_index < app->horizontal_regions.len) {
            TintaHorizontalRegion *region = TINTA_VEC_PTR(
                TintaHorizontalRegion, app->horizontal_regions, region_index);
            float visible_bottom;
            if (region->overflow) {
                float scrollbar_height = ui_scale(app, 14);
                block_height += scrollbar_height;
                region->viewport.bottom = (LONG)(top + block_height -
                                                  scrollbar_height);
            }
            visible_bottom = top + header_height +
                (block_height - header_height) * region->expansion;
            region->viewport.bottom = min(
                region->viewport.bottom, (LONG)visible_bottom);
            TintaDrawRect *background = TINTA_VEC_PTR(TintaDrawRect, app->rects, rect_index);
            TintaCodeBlock *command = TINTA_VEC_PTR(TintaCodeBlock, app->code_blocks, block_index);
            background->rect.bottom = (LONG)visible_bottom;
            command->rect.bottom = (LONG)visible_bottom;
            command->expansion = region->expansion;
            block_height = visible_bottom - top;
        }
        if (ok) ok = tinta_str16_append(&app->doc_text, L"\n\n", 2);
        *y = top + block_height + scale(app, 14);
    }
    tinta_str8_destroy(&utf8); tinta_str16_destroy(&wide);
    tinta_str16_destroy(&language_label); return ok;
}

static bool layout_list(TintaApp *app, const TintaElement *element,
                        float *y, float left, float right) {
    size_t i;
    int number = element->start;
    for (i = 0; i < element->child_count; i++) {
        const TintaElement *item = element->children[i];
        wchar_t marker[32];
        float item_start = *y;
        float line_height = format_line_height(app->body_format);
        float item_left = left + scale(app, 24);
        InlineState state = {item_left, right, item_left, *y,
                             line_height, line_height};
        bool inline_active = false;
        size_t child;
        inline_begin(app, &state);
        if (item->task)
            wcscpy_s(marker, 32, item->task_checked ? L"\x2611 " : L"\x2610 ");
        else if (element->ordered)
            _snwprintf_s(marker, 32, _TRUNCATE, L"%d. ", number++);
        else
            wcscpy_s(marker, 32, L"• ");
        if (!append_run(app, marker, wcslen(marker), app->body_format, app->theme->text,
                        left, *y, NULL, NULL)) return false;
        for (child = 0; child < item->child_count; child++) {
            const TintaElement *content = item->children[child];
            if (content->type == TINTA_ELEMENT_PARAGRAPH) {
                size_t inline_index;
                if (inline_active) {
                    *y = state.y + state.line_height;
                    if (!tinta_str16_append(&app->doc_text, L"\n", 1))
                        return false;
                    inline_active = false;
                }
                state = (InlineState){item_left, right, item_left, *y,
                                      line_height, line_height};
                inline_begin(app, &state);
                for (inline_index = 0; inline_index < content->child_count;
                     inline_index++) {
                    InlineStyle style = {
                        .format = app->body_format,
                        .color = app->theme->text
                    };
                    if (!layout_inline(app, content->children[inline_index],
                                       &state, style)) return false;
                }
                *y = state.y + state.line_height + scale(app, 4);
                if (!tinta_str16_append(&app->doc_text, L"\n", 1))
                    return false;
            } else if (content->type == TINTA_ELEMENT_TEXT ||
                       content->type == TINTA_ELEMENT_CODE ||
                       content->type == TINTA_ELEMENT_MATH_INLINE ||
                       content->type == TINTA_ELEMENT_MATH_DISPLAY ||
                       content->type == TINTA_ELEMENT_EMPHASIS ||
                       content->type == TINTA_ELEMENT_STRONG ||
                       content->type == TINTA_ELEMENT_LINK ||
                       content->type == TINTA_ELEMENT_IMAGE ||
                       content->type == TINTA_ELEMENT_SOFT_BREAK ||
                       content->type == TINTA_ELEMENT_HARD_BREAK ||
                       content->type == TINTA_ELEMENT_RUBY ||
                       content->type == TINTA_ELEMENT_HIGHLIGHT ||
                       content->type == TINTA_ELEMENT_SUPERSCRIPT ||
                       content->type == TINTA_ELEMENT_SUBSCRIPT ||
                       content->type == TINTA_ELEMENT_STRIKETHROUGH) {
                InlineStyle style = {
                    .format = app->body_format,
                    .color = app->theme->text
                };
                if (!inline_active) {
                    state = (InlineState){item_left, right, item_left, *y,
                                          line_height, line_height};
                    inline_active = true;
                }
                if (!layout_inline(app, content, &state, style)) return false;
            } else {
                if (inline_active) {
                    *y = state.y + state.line_height + scale(app, 4);
                    if (!tinta_str16_append(&app->doc_text, L"\n", 1))
                        return false;
                    inline_active = false;
                }
                if (!layout_element(app, content, y, item_left, right)) return false;
            }
        }
        if (inline_active) {
            *y = state.y + state.line_height;
            if (!tinta_str16_append(&app->doc_text, L"\n", 1)) return false;
        }
        *y = maxf(*y, item_start + scale(app, 28));
        if ((!app->doc_text.len ||
             app->doc_text.data[app->doc_text.len - 1] != L'\n') &&
            !tinta_str16_append(&app->doc_text, L"\n", 1)) return false;
        if (!element->tight &&
            !tinta_str16_append(&app->doc_text, L"\n", 1)) return false;
    }
    *y += scale(app, 8);
    return true;
}

static float snapshot_right_edge(const TintaApp *app, const LayoutSnapshot *snap) {
    float max_right = 0;
    size_t i;
    for (i = snap->text_runs; i < app->text_runs.len; i++) {
        const TintaTextRun *run = TINTA_VEC_PTR(TintaTextRun, app->text_runs, i);
        max_right = maxf(max_right, run->x + run->width);
    }
    for (i = snap->rects; i < app->rects.len; i++) {
        const TintaDrawRect *rect = TINTA_VEC_PTR(TintaDrawRect, app->rects, i);
        max_right = maxf(max_right, (float)rect->rect.right);
    }
    for (i = snap->bitmaps; i < app->bitmaps.len; i++) {
        const TintaDrawBitmap *item = TINTA_VEC_PTR(
            TintaDrawBitmap, app->bitmaps, i);
        max_right = maxf(max_right, (float)item->rect.right);
    }
    for (i = snap->svgs; i < app->svgs.len; i++) {
        const TintaDrawSvg *item = TINTA_VEC_PTR(TintaDrawSvg, app->svgs, i);
        max_right = maxf(max_right, (float)item->rect.right);
    }
    return max_right;
}

static bool layout_table_cell(TintaApp *app, const TintaElement *cell,
                              bool header, float left, float right, float top,
                              float *bottom) {
    float line_height = format_line_height(header ? app->bold_format : app->body_format);
    InlineState state = {left, right, left, top, line_height, line_height};
    InlineStyle style = {
        .format = header ? app->bold_format : app->body_format,
        .color = header ? app->theme->heading : app->theme->text,
        .bold = header
    };
    size_t child;
    state.allow_inline_images = true;
    inline_begin(app, &state);
    for (child = 0; child < cell->child_count; child++)
        if (!layout_inline(app, cell->children[child], &state, style))
            return false;
    *bottom = state.y + state.line_height;
    return true;
}

static bool layout_table(TintaApp *app, const TintaElement *element,
                         float *y, float left, float right) {
    size_t r, c, columns = element->col_count > 0 ? (size_t)element->col_count : 1;
    float *desired = (float *)calloc(columns, sizeof(*desired));
    float *widths = (float *)calloc(columns, sizeof(*widths));
    float available = right - left;
    float desired_sum = 0, table_width;
    float padding = scale(app, 7);
    float min_col = maxf(scale(app, 40),
                         format_line_height(app->body_format) * 2.5f + padding * 2);
    TintaFitState *fit = fit_state(app, TINTA_HORIZONTAL_TABLE,
                                   element->source_offset, 0, true);
    bool fitted = fit && fit->fitted;
    bool ok = desired && widths;
    if (!ok) goto done;
    for (c = 0; c < columns; c++) desired[c] = min_col;
    for (r = 0; r < element->child_count; r++) {
        const TintaElement *row = element->children[r];
        for (c = 0; c < row->child_count && c < columns; c++) {
            LayoutSnapshot snap = take_snapshot(app);
            float bottom = 0;
            float natural;
            if (!layout_table_cell(app, row->children[c], r == 0, 0,
                                   100000.0f, 0, &bottom)) {
                rollback_to(app, &snap);
                ok = false;
                goto done;
            }
            natural = snapshot_right_edge(app, &snap) + padding * 2 + scale(app, 6);
            rollback_to(app, &snap);
            desired[c] = maxf(desired[c], natural);
        }
    }
    for (c = 0; c < columns; c++) desired_sum += desired[c];
    table_width = desired_sum;
    if (fitted && table_width > available && available > 1) {
        float k = available / table_width;
        for (c = 0; c < columns; c++) widths[c] = desired[c] * k;
        table_width = available;
    } else if (table_width <= available) {
        float extra = (available - table_width) / columns;
        for (c = 0; c < columns; c++) widths[c] = desired[c] + extra;
        table_width = available;
    } else {
        bool *fixed = (bool *)calloc(columns, sizeof(*fixed));
        float remaining = available;
        size_t unfixed = columns;
        bool changed = true;
        if (!fixed) { ok = false; goto done; }
        while (changed && unfixed) {
            float fair = remaining / unfixed;
            changed = false;
            for (c = 0; c < columns; c++) {
                if (!fixed[c] && desired[c] <= fair) {
                    fixed[c] = true;
                    remaining -= desired[c];
                    unfixed--;
                    changed = true;
                }
            }
        }
        {
            float natural_sum = 0;
            for (c = 0; c < columns; c++)
                if (!fixed[c]) natural_sum += desired[c];
            for (c = 0; c < columns; c++) {
                if (fixed[c]) widths[c] = desired[c];
                else if (unfixed)
                    widths[c] = maxf(min_col,
                        remaining * (natural_sum > 0 ? desired[c] / natural_sum : 1.0f / unfixed));
            }
        }
        free(fixed);
        table_width = 0;
        for (c = 0; c < columns; c++) table_width += widths[c];
    }
    app->content_width = maxf(app->content_width, left + table_width);
    for (r = 0; r < element->child_count; r++) {
        const TintaElement *row = element->children[r];
        float row_top = *y, row_bottom = row_top + scale(app, 36);
        float x = left;
        for (c = 0; c < row->child_count && c < columns; c++) {
            float cell_width = widths[c];
            float inner_left = x + padding;
            float inner_right = x + cell_width - padding;
            float content_left = inner_left;
            float cell_bottom = row_top + padding;
            if (row->children[c]->align == 2 || row->children[c]->align == 3) {
                LayoutSnapshot snap = take_snapshot(app);
                float measured_bottom = 0;
                if (layout_table_cell(app, row->children[c], r == 0, 0,
                                      inner_right - inner_left,
                                      0, &measured_bottom)) {
                    float content_width = minf(snapshot_right_edge(app, &snap),
                                               inner_right - inner_left);
                    if (row->children[c]->align == 2)
                        content_left = inner_left +
                            (inner_right - inner_left - content_width) * 0.5f;
                    else
                        content_left = inner_right - content_width;
                }
                rollback_to(app, &snap);
            }
            if (!layout_table_cell(app, row->children[c], r == 0, content_left,
                                   inner_right, row_top + padding, &cell_bottom)) {
                ok = false;
                goto done;
            }
            row_bottom = maxf(row_bottom, cell_bottom + padding);
            if (c + 1 < columns &&
                !tinta_str16_append(&app->doc_text, L"\t", 1)) {
                ok = false;
                goto done;
            }
            x += cell_width;
        }
        x = left;
        if (r > 0 && (r & 1) &&
            !add_rect_alpha(app, left, row_top, left + table_width, row_bottom,
                            app->theme->code_background, 0.18f, 0,
                            false, 0)) {
            ok = false;
            goto done;
        }
        for (c = 0; c < columns; c++) {
            if (!add_rect(app, x, row_top, x + widths[c], row_bottom,
                          app->theme->quote, 0, true, 1)) {
                ok = false;
                goto done;
            }
            x += widths[c];
        }
        if (!tinta_str16_append(&app->doc_text, L"\n", 1)) {
            ok = false;
            goto done;
        }
        *y = row_bottom;
    }
    *y += scale(app, 12);
    if (!tinta_str16_append(&app->doc_text, L"\n", 1)) ok = false;
    if (fit && table_width > available + 1.0f) {
        fit->candidate = true;
        fit->button = fit_button_rect(app, left, *y - scale(app, 12) - scale(app, 30),
                                      left + minf(table_width, available));
    } else if (fit) {
        fit->candidate = false;
        memset(&fit->button, 0, sizeof(fit->button));
    }
done:
    free(desired); free(widths);
    return ok;
}

static bool layout_details(TintaApp *app, const TintaElement *element,
                           float *y, float left, float right) {
    const TintaElement *summary;
    InlineState state;
    InlineStyle style;
    TintaDetailsBlock block;
    RECT viewport;
    size_t region_index;
    size_t i;
    float top = *y;
    float text_left = left + scale(app, 24);
    float line_height = format_line_height(app->bold_format);
    float summary_bottom;
    float body_top;
    float full_bottom;
    float visible_bottom;
    if (!element->child_count) return true;
    summary = element->children[0];
    state = (InlineState){text_left, right, text_left,
        top + scale(app, 6), line_height, line_height};
    inline_begin(app, &state);
    style = (InlineStyle){
        .format = app->bold_format,
        .color = app->theme->text,
        .bold = true
    };
    for (i = 0; i < summary->child_count; i++)
        if (!layout_inline(app, summary->children[i], &state, style))
            return false;
    summary_bottom = state.y + state.line_height + scale(app, 6);
    if (!tinta_str16_append(&app->doc_text, L"\n", 1)) return false;
    body_top = summary_bottom;
    full_bottom = body_top;
    viewport = (RECT){(LONG)left, (LONG)body_top,
                      (LONG)right, (LONG)body_top};
    region_index = begin_horizontal_region(
        app, TINTA_HORIZONTAL_DETAILS, element->source_offset, viewport,
        element->open);
    if (region_index == SIZE_MAX) return false;
    if (element->child_count > 1) {
        full_bottom += scale(app, 6);
        for (i = 1; i < element->child_count; i++)
            if (!layout_element(app, element->children[i], &full_bottom,
                                left + scale(app, 24), right)) return false;
    }
    memset(&block, 0, sizeof(block));
    block.summary_rect = (RECT){(LONG)left, (LONG)top,
                                (LONG)right, (LONG)summary_bottom};
    block.body_rect = (RECT){(LONG)left, (LONG)body_top,
                             (LONG)right, (LONG)full_bottom};
    {
        const TintaHorizontalRegion *region = horizontal_region_const(
            app, region_index);
        block.summary_region = region ? region->parent_region : SIZE_MAX;
    }
    block.horizontal_region = region_index;
    block.collapse_state = SIZE_MAX;
    block.expansion = 1.0f;
    {
        TintaHorizontalRegion *region = horizontal_region(app, region_index);
        if (region) {
            block.collapse_state = region->collapse_state;
            block.expansion = region->expansion;
        }
    }
    finish_horizontal_region(app, region_index);
    visible_bottom = body_top + (full_bottom - body_top) * block.expansion;
    {
        TintaHorizontalRegion *region = horizontal_region(app, region_index);
        if (region) region->viewport.bottom = (LONG)visible_bottom;
    }
    block.body_rect.bottom = (LONG)visible_bottom;
    if (!tinta_vec_push(&app->details_blocks, &block)) return false;
    *y = visible_bottom + scale(app, 8);
    if (!app->doc_text.len ||
        app->doc_text.data[app->doc_text.len - 1] != L'\n')
        if (!tinta_str16_append(&app->doc_text, L"\n", 1)) return false;
    return tinta_str16_append(&app->doc_text, L"\n", 1);
}

#if TINTA_ENABLE_MERMAID
static bool rects_overlap(D2D1_RECT_F a, D2D1_RECT_F b) {
    return a.left < b.right && a.right > b.left &&
           a.top < b.bottom && a.bottom > b.top;
}

static bool mermaid_label_collides(const TintaMermaidLayout *graph,
                                    float offset, float top,
                                    const TintaVec *labels,
                                    D2D1_RECT_F candidate) {
    size_t i;
    for (i = 0; i < graph->node_count; i++) {
        D2D1_RECT_F node = {
            graph->nodes[i].left + offset,
            graph->nodes[i].top + top,
            graph->nodes[i].right + offset,
            graph->nodes[i].bottom + top
        };
        if (rects_overlap(candidate, node)) return true;
    }
    for (i = 0; i < labels->len; i++) {
        if (rects_overlap(candidate,
                          TINTA_VEC_AT(D2D1_RECT_F, *labels, i))) return true;
    }
    return false;
}

#endif

static bool layout_image_placeholder(TintaApp *app, const TintaElement *element,
                                     float *y, float left) {
    TintaStr8 alt8 = {0};
    TintaStr16 text = {0};
    TintaTextRun *prefix_run = NULL;
    TintaTextRun *link_run = NULL;
    const wchar_t prefix[] = L"Image: ";
    bool ok = flatten(element, &alt8);
    if (ok && alt8.len)
        ok = tinta_utf8_to_utf16(alt8.data, alt8.len, &text);
    else if (ok && element->url && element->url[0])
        ok = tinta_utf8_to_utf16(element->url, strlen(element->url), &text);
    else if (ok)
        ok = tinta_str16_assign(&text, L"image", 5);
    if (ok) {
        ok = append_run(app, prefix, 7, app->italic_format,
                        app->theme->syntax_comment, left, *y, NULL,
                        &prefix_run);
    }
    if (ok) {
        float x = left + (prefix_run ? prefix_run->width : 0);
        const char *url = element->url && element->url[0] ?
                          element->url : NULL;
        ok = append_run(app, text.data, text.len, app->italic_format,
                        url ? app->theme->link : app->theme->syntax_comment,
                        x, *y, url, &link_run);
        if (link_run) link_run->underline = url != NULL;
    }
    if (ok) {
        float height = prefix_run ? prefix_run->height : 0;
        if (link_run) height = maxf(height, link_run->height);
        *y += height + scale(app, 12);
    }
    tinta_str8_destroy(&alt8);
    tinta_str16_destroy(&text);
    return ok;
}

#if TINTA_ENABLE_SVG
static bool layout_svg_link(TintaApp *app, const TintaElement *element,
                            float *y, float left) {
    TintaStr8 alt8 = {0};
    TintaStr16 text = {0};
    TintaTextRun *run = NULL;
    bool ok = flatten(element, &alt8);
    if (ok && alt8.len)
        ok = tinta_utf8_to_utf16(alt8.data, alt8.len, &text);
    else if (ok && tinta_svg_data_uri(element->url))
        ok = tinta_str16_assign(&text, L"SVG image", 9);
    else if (ok && element->url && element->url[0]) {
        const char *end = element->url + strcspn(element->url, "?#");
        const char *name = end;
        while (name > element->url && name[-1] != '/' && name[-1] != '\\')
            name--;
        if (name == end) name = element->url;
        ok = tinta_utf8_to_utf16(name, (size_t)(end - name), &text);
    } else if (ok) {
        ok = tinta_str16_assign(&text, L"SVG image", 9);
    }
    if (ok) {
        ok = append_run(app, text.data, text.len, app->italic_format,
                        app->theme->link, left, *y,
                        element->url && element->url[0] ? element->url : NULL,
                        &run);
        if (run) run->underline = true;
    }
    if (ok) *y += (run ? run->height : 0) + scale(app, 12);
    tinta_str8_destroy(&alt8);
    tinta_str16_destroy(&text);
    return ok;
}

static bool layout_svg_block(TintaApp *app, const TintaElement *element,
                             float *y, float left, float right) {
    size_t resource_index = 0;
    TintaImageResource *resource;
    TintaSvgBlock block;
    TintaDrawSvg draw;
    size_t region_index;
    size_t rect_index;
    float top = *y;
    float header = code_header_height(app);
    float padding = scale(app, 12);
    float block_right = right;
    float natural_width = scale(app, 300);
    float natural_height = scale(app, 150);
    float ratio;
    float render_width;
    float render_height;
    float visible_bottom;
    bool ready = false;
    if (!tinta_image_resource_get(app, element->url,
                                  &resource_index, &ready)) return false;
    if (resource_index >= app->image_resources.len)
        return layout_svg_link(app, element, y, left);
    resource = TINTA_VEC_PTR(TintaImageResource,
                              app->image_resources, resource_index);
    if (resource->state < 0)
        return layout_svg_link(app, element, y, left);
    if (resource->svg_width > 0 && resource->svg_height > 0) {
        natural_width = scale(app, resource->svg_width);
        natural_height = scale(app, resource->svg_height);
    }
    ratio = minf(1.0f, maxf(1, block_right - left - padding * 2) /
                              maxf(1, natural_width));
    render_width = natural_width * ratio;
    render_height = natural_height * ratio;
    rect_index = app->rects.len;
    if (!add_rect(app, left, top, block_right,
                  top + header + padding * 2 + render_height,
                  app->theme->code_background, 0, false, 0)) return false;
    {
        RECT viewport = {(LONG)left, (LONG)(top + header),
                         (LONG)block_right,
                         (LONG)(top + header + padding * 2 + render_height)};
        region_index = begin_horizontal_region(
            app, TINTA_HORIZONTAL_SVG, element->source_offset, viewport,
            true);
    }
    if (region_index == SIZE_MAX) return false;
    memset(&block, 0, sizeof(block));
    block.rect.left = (LONG)left;
    block.rect.top = (LONG)top;
    block.rect.right = (LONG)block_right;
    block.rect.bottom = (LONG)(top + header + padding * 2 + render_height);
    block.resource_index = resource_index;
    block.horizontal_region = region_index;
    block.collapse_state = SIZE_MAX;
    block.expansion = 1.0f;
    {
        TintaHorizontalRegion *region = horizontal_region(app, region_index);
        if (region) {
            block.collapse_state = region->collapse_state;
            block.expansion = region->expansion;
        }
    }
    if (!tinta_vec_push(&app->svg_blocks, &block)) return false;
    if (ready && resource->svg && resource->svg_source) {
        draw.resource_index = resource_index;
        draw.horizontal_region = region_index;
        draw.rect.left = (LONG)(left + (block_right - left - render_width) * 0.5f);
        draw.rect.top = (LONG)(top + header + padding);
        draw.rect.right = (LONG)(draw.rect.left + render_width);
        draw.rect.bottom = (LONG)(draw.rect.top + render_height);
        if (!tinta_vec_push(&app->svgs, &draw)) return false;
    }
    finish_horizontal_region(app, region_index);
    visible_bottom = top + header +
        (padding * 2 + render_height) * block.expansion;
    {
        TintaHorizontalRegion *region = horizontal_region(app, region_index);
        TintaDrawRect *background = TINTA_VEC_PTR(
            TintaDrawRect, app->rects, rect_index);
        TintaSvgBlock *stored = TINTA_VEC_PTR(
            TintaSvgBlock, app->svg_blocks, app->svg_blocks.len - 1);
        if (region) region->viewport.bottom = (LONG)visible_bottom;
        background->rect.bottom = (LONG)visible_bottom;
        stored->rect.bottom = (LONG)visible_bottom;
    }
    *y = visible_bottom + scale(app, 14);
    return tinta_str16_append(&app->doc_text, L"\n\n", 2);
}
#endif

static bool layout_image(TintaApp *app, const TintaElement *element, float *y, float left, float right) {
#if TINTA_ENABLE_IMAGES
    size_t resource_index = 0;
    TintaImageResource *resource;
    TintaDrawBitmap item;
    float ratio;
    bool ready = false;
    if (!element->url) return layout_image_placeholder(app, element, y, left);
    if (!tinta_image_resource_get(app, element->url,
                                  &resource_index, &ready))
        return false;
    if (resource_index >= app->image_resources.len) {
#if TINTA_ENABLE_SVG
        if (tinta_svg_uri_candidate(element->url))
            return layout_svg_link(app, element, y, left);
#endif
        return layout_image_placeholder(app, element, y, left);
    }
    resource = TINTA_VEC_PTR(
        TintaImageResource, app->image_resources, resource_index);
#if TINTA_ENABLE_SVG
    if (resource->state < 0 &&
        (resource->svg || tinta_svg_uri_candidate(element->url)))
        return layout_svg_link(app, element, y, left);
    if (resource->svg && resource->svg_source &&
        resource->svg_width > 0 && resource->svg_height > 0) {
        TintaDrawSvg svg;
        ratio = minf(1, (right - left) /
                        scale(app, resource->svg_width));
        svg.resource_index = resource_index;
        svg.horizontal_region = SIZE_MAX;
        svg.rect.left = (LONG)left;
        svg.rect.top = (LONG)*y;
        svg.rect.right = (LONG)(left + scale(app, resource->svg_width) * ratio);
        svg.rect.bottom = (LONG)(*y + scale(app, resource->svg_height) * ratio);
        if (!tinta_vec_push(&app->svgs, &svg)) return false;
        app->content_width = maxf(app->content_width, (float)svg.rect.right);
        *y = (float)svg.rect.bottom + scale(app, 16);
        return true;
    }
#endif
    if (!ready) return layout_image_placeholder(app, element, y, left);
    if (!resource->source || !resource->width || !resource->height)
        return layout_image_placeholder(app, element, y, left);
    ratio = minf(1, (right - left) / resource->width);
    item.resource_index = resource_index;
    item.rect.left = (LONG)left; item.rect.top = (LONG)*y;
    item.rect.right = (LONG)(left + resource->width * ratio);
    item.rect.bottom = (LONG)(*y + resource->height * ratio);
    if (!tinta_vec_push(&app->bitmaps, &item)) return false;
    app->content_width = maxf(app->content_width, (float)item.rect.right);
    *y = (float)item.rect.bottom + scale(app, 16); return true;
#else
    (void)right;
    return layout_image_placeholder(app, element, y, left);
#endif
}

#if TINTA_ENABLE_MERMAID
static TintaMermaidExtSize measure_mermaid_ext(
        void *ctx, const char *utf8, size_t len,
        const TintaMermaidTextStyle *style, float wrap_width) {
    TintaApp *app = (TintaApp *)ctx;
    TintaStr16 wide = {0};
    TintaMermaidExtSize size = {0, 0};
    IDWriteTextFormat *format = app->body_format;
    SIZE measured;
    if (style) {
        if (style->mono) format = app->code_format;
        else if (style->bold) format = app->bold_format;
        else if (style->italic) format = app->italic_format;
    }
    if (!tinta_utf8_to_utf16(utf8, len, &wide)) return size;
    if (wrap_width > 0)
        measured = measure_wrapped(app, format, wide.data, wide.len, wrap_width);
    else
        measured = measure(app, format, wide.data, wide.len);
    size.w = (float)measured.cx;
    size.h = (float)measured.cy;
    if (style && style->scale > 0 && style->scale != 1.0f) {
        size.w *= style->scale;
        size.h *= style->scale;
    }
    tinta_str16_destroy(&wide);
    return size;
}

static uint32_t mermaid_role_color(const TintaApp *app, TintaMermaidRole role,
                                   const TintaMermaidPrim *prim, float *opacity) {
    static const uint32_t series[] = {
        0x4C78A8, 0xF58518, 0x54A24B, 0xE45756, 0xB279A2,
        0x72B7B2, 0xEECA3B, 0x9D755D, 0xBAB0AC, 0x1F77B4
    };
    *opacity = 1.0f;
    switch (role) {
        case TINTA_MERMAID_ROLE_TEXT: return app->theme->text;
        case TINTA_MERMAID_ROLE_MUTED:
            *opacity = 0.55f;
            return app->theme->text;
        case TINTA_MERMAID_ROLE_STROKE:
        case TINTA_MERMAID_ROLE_ACCENT:
            return app->theme->accent ? app->theme->accent : app->theme->heading;
        case TINTA_MERMAID_ROLE_FILL:
            return app->theme->code_background;
        case TINTA_MERMAID_ROLE_ACCENT_SOFT:
            *opacity = 0.18f;
            return app->theme->accent ? app->theme->accent : app->theme->heading;
        case TINTA_MERMAID_ROLE_BACKGROUND:
            return app->theme->background;
        case TINTA_MERMAID_ROLE_SERIES:
            return series[(unsigned)(prim->series_index < 0 ? 0 :
                prim->series_index) % 10];
        case TINTA_MERMAID_ROLE_SERIES_SOFT:
            *opacity = 0.28f;
            return series[(unsigned)(prim->series_index < 0 ? 0 :
                prim->series_index) % 10];
        case TINTA_MERMAID_ROLE_CUSTOM:
            *opacity = prim->custom_a > 0 ? prim->custom_a : 1.0f;
            return ((uint32_t)(prim->custom_r * 255.0f) << 16) |
                   ((uint32_t)(prim->custom_g * 255.0f) << 8) |
                   (uint32_t)(prim->custom_b * 255.0f);
        default:
            return 0;
    }
}

static bool add_polygon_path(TintaApp *app, const TintaMermaidExtPoint *pts,
                             size_t count, uint32_t color, float opacity,
                             float stroke, bool filled, bool closed,
                             bool dashed) {
    TintaDrawPath item;
    size_t old_length = app->path_points.len;
    size_t i;
    float left, right;
    if (!pts || count < 2) return true;
    left = right = pts[0].x;
    memset(&item, 0, sizeof(item));
    for (i = 0; i < count; i++) {
        D2D1_POINT_2F point = {pts[i].x, pts[i].y};
        left = minf(left, pts[i].x);
        right = maxf(right, pts[i].x);
        if (!tinta_vec_push(&app->path_points, &point)) {
            app->path_points.len = old_length;
            return false;
        }
    }
    item.point_offset = old_length;
    item.point_count = count;
    item.color = color;
    item.stroke = stroke;
    item.opacity = opacity;
    item.dashed = dashed;
    item.filled = filled;
    item.closed = closed;
    item.layer = 2;
    item.horizontal_region = app->active_horizontal_region;
    if (!tinta_vec_push(&app->paths, &item)) {
        app->path_points.len = old_length;
        return false;
    }
    track_horizontal_extent(app, left, right);
    return true;
}

static bool add_slice_path(TintaApp *app, float cx, float cy, float radius,
                           float a0, float a1, uint32_t color, float opacity,
                           float stroke, bool filled) {
    TintaDrawPath item;
    memset(&item, 0, sizeof(item));
    item.color = color;
    item.stroke = stroke;
    item.opacity = opacity;
    item.filled = filled;
    item.slice = true;
    item.cx = cx;
    item.cy = cy;
    item.radius = radius;
    item.a0 = a0;
    item.a1 = a1;
    item.layer = 2;
    item.horizontal_region = app->active_horizontal_region;
    track_horizontal_extent(app, cx - radius, cx + radius);
    return tinta_vec_push(&app->paths, &item) != NULL;
}

static bool emit_mermaid_arrow(TintaApp *app, float x1, float y1,
                               float x2, float y2, uint32_t color,
                               float stroke, bool open_arrow) {
    float dx = x2 - x1;
    float dy = y2 - y1;
    float length = sqrtf(dx * dx + dy * dy);
    float nx, ny, size;
    if (length < 0.001f) return true;
    nx = dx / length;
    ny = dy / length;
    size = maxf(stroke * 3.0f, scale(app, 6));
    if (!add_line(app, x2, y2, x2 - nx * size + ny * size * 0.45f,
                  y2 - ny * size - nx * size * 0.45f, color, stroke))
        return false;
    if (!add_line(app, x2, y2, x2 - nx * size - ny * size * 0.45f,
                  y2 - ny * size + nx * size * 0.45f, color, stroke))
        return false;
    if (!open_arrow &&
        !add_line(app, x2 - nx * size + ny * size * 0.45f,
                  y2 - ny * size - nx * size * 0.45f,
                  x2 - nx * size - ny * size * 0.45f,
                  y2 - ny * size + nx * size * 0.45f, color, stroke))
        return false;
    (void)open_arrow;
    return true;
}

static bool emit_mermaid_prims(TintaApp *app, const TintaMermaidBuilt *built,
                               float ox, float oy) {
    size_t i;
    for (i = 0; i < built->prim_count; i++) {
        const TintaMermaidPrim *prim = &built->prims[i];
        float fill_a = 1.0f, stroke_a = 1.0f;
        uint32_t fill = mermaid_role_color(app, prim->fill, prim, &fill_a);
        uint32_t stroke = mermaid_role_color(app, prim->stroke, prim, &stroke_a);
        float x1 = ox + prim->x1, y1 = oy + prim->y1;
        float x2 = ox + prim->x2, y2 = oy + prim->y2;
        float sw = prim->stroke_width > 0 ? prim->stroke_width : scale(app, 1);
        if (prim->type == TINTA_MERMAID_PRIM_RECT ||
            prim->type == TINTA_MERMAID_PRIM_ROUNDRECT ||
            prim->type == TINTA_MERMAID_PRIM_ELLIPSE) {
            TintaDrawShape shape = prim->type == TINTA_MERMAID_PRIM_ELLIPSE ?
                TINTA_DRAW_SHAPE_ELLIPSE :
                prim->type == TINTA_MERMAID_PRIM_ROUNDRECT ?
                    TINTA_DRAW_SHAPE_ROUNDED : TINTA_DRAW_SHAPE_RECTANGLE;
            if (prim->fill != TINTA_MERMAID_ROLE_NONE &&
                !add_shape(app, x1, y1, x2, y2, fill, fill_a, shape, false, 0))
                return false;
            if (prim->stroke != TINTA_MERMAID_ROLE_NONE &&
                !add_shape(app, x1, y1, x2, y2, stroke, stroke_a, shape,
                           true, sw))
                return false;
        } else if (prim->type == TINTA_MERMAID_PRIM_LINE) {
            TintaDrawLine *line;
            if (prim->stroke != TINTA_MERMAID_ROLE_NONE &&
                !add_line_alpha(app, x1, y1, x2, y2, stroke, sw, stroke_a))
                return false;
            if (app->lines.len) {
                line = TINTA_VEC_PTR(TintaDrawLine, app->lines,
                                     app->lines.len - 1);
                line->dashed = prim->dashed;
                line->layer = 2;
            }
            if ((prim->arrow || prim->open_arrow) &&
                !emit_mermaid_arrow(app, x1, y1, x2, y2, stroke, sw,
                                    prim->open_arrow))
                return false;
        } else if (prim->type == TINTA_MERMAID_PRIM_POLYGON) {
            TintaMermaidExtPoint *shifted = NULL;
            size_t p;
            bool ok;
            if (!prim->pts || !prim->pt_count) continue;
            shifted = (TintaMermaidExtPoint *)malloc(
                prim->pt_count * sizeof(*shifted));
            if (!shifted) return false;
            for (p = 0; p < prim->pt_count; p++) {
                shifted[p].x = ox + prim->pts[p].x;
                shifted[p].y = oy + prim->pts[p].y;
            }
            ok = true;
            if (prim->fill != TINTA_MERMAID_ROLE_NONE)
                ok = add_polygon_path(app, shifted, prim->pt_count, fill,
                                      fill_a, 0, true, true, false);
            if (ok && prim->stroke != TINTA_MERMAID_ROLE_NONE)
                ok = add_polygon_path(app, shifted, prim->pt_count, stroke,
                                      stroke_a, sw, false, true, prim->dashed);
            free(shifted);
            if (!ok) return false;
        } else if (prim->type == TINTA_MERMAID_PRIM_SLICE) {
            if (prim->fill != TINTA_MERMAID_ROLE_NONE &&
                !add_slice_path(app, ox + prim->x1, oy + prim->y1, prim->radius,
                                prim->a0, prim->a1, fill, fill_a, 0, true))
                return false;
            if (prim->stroke != TINTA_MERMAID_ROLE_NONE &&
                !add_slice_path(app, ox + prim->x1, oy + prim->y1, prim->radius,
                                prim->a0, prim->a1, stroke, stroke_a, sw, false))
                return false;
        } else if (prim->type == TINTA_MERMAID_PRIM_TEXT && prim->text) {
            TintaStr16 wide = {0};
            IDWriteTextFormat *format = prim->style.mono ? app->code_format :
                prim->style.bold ? app->bold_format :
                prim->style.italic ? app->italic_format : app->body_format;
            SIZE measured;
            float tx, ty;
            TintaTextRun *run = NULL;
            if (!tinta_utf8_to_utf16(prim->text, strlen(prim->text), &wide))
                return false;
            measured = measure(app, format, wide.data, wide.len);
            tx = x1;
            ty = y1;
            if (prim->align_h == 0)
                tx = x1 + (x2 - x1 - measured.cx) * 0.5f;
            else if (prim->align_h > 0)
                tx = x2 - measured.cx;
            if (prim->align_v == 0)
                ty = y1 + (y2 - y1 - measured.cy) * 0.5f;
            else if (prim->align_v > 0)
                ty = y2 - measured.cy;
            if (!append_run_ex(app, wide.data, wide.len, format, fill,
                               tx, ty, NULL, false, &run)) {
                tinta_str16_destroy(&wide);
                return false;
            }
            if (run) {
                run->decorative = true;
                run->opacity = fill_a;
            }
            tinta_str16_destroy(&wide);
        }
    }
    return true;
}

static bool layout_mermaid_ext(TintaApp *app, const TintaElement *element,
                               float *y, float left, float right,
                               const char *source, size_t length,
                               TintaMermaidExtKind kind) {
    TintaMermaidBuilt built;
    TintaFitState *fit;
    float available = maxf(1, right - left);
    float scale_factor = scale(app, 1);
    float top = *y;
    float block_right = left + maxf(right - left, scale(app, 240));
    size_t region_index = SIZE_MAX;
    size_t mermaid_block_index = SIZE_MAX;
    RECT viewport;
    memset(&built, 0, sizeof(built));
    built = tinta_mermaid_ext_build(kind, source, length,
                                    measure_mermaid_ext, app, scale_factor);
    if (!built.ok) {
        tinta_mermaid_built_destroy(&built);
        return false;
    }
    fit = fit_state(app, TINTA_HORIZONTAL_MERMAID, element->source_offset,
                    0, true);
    if (fit && built.width > available + 1.0f) {
        fit->candidate = true;
        if (fit->fitted) {
            float shrink = available / built.width;
            tinta_mermaid_built_destroy(&built);
            built = tinta_mermaid_ext_build(
                kind, source, length, measure_mermaid_ext, app,
                scale_factor * shrink);
            if (!built.ok) {
                tinta_mermaid_built_destroy(&built);
                return false;
            }
        }
    } else if (fit) {
        fit->candidate = false;
    }
    top += code_header_height(app);
    viewport.left = (LONG)left;
    viewport.right = (LONG)block_right;
    viewport.top = (LONG)top;
    viewport.bottom = (LONG)ceilf(top + built.height);
    region_index = begin_horizontal_region(
        app, TINTA_HORIZONTAL_MERMAID, element->source_offset, viewport, true);
    if (region_index == SIZE_MAX) {
        tinta_mermaid_built_destroy(&built);
        return false;
    }
    {
        TintaStr16 wide_source = {0};
        TintaMermaidBlock block;
        if (!tinta_utf8_to_utf16(source, length, &wide_source)) {
            tinta_mermaid_built_destroy(&built);
            return false;
        }
        memset(&block, 0, sizeof(block));
        block.rect.left = (LONG)left;
        block.rect.top = (LONG)*y;
        block.rect.right = (LONG)block_right;
        block.rect.bottom = (LONG)(top + built.height);
        block.text = tinta_wcsdup_n(wide_source.data, wide_source.len);
        block.horizontal_region = region_index;
        block.collapse_state = SIZE_MAX;
        block.expansion = 1.0f;
        {
            const TintaHorizontalRegion *region = horizontal_region_const(
                app, region_index);
            if (region) {
                block.collapse_state = region->collapse_state;
                block.expansion = region->expansion;
            }
        }
        tinta_str16_destroy(&wide_source);
        if (!block.text || !tinta_vec_push(&app->mermaid_blocks, &block)) {
            free(block.text);
            tinta_mermaid_built_destroy(&built);
            return false;
        }
        mermaid_block_index = app->mermaid_blocks.len - 1;
    }
    {
        float offset = left + maxf(0, (block_right - left - built.width) * 0.5f);
        if (!emit_mermaid_prims(app, &built, offset, top)) {
            tinta_mermaid_built_destroy(&built);
            return false;
        }
    }
    finish_horizontal_region(app, region_index);
    {
        TintaHorizontalRegion *region = horizontal_region(app, region_index);
        float natural_bottom = top + built.height +
            (region && region->overflow ? ui_scale(app, 14) : 0);
        float visible_bottom = *y + code_header_height(app) +
            (natural_bottom - *y - code_header_height(app)) *
                (region ? region->expansion : 1.0f);
        if (region)
            region->viewport.bottom = min(region->viewport.bottom,
                                          (LONG)visible_bottom);
        if (mermaid_block_index < app->mermaid_blocks.len) {
            TintaMermaidBlock *block = TINTA_VEC_PTR(
                TintaMermaidBlock, app->mermaid_blocks, mermaid_block_index);
            block->rect.bottom = (LONG)visible_bottom;
            block->expansion = region ? region->expansion : 1.0f;
            if (fit && fit->candidate)
                fit->button = fit_button_rect(
                    app, (float)block->rect.left, (float)block->rect.top,
                    (float)block->rect.right);
        }
        *y = visible_bottom + scale(app, 24);
    }
    tinta_mermaid_built_destroy(&built);
    return true;
}

static bool layout_mermaid(TintaApp *app, const TintaElement *element,
                           float *y, float left, float right) {
    TintaStr8 source={0};
    TintaMermaidParseResult parsed;
    const TintaMermaidParseResult *cached;
    TintaMermaidSize *sizes = NULL;
    TintaMermaidSize *subgraph_title_sizes = NULL;
    TintaMermaidLayout graph; size_t i; float top = *y;
    size_t region_index = SIZE_MAX;
    size_t mermaid_block_index = SIZE_MAX;
    TintaVec label_boxes = {0};
    memset(&graph, 0, sizeof(graph));
    if (!tinta_vec_init(&label_boxes, sizeof(D2D1_RECT_F))) {
        tinta_vec_destroy(&label_boxes);
        return false;
    }
    if(!flatten(element,&source)) {
        tinta_vec_destroy(&label_boxes);
        return false;
    }
    {
        TintaMermaidExtKind kind = tinta_mermaid_ext_detect(
            source.data, source.len);
        if (kind != TINTA_MERMAID_EXT_NONE &&
            kind != TINTA_MERMAID_EXT_FLOWCHART) {
            bool ok;
            tinta_vec_destroy(&label_boxes);
            ok = layout_mermaid_ext(app, element, y, left, right,
                                    source.data, source.len, kind);
            tinta_str8_destroy(&source);
            if (!ok) return layout_code(app, element, y, left, right);
            return true;
        }
    }
    cached = tinta_app_mermaid_parse(app, element, source.data, source.len);
    if (!cached) goto failed;
    parsed = *cached;
    if (!parsed.success) {
        bool fallback;
        app->focus_mermaid_on_next_layout = false;
        tinta_str8_destroy(&source);
        tinta_vec_destroy(&label_boxes);
        fallback = layout_code(app, element, y, left, right);
        return fallback;
    }
    sizes = (TintaMermaidSize *)calloc(
        parsed.diagram.node_count ? parsed.diagram.node_count : 1,
        sizeof(*sizes));
    subgraph_title_sizes = (TintaMermaidSize *)calloc(
        parsed.diagram.subgraph_count ? parsed.diagram.subgraph_count : 1,
        sizeof(*subgraph_title_sizes));
    if (!sizes || !subgraph_title_sizes) goto failed;
    for (i = 0; i < parsed.diagram.node_count; i++) {
        TintaStr16 wide = {0};
        SIZE wrapped;
        float label_width = scale(app, 280);
        if (!tinta_utf8_to_utf16(parsed.diagram.nodes[i].label,
                                 strlen(parsed.diagram.nodes[i].label), &wide)) {
            tinta_str16_destroy(&wide);
            goto failed;
        }
        wrapped = measure_wrapped(app, app->body_format, wide.data, wide.len,
                                  label_width);
        sizes[i].width = maxf(scale(app, 120), wrapped.cx + scale(app, 36));
        sizes[i].height = maxf(scale(app, 52), wrapped.cy + scale(app, 24));
        if (parsed.diagram.nodes[i].shape == TINTA_MERMAID_DIAMOND) {
            sizes[i].width = maxf(sizes[i].width * 1.28f, scale(app, 150));
            sizes[i].height = maxf(sizes[i].height * 1.45f, scale(app, 82));
        } else if (parsed.diagram.nodes[i].shape == TINTA_MERMAID_HEXAGON) {
            sizes[i].width += scale(app, 40);
        } else if (parsed.diagram.nodes[i].shape == TINTA_MERMAID_CIRCLE) {
            float side = maxf(sizes[i].width, sizes[i].height);
            sizes[i].width = side;
            sizes[i].height = side;
        }
        tinta_str16_destroy(&wide);
    }
    for (i = 0; i < parsed.diagram.subgraph_count; i++) {
        TintaStr16 wide = {0};
        SIZE wrapped;
        if (!tinta_utf8_to_utf16(parsed.diagram.subgraphs[i].label,
                strlen(parsed.diagram.subgraphs[i].label), &wide)) {
            tinta_str16_destroy(&wide);
            goto failed;
        }
        wrapped = measure_wrapped(app, app->bold_format,
                                  wide.data, wide.len, scale(app, 280));
        subgraph_title_sizes[i].width = (float)wrapped.cx;
        subgraph_title_sizes[i].height = (float)wrapped.cy;
        tinta_str16_destroy(&wide);
    }
    float mermaid_rank_gap = scale(app, 78);
    {
        bool vertical = parsed.diagram.direction == TINTA_MERMAID_TOP_TO_BOTTOM ||
                        parsed.diagram.direction == TINTA_MERMAID_BOTTOM_TO_TOP;
        for (i = 0; i < parsed.diagram.edge_count; i++) {
            const char *edge_label = parsed.diagram.edges[i].label;
            TintaStr16 wide = {0};
            SIZE measured;
            float label_width;
            float label_height;
            float extent;
            if (!edge_label || !edge_label[0]) continue;
            if (!tinta_utf8_to_utf16(edge_label, strlen(edge_label), &wide)) {
                tinta_str16_destroy(&wide);
                goto failed;
            }
            measured = measure(app, app->body_format, wide.data, wide.len);
            label_width = minf(scale(app, 180),
                               maxf(scale(app, 60), measured.cx + scale(app, 12)));
            label_height = maxf(scale(app, 28), measured.cy + scale(app, 8));
            extent = vertical ? label_height : label_width;
            mermaid_rank_gap = maxf(mermaid_rank_gap, extent + scale(app, 20));
            tinta_str16_destroy(&wide);
        }
        graph = tinta_mermaid_layout(&parsed.diagram, sizes,
                                     parsed.diagram.node_count,
                                     subgraph_title_sizes,
                                     parsed.diagram.subgraph_count,
                                     scale(app, 1),
                                     scale(app, 32), mermaid_rank_gap);
    }
    if (graph.node_count != parsed.diagram.node_count ||
        graph.subgraph_count != parsed.diagram.subgraph_count) goto failed;
    {
        TintaFitState *fit = fit_state(app, TINTA_HORIZONTAL_MERMAID,
                                       element->source_offset, 0, true);
        float available = maxf(1, right - left);
        if (fit && graph.width > available + 1.0f) {
            fit->candidate = true;
            if (fit->fitted) {
                float shrink = available / graph.width;
                tinta_mermaid_layout_destroy(&graph);
                graph = tinta_mermaid_layout(&parsed.diagram, sizes,
                                             parsed.diagram.node_count,
                                             subgraph_title_sizes,
                                             parsed.diagram.subgraph_count,
                                             scale(app, 1) * shrink,
                                             scale(app, 32) * shrink,
                                             mermaid_rank_gap * shrink);
                if (graph.node_count != parsed.diagram.node_count) goto failed;
            }
        } else if (fit) {
            fit->candidate = false;
        }
    }
    {
        float block_top = top;
        float block_right = left + maxf(right - left, scale(app, 240));
        top += code_header_height(app);
        float content_top = top + 1.0f;
        RECT viewport = {(LONG)left, (LONG)top, (LONG)block_right, (LONG)top};
        float offset;
        region_index = begin_horizontal_region(
            app, TINTA_HORIZONTAL_MERMAID, element->source_offset, viewport,
            true);
        if (region_index == SIZE_MAX) goto failed;
        {
            TintaStr16 wide_source = {0};
            TintaMermaidBlock block;
            if (!tinta_utf8_to_utf16(source.data, source.len, &wide_source))
                goto failed;
            block.rect.left = (LONG)left;
            block.rect.top = (LONG)block_top;
            block.rect.right = (LONG)block_right;
            block.rect.bottom = (LONG)top;
            block.text = tinta_wcsdup_n(wide_source.data, wide_source.len);
            block.horizontal_region = region_index;
            block.collapse_state = SIZE_MAX;
            block.expansion = 1.0f;
            {
                const TintaHorizontalRegion *region = horizontal_region_const(
                    app, region_index);
                if (region) {
                    block.collapse_state = region->collapse_state;
                    block.expansion = region->expansion;
                }
            }
            tinta_str16_destroy(&wide_source);
            if (!block.text ||
                !tinta_vec_push(&app->mermaid_blocks, &block)) {
                free(block.text);
                goto failed;
            }
            mermaid_block_index = app->mermaid_blocks.len - 1;
        }
        offset = left + maxf(0, (block_right - left - graph.width) * 0.5f);
        float diagram_bottom = content_top + graph.height;
        for (i = 0; i < parsed.diagram.subgraph_count; i++) {
            const TintaMermaidSubgraph *subgraph =
                &parsed.diagram.subgraphs[i];
            const TintaMermaidStyle *class_style =
                tinta_mermaid_find_class_style(
                    &parsed.diagram, subgraph->class_name);
            TintaMermaidRect box = graph.subgraphs[i];
            uint32_t fill = subgraph->style.has_fill ?
                subgraph->style.fill.rgb :
                class_style && class_style->has_fill ?
                    class_style->fill.rgb : app->theme->code_background;
            float opacity = subgraph->style.has_fill ?
                subgraph->style.fill.alpha :
                class_style && class_style->has_fill ?
                    class_style->fill.alpha : 0.38f;
            TintaStr16 title = {0};
            SIZE title_size;
            D2D1_RECT_F title_rect;
            float title_area;
            box.left += offset; box.right += offset;
            box.top += content_top; box.bottom += content_top;
            if (!add_rect_alpha(app, box.left, box.top,
                    box.right, box.bottom, fill, opacity,
                    scale(app, 4), false, 0)) goto failed;
            if (!tinta_utf8_to_utf16(subgraph->label,
                    strlen(subgraph->label), &title)) {
                tinta_str16_destroy(&title);
                goto failed;
            }
            title_size = measure_wrapped(app, app->bold_format,
                title.data, title.len,
                maxf(1, box.right - box.left - scale(app, 40)));
            title_area = maxf(scale(app, 36),
                              title_size.cy + scale(app, 12));
            title_rect = (D2D1_RECT_F){
                box.left + scale(app, 20),
                box.top + maxf(0, (title_area - title_size.cy) * 0.5f),
                box.right - scale(app, 20),
                box.top + maxf(0, (title_area - title_size.cy) * 0.5f) +
                    title_size.cy
            };
            if (!tinta_vec_push(&label_boxes, &title_rect)) {
                tinta_str16_destroy(&title);
                goto failed;
            }
            tinta_str16_destroy(&title);
        }
        if (graph.edge_count != parsed.diagram.edge_count) goto failed;
        for (i = 0; i < parsed.diagram.edge_count; i++) {
            const TintaMermaidEdge *edge = &parsed.diagram.edges[i];
            const TintaMermaidEdgeRoute *route = &graph.edges[i];
            const TintaMermaidPoint *source_points;
            D2D1_POINT_2F *path;
            D2D1_POINT_2F tip;
            D2D1_POINT_2F previous;
            float route_dx;
            float route_dy;
            size_t p;
            if (route->point_count < 4 ||
                ((route->point_count - 1) % 3) != 0 ||
                route->point_offset + route->point_count > graph.point_count)
                goto failed;
            source_points = graph.points + route->point_offset;
            path = (D2D1_POINT_2F *)calloc(
                route->point_count, sizeof(*path));
            if (!path) goto failed;
            for (p = 0; p < route->point_count; p++) {
                path[p].x = source_points[p].x + offset;
                path[p].y = source_points[p].y + content_top;
                diagram_bottom = maxf(diagram_bottom, path[p].y);
            }
            if (!add_connector_path(app, path, route->point_count,
                    app->theme->quote, edge->stroke_scale * 1.5f,
                    edge->dashed)) {
                free(path);
                goto failed;
            }
            tip = path[route->point_count - 1];
            previous = path[route->point_count - 2];
            route_dx = tip.x - path[0].x;
            route_dy = tip.y - path[0].y;
            if(edge->directed) {
                float angle=atan2f(tip.y-previous.y,tip.x-previous.x),arrow=scale(app,9);
                if (!add_line(app,tip.x,tip.y,
                        tip.x-cosf(angle-.5f)*arrow,
                        tip.y-sinf(angle-.5f)*arrow,
                        app->theme->quote,1.5f) ||
                    !add_line(app,tip.x,tip.y,
                        tip.x-cosf(angle+.5f)*arrow,
                        tip.y-sinf(angle+.5f)*arrow,
                        app->theme->quote,1.5f)) {
                    free(path);
                    goto failed;
                }
                set_recent_line_layer(app, 2, 1);
            }
            if(edge->label && edge->label[0]) {
                TintaStr16 label={0}; SIZE label_size;
                float label_x=route->label_x+offset;
                float label_y=route->label_y+content_top;
                D2D1_RECT_F label_rect;
                int attempt;
                tinta_utf8_to_utf16(edge->label,strlen(edge->label),&label);
                label_size=measure(app,app->ui_format,label.data,label.len);
                for (attempt = 0; attempt < 9; attempt++) {
                    int magnitude = (attempt + 1) / 2;
                    float shift = attempt == 0 ? 0 :
                        scale(app, 12) * magnitude * (attempt & 1 ? 1 : -1);
                    float shifted_x = label_x;
                    float shifted_y = label_y;
                    if (fabsf(route_dx) >= fabsf(route_dy)) shifted_y += shift;
                    else shifted_x += shift;
                    label_rect = (D2D1_RECT_F){
                        shifted_x-label_size.cx*.5f-scale(app,4),
                        shifted_y-label_size.cy*.5f-scale(app,2),
                        shifted_x+label_size.cx*.5f+scale(app,4),
                        shifted_y+label_size.cy*.5f+scale(app,2)
                    };
                    if (!mermaid_label_collides(&graph, offset, content_top,
                                                &label_boxes, label_rect)) {
                        label_x = shifted_x;
                        label_y = shifted_y;
                        break;
                    }
                }
                if (!tinta_vec_push(&label_boxes, &label_rect)) {
                    tinta_str16_destroy(&label);
                    free(path);
                    goto failed;
                }
                if (!add_rect(app,label_rect.left,label_rect.top,
                              label_rect.right,label_rect.bottom,
                              app->theme->background,scale(app,2),false,0) ||
                    !add_rect(app,label_rect.left,label_rect.top,
                              label_rect.right,label_rect.bottom,
                              app->theme->quote,scale(app,2),true,
                              scale(app,1))) {
                    tinta_str16_destroy(&label);
                    free(path);
                    goto failed;
                }
                set_recent_rect_layer(app, 2, 2);
                if (!append_run(app,label.data,label.len,app->ui_format,
                                app->theme->text,
                                label_x-label_size.cx*.5f,
                                label_y-label_size.cy*.5f,NULL,NULL)) {
                    tinta_str16_destroy(&label);
                    free(path);
                    goto failed;
                }
                diagram_bottom=maxf(diagram_bottom,label_rect.bottom);
                tinta_str16_destroy(&label);
            }
            free(path);
        }
        for (i = 0; i < parsed.diagram.node_count; i++) {
            const TintaMermaidNode *node = &parsed.diagram.nodes[i]; TintaMermaidRect box = graph.nodes[i];
            const TintaMermaidStyle *class_style =
                tinta_mermaid_find_class_style(&parsed.diagram, node->class_name);
            uint32_t fill = node->style.has_fill ? node->style.fill.rgb :
                class_style && class_style->has_fill ? class_style->fill.rgb :
                app->theme->code_background;
            uint32_t stroke = node->style.has_stroke ? node->style.stroke.rgb :
                class_style && class_style->has_stroke ? class_style->stroke.rgb :
                app->theme->accent;
            uint32_t text = node->style.has_text ? node->style.text.rgb :
                class_style && class_style->has_text ? class_style->text.rgb :
                app->theme->text;
            float fill_opacity = node->style.has_fill ? node->style.fill.alpha :
                class_style && class_style->has_fill ? class_style->fill.alpha : 1.0f;
            float stroke_opacity = node->style.has_stroke ? node->style.stroke.alpha :
                class_style && class_style->has_stroke ? class_style->stroke.alpha : 1.0f;
            float text_opacity = node->style.has_text ? node->style.text.alpha :
                class_style && class_style->has_text ? class_style->text.alpha : 1.0f;
            float stroke_width = node->style.has_stroke_width ?
                node->style.stroke_width :
                class_style && class_style->has_stroke_width ?
                    class_style->stroke_width : 1.5f;
            TintaStr16 wide = {0};
            box.left += offset; box.right += offset;
            box.top += content_top; box.bottom += content_top;
            {
                TintaDrawShape shape = node->shape == TINTA_MERMAID_DIAMOND ? TINTA_DRAW_SHAPE_DIAMOND :
                            node->shape == TINTA_MERMAID_CIRCLE ? TINTA_DRAW_SHAPE_ELLIPSE :
                            node->shape == TINTA_MERMAID_HEXAGON ? TINTA_DRAW_SHAPE_HEXAGON :
                            node->shape == TINTA_MERMAID_STADIUM ? TINTA_DRAW_SHAPE_STADIUM :
                            node->shape == TINTA_MERMAID_RECTANGLE ? TINTA_DRAW_SHAPE_RECTANGLE :
                            TINTA_DRAW_SHAPE_ROUNDED;
                if (!add_shape(app,box.left,box.top,box.right,box.bottom,
                               fill,fill_opacity,shape,false,0) ||
                    !add_shape(app,box.left,box.top,box.right,box.bottom,
                               stroke,stroke_opacity,shape,true,
                               scale(app,stroke_width)))
                    goto failed;
            }
            if (!tinta_utf8_to_utf16(node->label, strlen(node->label), &wide)) {
                tinta_str16_destroy(&wide);
                goto failed;
            }
            {
                float inset_x = scale(app, 18);
                float inset_y = scale(app, 12);
                float label_width;
                float label_height;
                SIZE label_size;
                TintaTextRun *label_run = NULL;
                if (node->shape == TINTA_MERMAID_DIAMOND) {
                    inset_x = (box.right - box.left) * 0.18f;
                    inset_y = (box.bottom - box.top) * 0.18f;
                } else if (node->shape == TINTA_MERMAID_HEXAGON) {
                    inset_x = (box.right - box.left) * 0.18f;
                }
                label_width = maxf(1, box.right - box.left - inset_x * 2);
                label_height = maxf(1, box.bottom - box.top - inset_y * 2);
                label_size = measure_wrapped(app, app->body_format,
                                             wide.data, wide.len, label_width);
                if (!append_centered_run_width(
                        app, wide.data, wide.len, app->body_format, text,
                        box.left + inset_x,
                        box.top + inset_y +
                            maxf(0, (label_height - label_size.cy) * 0.5f),
                        label_width, &label_run)) {
                    tinta_str16_destroy(&wide);
                    goto failed;
                }
                label_run->opacity = text_opacity;
            }
            tinta_str16_destroy(&wide);
        }
        for (i = 0; i < parsed.diagram.subgraph_count; i++) {
            const TintaMermaidSubgraph *subgraph =
                &parsed.diagram.subgraphs[i];
            const TintaMermaidStyle *class_style =
                tinta_mermaid_find_class_style(
                    &parsed.diagram, subgraph->class_name);
            TintaMermaidRect box = graph.subgraphs[i];
            uint32_t stroke = subgraph->style.has_stroke ?
                subgraph->style.stroke.rgb :
                class_style && class_style->has_stroke ?
                    class_style->stroke.rgb : app->theme->quote;
            uint32_t text = subgraph->style.has_text ?
                subgraph->style.text.rgb :
                class_style && class_style->has_text ?
                    class_style->text.rgb : app->theme->text;
            float stroke_opacity = subgraph->style.has_stroke ?
                subgraph->style.stroke.alpha :
                class_style && class_style->has_stroke ?
                    class_style->stroke.alpha : 0.85f;
            float text_opacity = subgraph->style.has_text ?
                subgraph->style.text.alpha :
                class_style && class_style->has_text ?
                    class_style->text.alpha : 0.92f;
            float stroke_width = subgraph->style.has_stroke_width ?
                subgraph->style.stroke_width :
                class_style && class_style->has_stroke_width ?
                    class_style->stroke_width : 1.0f;
            TintaStr16 title = {0};
            SIZE title_size;
            TintaTextRun *title_run = NULL;
            float title_width;
            float title_y;
            float title_area;
            box.left += offset; box.right += offset;
            box.top += content_top; box.bottom += content_top;
            if (!add_line_alpha(app, box.left, box.top,
                    box.right, box.top, stroke,
                    scale(app, stroke_width), stroke_opacity) ||
                !add_line_alpha(app, box.right, box.top,
                    box.right, box.bottom, stroke,
                    scale(app, stroke_width), stroke_opacity) ||
                !add_line_alpha(app, box.right, box.bottom,
                    box.left, box.bottom, stroke,
                    scale(app, stroke_width), stroke_opacity) ||
                !add_line_alpha(app, box.left, box.bottom,
                    box.left, box.top, stroke,
                    scale(app, stroke_width), stroke_opacity)) goto failed;
            set_recent_line_layer(app, 4, 3);
            if (!tinta_utf8_to_utf16(subgraph->label,
                    strlen(subgraph->label), &title)) {
                tinta_str16_destroy(&title);
                goto failed;
            }
            title_width = maxf(1, box.right - box.left - scale(app, 40));
            title_size = measure_wrapped(app, app->bold_format,
                title.data, title.len, title_width);
            title_area = maxf(scale(app, 36),
                              title_size.cy + scale(app, 12));
            title_y = box.top +
                maxf(0, (title_area - title_size.cy) * 0.5f);
            if (!append_centered_run_width(app, title.data, title.len,
                    app->bold_format, text, box.left + scale(app, 20),
                    title_y, title_width, &title_run)) {
                tinta_str16_destroy(&title);
                goto failed;
            }
            if (title_run) title_run->opacity = text_opacity;
            tinta_str16_destroy(&title);
        }
        {
            TintaHorizontalRegion *region = horizontal_region(app, region_index);
            if (region) region->viewport.bottom = (LONG)diagram_bottom;
        }
        finish_horizontal_region(app, region_index);
        if (app->focus_mermaid_on_next_layout && graph.node_count) {
            bool *has_incoming = (bool *)calloc(
                parsed.diagram.node_count, sizeof(*has_incoming));
            size_t root_index = 0;
            if (has_incoming) {
                float root_center;
                TintaHorizontalRegion *region = horizontal_region(
                    app, region_index);
                for (i = 0; i < parsed.diagram.edge_count; i++) {
                    size_t target = parsed.diagram.edges[i].to;
                    if (!parsed.diagram.edges[i].to_subgraph &&
                        target < parsed.diagram.node_count)
                        has_incoming[target] = true;
                }
                for (i = 0; i < parsed.diagram.node_count; i++) {
                    if (!has_incoming[i]) {
                        root_index = i;
                        break;
                    }
                }
                root_center = offset +
                    (graph.nodes[root_index].left +
                     graph.nodes[root_index].right) * 0.5f;
                if (region) {
                    float visible = (float)(region->viewport.right -
                                            region->viewport.left);
                    float maximum = maxf(0,
                        region->content_right - region->content_left - visible);
                    region->scroll_x = minf(maxf(
                        root_center - region->content_left - visible * 0.5f,
                        0), maximum);
                }
                free(has_incoming);
            }
            app->focus_mermaid_on_next_layout = false;
        }
        {
            TintaHorizontalRegion *region = horizontal_region(
                app, region_index);
            float natural_bottom = diagram_bottom +
                (region && region->overflow ? ui_scale(app, 14) : 0);
            float visible_bottom = block_top + code_header_height(app) +
                (natural_bottom - block_top - code_header_height(app)) *
                    (region ? region->expansion : 1.0f);
            if (region)
                region->viewport.bottom = min(
                    region->viewport.bottom, (LONG)visible_bottom);
            if (mermaid_block_index < app->mermaid_blocks.len) {
                TintaMermaidBlock *block = TINTA_VEC_PTR(
                    TintaMermaidBlock, app->mermaid_blocks,
                    mermaid_block_index);
                block->rect.bottom = (LONG)visible_bottom;
                block->expansion = region ? region->expansion : 1.0f;
                {
                    TintaFitState *fit = fit_state(
                        app, TINTA_HORIZONTAL_MERMAID,
                        element->source_offset, 0, false);
                    if (fit && fit->candidate)
                        fit->button = fit_button_rect(
                            app, (float)block->rect.left, (float)block->rect.top,
                            (float)block->rect.right);
                }
            }
            *y = visible_bottom + scale(app, 24);
        }
    }
    tinta_mermaid_layout_destroy(&graph); tinta_str8_destroy(&source);
    free(sizes); free(subgraph_title_sizes);
    tinta_vec_destroy(&label_boxes);
    return true;
failed:
    app->active_horizontal_region = SIZE_MAX;
    tinta_mermaid_layout_destroy(&graph); tinta_str8_destroy(&source);
    free(sizes); free(subgraph_title_sizes);
    tinta_vec_destroy(&label_boxes);
    return false;
}
#endif

static bool add_scroll_anchor(TintaApp *app, const TintaElement *element,
                              float rendered_y) {
    TintaScrollAnchor anchor;
    TintaScrollAnchor *last;
    if (element->source_offset == SIZE_MAX) return true;
    if (app->scroll_anchors.len) {
        last = TINTA_VEC_PTR(TintaScrollAnchor, app->scroll_anchors,
                             app->scroll_anchors.len - 1);
        if (element->source_offset <= last->source_offset) return true;
    }
    anchor.source_offset = element->source_offset;
    anchor.rendered_y = rendered_y;
    return tinta_vec_push(&app->scroll_anchors, &anchor) != NULL;
}

static bool layout_frontmatter(TintaApp *app, const TintaElement *element,
                               float *y, float left, float right) {
    float chip_h = scale(app, 22);
    float pad = scale(app, 8);
    float gap = scale(app, 6);
    float x = left;
    size_t i;
    TintaStr16 title = {0};
    if (element->text && element->text[0] &&
        tinta_utf8_to_utf16(element->text, strlen(element->text), &title)) {
        TintaTextRun *run = NULL;
        SIZE size = measure(app, app->small_format, title.data, title.len);
        if (!append_run_ex(app, title.data, title.len, app->small_format,
                           app->theme->text, x, *y + (chip_h - size.cy) * 0.5f,
                           NULL, false, &run)) {
            tinta_str16_destroy(&title);
            return false;
        }
        if (run) run->opacity = 0.65f;
        x += size.cx + gap;
    }
    tinta_str16_destroy(&title);
    for (i = 0; i < element->child_count; i++) {
        const TintaElement *tag = element->children[i];
        TintaStr8 label8 = {0};
        TintaStr16 label = {0};
        SIZE size;
        if (!tag->text || !tag->text[0]) continue;
        if (!tinta_str8_append(&label8, "#", 1) ||
            !tinta_str8_append(&label8, tag->text, strlen(tag->text)) ||
            !tinta_utf8_to_utf16(label8.data, label8.len, &label)) {
            tinta_str8_destroy(&label8);
            tinta_str16_destroy(&label);
            return false;
        }
        size = measure(app, app->small_format, label.data, label.len);
        if (x + size.cx + pad * 2 > right && x > left) {
            x = left;
            *y += chip_h + gap;
        }
        if (!add_rect(app, x, *y, x + size.cx + pad * 2, *y + chip_h,
                      app->theme->code_background, scale(app, 8), false, 0) ||
            !append_run_ex(app, label.data, label.len, app->small_format,
                           app->theme->accent, x + pad,
                           *y + (chip_h - size.cy) * 0.5f, NULL, false, NULL)) {
            tinta_str8_destroy(&label8);
            tinta_str16_destroy(&label);
            return false;
        }
        x += size.cx + pad * 2 + gap;
        tinta_str8_destroy(&label8);
        tinta_str16_destroy(&label);
    }
    *y += chip_h + scale(app, 14);
    return true;
}

static RECT fit_button_rect(const TintaApp *app, float left, float top,
                            float right) {
    LONG width = (LONG)scale(app, 44);
    LONG height = (LONG)scale(app, 22);
    LONG padding = (LONG)scale(app, 8);
    LONG copy_slot = (LONG)scale(app, 78) + (LONG)scale(app, 6);
    RECT result;
    result.right = (LONG)minf(right, app->scroll_x + viewport_width(app)) -
                   padding - copy_slot;
    result.left = result.right - width;
    result.top = (LONG)top + padding;
    result.bottom = result.top + height;
    (void)left;
    return result;
}

static bool layout_element(TintaApp *app, const TintaElement *element,
                           float *y, float left, float right) {
    if (!add_scroll_anchor(app, element, *y)) return false;
    switch (element->type) {
        case TINTA_ELEMENT_DOCUMENT: return layout_children(app, element, y, left, right);
        case TINTA_ELEMENT_PARAGRAPH: return layout_paragraph(app, element, y, left, right);
        case TINTA_ELEMENT_HEADING: return layout_heading(app, element, y, left, right);
        case TINTA_ELEMENT_CODE_BLOCK:
#if TINTA_ENABLE_MERMAID
            if (element->language && !_stricmp(element->language, "mermaid"))
                return layout_mermaid(app, element, y, left, right);
#endif
            return layout_code(app, element, y, left, right);
        case TINTA_ELEMENT_MERMAID_DIAGRAM:
#if TINTA_ENABLE_MERMAID
            return layout_mermaid(app, element, y, left, right);
#else
            return layout_code(app, element, y, left, right);
#endif
        case TINTA_ELEMENT_FRONTMATTER:
            return layout_frontmatter(app, element, y, left, right);
        case TINTA_ELEMENT_BLOCK_QUOTE: {
            float top = *y;
            uint32_t bar_color = app->theme->quote;
            LayoutSnapshot content_start;
            float content_bottom;
            size_t i;
            if(element->alert_kind) {
                static const wchar_t *names[] = {
                    L"", L"\x24d8  Note", L"\U0001F4A1  Tip",
                    L"\x2757  Important", L"\x26a0  Warning",
                    L"\x26d4  Caution"
                };
                static const uint32_t light_colors[] = {
                    0, 0x0969DA, 0x1A7F37, 0x8250DF, 0x9A6700, 0xCF222E
                };
                static const uint32_t dark_colors[] = {
                    0, 0x4493F8, 0x3FB950, 0xAB7DF8, 0xD29922, 0xF85149
                };
                TintaTextRun *label=NULL;
                int alert_kind = element->alert_kind;
                if (alert_kind < 1 || alert_kind > 5) alert_kind = 1;
                bar_color = app->theme->dark ? dark_colors[alert_kind] :
                                              light_colors[alert_kind];
                if (!append_run(app,names[alert_kind],
                                wcslen(names[alert_kind]),
                                app->bold_format,bar_color,
                                left+scale(app,18),*y,NULL,&label)) return false;
                *y += label ? label->height + scale(app,4) : scale(app,24);
            }
            content_start = take_snapshot(app);
            if (!layout_children(app, element, y, left + scale(app, 18), right)) return false;
            content_bottom = top;
            for (i = content_start.text_runs; i < app->text_runs.len; i++) {
                const TintaTextRun *run = TINTA_VEC_PTR(
                    TintaTextRun, app->text_runs, i);
                content_bottom = maxf(content_bottom, run->y + run->height);
            }
            for (i = content_start.rects; i < app->rects.len; i++) {
                const TintaDrawRect *rect = TINTA_VEC_PTR(
                    TintaDrawRect, app->rects, i);
                content_bottom = maxf(content_bottom, (float)rect->rect.bottom);
            }
            return add_rect(app, left, top, left + scale(app, 4),
                            minf(*y, content_bottom), bar_color, 0, false, 0);
        }
        case TINTA_ELEMENT_LIST: return layout_list(app, element, y, left, right);
        /* MD4C omits paragraph wrappers for tight list items, so treat the
           list item itself as an inline paragraph. */
        case TINTA_ELEMENT_LIST_ITEM: return layout_paragraph(app, element, y, left, right);
        case TINTA_ELEMENT_HORIZONTAL_RULE:
            *y += scale(app, 16);
            add_line(app, left, *y, right, *y, app->theme->quote, scale(app, 1));
            *y += scale(app, 16);
            return true;
        case TINTA_ELEMENT_TABLE: return layout_table(app, element, y, left, right);
        case TINTA_ELEMENT_DETAILS: return layout_details(app, element, y, left, right);
        case TINTA_ELEMENT_SUMMARY: return layout_paragraph(app, element, y, left, right);
        case TINTA_ELEMENT_IMAGE: return layout_image(app, element, y, left, right);
        default: return element->child_count ? layout_children(app, element, y, left, right) : true;
    }
}

static void validate_document_positions(TintaApp *app) {
    if (app->selection_anchor > app->doc_text.len)
        app->selection_anchor = app->doc_text.len;
    if (app->selection_focus > app->doc_text.len)
        app->selection_focus = app->doc_text.len;
}

bool tinta_layout_document(TintaApp *app) {
    uint64_t start = performance_time_us();
    float width = viewport_width(app);
    float left = scale(app, app->page_margin_left);
    float right = scale(app, app->page_margin_right);
    float y = scale(app, app->page_margin_top);
    if (!app->document.root || width <= 0) {
        app->layout_complete = true;
        app->layout_dirty = false;
        return true;
    }
    capture_scroll_anchor(app);
    tinta_layout_clear(app); app->content_width = width;
    if (!layout_element(app, app->document.root, &y, left,
                        maxf(left + 1, width - right))) return false;
    app->content_height = y + scale(app, app->page_margin_bottom);
    app->layout_time_us = (size_t)(performance_time_us() - start);
    app->layout_next_block = app->document.root->child_count;
    app->layout_cursor_y = y;
    app->layout_complete = true;
    app->layout_chunk_posted = false;
    app->layout_dirty = false;
    validate_document_positions(app);
    restore_scroll_anchor(app, true);
    return true;
}

static bool layout_incremental_chunk(TintaApp *app, DWORD time_budget_ms,
                                     float target_y) {
    const TintaElement *root = app->document.root;
    float width = viewport_width(app);
    float left = scale(app, app->page_margin_left);
    float right = scale(app, app->page_margin_right);
    uint64_t start = performance_time_us();
    bool laid_out_block = false;
    if (!root || width <= 0) {
        if (!root) app->content_height = 0;
        app->layout_complete = true;
        app->layout_dirty = false;
        return true;
    }
    while (app->layout_next_block < root->child_count) {
        const TintaElement *block = root->children[app->layout_next_block];
        if (!layout_element(app, block, &app->layout_cursor_y, left,
                            maxf(left + 1, width - right))) return false;
        app->layout_next_block++;
        laid_out_block = true;
        if (app->layout_cursor_y >= target_y) break;
        if (performance_time_us() - start >= (uint64_t)time_budget_ms * 1000)
            break;
    }
    app->layout_time_us += (size_t)(performance_time_us() - start);
    app->layout_complete = app->layout_next_block >= root->child_count;
    if (!laid_out_block && !root->child_count) app->layout_complete = true;
    {
        float measured_height = app->layout_cursor_y +
                                scale(app, app->page_margin_bottom);
        app->content_height = app->layout_complete
                                  ? measured_height
                                  : maxf(app->content_height, measured_height);
    }
    if (app->layout_complete) validate_document_positions(app);
    restore_scroll_anchor(app, app->layout_complete);
    return true;
}

bool tinta_layout_document_viewport_first(TintaApp *app) {
    float width = viewport_width(app);
    float target_y = app->scroll_y + app->height * 2.0f;
    capture_scroll_anchor(app);
    tinta_layout_clear(app);
    app->content_width = width;
    app->layout_time_us = 0;
    app->layout_next_block = 0;
    app->layout_cursor_y = scale(app, app->page_margin_top);
    app->layout_complete = false;
    app->layout_chunk_posted = false;
    app->layout_dirty = false;
    return layout_incremental_chunk(app, 10, target_y);
}

bool tinta_layout_continue(TintaApp *app) {
    if (app->layout_dirty || app->layout_complete) return true;
    return layout_incremental_chunk(app, 8, FLT_MAX);
}

static RECT code_button_rect(const TintaApp *app, const TintaCodeBlock *block) {
    LONG width = (LONG)scale(app, 78);
    LONG height = (LONG)scale(app, 28);
    LONG padding = (LONG)scale(app, 8);
    LONG visible_right = (LONG)(app->scroll_x + viewport_width(app));
    LONG header_height = (LONG)code_header_height(app);
    RECT result;
    result.right = min(block->rect.right, visible_right) - padding;
    result.left = result.right - width;
    result.top = block->rect.top + max(0L, (header_height - height) / 2);
    result.bottom = result.top + height;
    return result;
}

static RECT mermaid_button_rect(const TintaApp *app,
                                const TintaMermaidBlock *block) {
    LONG width = (LONG)scale(app, 78);
    LONG height = (LONG)scale(app, 28);
    LONG padding = (LONG)scale(app, 8);
    LONG header_height = (LONG)code_header_height(app);
    LONG visible_right = (LONG)(app->scroll_x + viewport_width(app));
    RECT result;
    result.right = min(block->rect.right, visible_right) - padding;
    result.left = result.right - width;
    result.top = block->rect.top + max(0L, (header_height - height) / 2);
    result.bottom = result.top + height;
    return result;
}

static RECT svg_button_rect(const TintaApp *app,
                            const TintaSvgBlock *block) {
    LONG width = (LONG)scale(app, 78);
    LONG height = (LONG)scale(app, 28);
    LONG padding = (LONG)scale(app, 8);
    LONG header_height = (LONG)code_header_height(app);
    LONG visible_right = (LONG)(app->scroll_x + viewport_width(app));
    RECT result;
    result.right = min(block->rect.right, visible_right) - padding;
    result.left = result.right - width;
    result.top = block->rect.top + max(0L, (header_height - height) / 2);
    result.bottom = result.top + height;
    return result;
}

static RECT document_button_rect(const TintaApp *app) {
    LONG width = (LONG)scale(app, 78);
    LONG height = (LONG)scale(app, 28);
    LONG right_padding = (LONG)scale(
        app, app->content_height > app->height ? 20.0f : 12.0f);
    LONG top_padding = (LONG)scale(app, 12);
    RECT result;
    result.right = (LONG)(app->scroll_x + viewport_width(app)) - right_padding;
    result.left = result.right - width;
    result.top = top_padding;
    result.bottom = result.top + height;
    return result;
}

static bool point_in_block_header(const TintaApp *app, const RECT *rect,
                                  int x, int y) {
    float document_x = x - viewport_x(app) + app->scroll_x;
    float document_y = y + app->scroll_y;
    return document_x >= rect->left && document_x <= rect->right &&
           document_y >= rect->top &&
           document_y <= rect->top + code_header_height(app);
}

static int details_summary_at(const TintaApp *app, int x, int y) {
    size_t i;
    float document_x;
    float document_y;
    if (!app) return -1;
    document_x = x - viewport_x(app) + app->scroll_x;
    document_y = y + app->scroll_y;
    for (i = app->details_blocks.len; i > 0; i--) {
        const TintaDetailsBlock *block = TINTA_VEC_PTR(
            TintaDetailsBlock, app->details_blocks, i - 1);
        if ((block->summary_region == SIZE_MAX ||
             horizontal_region_point_visible(
                 app, block->summary_region, document_x, document_y)) &&
            point_in_block_header(app, &block->summary_rect, x, y))
            return (int)(i - 1);
    }
    return -1;
}

bool tinta_collapsible_header_at(const TintaApp *app, int x, int y) {
    size_t i;
    if (!app) return false;
    if (details_summary_at(app, x, y) >= 0) return true;
    for (i = app->svg_blocks.len; i > 0; i--) {
        const TintaSvgBlock *block = TINTA_VEC_PTR(
            TintaSvgBlock, app->svg_blocks, i - 1);
        if (point_in_block_header(app, &block->rect, x, y) &&
            tinta_svg_block_at(app, x, y) == (int)(i - 1)) return true;
    }
    for (i = app->mermaid_blocks.len; i > 0; i--) {
        const TintaMermaidBlock *block = TINTA_VEC_PTR(
            TintaMermaidBlock, app->mermaid_blocks, i - 1);
        if (point_in_block_header(app, &block->rect, x, y) &&
            tinta_mermaid_block_at(app, x, y) == (int)(i - 1)) return true;
    }
    for (i = app->code_blocks.len; i > 0; i--) {
        const TintaCodeBlock *block = TINTA_VEC_PTR(
            TintaCodeBlock, app->code_blocks, i - 1);
        if (point_in_block_header(app, &block->rect, x, y) &&
            tinta_code_block_at(app, x, y) == (int)(i - 1)) return true;
    }
    return false;
}

static bool toggle_collapse_state(TintaApp *app, size_t state_index,
                                  bool animate) {
    TintaBlockCollapseState *state = collapse_state(app, state_index);
    if (!state) return false;
    state->target = state->target >= 0.5f ? 0.0f : 1.0f;
    if (animate && fabsf(state->progress - state->target) > 0.0001f) {
        state->animating = true;
        app->block_animation_tick = GetTickCount64();
    } else {
        state->progress = state->target;
        state->animating = false;
    }
    app->layout_dirty = true;
    return true;
}

bool tinta_toggle_collapsible_at(TintaApp *app, int x, int y, bool animate) {
    size_t i;
    int details_index;
    if (!app) return false;
    details_index = details_summary_at(app, x, y);
    if (details_index >= 0) {
        const char *url = NULL;
        TintaDetailsBlock *block = TINTA_VEC_PTR(
            TintaDetailsBlock, app->details_blocks, (size_t)details_index);
        if (tinta_text_at(app, (float)x, (float)y, &url) && url && url[0])
            return false;
        return toggle_collapse_state(app, block->collapse_state, animate);
    }
    for (i = app->svg_blocks.len; i > 0; i--) {
        TintaSvgBlock *block = TINTA_VEC_PTR(
            TintaSvgBlock, app->svg_blocks, i - 1);
        if (point_in_block_header(app, &block->rect, x, y) &&
            tinta_svg_block_at(app, x, y) == (int)(i - 1))
            return toggle_collapse_state(app, block->collapse_state, animate);
    }
    for (i = app->mermaid_blocks.len; i > 0; i--) {
        TintaMermaidBlock *block = TINTA_VEC_PTR(
            TintaMermaidBlock, app->mermaid_blocks, i - 1);
        if (point_in_block_header(app, &block->rect, x, y) &&
            tinta_mermaid_block_at(app, x, y) == (int)(i - 1))
            return toggle_collapse_state(app, block->collapse_state, animate);
    }
    for (i = app->code_blocks.len; i > 0; i--) {
        TintaCodeBlock *block = TINTA_VEC_PTR(
            TintaCodeBlock, app->code_blocks, i - 1);
        if (point_in_block_header(app, &block->rect, x, y) &&
            tinta_code_block_at(app, x, y) == (int)(i - 1))
            return toggle_collapse_state(app, block->collapse_state, animate);
    }
    return false;
}

int tinta_code_block_at(const TintaApp *app, int x, int y) {
    size_t i;
    float document_x = x - viewport_x(app) + app->scroll_x;
    float document_y = y + app->scroll_y;
    for (i = 0; i < app->code_blocks.len; i++) {
        const TintaCodeBlock *block = TINTA_VEC_PTR(TintaCodeBlock, app->code_blocks, i);
        const TintaHorizontalRegion *region = horizontal_region_const(
            app, block->horizontal_region);
        if (region && region->parent_region != SIZE_MAX &&
            !horizontal_region_point_visible(
                app, region->parent_region, document_x, document_y))
            continue;
        if (document_x >= block->rect.left && document_x <= block->rect.right &&
            document_y >= block->rect.top && document_y <= block->rect.bottom)
            return (int)i;
    }
    return -1;
}

bool tinta_code_button_at(const TintaApp *app, int x, int y) {
    int index = tinta_code_block_at(app, x, y);
    float document_x = x - viewport_x(app) + app->scroll_x;
    float document_y = y + app->scroll_y;
    RECT button;
    if (index < 0) return false;
    button = code_button_rect(app, TINTA_VEC_PTR(TintaCodeBlock, app->code_blocks, index));
    return document_x >= button.left && document_x <= button.right &&
           document_y >= button.top && document_y <= button.bottom;
}

int tinta_mermaid_block_at(const TintaApp *app, int x, int y) {
    size_t i;
    float document_x = x - viewport_x(app) + app->scroll_x;
    float document_y = y + app->scroll_y;
    for (i = 0; i < app->mermaid_blocks.len; i++) {
        const TintaMermaidBlock *block = TINTA_VEC_PTR(
            TintaMermaidBlock, app->mermaid_blocks, i);
        const TintaHorizontalRegion *region = horizontal_region_const(
            app, block->horizontal_region);
        if (region && region->parent_region != SIZE_MAX &&
            !horizontal_region_point_visible(
                app, region->parent_region, document_x, document_y))
            continue;
        if (document_x >= block->rect.left &&
            document_x <= block->rect.right &&
            document_y >= block->rect.top &&
            document_y <= block->rect.bottom)
            return (int)i;
    }
    return -1;
}

bool tinta_mermaid_button_at(const TintaApp *app, int x, int y) {
    int index = tinta_mermaid_block_at(app, x, y);
    float document_x = x - viewport_x(app) + app->scroll_x;
    float document_y = y + app->scroll_y;
    RECT button;
    if (index < 0) return false;
    button = mermaid_button_rect(app, TINTA_VEC_PTR(
        TintaMermaidBlock, app->mermaid_blocks, index));
    return document_x >= button.left && document_x <= button.right &&
           document_y >= button.top && document_y <= button.bottom;
}

int tinta_svg_block_at(const TintaApp *app, int x, int y) {
    size_t i;
    float document_x = x - viewport_x(app) + app->scroll_x;
    float document_y = y + app->scroll_y;
    for (i = 0; i < app->svg_blocks.len; i++) {
        const TintaSvgBlock *block = TINTA_VEC_PTR(
            TintaSvgBlock, app->svg_blocks, i);
        const TintaHorizontalRegion *region = horizontal_region_const(
            app, block->horizontal_region);
        if (region && region->parent_region != SIZE_MAX &&
            !horizontal_region_point_visible(
                app, region->parent_region, document_x, document_y))
            continue;
        if (document_x >= block->rect.left &&
            document_x <= block->rect.right &&
            document_y >= block->rect.top &&
            document_y <= block->rect.bottom)
            return (int)i;
    }
    return -1;
}

bool tinta_toggle_fit_at(TintaApp *app, int x, int y) {
    float document_x;
    float document_y;
    size_t i;
    if (!app) return false;
    document_x = x - viewport_x(app) + app->scroll_x;
    document_y = y + app->scroll_y;
    for (i = 0; i < app->fit_states.len; i++) {
        TintaFitState *state = TINTA_VEC_PTR(TintaFitState, app->fit_states, i);
        if (!state->candidate || state->button.right <= state->button.left)
            continue;
        if (document_x >= state->button.left &&
            document_x <= state->button.right &&
            document_y >= state->button.top &&
            document_y <= state->button.bottom) {
            state->fitted = !state->fitted;
            app->layout_dirty = true;
            InvalidateRect(app->hwnd, NULL, FALSE);
            return true;
        }
    }
    return false;
}

bool tinta_svg_button_at(const TintaApp *app, int x, int y) {
    int index = tinta_svg_block_at(app, x, y);
    float document_x = x - viewport_x(app) + app->scroll_x;
    float document_y = y + app->scroll_y;
    RECT button;
    const TintaSvgBlock *block;
    const TintaImageResource *resource;
    if (index < 0) return false;
    block = TINTA_VEC_PTR(TintaSvgBlock, app->svg_blocks, index);
    if (block->resource_index >= app->image_resources.len) return false;
    resource = TINTA_VEC_PTR(
        TintaImageResource, app->image_resources, block->resource_index);
    if (!resource->svg_source) return false;
    button = svg_button_rect(app, block);
    return document_x >= button.left && document_x <= button.right &&
           document_y >= button.top && document_y <= button.bottom;
}

bool tinta_document_button_at(const TintaApp *app, int x, int y) {
    float document_x;
    float document_y;
    RECT button;
    if (!app || !app->document_copy_button_enabled) return false;
    document_x = x - viewport_x(app) + app->scroll_x;
    document_y = y + app->scroll_y;
    button = document_button_rect(app);
    return button.left >= app->scroll_x &&
           document_x >= button.left && document_x <= button.right &&
           document_y >= button.top && document_y <= button.bottom;
}

bool tinta_document_copy_hover_at(const TintaApp *app, int x, int y) {
    float document_x;
    float document_y;
    RECT button;
    if (!app || !app->document_copy_button_enabled || !app->tracking_mouse)
        return false;
    button = document_button_rect(app);
    if (button.left < app->scroll_x ||
        button.bottom <= app->scroll_y ||
        button.top >= app->scroll_y + app->height)
        return false;
    document_x = x - viewport_x(app) + app->scroll_x;
    document_y = y + app->scroll_y;
    return document_x >= app->scroll_x &&
           document_x <= app->scroll_x + viewport_width(app) &&
           document_y >= 0 && document_y <= scale(app, 40);
}

static D2D1_COLOR_F d2d_color(uint32_t color) {
    D2D1_COLOR_F result;
    result.r = ((color >> 16) & 0xff) / 255.0f;
    result.g = ((color >> 8) & 0xff) / 255.0f;
    result.b = (color & 0xff) / 255.0f;
    result.a = 1.0f;
    return result;
}

static void set_brush(TintaApp *app, uint32_t color) {
    D2D1_COLOR_F value = d2d_color(color);
    app->brush->lpVtbl->SetColor(app->brush, &value);
}

static void set_brush_alpha(TintaApp *app, uint32_t color, float opacity) {
    D2D1_COLOR_F value = d2d_color(color);
    value.a = opacity;
    app->brush->lpVtbl->SetColor(app->brush, &value);
}

static void set_brush_gray(TintaApp *app, float value, float opacity) {
    D2D1_COLOR_F color = {value, value, value, opacity};
    app->brush->lpVtbl->SetColor(app->brush, &color);
}

static D2D1_RECT_F d2d_rect(const RECT *rect) {
    D2D1_RECT_F result;
    result.left = (FLOAT)rect->left; result.top = (FLOAT)rect->top;
    result.right = (FLOAT)rect->right; result.bottom = (FLOAT)rect->bottom;
    return result;
}

static void fill_color(TintaApp *app, const RECT *rect, uint32_t color) {
    D2D1_RECT_F area = d2d_rect(rect);
    set_brush(app, color);
    app->render_target->lpVtbl->FillRectangle(
        app->render_target, &area, (ID2D1Brush *)app->brush);
}

static void draw_run(TintaApp *app, const TintaTextRun *run, float vx, float scroll) {
    D2D1_POINT_2F origin = {vx + run->x, run->y - scroll};
    D2D1_POINT_2F a, b;
    if (run->hidden) return;
    if (origin.y + run->height < 0 || origin.y > app->height) return;
    set_brush_alpha(app, run->color, run->opacity);
    tinta_draw_text_layout(app, origin, run->layout,
                           (ID2D1Brush *)app->brush,
                           D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
    if (run->underline || run->strikethrough) {
        float y = origin.y + run->height * (run->strikethrough ? 0.55f : 0.92f);
        a = (D2D1_POINT_2F){origin.x, y};
        b = (D2D1_POINT_2F){origin.x + run->width, y};
        app->render_target->lpVtbl->DrawLine(
            app->render_target, a, b, (ID2D1Brush *)app->brush,
            maxf(1.0f, scale(app, 1.0f)), NULL);
    }
}

static void highlight_run(TintaApp *app, const TintaTextRun *run, float vx,
                          float scroll, size_t start, size_t end, uint32_t color) {
    size_t local_start, local_end;
    FLOAT x1 = 0, y1 = 0, x2 = 0, y2 = 0;
    TintaDWriteHitTestMetrics metrics;
    RECT rect;
    if (run->y - scroll + run->height < 0 ||
        run->y - scroll > app->height ||
        end <= run->doc_start || start >= run->doc_start + run->doc_length)
        return;
    if (run->atomic) {
        rect.left = (LONG)(vx + run->x);
        rect.right = (LONG)ceilf(vx + run->x + run->width);
        rect.top = (LONG)(run->y - scroll);
        rect.bottom = (LONG)ceilf(run->y - scroll + run->height);
        fill_color(app, &rect, color);
        return;
    }
    local_start = start > run->doc_start ? start - run->doc_start : 0;
    local_end = end < run->doc_start + run->doc_length ? end - run->doc_start : run->doc_length;
    if (local_start >= local_end || local_start > UINT32_MAX || local_end > UINT32_MAX) return;
    if (FAILED(run->layout->lpVtbl->HitTestTextPosition(
            run->layout, (UINT32)local_start, FALSE, &x1, &y1, &metrics))) return;
    if (FAILED(run->layout->lpVtbl->HitTestTextPosition(
            run->layout, (UINT32)(local_end - 1), TRUE, &x2, &y2, &metrics))) return;
    rect.left = (LONG)(vx + run->x + x1);
    rect.right = (LONG)ceilf(vx + run->x + x2);
    rect.top = (LONG)(run->y - scroll);
    rect.bottom = (LONG)ceilf(run->y - scroll + run->height);
    fill_color(app, &rect, color);
}

static void immediate_text(TintaApp *app, IDWriteTextFormat *format,
                           const wchar_t *text, RECT rect, uint32_t color) {
    IDWriteTextLayout *layout = NULL;
    TintaDWriteTextMetrics metrics;
    D2D1_POINT_2F origin = {(FLOAT)rect.left, (FLOAT)rect.top};
    float width = maxf(1, (float)(rect.right - rect.left));
    float height = maxf(1, (float)(rect.bottom - rect.top));
    HRESULT hr = app->dwrite_factory->lpVtbl->CreateTextLayout(
        app->dwrite_factory, text, (UINT32)wcslen(text), format, width, height,
        &layout);
    if (FAILED(hr) || !layout) return;
    apply_font_fallback(app, layout);
    memset(&metrics, 0, sizeof(metrics));
    layout->lpVtbl->GetMetrics(layout, &metrics);
    set_brush(app, color);
    tinta_draw_text_layout(app, origin, layout,
                           (ID2D1Brush *)app->brush,
                           D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
    layout->lpVtbl->Release(layout);
}

static void immediate_text_ellipsis(TintaApp *app, IDWriteTextFormat *format,
                                    const wchar_t *text, RECT rect,
                                    uint32_t color, bool keep_end) {
    const wchar_t ellipsis[] = L"\x2026";
    size_t length = text ? wcslen(text) : 0;
    float available = maxf(1, (float)(rect.right - rect.left));
    SIZE full = measure(app, format, text ? text : L"", length);
    TintaStr16 clipped = {0};
    size_t low = 0;
    size_t high = length;
    if ((float)full.cx <= available || !length) {
        immediate_text(app, format, text ? text : L"", rect, color);
        return;
    }
    while (low < high) {
        size_t middle = low + (high - low + 1) / 2;
        SIZE part = {0};
        if (keep_end) {
            TintaStr16 candidate = {0};
            if (!tinta_str16_append(&candidate, ellipsis, 1) ||
                !tinta_str16_append(
                    &candidate, text + length - middle, middle))
                part.cx = INT_MAX;
            else
                part = measure(app, format, candidate.data, candidate.len);
            tinta_str16_destroy(&candidate);
        } else {
            TintaStr16 candidate = {0};
            if (!tinta_str16_append(&candidate, text, middle) ||
                !tinta_str16_append(&candidate, ellipsis, 1))
                part.cx = INT_MAX;
            else
                part = measure(app, format, candidate.data, candidate.len);
            tinta_str16_destroy(&candidate);
        }
        if ((float)part.cx <= available) low = middle;
        else high = middle - 1;
    }
    if (keep_end) {
        if (!tinta_str16_append(&clipped, ellipsis, 1) ||
            !tinta_str16_append(&clipped, text + length - low, low))
            tinta_str16_clear(&clipped);
    } else {
        if (!tinta_str16_append(&clipped, text, low) ||
            !tinta_str16_append(&clipped, ellipsis, 1))
            tinta_str16_clear(&clipped);
    }
    immediate_text(app, format, clipped.len ? clipped.data : ellipsis,
                   rect, color);
    tinta_str16_destroy(&clipped);
}

static bool draw_polygon(TintaApp *app, const D2D1_POINT_2F *points, UINT count,
                         bool outline, float stroke) {
    ID2D1PathGeometry *geometry = NULL;
    ID2D1GeometrySink *sink = NULL;
    HRESULT hr;
    if (count < 3) return false;
    hr = app->d2d_factory->lpVtbl->CreatePathGeometry(app->d2d_factory, &geometry);
    if (SUCCEEDED(hr)) hr = geometry->lpVtbl->Open(geometry, &sink);
    if (SUCCEEDED(hr)) {
        sink->lpVtbl->SetFillMode(sink, D2D1_FILL_MODE_WINDING);
        sink->lpVtbl->BeginFigure(sink, points[0], D2D1_FIGURE_BEGIN_FILLED);
        sink->lpVtbl->AddLines(sink, points + 1, count - 1);
        sink->lpVtbl->EndFigure(sink, D2D1_FIGURE_END_CLOSED);
        hr = sink->lpVtbl->Close(sink);
    }
    if (SUCCEEDED(hr)) {
        if (outline)
            app->render_target->lpVtbl->DrawGeometry(
                app->render_target, (ID2D1Geometry *)geometry,
                (ID2D1Brush *)app->brush, stroke, NULL);
        else
            app->render_target->lpVtbl->FillGeometry(
                app->render_target, (ID2D1Geometry *)geometry,
                (ID2D1Brush *)app->brush, NULL);
    }
    if (sink) sink->lpVtbl->Release(sink);
    if (geometry) geometry->lpVtbl->Release(geometry);
    return SUCCEEDED(hr);
}

static void draw_rect_item(TintaApp *app, const TintaDrawRect *item,
                           float vx, float scroll) {
    D2D1_RECT_F rect = {(FLOAT)item->rect.left + vx,
                        (FLOAT)item->rect.top - scroll,
                        (FLOAT)item->rect.right + vx,
                        (FLOAT)item->rect.bottom - scroll};
    if (rect.bottom < 0 || rect.top > app->height) return;
    set_brush_alpha(app, item->color, item->opacity);
    if (item->shape == TINTA_DRAW_SHAPE_ELLIPSE) {
        D2D1_ELLIPSE ellipse = {{(rect.left + rect.right) * 0.5f,
                                 (rect.top + rect.bottom) * 0.5f},
                                (rect.right - rect.left) * 0.5f,
                                (rect.bottom - rect.top) * 0.5f};
        if (item->outline)
            app->render_target->lpVtbl->DrawEllipse(
                app->render_target, &ellipse, (ID2D1Brush *)app->brush,
                item->stroke, NULL);
        else
            app->render_target->lpVtbl->FillEllipse(
                app->render_target, &ellipse, (ID2D1Brush *)app->brush);
    } else if (item->shape == TINTA_DRAW_SHAPE_DIAMOND ||
               item->shape == TINTA_DRAW_SHAPE_HEXAGON) {
        D2D1_POINT_2F points[6];
        UINT count;
        float center_x = (rect.left + rect.right) * 0.5f;
        float center_y = (rect.top + rect.bottom) * 0.5f;
        if (item->shape == TINTA_DRAW_SHAPE_DIAMOND) {
            points[0] = (D2D1_POINT_2F){center_x, rect.top};
            points[1] = (D2D1_POINT_2F){rect.right, center_y};
            points[2] = (D2D1_POINT_2F){center_x, rect.bottom};
            points[3] = (D2D1_POINT_2F){rect.left, center_y};
            count = 4;
        } else {
            float inset = (rect.right - rect.left) * 0.25f;
            points[0] = (D2D1_POINT_2F){rect.left + inset, rect.top};
            points[1] = (D2D1_POINT_2F){rect.right - inset, rect.top};
            points[2] = (D2D1_POINT_2F){rect.right, center_y};
            points[3] = (D2D1_POINT_2F){rect.right - inset, rect.bottom};
            points[4] = (D2D1_POINT_2F){rect.left + inset, rect.bottom};
            points[5] = (D2D1_POINT_2F){rect.left, center_y};
            count = 6;
        }
        draw_polygon(app, points, count, item->outline, item->stroke);
    } else if (item->shape == TINTA_DRAW_SHAPE_RECTANGLE) {
        if (item->outline)
            app->render_target->lpVtbl->DrawRectangle(
                app->render_target, &rect, (ID2D1Brush *)app->brush,
                item->stroke, NULL);
        else
            app->render_target->lpVtbl->FillRectangle(
                app->render_target, &rect, (ID2D1Brush *)app->brush);
    } else {
        D2D1_ROUNDED_RECT rounded = {rect, item->radius, item->radius};
        if (item->outline)
            app->render_target->lpVtbl->DrawRoundedRectangle(
                app->render_target, &rounded, (ID2D1Brush *)app->brush,
                item->stroke, NULL);
        else
            app->render_target->lpVtbl->FillRoundedRectangle(
                app->render_target, &rounded, (ID2D1Brush *)app->brush);
    }
}

static void draw_line_item(TintaApp *app, const TintaDrawLine *item,
                           float vx, float scroll) {
    D2D1_POINT_2F a = {vx + item->a.x, item->a.y - scroll};
    D2D1_POINT_2F b = {vx + item->b.x, item->b.y - scroll};
    if (maxf(a.y, b.y) < 0 || minf(a.y, b.y) > app->height) return;
    set_brush_alpha(app, item->color, item->opacity);
    if (item->dashed) {
        float dx=b.x-a.x,dy=b.y-a.y,length=sqrtf(dx*dx+dy*dy);
        float dash=ui_scale(app,6),gap=ui_scale(app,4),position=0;
        if(length>0.001f) {
            dx/=length;dy/=length;
            while(position<length) {
                float end=minf(position+dash,length);
                D2D1_POINT_2F dash_a={a.x+dx*position,a.y+dy*position};
                D2D1_POINT_2F dash_b={a.x+dx*end,a.y+dy*end};
                app->render_target->lpVtbl->DrawLine(
                    app->render_target,dash_a,dash_b,
                    (ID2D1Brush *)app->brush,item->stroke,NULL);
                position+=dash+gap;
            }
        }
    } else {
        app->render_target->lpVtbl->DrawLine(
            app->render_target, a, b, (ID2D1Brush *)app->brush,
            item->stroke, NULL);
    }
}

#if TINTA_ENABLE_MERMAID
static ID2D1StrokeStyle *mermaid_dashed_stroke(TintaApp *app) {
    if (!app->dashed_stroke) {
        D2D1_STROKE_STYLE_PROPERTIES properties;
        FLOAT dashes[2] = {4.0f, 3.0f};
        memset(&properties, 0, sizeof(properties));
        properties.startCap = D2D1_CAP_STYLE_FLAT;
        properties.endCap = D2D1_CAP_STYLE_FLAT;
        properties.dashCap = D2D1_CAP_STYLE_FLAT;
        properties.lineJoin = D2D1_LINE_JOIN_ROUND;
        properties.miterLimit = 10.0f;
        properties.dashStyle = D2D1_DASH_STYLE_CUSTOM;
        properties.dashOffset = 0;
        if (FAILED(app->d2d_factory->lpVtbl->CreateStrokeStyle(
                app->d2d_factory, &properties, dashes, 2,
                &app->dashed_stroke)))
            app->dashed_stroke = NULL;
    }
    return app->dashed_stroke;
}

static void draw_path_item(TintaApp *app, const TintaDrawPath *item,
                           float vx, float scroll) {
    ID2D1PathGeometry *geometry = NULL;
    ID2D1GeometrySink *sink = NULL;
    D2D1_BEZIER_SEGMENT *segments = NULL;
    const D2D1_POINT_2F *source = NULL;
    D2D1_POINT_2F start;
    size_t segment_count;
    size_t i;
    float minimum_y = FLT_MAX;
    float maximum_y = -FLT_MAX;
    HRESULT hr;
    if (item->slice) {
        float cx = vx + item->cx;
        float cy = item->cy - scroll;
        float a0 = item->a0;
        float a1 = item->a1;
        float sweep = a1 - a0;
        D2D1_POINT_2F origin = {cx, cy};
        D2D1_POINT_2F arc_pts[32];
        UINT steps;
        UINT s;
        if (cy + item->radius < 0 || cy - item->radius > app->height) return;
        steps = 24;
        if (fabsf(sweep) < 0.0001f) return;
        for (s = 0; s <= steps; s++) {
            float t = a0 + sweep * (float)s / (float)steps;
            arc_pts[s].x = cx + item->radius * cosf(t);
            arc_pts[s].y = cy + item->radius * sinf(t);
        }
        hr = app->d2d_factory->lpVtbl->CreatePathGeometry(
            app->d2d_factory, &geometry);
        if (SUCCEEDED(hr)) hr = geometry->lpVtbl->Open(geometry, &sink);
        if (SUCCEEDED(hr)) {
            sink->lpVtbl->BeginFigure(sink, origin, D2D1_FIGURE_BEGIN_FILLED);
            sink->lpVtbl->AddLines(sink, arc_pts, steps + 1);
            sink->lpVtbl->EndFigure(sink, D2D1_FIGURE_END_CLOSED);
            hr = sink->lpVtbl->Close(sink);
        }
        if (SUCCEEDED(hr)) {
            set_brush_alpha(app, item->color, item->opacity);
            if (item->filled)
                app->render_target->lpVtbl->FillGeometry(
                    app->render_target, (ID2D1Geometry *)geometry,
                    (ID2D1Brush *)app->brush, NULL);
            if (item->stroke > 0)
                app->render_target->lpVtbl->DrawGeometry(
                    app->render_target, (ID2D1Geometry *)geometry,
                    (ID2D1Brush *)app->brush, item->stroke,
                    item->dashed ? mermaid_dashed_stroke(app) : NULL);
        }
        if (sink) sink->lpVtbl->Release(sink);
        if (geometry) geometry->lpVtbl->Release(geometry);
        return;
    }
    if (item->point_offset + item->point_count > app->path_points.len)
        return;
    source = (const D2D1_POINT_2F *)app->path_points.data +
             item->point_offset;
    if (item->filled || item->closed ||
        item->point_count < 4 || ((item->point_count - 1) % 3) != 0) {
        if (item->point_count < 2) return;
        for (i = 0; i < item->point_count; i++) {
            minimum_y = minf(minimum_y, source[i].y - scroll);
            maximum_y = maxf(maximum_y, source[i].y - scroll);
        }
        if (maximum_y < 0 || minimum_y > app->height) return;
        hr = app->d2d_factory->lpVtbl->CreatePathGeometry(
            app->d2d_factory, &geometry);
        if (SUCCEEDED(hr)) hr = geometry->lpVtbl->Open(geometry, &sink);
        if (SUCCEEDED(hr)) {
            D2D1_POINT_2F first = {vx + source[0].x, source[0].y - scroll};
            sink->lpVtbl->BeginFigure(
                sink, first,
                item->filled ? D2D1_FIGURE_BEGIN_FILLED :
                               D2D1_FIGURE_BEGIN_HOLLOW);
            if (item->point_count > 1) {
                D2D1_POINT_2F *rest = (D2D1_POINT_2F *)malloc(
                    (item->point_count - 1) * sizeof(*rest));
                if (rest) {
                    for (i = 1; i < item->point_count; i++) {
                        rest[i - 1].x = vx + source[i].x;
                        rest[i - 1].y = source[i].y - scroll;
                    }
                    sink->lpVtbl->AddLines(
                        sink, rest, (UINT)(item->point_count - 1));
                    free(rest);
                }
            }
            sink->lpVtbl->EndFigure(
                sink, item->closed || item->filled ?
                    D2D1_FIGURE_END_CLOSED : D2D1_FIGURE_END_OPEN);
            hr = sink->lpVtbl->Close(sink);
        }
        if (SUCCEEDED(hr)) {
            set_brush_alpha(app, item->color, item->opacity);
            if (item->filled)
                app->render_target->lpVtbl->FillGeometry(
                    app->render_target, (ID2D1Geometry *)geometry,
                    (ID2D1Brush *)app->brush, NULL);
            if (item->stroke > 0)
                app->render_target->lpVtbl->DrawGeometry(
                    app->render_target, (ID2D1Geometry *)geometry,
                    (ID2D1Brush *)app->brush, item->stroke,
                    item->dashed ? mermaid_dashed_stroke(app) : NULL);
        }
        if (sink) sink->lpVtbl->Release(sink);
        if (geometry) geometry->lpVtbl->Release(geometry);
        return;
    }
    if (item->point_count < 4 || ((item->point_count - 1) % 3) != 0)
        return;
    for (i = 0; i < item->point_count; i++) {
        minimum_y = minf(minimum_y, source[i].y - scroll);
        maximum_y = maxf(maximum_y, source[i].y - scroll);
    }
    if (maximum_y < 0 || minimum_y > app->height) return;
    segment_count = (item->point_count - 1) / 3;
    segments = (D2D1_BEZIER_SEGMENT *)calloc(
        segment_count, sizeof(*segments));
    if (!segments) return;
    for (i = 0; i < segment_count; i++) {
        size_t base = 1 + i * 3;
        segments[i].point1 = (D2D1_POINT_2F){
            vx + source[base].x, source[base].y - scroll};
        segments[i].point2 = (D2D1_POINT_2F){
            vx + source[base + 1].x, source[base + 1].y - scroll};
        segments[i].point3 = (D2D1_POINT_2F){
            vx + source[base + 2].x, source[base + 2].y - scroll};
    }
    start = (D2D1_POINT_2F){vx + source[0].x, source[0].y - scroll};
    hr = app->d2d_factory->lpVtbl->CreatePathGeometry(
        app->d2d_factory, &geometry);
    if (SUCCEEDED(hr)) hr = geometry->lpVtbl->Open(geometry, &sink);
    if (SUCCEEDED(hr)) {
        sink->lpVtbl->BeginFigure(sink, start, D2D1_FIGURE_BEGIN_HOLLOW);
        sink->lpVtbl->AddBeziers(sink, segments, (UINT)segment_count);
        sink->lpVtbl->EndFigure(sink, D2D1_FIGURE_END_OPEN);
        hr = sink->lpVtbl->Close(sink);
    }
    if (SUCCEEDED(hr)) {
        set_brush_alpha(app, item->color, item->opacity);
        app->render_target->lpVtbl->DrawGeometry(
            app->render_target, (ID2D1Geometry *)geometry,
            (ID2D1Brush *)app->brush, item->stroke,
            item->dashed ? mermaid_dashed_stroke(app) : NULL);
    }
    if (sink) sink->lpVtbl->Release(sink);
    if (geometry) geometry->lpVtbl->Release(geometry);
    free(segments);
}
#endif

static bool push_horizontal_region_clip_one(TintaApp *app, size_t index,
                                            float vx, float scroll) {
    const TintaHorizontalRegion *region = horizontal_region_const(app, index);
    D2D1_RECT_F clip;
    if (!region) return false;
    clip = (D2D1_RECT_F){vx + region->viewport.left,
                         region->viewport.top - scroll,
                         vx + region->viewport.right,
                         region->viewport.bottom - scroll};
    if (clip.bottom <= clip.top || clip.bottom <= 0 || clip.top >= app->height ||
        clip.right <= 0 || clip.left >= app->width)
        return false;
    app->render_target->lpVtbl->PushAxisAlignedClip(
        app->render_target, &clip, D2D1_ANTIALIAS_MODE_ALIASED);
    return true;
}

static bool push_horizontal_region_clips_recursive(
        TintaApp *app, size_t index, float vx, float scroll, size_t *count) {
    const TintaHorizontalRegion *region = horizontal_region_const(app, index);
    if (!region) return false;
    if (region->parent_region != SIZE_MAX &&
        !push_horizontal_region_clips_recursive(
            app, region->parent_region, vx, scroll, count)) return false;
    if (!push_horizontal_region_clip_one(app, index, vx, scroll)) return false;
    (*count)++;
    return true;
}

static size_t push_horizontal_region_clips(TintaApp *app, size_t index,
                                           float vx, float scroll) {
    size_t count = 0;
    if (!push_horizontal_region_clips_recursive(
            app, index, vx, scroll, &count)) {
        while (count--) app->render_target->lpVtbl->PopAxisAlignedClip(
            app->render_target);
        return 0;
    }
    return count;
}

static void pop_horizontal_region_clips(TintaApp *app, size_t count) {
    while (count--) app->render_target->lpVtbl->PopAxisAlignedClip(
        app->render_target);
}

static void draw_horizontal_region_scrollbar(TintaApp *app, size_t index) {
    TintaScrollbarGeometry geometry;
    D2D1_ROUNDED_RECT thumb;
    bool hovered;
    float height;
    float center;
    float gray;
    if (!horizontal_region_scrollbar_geometry(app, index, &geometry)) return;
    hovered = app->hovered_horizontal_region == (int)index ||
              app->dragging_horizontal_region == (int)index;
    height = ui_scale(app, hovered ? 8.0f : 5.0f);
    center = (geometry.top + geometry.bottom) * 0.5f;
    thumb = (D2D1_ROUNDED_RECT){{geometry.left, center - height * 0.5f,
                                 geometry.right, center + height * 0.5f},
                                height * 0.5f, height * 0.5f};
    gray = app->theme->dark ? 1.0f : 0.0f;
    set_brush_gray(app, gray, hovered ? 0.5f : 0.3f);
    app->render_target->lpVtbl->FillRoundedRectangle(
        app->render_target, &thumb, (ID2D1Brush *)app->brush);
}

static void highlight_run_with_region(TintaApp *app, const TintaTextRun *run,
                                      float vx, float scroll, size_t start,
                                      size_t end, uint32_t color) {
    const TintaHorizontalRegion *region = horizontal_region_const(
        app, run->horizontal_region);
    if (!region) {
        highlight_run(app, run, vx, scroll, start, end, color);
        return;
    }
    {
        size_t clips = push_horizontal_region_clips(
            app, run->horizontal_region, vx, scroll);
        if (!clips) return;
        highlight_run(app, run, vx + horizontal_region_total_offset(
            app, run->horizontal_region), scroll,
                      start, end, color);
        pop_horizontal_region_clips(app, clips);
    }
}

static void draw_collapse_chevron(TintaApp *app, float left, float top,
                                  float expansion, bool hovered) {
    float angle = minf(maxf(expansion, 0), 1) * 1.5707963268f;
    float cosine = cosf(angle);
    float sine = sinf(angle);
    float cx = left + scale(app, 12);
    float cy = top + code_header_height(app) * 0.5f;
    D2D1_POINT_2F source[3] = {
        {-3.0f, -5.0f}, {2.0f, 0.0f}, {-3.0f, 5.0f}
    };
    D2D1_POINT_2F points[3];
    size_t i;
    for (i = 0; i < 3; i++) {
        float x = scale(app, source[i].x);
        float y = scale(app, source[i].y);
        points[i].x = cx + x * cosine - y * sine;
        points[i].y = cy + x * sine + y * cosine;
    }
    set_brush_alpha(app, hovered ? app->theme->accent :
                    app->theme->syntax_comment, hovered ? 1.0f : 0.88f);
    app->render_target->lpVtbl->DrawLine(
        app->render_target, points[0], points[1],
        (ID2D1Brush *)app->brush, maxf(1.0f, ui_scale(app, 1.5f)), NULL);
    app->render_target->lpVtbl->DrawLine(
        app->render_target, points[1], points[2],
        (ID2D1Brush *)app->brush, maxf(1.0f, ui_scale(app, 1.5f)), NULL);
}

static void draw_details_chevron(TintaApp *app,
                                 const TintaDetailsBlock *block,
                                 size_t block_index,
                                 float vx, float scroll) {
    float angle = minf(maxf(block->expansion, 0), 1) * 1.5707963268f;
    float cosine = cosf(angle);
    float sine = sinf(angle);
    float offset = horizontal_region_total_offset(app, block->summary_region);
    float cx = vx + offset + block->summary_rect.left + scale(app, 8);
    float cy = (block->summary_rect.top + block->summary_rect.bottom) * 0.5f -
               scroll;
    D2D1_POINT_2F source[3] = {
        {-3.0f, -5.0f}, {2.0f, 0.0f}, {-3.0f, 5.0f}
    };
    D2D1_POINT_2F points[3];
    bool hovered = details_summary_at(
        app, app->mouse_x, app->mouse_y) == (int)block_index;
    size_t i;
    size_t clips = 0;
    if (block->summary_region != SIZE_MAX) {
        clips = push_horizontal_region_clips(
            app, block->summary_region, vx, scroll);
        if (!clips) return;
    }
    for (i = 0; i < 3; i++) {
        float x = scale(app, source[i].x);
        float y = scale(app, source[i].y);
        points[i].x = cx + x * cosine - y * sine;
        points[i].y = cy + x * sine + y * cosine;
    }
    set_brush_alpha(app, app->theme->syntax_comment,
                    hovered ? 1.0f : 0.78f);
    app->render_target->lpVtbl->DrawLine(
        app->render_target, points[0], points[1],
        (ID2D1Brush *)app->brush, maxf(1.0f, scale(app, 1.4f)), NULL);
    app->render_target->lpVtbl->DrawLine(
        app->render_target, points[1], points[2],
        (ID2D1Brush *)app->brush, maxf(1.0f, scale(app, 1.4f)), NULL);
    if (clips) pop_horizontal_region_clips(app, clips);
}

static void draw_code_header(TintaApp *app, const TintaCodeBlock *block,
                             float vx, float scroll) {
    float document_left;
    float document_right;
    float padding = scale(app, 12);
    float top = block->rect.top - scroll;
    float bottom = top + code_header_height(app);
    RECT button;
    D2D1_RECT_F background;
    IDWriteTextLayout *label = NULL;
    bool hovered;
    if (!block->language || bottom < 0 || top > app->height) return;
    document_left = maxf((float)block->rect.left, app->scroll_x);
    document_right = minf((float)block->rect.right,
                          app->scroll_x + viewport_width(app));
    if (document_right <= document_left) return;
    background = (D2D1_RECT_F){document_left + vx, top,
                               document_right + vx, bottom};
    set_brush_alpha(app, app->theme->quote, app->theme->dark ? 0.16f : 0.10f);
    app->render_target->lpVtbl->FillRectangle(
        app->render_target, &background, (ID2D1Brush *)app->brush);
    set_brush_alpha(app, app->theme->quote, 0.45f);
    app->render_target->lpVtbl->DrawLine(
        app->render_target,
        (D2D1_POINT_2F){background.left, background.bottom},
        (D2D1_POINT_2F){background.right, background.bottom},
        (ID2D1Brush *)app->brush, maxf(1.0f, scale(app, 1)), NULL);
    hovered = tinta_collapsible_header_at(app, app->mouse_x, app->mouse_y) &&
              tinta_code_block_at(app, app->mouse_x, app->mouse_y) >= 0 &&
              !tinta_code_button_at(app, app->mouse_x, app->mouse_y);
    draw_collapse_chevron(app, document_left + vx, top,
                          block->expansion, hovered);
    button = code_button_rect(app, block);
    if (button.left > document_left + padding + scale(app, 18) &&
        SUCCEEDED(app->dwrite_factory->lpVtbl->CreateTextLayout(
            app->dwrite_factory, block->language,
            (UINT32)wcslen(block->language), app->code_format,
            button.left - document_left - padding * 2 - scale(app, 18),
            code_header_height(app), &label))) {
        D2D1_POINT_2F origin = {
            document_left + padding + scale(app, 18) + vx, top};
        apply_font_fallback(app, label);
        label->lpVtbl->SetWordWrapping(
            label, TINTA_DWRITE_WORD_WRAPPING_NO_WRAP);
        label->lpVtbl->SetParagraphAlignment(
            label, TINTA_DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        set_brush_alpha(app, app->theme->syntax_comment, 0.95f);
        tinta_draw_text_layout(app, origin, label,
            (ID2D1Brush *)app->brush,
            D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
        label->lpVtbl->Release(label);
    }
}

static void draw_mermaid_header(TintaApp *app,
                                const TintaMermaidBlock *block,
                                float vx, float scroll) {
    static const wchar_t label_text[] = L"Mermaid";
    float document_left;
    float document_right;
    float padding = scale(app, 12);
    float top = block->rect.top - scroll;
    float bottom = top + code_header_height(app);
    RECT button;
    D2D1_RECT_F background;
    IDWriteTextLayout *label = NULL;
    bool hovered;
    if (bottom < 0 || top > app->height) return;
    document_left = maxf((float)block->rect.left, app->scroll_x);
    document_right = minf((float)block->rect.right,
                          app->scroll_x + viewport_width(app));
    if (document_right <= document_left) return;
    background = (D2D1_RECT_F){document_left + vx, top,
                               document_right + vx, bottom};
    set_brush_alpha(app, app->theme->quote,
                    app->theme->dark ? 0.16f : 0.10f);
    app->render_target->lpVtbl->FillRectangle(
        app->render_target, &background, (ID2D1Brush *)app->brush);
    set_brush_alpha(app, app->theme->quote, 0.45f);
    app->render_target->lpVtbl->DrawLine(
        app->render_target,
        (D2D1_POINT_2F){background.left, background.bottom},
        (D2D1_POINT_2F){background.right, background.bottom},
        (ID2D1Brush *)app->brush, maxf(1.0f, scale(app, 1)), NULL);
    hovered = tinta_collapsible_header_at(app, app->mouse_x, app->mouse_y) &&
              tinta_mermaid_block_at(app, app->mouse_x, app->mouse_y) >= 0 &&
              !tinta_mermaid_button_at(app, app->mouse_x, app->mouse_y);
    draw_collapse_chevron(app, document_left + vx, top,
                          block->expansion, hovered);
    button = mermaid_button_rect(app, block);
    if (button.left > document_left + padding + scale(app, 18) &&
        SUCCEEDED(app->dwrite_factory->lpVtbl->CreateTextLayout(
            app->dwrite_factory, label_text, 7, app->code_format,
            button.left - document_left - padding * 2 - scale(app, 18),
            code_header_height(app), &label))) {
        D2D1_POINT_2F origin = {
            document_left + padding + scale(app, 18) + vx, top};
        apply_font_fallback(app, label);
        label->lpVtbl->SetWordWrapping(
            label, TINTA_DWRITE_WORD_WRAPPING_NO_WRAP);
        label->lpVtbl->SetParagraphAlignment(
            label, TINTA_DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        set_brush_alpha(app, app->theme->syntax_comment, 0.95f);
        tinta_draw_text_layout(app, origin, label,
            (ID2D1Brush *)app->brush,
            D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
        label->lpVtbl->Release(label);
    }
}

static void draw_svg_header(TintaApp *app, const TintaSvgBlock *block,
                            float vx, float scroll) {
    static const wchar_t label_text[] = L"SVG";
    float document_left;
    float document_right;
    float padding = scale(app, 12);
    float top = block->rect.top - scroll;
    float bottom = top + code_header_height(app);
    RECT button;
    D2D1_RECT_F background;
    IDWriteTextLayout *label = NULL;
    bool hovered;
    if (bottom < 0 || top > app->height) return;
    document_left = maxf((float)block->rect.left, app->scroll_x);
    document_right = minf((float)block->rect.right,
                          app->scroll_x + viewport_width(app));
    if (document_right <= document_left) return;
    background = (D2D1_RECT_F){document_left + vx, top,
                               document_right + vx, bottom};
    set_brush_alpha(app, app->theme->quote,
                    app->theme->dark ? 0.16f : 0.10f);
    app->render_target->lpVtbl->FillRectangle(
        app->render_target, &background, (ID2D1Brush *)app->brush);
    set_brush_alpha(app, app->theme->quote, 0.45f);
    app->render_target->lpVtbl->DrawLine(
        app->render_target,
        (D2D1_POINT_2F){background.left, background.bottom},
        (D2D1_POINT_2F){background.right, background.bottom},
        (ID2D1Brush *)app->brush, maxf(1.0f, scale(app, 1)), NULL);
    hovered = tinta_collapsible_header_at(app, app->mouse_x, app->mouse_y) &&
              tinta_svg_block_at(app, app->mouse_x, app->mouse_y) >= 0 &&
              !tinta_svg_button_at(app, app->mouse_x, app->mouse_y);
    draw_collapse_chevron(app, document_left + vx, top,
                          block->expansion, hovered);
    button = svg_button_rect(app, block);
    if (button.left > document_left + padding + scale(app, 18) &&
        SUCCEEDED(app->dwrite_factory->lpVtbl->CreateTextLayout(
            app->dwrite_factory, label_text, 3, app->code_format,
            button.left - document_left - padding * 2 - scale(app, 18),
            code_header_height(app), &label))) {
        D2D1_POINT_2F origin = {
            document_left + padding + scale(app, 18) + vx, top};
        apply_font_fallback(app, label);
        label->lpVtbl->SetWordWrapping(
            label, TINTA_DWRITE_WORD_WRAPPING_NO_WRAP);
        label->lpVtbl->SetParagraphAlignment(
            label, TINTA_DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        set_brush_alpha(app, app->theme->syntax_comment, 0.95f);
        tinta_draw_text_layout(app, origin, label,
            (ID2D1Brush *)app->brush,
            D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
        label->lpVtbl->Release(label);
    }
}

#if TINTA_ENABLE_SVG
static bool ensure_svg_document(TintaApp *app, TintaImageResource *resource) {
    IStream *stream;
    D2D1_SIZE_F viewport;
    HRESULT hr;
    if (resource->svg_document) return true;
    if (!app->svg_context || !resource->svg_source ||
        !resource->svg_source_length) {
        hr = app->svg_context ? E_INVALIDARG : E_NOINTERFACE;
        goto failed;
    }
    if (resource->svg_source_length > UINT_MAX) {
        hr = E_INVALIDARG;
        goto failed;
    }
    stream = SHCreateMemStream((const BYTE *)resource->svg_source,
                               (UINT)resource->svg_source_length);
    if (!stream) {
        hr = E_OUTOFMEMORY;
        goto failed;
    }
    viewport.width = resource->svg_width;
    viewport.height = resource->svg_height;
    hr = app->svg_context->lpVtbl->CreateSvgDocument(
        app->svg_context, stream, viewport, &resource->svg_document);
    IStream_Release(stream);
    if (SUCCEEDED(hr) && resource->svg_document) return true;
failed:
    resource->state = -1;
    resource->svg_error = hr;
    if (!resource->svg_error_notified && app->resource_error) {
        app->resource_error(app, resource->remote,
                            resource->resolved_uri, hr);
        resource->svg_error_notified = true;
    }
    app->layout_dirty = true;
    InvalidateRect(app->hwnd, NULL, FALSE);
    return false;
}

static void draw_svg_item(TintaApp *app, const TintaDrawSvg *item,
                          float vx, float scroll) {
    TintaImageResource *resource;
    D2D1_RECT_F destination;
    D2D1_MATRIX_3X2_F previous;
    D2D1_MATRIX_3X2_F transform;
    float width;
    float height;
    if (item->resource_index >= app->image_resources.len) return;
    resource = TINTA_VEC_PTR(TintaImageResource, app->image_resources,
                             item->resource_index);
    if (resource->state != 2 || !resource->svg ||
        !ensure_svg_document(app, resource)) return;
    destination = (D2D1_RECT_F){vx + item->rect.left,
        item->rect.top - scroll, vx + item->rect.right,
        item->rect.bottom - scroll};
    if (destination.bottom < 0 || destination.top > app->height) return;
    width = destination.right - destination.left;
    height = destination.bottom - destination.top;
    if (width <= 0 || height <= 0 || resource->svg_width <= 0 ||
        resource->svg_height <= 0) return;
    app->render_target->lpVtbl->GetTransform(app->render_target, &previous);
    transform = (D2D1_MATRIX_3X2_F){
        width / resource->svg_width, 0, 0,
        height / resource->svg_height, destination.left, destination.top};
    app->render_target->lpVtbl->SetTransform(app->render_target, &transform);
    app->svg_context->lpVtbl->DrawSvgDocument(
        app->svg_context, resource->svg_document);
    app->render_target->lpVtbl->SetTransform(app->render_target, &previous);
    app->draw_calls++;
}
#endif

static void draw_copy_button(TintaApp *app, D2D1_RECT_F rect,
                             bool copied, bool hovered) {
    const wchar_t *button_text = copied ? L"Copied" : L"Copy";
    size_t button_text_length = copied ? 6 : 4;
    D2D1_ROUNDED_RECT button = {rect, scale(app, 4), scale(app, 4)};
    IDWriteTextLayout *label = NULL;
    float icon_size = scale(app, 12);
    float icon_left = rect.left + scale(app, 7);
    float icon_top = rect.top + (rect.bottom - rect.top - icon_size) * 0.5f;
    float text_left = icon_left + icon_size + scale(app, 7);
    uint32_t foreground = copied ? app->theme->accent :
                                   app->theme->syntax_comment;
    if (hovered || copied) {
        set_brush_alpha(app, copied ? app->theme->accent : app->theme->quote,
                        copied ? 0.12f : 0.16f);
        app->render_target->lpVtbl->FillRoundedRectangle(
            app->render_target, &button, (ID2D1Brush *)app->brush);
    }
    set_brush_alpha(app, foreground, hovered || copied ? 1.0f : 0.82f);
    if (copied) {
        D2D1_POINT_2F a = {icon_left, icon_top + icon_size * 0.55f};
        D2D1_POINT_2F b = {icon_left + icon_size * 0.36f,
                           icon_top + icon_size * 0.88f};
        D2D1_POINT_2F c = {icon_left + icon_size,
                           icon_top + icon_size * 0.12f};
        app->render_target->lpVtbl->DrawLine(
            app->render_target, a, b, (ID2D1Brush *)app->brush,
            scale(app, 1.5f), NULL);
        app->render_target->lpVtbl->DrawLine(
            app->render_target, b, c, (ID2D1Brush *)app->brush,
            scale(app, 1.5f), NULL);
    } else {
        D2D1_RECT_F back = {icon_left + scale(app, 3), icon_top,
            icon_left + icon_size, icon_top + icon_size - scale(app, 3)};
        D2D1_RECT_F front = {icon_left, icon_top + scale(app, 3),
            icon_left + icon_size - scale(app, 3), icon_top + icon_size};
        app->render_target->lpVtbl->DrawRectangle(
            app->render_target, &back, (ID2D1Brush *)app->brush,
            scale(app, 1.1f), NULL);
        app->render_target->lpVtbl->DrawRectangle(
            app->render_target, &front, (ID2D1Brush *)app->brush,
            scale(app, 1.1f), NULL);
    }
    if (SUCCEEDED(app->dwrite_factory->lpVtbl->CreateTextLayout(
            app->dwrite_factory, button_text, (UINT32)button_text_length,
            app->chrome_format, rect.right - text_left - scale(app, 4),
            rect.bottom - rect.top, &label))) {
        D2D1_POINT_2F origin = {text_left, rect.top};
        apply_font_fallback(app, label);
        label->lpVtbl->SetParagraphAlignment(
            label, TINTA_DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        set_brush_alpha(app, foreground, hovered || copied ? 1.0f : 0.82f);
        tinta_draw_text_layout(app, origin, label,
            (ID2D1Brush *)app->brush,
            D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
        label->lpVtbl->Release(label);
    }
}


void tinta_render(TintaApp *app) {
    size_t i;
    unsigned char layer;
    float vx;
    float scroll;
    HRESULT hr;
    if (app->layout_dirty) {
        bool laid_out = tinta_layout_document_viewport_first(app);
        if (!laid_out) return;
    }
    if (!app->layout_complete && !app->layout_chunk_posted) {
        app->layout_chunk_posted =
            PostMessageW(app->hwnd, TINTA_WM_LAYOUT_CHUNK, 0, 0) != FALSE;
    }
    if (app->layout_complete || !app->scroll_anchor_pending)
        app->scroll_y = minf(maxf(app->scroll_y, 0),
                             maxf(0, app->content_height - app->height));
    app->scroll_x = minf(maxf(app->scroll_x, 0),
                         maxf(0, app->content_width - viewport_width(app)));
    vx = viewport_x(app) - app->scroll_x;
    scroll = app->scroll_y;
    if (!app->render_target && !tinta_app_create_device(app)) return;
    app->render_target->lpVtbl->BeginDraw(app->render_target);
    app->draw_calls = 0;
    { D2D1_COLOR_F background = d2d_color(app->theme->background);
      app->render_target->lpVtbl->Clear(app->render_target, &background); }
    {
        D2D1_RECT_F clip = {viewport_x(app), 0, (FLOAT)app->width, (FLOAT)app->height};
        app->render_target->lpVtbl->PushAxisAlignedClip(
            app->render_target, &clip, D2D1_ANTIALIAS_MODE_ALIASED);
        for (layer = 0; layer <= 3; layer++) {
            for (i = 0; i < app->rects.len; i++) {
                TintaDrawRect *item = TINTA_VEC_PTR(
                    TintaDrawRect, app->rects, i);
                if (item->horizontal_region == SIZE_MAX &&
                    item->layer == layer)
                    draw_rect_item(app, item, vx, scroll);
            }
#if TINTA_ENABLE_MERMAID
            for (i = 0; i < app->paths.len; i++) {
                TintaDrawPath *item = TINTA_VEC_PTR(
                    TintaDrawPath, app->paths, i);
                if (item->horizontal_region == SIZE_MAX &&
                    item->layer == layer)
                    draw_path_item(app, item, vx, scroll);
            }
#endif
            for (i = 0; i < app->lines.len; i++) {
                TintaDrawLine *item = TINTA_VEC_PTR(
                    TintaDrawLine, app->lines, i);
                if (item->horizontal_region == SIZE_MAX &&
                    item->layer == layer)
                    draw_line_item(app, item, vx, scroll);
            }
        }
        {
            size_t region_index;
            for (region_index = 0;
                 region_index < app->horizontal_regions.len; region_index++) {
                size_t clips = push_horizontal_region_clips(
                    app, region_index, vx, scroll);
                float region_vx = vx + horizontal_region_total_offset(
                    app, region_index);
                if (!clips) continue;
                for (layer = 0; layer <= 3; layer++) {
                    for (i = 0; i < app->rects.len; i++) {
                        TintaDrawRect *item = TINTA_VEC_PTR(
                            TintaDrawRect, app->rects, i);
                        if (item->horizontal_region == region_index &&
                            item->layer == layer)
                            draw_rect_item(app, item, region_vx, scroll);
                    }
#if TINTA_ENABLE_MERMAID
                    for (i = 0; i < app->paths.len; i++) {
                        TintaDrawPath *item = TINTA_VEC_PTR(
                            TintaDrawPath, app->paths, i);
                        if (item->horizontal_region == region_index &&
                            item->layer == layer)
                            draw_path_item(app, item, region_vx, scroll);
                    }
#endif
                    for (i = 0; i < app->lines.len; i++) {
                        TintaDrawLine *item = TINTA_VEC_PTR(
                            TintaDrawLine, app->lines, i);
                        if (item->horizontal_region == region_index &&
                            item->layer == layer)
                            draw_line_item(app, item, region_vx, scroll);
                    }
                }
                pop_horizontal_region_clips(app, clips);
            }
        }
#if TINTA_ENABLE_IMAGES
        for (i = 0; i < app->bitmaps.len; i++) {
            TintaDrawBitmap *item = TINTA_VEC_PTR(TintaDrawBitmap, app->bitmaps, i);
            TintaImageResource *resource;
            D2D1_RECT_F destination = {vx + item->rect.left,
                                       item->rect.top - scroll,
                                       vx + item->rect.right,
                                       item->rect.bottom - scroll};
            if (destination.bottom < 0 || destination.top > app->height)
                continue;
            if (item->resource_index >= app->image_resources.len) continue;
            resource = TINTA_VEC_PTR(TintaImageResource,
                app->image_resources, item->resource_index);
            if (!resource->bitmap && resource->source)
                app->render_target->lpVtbl->CreateBitmapFromWicBitmap(
                    app->render_target, resource->source, NULL,
                    &resource->bitmap);
            if (resource->bitmap)
                app->render_target->lpVtbl->DrawBitmap(
                    app->render_target, resource->bitmap, &destination, 1.0f,
                    D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, NULL);
        }
#endif
#if TINTA_ENABLE_SVG
        for (i = 0; i < app->svgs.len; i++) {
            TintaDrawSvg *item = TINTA_VEC_PTR(TintaDrawSvg, app->svgs, i);
            const TintaHorizontalRegion *region;
            if (item->horizontal_region == SIZE_MAX) {
                draw_svg_item(app, item, vx, scroll);
                continue;
            }
            region = horizontal_region_const(app, item->horizontal_region);
            {
                size_t clips;
                if (!region) continue;
                clips = push_horizontal_region_clips(
                    app, item->horizontal_region, vx, scroll);
                if (!clips) continue;
                draw_svg_item(app, item, vx + horizontal_region_total_offset(
                    app, item->horizontal_region), scroll);
                pop_horizontal_region_clips(app, clips);
            }
        }
#endif
        for (i = 0; i < app->code_blocks.len; i++) {
            TintaCodeBlock *block = TINTA_VEC_PTR(
                TintaCodeBlock, app->code_blocks, i);
            const TintaHorizontalRegion *region = horizontal_region_const(
                app, block->horizontal_region);
            size_t parent = region ? region->parent_region : SIZE_MAX;
            size_t clips = parent == SIZE_MAX ? 0 :
                push_horizontal_region_clips(app, parent, vx, scroll);
            if (parent == SIZE_MAX || clips)
                draw_code_header(app, block,
                    vx + horizontal_region_total_offset(app, parent), scroll);
            if (clips) pop_horizontal_region_clips(app, clips);
        }
        for (i = 0; i < app->mermaid_blocks.len; i++) {
            TintaMermaidBlock *block = TINTA_VEC_PTR(
                TintaMermaidBlock, app->mermaid_blocks, i);
            const TintaHorizontalRegion *region = horizontal_region_const(
                app, block->horizontal_region);
            size_t parent = region ? region->parent_region : SIZE_MAX;
            size_t clips = parent == SIZE_MAX ? 0 :
                push_horizontal_region_clips(app, parent, vx, scroll);
            if (parent == SIZE_MAX || clips)
                draw_mermaid_header(app, block,
                    vx + horizontal_region_total_offset(app, parent), scroll);
            if (clips) pop_horizontal_region_clips(app, clips);
        }
        for (i = 0; i < app->svg_blocks.len; i++) {
            TintaSvgBlock *block = TINTA_VEC_PTR(
                TintaSvgBlock, app->svg_blocks, i);
            const TintaHorizontalRegion *region = horizontal_region_const(
                app, block->horizontal_region);
            size_t parent = region ? region->parent_region : SIZE_MAX;
            size_t clips = parent == SIZE_MAX ? 0 :
                push_horizontal_region_clips(app, parent, vx, scroll);
            if (parent == SIZE_MAX || clips)
                draw_svg_header(app, block,
                    vx + horizontal_region_total_offset(app, parent), scroll);
            if (clips) pop_horizontal_region_clips(app, clips);
        }
        for (i = 0; i < app->details_blocks.len; i++)
            draw_details_chevron(app,
                TINTA_VEC_PTR(TintaDetailsBlock, app->details_blocks, i),
                i, vx, scroll);
        for (i = 0; i < app->fit_states.len; i++) {
            TintaFitState *fit = TINTA_VEC_PTR(TintaFitState, app->fit_states, i);
            D2D1_RECT_F button;
            const wchar_t *label;
            IDWriteTextLayout *text = NULL;
            TintaDWriteTextMetrics metrics;
            if (!fit->candidate || !fit->button.right) continue;
            button = (D2D1_RECT_F){
                vx + fit->button.left - app->scroll_x,
                fit->button.top - scroll,
                vx + fit->button.right - app->scroll_x,
                fit->button.bottom - scroll
            };
            {
                D2D1_ROUNDED_RECT rounded = {button, 4, 4};
                set_brush_alpha(app, app->theme->code_background, 0.95f);
                app->render_target->lpVtbl->FillRoundedRectangle(
                    app->render_target, &rounded, (ID2D1Brush *)app->brush);
            }
            label = fit->fitted ? L"1:1" : L"Fit";
            if (create_text_layout(app, app->chrome_format, label, wcslen(label),
                                   button.right - button.left, &text, &metrics)) {
                D2D1_POINT_2F origin = {
                    button.left,
                    button.top + (button.bottom - button.top - metrics.height) * 0.5f
                };
                text->lpVtbl->SetTextAlignment(
                    text, TINTA_DWRITE_TEXT_ALIGNMENT_CENTER);
                set_brush_alpha(app, app->theme->text, 1.0f);
                tinta_draw_text_layout(app, origin, text,
                    (ID2D1Brush *)app->brush,
                    D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
                text->lpVtbl->Release(text);
            }
        }
        if (app->search_query.len && app->viewer_search_matches.len) {
            size_t match_index = 0;
            size_t run_index = 0;
            while (match_index < app->viewer_search_matches.len &&
                   run_index < app->text_runs.len) {
                TintaSearchMatch match = TINTA_VEC_AT(TintaSearchMatch,
                    app->viewer_search_matches, match_index);
                TintaTextRun *run = TINTA_VEC_PTR(
                    TintaTextRun, app->text_runs, run_index);
                size_t match_end = match.start + match.length;
                size_t run_end = run->doc_start + run->doc_length;
                uint32_t color = match_index == (size_t)app->viewer_search_index ?
                    0xF59E0B : 0xFACC15;
                if (match_end <= run->doc_start) {
                    match_index++;
                } else if (run_end <= match.start) {
                    run_index++;
                } else {
                    highlight_run_with_region(app, run, vx, scroll,
                                              match.start, match_end, color);
                    if (run_end < match_end) run_index++;
                    else match_index++;
                }
            }
        } else if (app->selection_anchor != app->selection_focus) {
            size_t start = min(app->selection_anchor, app->selection_focus);
            size_t end = max(app->selection_anchor, app->selection_focus);
            for (i = 0; i < app->text_runs.len; i++)
                highlight_run_with_region(app,
                    TINTA_VEC_PTR(TintaTextRun, app->text_runs, i),
                    vx, scroll, start, end, app->theme->quote);
        }
        for (i = 0; i < app->text_runs.len; i++) {
            TintaTextRun *run = TINTA_VEC_PTR(
                TintaTextRun, app->text_runs, i);
            if (run->horizontal_region == SIZE_MAX) {
                draw_run(app, run, vx, scroll);
                app->draw_calls++;
            }
        }
        {
            size_t region_index;
            for (region_index = 0;
                 region_index < app->horizontal_regions.len; region_index++) {
                size_t clips = push_horizontal_region_clips(
                    app, region_index, vx, scroll);
                float region_vx = vx + horizontal_region_total_offset(
                    app, region_index);
                if (!clips) continue;
                for (i = 0; i < app->text_runs.len; i++) {
                    TintaTextRun *run = TINTA_VEC_PTR(
                        TintaTextRun, app->text_runs, i);
                    if (run->horizontal_region == region_index) {
                        draw_run(app, run, region_vx, scroll);
                        app->draw_calls++;
                    }
                }
                pop_horizontal_region_clips(app, clips);
            }
        }
        if (app->hovered_code_block >= 0 &&
            (size_t)app->hovered_code_block < app->code_blocks.len) {
            TintaCodeBlock *block = TINTA_VEC_PTR(
                TintaCodeBlock, app->code_blocks, (size_t)app->hovered_code_block);
            bool copied = app->notice_kind == TINTA_NOTICE_COPIED &&
                          app->notice_code_block == app->hovered_code_block;
            bool over_button = tinta_code_button_at(
                app, app->mouse_x, app->mouse_y);
            RECT document_button = code_button_rect(app, block);
            D2D1_RECT_F button = {(float)document_button.left + vx,
                                  (float)document_button.top - scroll,
                                  (float)document_button.right + vx,
                                  (float)document_button.bottom - scroll};
            if (button.bottom > 0 && button.top < app->height)
                draw_copy_button(app, button, copied, over_button);
        }
        if (app->hovered_mermaid_block >= 0 &&
            (size_t)app->hovered_mermaid_block < app->mermaid_blocks.len) {
            TintaMermaidBlock *block = TINTA_VEC_PTR(
                TintaMermaidBlock, app->mermaid_blocks,
                (size_t)app->hovered_mermaid_block);
            bool copied = app->notice_kind == TINTA_NOTICE_COPIED &&
                          app->notice_mermaid_block ==
                          app->hovered_mermaid_block;
            bool over_button = tinta_mermaid_button_at(
                app, app->mouse_x, app->mouse_y);
            RECT document_button = mermaid_button_rect(app, block);
            D2D1_RECT_F button = {(float)document_button.left + vx,
                                  (float)document_button.top - scroll,
                                  (float)document_button.right + vx,
                                  (float)document_button.bottom - scroll};
            if (button.bottom > 0 && button.top < app->height)
                draw_copy_button(app, button, copied, over_button);
        }
        if (app->hovered_svg_block >= 0 &&
            (size_t)app->hovered_svg_block < app->svg_blocks.len) {
            TintaSvgBlock *block = TINTA_VEC_PTR(
                TintaSvgBlock, app->svg_blocks,
                (size_t)app->hovered_svg_block);
            bool copied = app->notice_kind == TINTA_NOTICE_COPIED &&
                          app->notice_svg_block == app->hovered_svg_block;
            bool over_button = tinta_svg_button_at(
                app, app->mouse_x, app->mouse_y);
            RECT document_button = svg_button_rect(app, block);
            D2D1_RECT_F button = {(float)document_button.left + vx,
                                  (float)document_button.top - scroll,
                                  (float)document_button.right + vx,
                                  (float)document_button.bottom - scroll};
            if (block->resource_index < app->image_resources.len &&
                TINTA_VEC_PTR(TintaImageResource, app->image_resources,
                              block->resource_index)->svg_source &&
                button.bottom > 0 && button.top < app->height)
                draw_copy_button(app, button, copied, over_button);
        }
        app->render_target->lpVtbl->PopAxisAlignedClip(app->render_target);
        for (i = 0; i < app->horizontal_regions.len; i++)
            draw_horizontal_region_scrollbar(app, i);
        if (app->document_copy_button_enabled) {
            RECT document_button = document_button_rect(app);
            D2D1_RECT_F button = {
                (float)document_button.left + vx,
                (float)document_button.top - scroll,
                (float)document_button.right + vx,
                (float)document_button.bottom - scroll};
            bool copied = app->notice_kind == TINTA_NOTICE_COPIED &&
                          app->notice_code_block < 0 &&
                          app->notice_mermaid_block < 0 &&
                          app->notice_svg_block < 0;
            bool hovered = tinta_document_copy_hover_at(
                app, app->mouse_x, app->mouse_y);
            if (document_button.left >= app->scroll_x &&
                button.bottom > 0 && button.top < app->height &&
                (hovered || copied))
                draw_copy_button(app, button, copied,
                    tinta_document_button_at(
                        app, app->mouse_x, app->mouse_y));
        }
        {
            float visible = viewport_width(app);
            bool vertical = app->content_height > app->height;
            bool horizontal = app->content_width > visible;
            float gray = app->theme->dark ? 1.0f : 0.0f;
            if (vertical) {
                TintaScrollbarGeometry geometry;
                if (tinta_vertical_scrollbar_geometry(app, &geometry)) {
                    bool hovered = app->scrollbar_hovered || app->scrollbar_dragging;
                    float width = ui_scale(app, hovered ? 10.0f : 6.0f);
                    D2D1_ROUNDED_RECT thumb = {{app->width - width - ui_scale(app, 4), geometry.top,
                                                 app->width - ui_scale(app, 4), geometry.bottom},
                                                ui_scale(app, 3), ui_scale(app, 3)};
                    set_brush_gray(app, gray, hovered ? 0.5f : 0.3f);
                    app->render_target->lpVtbl->FillRoundedRectangle(
                        app->render_target, &thumb, (ID2D1Brush *)app->brush);
                }
            }
            if (horizontal) {
                TintaScrollbarGeometry geometry;
                if (tinta_horizontal_scrollbar_geometry(app, &geometry)) {
                    bool hovered = app->h_scrollbar_hovered || app->h_scrollbar_dragging;
                    float height = ui_scale(app, hovered ? 10.0f : 6.0f);
                    D2D1_ROUNDED_RECT thumb = {{geometry.left,
                                                 app->height - height - ui_scale(app, 4),
                                                 geometry.right,
                                                 app->height - ui_scale(app, 4)},
                                                ui_scale(app, 3), ui_scale(app, 3)};
                    set_brush_gray(app, gray, hovered ? 0.5f : 0.3f);
                    app->render_target->lpVtbl->FillRoundedRectangle(
                        app->render_target, &thumb, (ID2D1Brush *)app->brush);
                }
            }
        }
    }
    hr = app->render_target->lpVtbl->EndDraw(app->render_target, NULL, NULL);
    if (hr == D2DERR_RECREATE_TARGET) {
        tinta_app_discard_device(app);
        InvalidateRect(app->hwnd, NULL, FALSE);
    }
}

void tinta_scroll(TintaApp *app, float amount) {
    set_scroll_y(app, app->scroll_y + amount);
}

enum { TINTA_HIT_BUCKET_HEIGHT = 128 };

typedef struct HitCandidate {
    TintaTextRun *nearest;
    float nearest_y_distance;
    float nearest_x_distance;
} HitCandidate;

static int compare_hit_entries(const void *left, const void *right) {
    const TintaHitEntry *a = (const TintaHitEntry *)left;
    const TintaHitEntry *b = (const TintaHitEntry *)right;
    if (a->bucket != b->bucket) return a->bucket < b->bucket ? -1 : 1;
    if (a->run_index == b->run_index) return 0;
    return a->run_index < b->run_index ? -1 : 1;
}

static bool rebuild_hit_index(TintaApp *app) {
    size_t run_index;
    tinta_vec_clear(&app->hit_entries);
    for (run_index = 0; run_index < app->text_runs.len; run_index++) {
        const TintaTextRun *run =
            TINTA_VEC_PTR(TintaTextRun, app->text_runs, run_index);
        int first_bucket;
        int last_bucket;
        int bucket;
        if (run->decorative || !isfinite(run->y) ||
            !isfinite(run->height) || run->height < 0 ||
            run->y < (float)INT_MIN * TINTA_HIT_BUCKET_HEIGHT ||
            run->y > (float)INT_MAX * TINTA_HIT_BUCKET_HEIGHT)
            continue;
        first_bucket = (int)floorf(run->y / TINTA_HIT_BUCKET_HEIGHT);
        last_bucket = (int)floorf(
            (run->y + maxf(run->height, 1.0f)) /
            TINTA_HIT_BUCKET_HEIGHT);
        if (last_bucket < first_bucket) last_bucket = first_bucket;
        for (bucket = first_bucket; bucket <= last_bucket; bucket++) {
            TintaHitEntry entry = {bucket, run_index};
            if (!tinta_vec_push(&app->hit_entries, &entry)) {
                tinta_vec_clear(&app->hit_entries);
                app->hit_index_dirty = false;
                return false;
            }
            if (bucket == INT_MAX) break;
        }
    }
    if (app->hit_entries.len > 1) {
        qsort(app->hit_entries.data, app->hit_entries.len,
              sizeof(TintaHitEntry), compare_hit_entries);
    }
    app->hit_index_dirty = false;
    return true;
}

static size_t hit_bucket_lower_bound(const TintaVec *entries, int bucket) {
    size_t low = 0;
    size_t high = entries->len;
    while (low < high) {
        size_t middle = low + (high - low) / 2;
        const TintaHitEntry *entry =
            TINTA_VEC_PTR(TintaHitEntry, *entries, middle);
        if (entry->bucket < bucket) low = middle + 1;
        else high = middle;
    }
    return low;
}

static bool consider_hit_run(TintaApp *app, TintaTextRun *run, float x, float y,
                             size_t *position,
                             const char **url, HitCandidate *candidate) {
    const TintaHorizontalRegion *region;
    if (run->decorative) return false;
    region = horizontal_region_const(
        app, run->horizontal_region);
    if (region) {
        if (!horizontal_region_point_visible(
                app, run->horizontal_region, x, y))
            return false;
        x -= horizontal_region_total_offset(app, run->horizontal_region);
    }
    float right = run->x + run->width;
    float bottom = run->y + run->height;
    float y_distance = y < run->y ? run->y - y :
        (y > bottom ? y - bottom : 0);
    float x_distance = x < run->x ? run->x - x :
        (x > right ? x - right : 0);
    if (x >= run->x && x <= right && y >= run->y && y <= bottom) {
        BOOL trailing = FALSE;
        BOOL inside = FALSE;
        TintaDWriteHitTestMetrics metrics;
        if (position && run->atomic) {
            *position = x < run->x + run->width * 0.5f ?
                run->doc_start : run->doc_start + run->doc_length;
        } else if (position && SUCCEEDED(run->layout->lpVtbl->HitTestPoint(
                run->layout, x - run->x, y - run->y,
                &trailing, &inside, &metrics))) {
            size_t offset = metrics.textPosition +
                (trailing ? metrics.length : 0);
            *position = run->doc_start + min(offset, run->text_length);
        }
        if (url && run->url[0]) *url = run->url;
        return true;
    }
    if (y_distance < candidate->nearest_y_distance ||
        (fabsf(y_distance - candidate->nearest_y_distance) < 0.01f &&
         x_distance < candidate->nearest_x_distance)) {
        candidate->nearest = run;
        candidate->nearest_y_distance = y_distance;
        candidate->nearest_x_distance = x_distance;
    }
    return false;
}

static bool scan_hit_bucket(TintaApp *app, int bucket, float x, float y,
                            size_t *position, const char **url,
                            HitCandidate *candidate) {
    size_t index = hit_bucket_lower_bound(&app->hit_entries, bucket);
    while (index < app->hit_entries.len) {
        const TintaHitEntry *entry =
            TINTA_VEC_PTR(TintaHitEntry, app->hit_entries, index);
        if (entry->bucket != bucket) break;
        if (entry->run_index < app->text_runs.len &&
            consider_hit_run(app,
                TINTA_VEC_PTR(TintaTextRun, app->text_runs, entry->run_index),
                x, y, position, url, candidate))
            return true;
        index++;
    }
    return false;
}

static bool hit_test_indexed(TintaApp *app, float x, float y,
                             size_t *position, const char **url,
                             HitCandidate *candidate) {
    int bucket;
    int minimum_bucket;
    int maximum_bucket;
    int radius;
    if (!app->hit_entries.len) return false;
    bucket = (int)floorf(y / TINTA_HIT_BUCKET_HEIGHT);
    minimum_bucket = TINTA_VEC_AT(TintaHitEntry, app->hit_entries, 0).bucket;
    maximum_bucket = TINTA_VEC_AT(
        TintaHitEntry, app->hit_entries, app->hit_entries.len - 1).bucket;
    if (scan_hit_bucket(app, bucket, x, y, position, url, candidate))
        return true;
    for (radius = 1; bucket - radius >= minimum_bucket ||
                     bucket + radius <= maximum_bucket; radius++) {
        if (bucket - radius >= minimum_bucket &&
            scan_hit_bucket(app, bucket - radius, x, y,
                            position, url, candidate))
            return true;
        if (bucket + radius <= maximum_bucket &&
            scan_hit_bucket(app, bucket + radius, x, y,
                            position, url, candidate))
            return true;
        if (candidate->nearest) {
            float above = bucket - radius > minimum_bucket ?
                y - (bucket - radius) * TINTA_HIT_BUCKET_HEIGHT : FLT_MAX;
            float below = bucket + radius < maximum_bucket ?
                (bucket + radius + 1) * TINTA_HIT_BUCKET_HEIGHT - y : FLT_MAX;
            if (minf(above, below) > candidate->nearest_y_distance)
                break;
        }
    }
    return false;
}

static bool hit_test_linear(TintaApp *app, float x, float y,
                            size_t *position, const char **url,
                            HitCandidate *candidate) {
    size_t index;
    for (index = 0; index < app->text_runs.len; index++) {
        if (consider_hit_run(app,
                TINTA_VEC_PTR(TintaTextRun, app->text_runs, index),
                x, y, position, url, candidate))
            return true;
    }
    return false;
}

void tinta_hit_test(TintaApp *app, float x, float y, size_t *position,
                    const char **url) {
    HitCandidate candidate = {0};
    bool exact;
    candidate.nearest_y_distance = FLT_MAX;
    candidate.nearest_x_distance = FLT_MAX;
    x -= viewport_x(app);
    x += app->scroll_x;
    y += app->scroll_y;
    if (position) *position = app->doc_text.len;
    if (url) *url = NULL;
    if (app->hit_index_dirty) rebuild_hit_index(app);
    if (app->hit_entries.len)
        exact = hit_test_indexed(app, x, y, position, url, &candidate);
    else
        exact = hit_test_linear(app, x, y, position, url, &candidate);
    if (!exact && position && candidate.nearest) {
        TintaTextRun *nearest = candidate.nearest;
        const TintaHorizontalRegion *region = horizontal_region_const(
            app, nearest->horizontal_region);
        float right = nearest->x + nearest->width;
        if (region) x -= horizontal_region_total_offset(
            app, nearest->horizontal_region);
        if (x <= nearest->x) {
            *position = nearest->doc_start;
        } else if (x >= right) {
            *position = nearest->doc_start + nearest->doc_length;
        } else if (nearest->atomic) {
            *position = x < nearest->x + nearest->width * 0.5f ?
                nearest->doc_start :
                nearest->doc_start + nearest->doc_length;
        } else {
            BOOL trailing = FALSE, inside = FALSE;
            TintaDWriteHitTestMetrics metrics;
            float local_y = minf(maxf(y - nearest->y, 0), nearest->height);
            if (SUCCEEDED(nearest->layout->lpVtbl->HitTestPoint(
                    nearest->layout, x - nearest->x, local_y,
                    &trailing, &inside, &metrics))) {
                size_t offset = metrics.textPosition +
                    (trailing ? metrics.length : 0);
                *position = nearest->doc_start +
                    min(offset, nearest->text_length);
            }
        }
    }
}

bool tinta_text_at(TintaApp *app, float x, float y, const char **url) {
    HitCandidate candidate = {0};
    candidate.nearest_y_distance = FLT_MAX;
    candidate.nearest_x_distance = FLT_MAX;
    x -= viewport_x(app);
    x += app->scroll_x;
    y += app->scroll_y;
    if (url) *url = NULL;
    if (app->hit_index_dirty) rebuild_hit_index(app);
    if (app->hit_entries.len &&
        y >= (float)INT_MIN * TINTA_HIT_BUCKET_HEIGHT &&
        y <= (float)INT_MAX * TINTA_HIT_BUCKET_HEIGHT) {
        int bucket = (int)floorf(y / TINTA_HIT_BUCKET_HEIGHT);
        return scan_hit_bucket(app, bucket, x, y, NULL, url, &candidate);
    }
    return hit_test_linear(app, x, y, NULL, url, &candidate);
}

static void show_copied_notice(TintaApp *app, int code_block,
                               int mermaid_block, int svg_block) {
    app->notice_kind = TINTA_NOTICE_COPIED;
    app->notice_code_block = code_block;
    app->notice_mermaid_block = mermaid_block;
    app->notice_svg_block = svg_block;
    if (!SetTimer(app->hwnd, TINTA_TIMER_NOTIFICATION, 1000, NULL)) {
        app->notice_kind = TINTA_NOTICE_NONE;
        app->notice_code_block = -1;
        app->notice_mermaid_block = -1;
        app->notice_svg_block = -1;
    }
    InvalidateRect(app->hwnd, NULL, FALSE);
}

bool tinta_copy_selection(TintaApp *app) {
    size_t start;
    size_t end;
    if (!app) return false;
    start = min(app->selection_anchor, app->selection_focus);
    end = max(app->selection_anchor, app->selection_focus);
    if (start > app->doc_text.len) start = app->doc_text.len;
    if (end > app->doc_text.len) end = app->doc_text.len;
    if (start == end) {
        start = 0;
        end = app->doc_text.len;
    }
    if (end <= start) return false;
    return tinta_set_clipboard_text(
        app->hwnd, app->doc_text.data + start, end - start);
}

bool tinta_copy_code_at(TintaApp *app, int x, int y, bool *copied) {
    int index = tinta_code_block_at(app, x, y);
    TintaCodeBlock *block;
    bool success;
    if (copied) *copied = false;
    if (index < 0 || !tinta_code_button_at(app, x, y)) return false;
    block = TINTA_VEC_PTR(TintaCodeBlock, app->code_blocks, (size_t)index);
    success = tinta_set_clipboard_text(
        app->hwnd, block->text, wcslen(block->text));
    if (success) show_copied_notice(app, index, -1, -1);
    if (copied) *copied = success;
    return true;
}

bool tinta_copy_mermaid_at(TintaApp *app, int x, int y, bool *copied) {
    int index = tinta_mermaid_block_at(app, x, y);
    TintaMermaidBlock *block;
    bool success;
    if (copied) *copied = false;
    if (index < 0 || !tinta_mermaid_button_at(app, x, y)) return false;
    block = TINTA_VEC_PTR(
        TintaMermaidBlock, app->mermaid_blocks, (size_t)index);
    success = tinta_set_clipboard_text(
        app->hwnd, block->text, wcslen(block->text));
    if (success) show_copied_notice(app, -1, index, -1);
    if (copied) *copied = success;
    return true;
}

bool tinta_copy_svg_at(TintaApp *app, int x, int y, bool *copied) {
    int index = tinta_svg_block_at(app, x, y);
    TintaSvgBlock *block;
    TintaImageResource *resource;
    TintaStr16 wide = {0};
    bool success = false;
    if (copied) *copied = false;
    if (index < 0 || !tinta_svg_button_at(app, x, y)) return false;
    block = TINTA_VEC_PTR(TintaSvgBlock, app->svg_blocks, (size_t)index);
    if (block->resource_index >= app->image_resources.len) return true;
    resource = TINTA_VEC_PTR(TintaImageResource, app->image_resources,
                             block->resource_index);
    if (resource->svg_source && tinta_utf8_to_utf16(
            resource->svg_source, resource->svg_source_length, &wide)) {
        success = tinta_set_clipboard_text(
            app->hwnd, wide.data ? wide.data : L"", wide.len);
    }
    tinta_str16_destroy(&wide);
    if (success) show_copied_notice(app, -1, -1, index);
    if (copied) *copied = success;
    return true;
}

bool tinta_copy_document_at(TintaApp *app, int x, int y, bool *copied) {
    TintaStr16 wide = {0};
    bool success = false;
    if (copied) *copied = false;
    if (!tinta_document_button_at(app, x, y)) return false;
    if (tinta_utf8_to_utf16(app->source.data ? app->source.data : "",
                            app->source.len, &wide)) {
        success = tinta_set_clipboard_text(
            app->hwnd, wide.data ? wide.data : L"", wide.len);
    }
    tinta_str16_destroy(&wide);
    if (success) show_copied_notice(app, -1, -1, -1);
    if (copied) *copied = success;
    return true;
}

bool tinta_jump_to_internal_link(TintaApp *app, const char *url) {
    TintaStr8 decoded = {0};
    TintaStr16 wide = {0};
    size_t i;
    bool found = false;
    if (!url || url[0] != '#') return false;
    for (i = 1; url[i]; i++) {
        unsigned char value;
        if (url[i] == '%' && url[i + 1] && url[i + 2] &&
            isxdigit((unsigned char)url[i + 1]) &&
            isxdigit((unsigned char)url[i + 2])) {
            char hex[3] = {url[i + 1], url[i + 2], 0};
            value = (unsigned char)strtoul(hex, NULL, 16);
            i += 2;
        } else value = (unsigned char)url[i];
        if (!tinta_str8_append_char(&decoded, (char)value)) goto done;
    }
    if (!tinta_utf8_to_utf16(decoded.data ? decoded.data : "", decoded.len, &wide))
        goto done;
    if (!wide.data) goto done;
    for (i = 0; i < app->headings.len; i++) {
        TintaHeading *heading = TINTA_VEC_PTR(TintaHeading, app->headings, i);
        if (heading->slug && !_wcsicmp(heading->slug, wide.data)) {
            app->scroll_y = maxf(0.0f, heading->y - ui_scale(app, 20));
            InvalidateRect(app->hwnd, NULL, FALSE);
            found = true;
            break;
        }
    }
done:
    tinta_str8_destroy(&decoded);
    tinta_str16_destroy(&wide);
    return found;
}
