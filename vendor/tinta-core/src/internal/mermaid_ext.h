#ifndef TINTA_MERMAID_EXT_H
#define TINTA_MERMAID_EXT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum TintaMermaidExtKind {
    TINTA_MERMAID_EXT_NONE,
    TINTA_MERMAID_EXT_FLOWCHART,
    TINTA_MERMAID_EXT_SEQUENCE,
    TINTA_MERMAID_EXT_CLASS,
    TINTA_MERMAID_EXT_STATE,
    TINTA_MERMAID_EXT_ER,
    TINTA_MERMAID_EXT_PIE,
    TINTA_MERMAID_EXT_GIT,
    TINTA_MERMAID_EXT_GANTT,
    TINTA_MERMAID_EXT_MINDMAP,
    TINTA_MERMAID_EXT_TIMELINE,
    TINTA_MERMAID_EXT_JOURNEY,
    TINTA_MERMAID_EXT_QUADRANT,
    TINTA_MERMAID_EXT_XY,
    TINTA_MERMAID_EXT_PACKET,
    TINTA_MERMAID_EXT_KANBAN,
    TINTA_MERMAID_EXT_TREEMAP,
    TINTA_MERMAID_EXT_RADAR,
    TINTA_MERMAID_EXT_SANKEY,
    TINTA_MERMAID_EXT_BLOCK,
    TINTA_MERMAID_EXT_REQUIREMENT,
    TINTA_MERMAID_EXT_C4,
    TINTA_MERMAID_EXT_ARCHITECTURE
} TintaMermaidExtKind;

typedef enum TintaMermaidPrimType {
    TINTA_MERMAID_PRIM_RECT,
    TINTA_MERMAID_PRIM_ROUNDRECT,
    TINTA_MERMAID_PRIM_ELLIPSE,
    TINTA_MERMAID_PRIM_LINE,
    TINTA_MERMAID_PRIM_POLYGON,
    TINTA_MERMAID_PRIM_SLICE,
    TINTA_MERMAID_PRIM_TEXT
} TintaMermaidPrimType;

typedef enum TintaMermaidRole {
    TINTA_MERMAID_ROLE_TEXT,
    TINTA_MERMAID_ROLE_MUTED,
    TINTA_MERMAID_ROLE_STROKE,
    TINTA_MERMAID_ROLE_FILL,
    TINTA_MERMAID_ROLE_ACCENT,
    TINTA_MERMAID_ROLE_ACCENT_SOFT,
    TINTA_MERMAID_ROLE_BACKGROUND,
    TINTA_MERMAID_ROLE_SERIES,
    TINTA_MERMAID_ROLE_SERIES_SOFT,
    TINTA_MERMAID_ROLE_CUSTOM,
    TINTA_MERMAID_ROLE_NONE
} TintaMermaidRole;

typedef struct TintaMermaidExtSize {
    float w;
    float h;
} TintaMermaidExtSize;

typedef struct TintaMermaidExtPoint {
    float x;
    float y;
} TintaMermaidExtPoint;

typedef struct TintaMermaidTextStyle {
    float scale;
    bool bold;
    bool italic;
    bool mono;
} TintaMermaidTextStyle;

typedef TintaMermaidExtSize (*TintaMermaidMeasureFn)(
    void *ctx, const char *utf8, size_t len,
    const TintaMermaidTextStyle *style, float wrap_width);

typedef struct TintaMermaidPrim {
    TintaMermaidPrimType type;
    float x1, y1, x2, y2;
    float radius;
    float a0, a1;
    TintaMermaidExtPoint *pts;
    size_t pt_count;
    char *text;
    TintaMermaidTextStyle style;
    TintaMermaidRole fill;
    TintaMermaidRole stroke;
    int series_index;
    float custom_r, custom_g, custom_b, custom_a;
    float stroke_width;
    bool dashed;
    bool arrow;
    bool open_arrow;
    int align_h; /* -1 left, 0 center, 1 right */
    int align_v; /* -1 top, 0 center, 1 bottom */
} TintaMermaidPrim;

typedef struct TintaMermaidBuilt {
    bool ok;
    float width;
    float height;
    TintaMermaidPrim *prims;
    size_t prim_count;
    char *error;
} TintaMermaidBuilt;

TintaMermaidExtKind tinta_mermaid_ext_detect(const char *source, size_t length);
TintaMermaidBuilt tinta_mermaid_ext_build(
    TintaMermaidExtKind kind, const char *source, size_t length,
    TintaMermaidMeasureFn measure, void *measure_ctx, float scale);
void tinta_mermaid_built_destroy(TintaMermaidBuilt *built);

#ifdef __cplusplus
}
#endif

#endif
