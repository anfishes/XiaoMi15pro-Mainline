/*
 * libhaotian-denial-ime.so: Denial Mobile Shell IME Candidate Popup Bridge
 *
 * Root cause on Denial 0.6.12 mobile profile (DENIAL_SHELL_PROFILE=mobile):
 * - deniald exports fcitx5's zwp_input_popup_surface_v2 as a standalone
 *   WindowContentKind::PopupSurface ("denia-systemui-input-method").
 * - Denial's DesktopScene renders positionedPopupSurfaces, but MobileApplicationScene
 *   never mounts positionedPopupSurfaces, while ShellOskPanel hides its own
 *   _SuggestionStrip whenever TextInputState.inputMethod == true.
 * - Meanwhile, MobilePrimaryWindowStage (WindowTextureRect) DOES render
 *   window.popupSurfaceLayers (WindowSurfaceTree(includePopups: true)), and
 *   ReferenceInputLayoutCoordinator DOES route touches on window.popupRootsFrontToBack
 *   straight to deniald's input_route() -> owns_popup_surface() (focus-inert wl_touch).
 *
 * This LD_PRELOAD shim (active ONLY inside deniald in mobile presentation mode)
 * intercepts the FlatBuffers wire boundary between deniald and libflutter_engine.so:
 * 1. Observes Flutter -> Native InputLayout to learn mobile presentation mode,
 *    the active foreground window ID, its visible content rect above the OSK,
 *    and rescales injected popup InputWindowRegion.source_rect for scaled apps
 *    (such as DroidLoom Android windows).
 * 2. Folds fcitx5's live "denia-systemui-input-method" SurfaceLayer(s) into the
 *    active foreground window's popupSurfaceLayers, docked right above the virtual
 *    keyboard, and cleanly removes them when fcitx5 hides its popup.
 */

#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* -------------------------------------------------------------------------- */
/* Minimal Flutter Embedder ABI (exact match to Denial 0.6.12 fe_sys.rs)      */
/* -------------------------------------------------------------------------- */

typedef int32_t FlutterEngineResult;
typedef void *FlutterEngine;
typedef void FlutterPlatformMessageResponseHandle;

typedef struct {
    size_t struct_size;
    const char *channel;
    const uint8_t *message;
    size_t message_size;
    const FlutterPlatformMessageResponseHandle *response_handle;
} FlutterPlatformMessage;

typedef void (*FlutterPlatformMessageCallback)(const FlutterPlatformMessage *, void *);

/* Only fields up to platform_message_callback are touched; full struct copied by struct_size. */
typedef struct {
    size_t struct_size;
    const char *assets_path;
    const char *main_path__unused__;
    const char *packages_path__unused__;
    const char *icu_data_path;
    int command_line_argc;
    const char *const *command_line_argv;
    FlutterPlatformMessageCallback platform_message_callback;
    /* remaining fields preserved via memcpy(args, args->struct_size) */
} FlutterProjectArgsHeader;

typedef FlutterEngineResult (*FlutterEngineRunFnPtr)(
    size_t version, const void *config, const void *args, void *user_data, FlutterEngine *engine_out);
typedef FlutterEngineResult (*FlutterEngineInitializeFnPtr)(
    size_t version, const void *config, const void *args, void *user_data, FlutterEngine *engine_out);
typedef FlutterEngineResult (*FlutterEngineSendPlatformMessageFnPtr)(
    FlutterEngine engine, const FlutterPlatformMessage *message);
typedef FlutterEngineResult (*FlutterEngineSendPlatformMessageResponseFnPtr)(
    FlutterEngine engine, const FlutterPlatformMessageResponseHandle *handle,
    const uint8_t *data, size_t data_length);

typedef struct {
    size_t struct_size;
    void *CreateAOTData;
    void *CollectAOTData;
    FlutterEngineRunFnPtr Run;
    void *Shutdown;
    FlutterEngineInitializeFnPtr Initialize;
    void *Deinitialize;
    void *RunInitialized;
    void *SendWindowMetricsEvent;
    void *SendPointerEvent;
    void *SendKeyEvent;
    FlutterEngineSendPlatformMessageFnPtr SendPlatformMessage;
    void *PlatformMessageCreateResponseHandle;
    void *PlatformMessageReleaseResponseHandle;
    FlutterEngineSendPlatformMessageResponseFnPtr SendPlatformMessageResponse;
} FlutterEngineProcTablePrefix;

typedef FlutterEngineResult (*FlutterEngineGetProcAddressesFnPtr)(void *table);

/* -------------------------------------------------------------------------- */
/* Denial Wire FlatBuffers Constants (exact match to denial_generated.rs)     */
/* -------------------------------------------------------------------------- */

enum {
    PAYLOAD_NONE = 0,
    PAYLOAD_INPUT_LAYOUT = 1,
    PAYLOAD_WINDOW_SNAPSHOT = 2,
    PAYLOAD_WINDOW_RESPONSE = 5,
    PAYLOAD_WINDOW_EVENT = 6,
    PAYLOAD_KEYBOARD_COMMAND = 9,
    PAYLOAD_TEXT_INPUT_STATE = 15,
};

/* KeyboardCommand */
#define VT_KC_KIND              4
#define VT_KC_ACTIVATION_SERIAL 12
#define KC_KIND_DISMISS_PANEL   2

/* TextInputState */
#define VT_TI_ACTIVE              4
#define VT_TI_INPUT_PANEL_VISIBLE 6
#define VT_TI_LEGACY              8
#define VT_TI_CONTENT_HINT        10
#define VT_TI_CONTENT_PURPOSE     12
#define VT_TI_ACTIVATION_SERIAL   14
#define VT_TI_INPUT_METHOD        16

enum {
    WCK_SURFACE_TREE = 0,
    WCK_LOCAL_FLUTTER = 1,
    WCK_POPUP_SURFACE = 6,
};

enum {
    SROLE_ROOT = 0,
    SROLE_SUBSURFACE = 1,
    SROLE_POPUP = 2,
};

/* Envelope */
#define VT_ENV_PROTOCOL_VERSION 4
#define VT_ENV_SEQUENCE         6
#define VT_ENV_REQUEST_ID       8
#define VT_ENV_PAYLOAD_TYPE     10
#define VT_ENV_PAYLOAD          12

/* WindowSnapshot */
#define VT_WS_WINDOWS             4
#define VT_WS_RESTORED_WINDOW_IDS 6
#define VT_WS_DELTA               8
#define VT_WS_WINDOW_ORDER        10

/* WindowResponse */
#define VT_WR_KIND    4
#define VT_WR_WINDOWS 8

/* WindowEvent */
#define VT_WE_KIND      4
#define VT_WE_WINDOW_ID 6

/* InputLayout */
#define VT_IL_FLAGS                     6
#define VT_IL_WINDOWS                   10
#define VT_IL_SOFTWARE_KEYBOARD_REGIONS 14

/* SurfaceLayer (21 fields, VT 4..44) */
#define VT_SL_SURFACE_ID            4
#define VT_SL_PARENT_SURFACE_ID     6
#define VT_SL_POPUP_ROOT_SURFACE_ID 8
#define VT_SL_ROLE                  10
#define VT_SL_TEXTURE_ID            12
#define VT_SL_WIDTH                 14
#define VT_SL_HEIGHT                16
#define VT_SL_SURFACE_X             18
#define VT_SL_SURFACE_Y             20
#define VT_SL_SURFACE_WIDTH         22
#define VT_SL_SURFACE_HEIGHT        24
#define VT_SL_TEXTURE_SOURCE_X      26
#define VT_SL_TEXTURE_SOURCE_Y      28
#define VT_SL_TEXTURE_SOURCE_WIDTH  30
#define VT_SL_TEXTURE_SOURCE_HEIGHT 32
#define VT_SL_TRANSFORM             34
#define VT_SL_SCALE_120             36
#define VT_SL_COMPOSITION_ORDER     38
#define VT_SL_OPACITY               40
#define VT_SL_OPAQUE                42
#define VT_SL_WINDOW_GEOMETRY       44

/* ClientTexture (5 fields, VT 4..12) */
#define VT_CT_TEXTURE_ID    4
#define VT_CT_WIDTH         6
#define VT_CT_HEIGHT        8
#define VT_CT_SOURCE_WIDTH  10
#define VT_CT_SOURCE_HEIGHT 12

/* Window (54 fields, VT 4..110) */
#define VT_W_OBJECT_ID             4
#define VT_W_OBJECT_KIND           6
#define VT_W_SURFACE_ID            8
#define VT_W_WINDOW_ID             10
#define VT_W_TEXTURE_ID            12
#define VT_W_TITLE                 14
#define VT_W_APP_ID                16
#define VT_W_WIDTH                 18
#define VT_W_HEIGHT                20
#define VT_W_SURFACE_X             22
#define VT_W_SURFACE_Y             24
#define VT_W_SURFACE_WIDTH         26
#define VT_W_SURFACE_HEIGHT        28
#define VT_W_TEXTURE_SOURCE_X      30
#define VT_W_TEXTURE_SOURCE_Y      32
#define VT_W_TEXTURE_SOURCE_WIDTH  34
#define VT_W_TEXTURE_SOURCE_HEIGHT 36
#define VT_W_GEOMETRY_X            38
#define VT_W_GEOMETRY_Y            40
#define VT_W_GEOMETRY_WIDTH        42
#define VT_W_GEOMETRY_HEIGHT       44
#define VT_W_MONITOR_ID            46
#define VT_W_TRANSFORM             48
#define VT_W_SCALE_120             50
#define VT_W_STATUS_COLOR_ARGB     52
#define VT_W_HAS_STATUS_COLOR      54
#define VT_W_CONTENT_X             56
#define VT_W_CONTENT_Y             58
#define VT_W_CONTENT_WIDTH         60
#define VT_W_CONTENT_HEIGHT        62
#define VT_W_SURFACES              64
#define VT_W_PINNED                66
#define VT_W_SUPPRESS_ANIMATIONS   68
#define VT_W_SERVER_SIDE_DECORATED 70
#define VT_W_OPACITY               72
#define VT_W_CONTENT_KIND          74
#define VT_W_OPACITY_CLASS         76
#define VT_W_WORKSPACE_ID          78
#define VT_W_MINIMIZED             80
#define VT_W_FULLSCREEN            82
#define VT_W_MAXIMIZED             84
#define VT_W_TRANSIENT_PARENT_ID   86
#define VT_W_HELD_BY_WINDOW_ID     88
#define VT_W_HELD_HOLD             90
#define VT_W_HELD_SHARE            92
#define VT_W_PET_ANCHOR_X          94
#define VT_W_PET_ANCHOR_Y          96
#define VT_W_PET_BELOW             98
#define VT_W_PET                   100
#define VT_W_PET_HOLDS             102
#define VT_W_PET_DRAGGED           104
#define VT_W_CLIENT_TEXTURE        106
#define VT_W_KEYBOARD_INSET        108
#define VT_W_CLIENT_TITLE_BAR      110

typedef struct __attribute__((packed)) {
    double x, y, width, height;
} wire_rect_t;

typedef struct __attribute__((packed)) {
    uint64_t object_id;
    uint64_t surface_id;
    uint64_t window_id;
    wire_rect_t rect;
    wire_rect_t source_rect;
    int32_t z;
    uint32_t flags;
} input_window_region_t;

_Static_assert(sizeof(wire_rect_t) == 32, "WireRect must be 32 bytes");
_Static_assert(sizeof(input_window_region_t) == 96, "InputWindowRegion must be 96 bytes");

/* -------------------------------------------------------------------------- */
/* Typed Window / SurfaceLayer Cache                                          */
/* -------------------------------------------------------------------------- */

typedef struct {
    uint64_t surface_id;
    uint64_t parent_surface_id;
    uint64_t popup_root_surface_id;
    uint8_t role;
    uint64_t texture_id;
    uint32_t width;
    uint32_t height;
    double surface_x;
    double surface_y;
    double surface_width;
    double surface_height;
    double texture_source_x;
    double texture_source_y;
    double texture_source_width;
    double texture_source_height;
    uint32_t transform;
    uint32_t scale_120;
    uint32_t composition_order;
    float opacity;
    uint8_t opaque;
    bool has_window_geometry;
    wire_rect_t window_geometry;
} fb_surface_layer_t;

typedef struct {
    bool present;
    uint64_t texture_id;
    uint32_t width;
    uint32_t height;
    double source_width;
    double source_height;
} fb_client_texture_t;

typedef struct {
    uint64_t object_id;
    uint8_t object_kind;
    uint64_t surface_id;
    uint64_t window_id;
    uint64_t texture_id;
    char *title;
    char *app_id;
    uint32_t width;
    uint32_t height;
    double surface_x;
    double surface_y;
    double surface_width;
    double surface_height;
    double texture_source_x;
    double texture_source_y;
    double texture_source_width;
    double texture_source_height;
    double geometry_x;
    double geometry_y;
    double geometry_width;
    double geometry_height;
    int64_t monitor_id;
    uint32_t transform;
    uint32_t scale_120;
    uint32_t status_color_argb;
    uint8_t has_status_color;
    double content_x;
    double content_y;
    double content_width;
    double content_height;
    fb_surface_layer_t *surfaces;
    size_t surface_count;
    uint8_t pinned;
    uint8_t suppress_animations;
    uint8_t server_side_decorated;
    float opacity;
    uint8_t content_kind;
    uint8_t opacity_class;
    int64_t workspace_id;
    uint8_t minimized;
    uint8_t fullscreen;
    uint8_t maximized;
    uint64_t transient_parent_id;
    uint64_t held_by_window_id;
    uint32_t held_hold;
    double held_share;
    double pet_anchor_x;
    double pet_anchor_y;
    uint8_t pet_below;
    uint8_t pet;
    uint32_t pet_holds;
    uint8_t pet_dragged;
    fb_client_texture_t client_texture;
    uint8_t keyboard_inset;
    uint8_t client_title_bar;
} fb_window_t;

static void fb_window_free(fb_window_t *w) {
    free(w->title);
    free(w->app_id);
    free(w->surfaces);
    memset(w, 0, sizeof(*w));
}

static bool fb_window_copy(fb_window_t *dst, const fb_window_t *src) {
    *dst = *src;
    dst->title = src->title ? strdup(src->title) : NULL;
    dst->app_id = src->app_id ? strdup(src->app_id) : NULL;
    dst->surfaces = NULL;
    if (src->surface_count > 0) {
        dst->surfaces = (fb_surface_layer_t *)malloc(src->surface_count * sizeof(fb_surface_layer_t));
        if (!dst->surfaces) {
            free(dst->title);
            free(dst->app_id);
            memset(dst, 0, sizeof(*dst));
            return false;
        }
        memcpy(dst->surfaces, src->surfaces, src->surface_count * sizeof(fb_surface_layer_t));
    }
    return true;
}

/* -------------------------------------------------------------------------- */
/* Safe FlatBuffers Reader                                                    */
/* -------------------------------------------------------------------------- */

static inline bool rd_u16(const uint8_t *buf, size_t len, size_t off, uint16_t *out) {
    if (off + 2 > len) return false;
    memcpy(out, buf + off, 2);
    return true;
}

static inline bool rd_u32(const uint8_t *buf, size_t len, size_t off, uint32_t *out) {
    if (off + 4 > len) return false;
    memcpy(out, buf + off, 4);
    return true;
}

static inline bool rd_i32(const uint8_t *buf, size_t len, size_t off, int32_t *out) {
    if (off + 4 > len) return false;
    memcpy(out, buf + off, 4);
    return true;
}

static inline bool rd_u64(const uint8_t *buf, size_t len, size_t off, uint64_t *out) {
    if (off + 8 > len) return false;
    memcpy(out, buf + off, 8);
    return true;
}

static inline bool rd_i64(const uint8_t *buf, size_t len, size_t off, int64_t *out) {
    if (off + 8 > len) return false;
    memcpy(out, buf + off, 8);
    return true;
}

static inline bool rd_f32(const uint8_t *buf, size_t len, size_t off, float *out) {
    if (off + 4 > len) return false;
    memcpy(out, buf + off, 4);
    return true;
}

static inline bool rd_f64(const uint8_t *buf, size_t len, size_t off, double *out) {
    if (off + 8 > len) return false;
    memcpy(out, buf + off, 8);
    return true;
}

/* Returns byte offset of field within buf, or 0 if absent/out-of-bounds. */
static size_t fb_field_pos(const uint8_t *buf, size_t len, size_t tbl, uint16_t vt) {
    int32_t vrel = 0;
    if (!rd_i32(buf, len, tbl, &vrel)) return 0;
    int64_t vtbl_i = (int64_t)tbl - (int64_t)vrel;
    if (vtbl_i < 0 || (size_t)vtbl_i + 4 > len) return 0;
    size_t vtbl = (size_t)vtbl_i;
    uint16_t vlen = 0;
    if (!rd_u16(buf, len, vtbl, &vlen)) return 0;
    if (vt + 2 > vlen || vtbl + vt + 2 > len) return 0;
    uint16_t foff = 0;
    if (!rd_u16(buf, len, vtbl + vt, &foff) || foff == 0) return 0;
    size_t pos = tbl + foff;
    if (pos >= len) return 0;
    return pos;
}

static uint8_t fb_get_u8(const uint8_t *b, size_t l, size_t t, uint16_t vt, uint8_t def) {
    size_t p = fb_field_pos(b, l, t, vt);
    return (p && p + 1 <= l) ? b[p] : def;
}

static uint16_t fb_get_u16(const uint8_t *b, size_t l, size_t t, uint16_t vt, uint16_t def) {
    size_t p = fb_field_pos(b, l, t, vt);
    uint16_t v = def;
    if (p) rd_u16(b, l, p, &v);
    return v;
}

static uint32_t fb_get_u32(const uint8_t *b, size_t l, size_t t, uint16_t vt, uint32_t def) {
    size_t p = fb_field_pos(b, l, t, vt);
    uint32_t v = def;
    if (p) rd_u32(b, l, p, &v);
    return v;
}

static uint64_t fb_get_u64(const uint8_t *b, size_t l, size_t t, uint16_t vt, uint64_t def) {
    size_t p = fb_field_pos(b, l, t, vt);
    uint64_t v = def;
    if (p) rd_u64(b, l, p, &v);
    return v;
}

static int64_t fb_get_i64(const uint8_t *b, size_t l, size_t t, uint16_t vt, int64_t def) {
    size_t p = fb_field_pos(b, l, t, vt);
    int64_t v = def;
    if (p) rd_i64(b, l, p, &v);
    return v;
}

static float fb_get_f32(const uint8_t *b, size_t l, size_t t, uint16_t vt, float def) {
    size_t p = fb_field_pos(b, l, t, vt);
    float v = def;
    if (p) rd_f32(b, l, p, &v);
    return v;
}

static double fb_get_f64(const uint8_t *b, size_t l, size_t t, uint16_t vt, double def) {
    size_t p = fb_field_pos(b, l, t, vt);
    double v = def;
    if (p) rd_f64(b, l, p, &v);
    return v;
}

static size_t fb_get_table(const uint8_t *b, size_t l, size_t t, uint16_t vt) {
    size_t p = fb_field_pos(b, l, t, vt);
    uint32_t uoff = 0;
    if (!p || !rd_u32(b, l, p, &uoff) || p + uoff >= l) return 0;
    return p + uoff;
}

static bool fb_get_vector(const uint8_t *b, size_t l, size_t t, uint16_t vt,
                          size_t *data_pos, uint32_t *count) {
    size_t p = fb_field_pos(b, l, t, vt);
    uint32_t uoff = 0;
    if (!p || !rd_u32(b, l, p, &uoff)) return false;
    size_t vpos = p + uoff;
    uint32_t cnt = 0;
    if (!rd_u32(b, l, vpos, &cnt)) return false;
    *data_pos = vpos + 4;
    *count = cnt;
    return (*data_pos <= l);
}

static char *fb_get_str_dup(const uint8_t *b, size_t l, size_t t, uint16_t vt) {
    size_t dpos = 0;
    uint32_t cnt = 0;
    if (!fb_get_vector(b, l, t, vt, &dpos, &cnt)) return NULL;
    if (dpos + cnt > l) return NULL;
    char *s = (char *)malloc(cnt + 1);
    if (!s) return NULL;
    if (cnt > 0) memcpy(s, b + dpos, cnt);
    s[cnt] = '\0';
    return s;
}

static bool parse_surface_layer(const uint8_t *b, size_t l, size_t tbl, fb_surface_layer_t *out) {
    memset(out, 0, sizeof(*out));
    out->surface_id            = fb_get_u64(b, l, tbl, VT_SL_SURFACE_ID, 0);
    out->parent_surface_id     = fb_get_u64(b, l, tbl, VT_SL_PARENT_SURFACE_ID, 0);
    out->popup_root_surface_id = fb_get_u64(b, l, tbl, VT_SL_POPUP_ROOT_SURFACE_ID, 0);
    out->role                  = fb_get_u8 (b, l, tbl, VT_SL_ROLE, SROLE_ROOT);
    out->texture_id            = fb_get_u64(b, l, tbl, VT_SL_TEXTURE_ID, 0);
    out->width                 = fb_get_u32(b, l, tbl, VT_SL_WIDTH, 0);
    out->height                = fb_get_u32(b, l, tbl, VT_SL_HEIGHT, 0);
    out->surface_x             = fb_get_f64(b, l, tbl, VT_SL_SURFACE_X, 0.0);
    out->surface_y             = fb_get_f64(b, l, tbl, VT_SL_SURFACE_Y, 0.0);
    out->surface_width         = fb_get_f64(b, l, tbl, VT_SL_SURFACE_WIDTH, 0.0);
    out->surface_height        = fb_get_f64(b, l, tbl, VT_SL_SURFACE_HEIGHT, 0.0);
    out->texture_source_x      = fb_get_f64(b, l, tbl, VT_SL_TEXTURE_SOURCE_X, 0.0);
    out->texture_source_y      = fb_get_f64(b, l, tbl, VT_SL_TEXTURE_SOURCE_Y, 0.0);
    out->texture_source_width  = fb_get_f64(b, l, tbl, VT_SL_TEXTURE_SOURCE_WIDTH, 0.0);
    out->texture_source_height = fb_get_f64(b, l, tbl, VT_SL_TEXTURE_SOURCE_HEIGHT, 0.0);
    out->transform             = fb_get_u32(b, l, tbl, VT_SL_TRANSFORM, 0);
    out->scale_120             = fb_get_u32(b, l, tbl, VT_SL_SCALE_120, 120);
    out->composition_order     = fb_get_u32(b, l, tbl, VT_SL_COMPOSITION_ORDER, 0);
    out->opacity               = fb_get_f32(b, l, tbl, VT_SL_OPACITY, 1.0f);
    out->opaque                = fb_get_u8 (b, l, tbl, VT_SL_OPAQUE, 0);
    size_t wg_pos = fb_field_pos(b, l, tbl, VT_SL_WINDOW_GEOMETRY);
    if (wg_pos && wg_pos + sizeof(wire_rect_t) <= l) {
        out->has_window_geometry = true;
        memcpy(&out->window_geometry, b + wg_pos, sizeof(wire_rect_t));
    }
    return true;
}

static bool parse_window(const uint8_t *b, size_t l, size_t tbl, fb_window_t *w) {
    memset(w, 0, sizeof(*w));
    w->object_id             = fb_get_u64(b, l, tbl, VT_W_OBJECT_ID, 0);
    w->object_kind           = fb_get_u8 (b, l, tbl, VT_W_OBJECT_KIND, 0);
    w->surface_id            = fb_get_u64(b, l, tbl, VT_W_SURFACE_ID, 0);
    w->window_id             = fb_get_u64(b, l, tbl, VT_W_WINDOW_ID, 0);
    w->texture_id            = fb_get_u64(b, l, tbl, VT_W_TEXTURE_ID, 0);
    w->title                 = fb_get_str_dup(b, l, tbl, VT_W_TITLE);
    w->app_id                = fb_get_str_dup(b, l, tbl, VT_W_APP_ID);
    w->width                 = fb_get_u32(b, l, tbl, VT_W_WIDTH, 0);
    w->height                = fb_get_u32(b, l, tbl, VT_W_HEIGHT, 0);
    w->surface_x             = fb_get_f64(b, l, tbl, VT_W_SURFACE_X, 0.0);
    w->surface_y             = fb_get_f64(b, l, tbl, VT_W_SURFACE_Y, 0.0);
    w->surface_width         = fb_get_f64(b, l, tbl, VT_W_SURFACE_WIDTH, 0.0);
    w->surface_height        = fb_get_f64(b, l, tbl, VT_W_SURFACE_HEIGHT, 0.0);
    w->texture_source_x      = fb_get_f64(b, l, tbl, VT_W_TEXTURE_SOURCE_X, 0.0);
    w->texture_source_y      = fb_get_f64(b, l, tbl, VT_W_TEXTURE_SOURCE_Y, 0.0);
    w->texture_source_width  = fb_get_f64(b, l, tbl, VT_W_TEXTURE_SOURCE_WIDTH, 0.0);
    w->texture_source_height = fb_get_f64(b, l, tbl, VT_W_TEXTURE_SOURCE_HEIGHT, 0.0);
    w->geometry_x            = fb_get_f64(b, l, tbl, VT_W_GEOMETRY_X, 0.0);
    w->geometry_y            = fb_get_f64(b, l, tbl, VT_W_GEOMETRY_Y, 0.0);
    w->geometry_width        = fb_get_f64(b, l, tbl, VT_W_GEOMETRY_WIDTH, 0.0);
    w->geometry_height       = fb_get_f64(b, l, tbl, VT_W_GEOMETRY_HEIGHT, 0.0);
    w->monitor_id            = fb_get_i64(b, l, tbl, VT_W_MONITOR_ID, -1);
    w->transform             = fb_get_u32(b, l, tbl, VT_W_TRANSFORM, 0);
    w->scale_120             = fb_get_u32(b, l, tbl, VT_W_SCALE_120, 120);
    w->status_color_argb     = fb_get_u32(b, l, tbl, VT_W_STATUS_COLOR_ARGB, 0);
    w->has_status_color      = fb_get_u8 (b, l, tbl, VT_W_HAS_STATUS_COLOR, 0);
    w->content_x             = fb_get_f64(b, l, tbl, VT_W_CONTENT_X, 0.0);
    w->content_y             = fb_get_f64(b, l, tbl, VT_W_CONTENT_Y, 0.0);
    w->content_width         = fb_get_f64(b, l, tbl, VT_W_CONTENT_WIDTH, 0.0);
    w->content_height        = fb_get_f64(b, l, tbl, VT_W_CONTENT_HEIGHT, 0.0);
    w->pinned                = fb_get_u8 (b, l, tbl, VT_W_PINNED, 0);
    w->suppress_animations   = fb_get_u8 (b, l, tbl, VT_W_SUPPRESS_ANIMATIONS, 0);
    w->server_side_decorated = fb_get_u8 (b, l, tbl, VT_W_SERVER_SIDE_DECORATED, 1);
    w->opacity               = fb_get_f32(b, l, tbl, VT_W_OPACITY, 1.0f);
    w->content_kind          = fb_get_u8 (b, l, tbl, VT_W_CONTENT_KIND, WCK_SURFACE_TREE);
    w->opacity_class         = fb_get_u8 (b, l, tbl, VT_W_OPACITY_CLASS, 0);
    w->workspace_id          = fb_get_i64(b, l, tbl, VT_W_WORKSPACE_ID, 1);
    w->minimized             = fb_get_u8 (b, l, tbl, VT_W_MINIMIZED, 0);
    w->fullscreen            = fb_get_u8 (b, l, tbl, VT_W_FULLSCREEN, 0);
    w->maximized             = fb_get_u8 (b, l, tbl, VT_W_MAXIMIZED, 0);
    w->transient_parent_id   = fb_get_u64(b, l, tbl, VT_W_TRANSIENT_PARENT_ID, 0);
    w->held_by_window_id     = fb_get_u64(b, l, tbl, VT_W_HELD_BY_WINDOW_ID, 0);
    w->held_hold             = fb_get_u32(b, l, tbl, VT_W_HELD_HOLD, 0);
    w->held_share            = fb_get_f64(b, l, tbl, VT_W_HELD_SHARE, 0.0);
    w->pet_anchor_x          = fb_get_f64(b, l, tbl, VT_W_PET_ANCHOR_X, 0.0);
    w->pet_anchor_y          = fb_get_f64(b, l, tbl, VT_W_PET_ANCHOR_Y, 0.0);
    w->pet_below             = fb_get_u8 (b, l, tbl, VT_W_PET_BELOW, 0);
    w->pet                   = fb_get_u8 (b, l, tbl, VT_W_PET, 0);
    w->pet_holds             = fb_get_u32(b, l, tbl, VT_W_PET_HOLDS, 0);
    w->pet_dragged           = fb_get_u8 (b, l, tbl, VT_W_PET_DRAGGED, 0);
    w->keyboard_inset        = fb_get_u8 (b, l, tbl, VT_W_KEYBOARD_INSET, 0);
    w->client_title_bar      = fb_get_u8 (b, l, tbl, VT_W_CLIENT_TITLE_BAR, 0);

    size_t ct = fb_get_table(b, l, tbl, VT_W_CLIENT_TEXTURE);
    if (ct) {
        w->client_texture.present       = true;
        w->client_texture.texture_id    = fb_get_u64(b, l, ct, VT_CT_TEXTURE_ID, 0);
        w->client_texture.width         = fb_get_u32(b, l, ct, VT_CT_WIDTH, 0);
        w->client_texture.height        = fb_get_u32(b, l, ct, VT_CT_HEIGHT, 0);
        w->client_texture.source_width  = fb_get_f64(b, l, ct, VT_CT_SOURCE_WIDTH, 0.0);
        w->client_texture.source_height = fb_get_f64(b, l, ct, VT_CT_SOURCE_HEIGHT, 0.0);
    }

    size_t s_data = 0;
    uint32_t s_cnt = 0;
    if (fb_get_vector(b, l, tbl, VT_W_SURFACES, &s_data, &s_cnt) && s_cnt > 0 && s_cnt <= 256) {
        if (s_data + (size_t)s_cnt * 4 <= l) {
            w->surfaces = (fb_surface_layer_t *)calloc(s_cnt, sizeof(fb_surface_layer_t));
            if (w->surfaces) {
                w->surface_count = s_cnt;
                for (uint32_t i = 0; i < s_cnt; i++) {
                    size_t epos = s_data + (size_t)i * 4;
                    uint32_t euoff = 0;
                    if (rd_u32(b, l, epos, &euoff) && epos + euoff < l) {
                        parse_surface_layer(b, l, epos + euoff, &w->surfaces[i]);
                    }
                }
            }
        }
    }
    return true;
}

/* -------------------------------------------------------------------------- */
/* Minimal Back-to-Front FlatBuffers Builder                                  */
/* -------------------------------------------------------------------------- */

typedef struct {
    uint8_t *buf;
    size_t cap;
    size_t head; /* grows downward from cap towards 0 */
    size_t min_align;
    bool oom;
    /* Current open table state */
    uint32_t cur_vtable[64];
    uint32_t cur_vtable_max_field;
    uint32_t cur_table_start; /* offset from end (cap - head) */
} fbb_t;

static void fbb_init(fbb_t *fb, size_t initial_cap) {
    memset(fb, 0, sizeof(*fb));
    if (initial_cap < 4096) initial_cap = 4096;
    fb->buf = (uint8_t *)malloc(initial_cap);
    if (!fb->buf) {
        fb->oom = true;
        return;
    }
    fb->cap = initial_cap;
    fb->head = initial_cap;
    fb->min_align = 1;
}

static void fbb_free(fbb_t *fb) {
    free(fb->buf);
    memset(fb, 0, sizeof(*fb));
}

static inline uint32_t fbb_offset(const fbb_t *fb) {
    return (uint32_t)(fb->cap - fb->head);
}

static bool fbb_ensure(fbb_t *fb, size_t need) {
    if (fb->oom) return false;
    if (fb->head >= need) return true;
    size_t used = fb->cap - fb->head;
    size_t new_cap = fb->cap * 2;
    while (new_cap - used < need) new_cap *= 2;
    uint8_t *nb = (uint8_t *)malloc(new_cap);
    if (!nb) {
        fb->oom = true;
        return false;
    }
    memcpy(nb + new_cap - used, fb->buf + fb->head, used);
    free(fb->buf);
    fb->buf = nb;
    fb->head = new_cap - used;
    fb->cap = new_cap;
    return true;
}

static void fbb_prep(fbb_t *fb, size_t align, size_t additional) {
    if (align > fb->min_align) fb->min_align = align;
    size_t used = fb->cap - fb->head;
    size_t pad = (~(used + additional) + 1) & (align - 1);
    if (!fbb_ensure(fb, pad + additional)) return;
    if (pad > 0) {
        fb->head -= pad;
        memset(fb->buf + fb->head, 0, pad);
    }
}

static void fbb_push_bytes(fbb_t *fb, const void *data, size_t n) {
    if (!fbb_ensure(fb, n)) return;
    fb->head -= n;
    memcpy(fb->buf + fb->head, data, n);
}

static void fbb_push_u8(fbb_t *fb, uint8_t v)  { fbb_prep(fb, 1, 1); fbb_push_bytes(fb, &v, 1); }
static void fbb_push_u16(fbb_t *fb, uint16_t v){ fbb_prep(fb, 2, 2); fbb_push_bytes(fb, &v, 2); }
static void fbb_push_u32(fbb_t *fb, uint32_t v){ fbb_prep(fb, 4, 4); fbb_push_bytes(fb, &v, 4); }
static void fbb_push_i32(fbb_t *fb, int32_t v) { fbb_prep(fb, 4, 4); fbb_push_bytes(fb, &v, 4); }
static void fbb_push_u64(fbb_t *fb, uint64_t v){ fbb_prep(fb, 8, 8); fbb_push_bytes(fb, &v, 8); }
static void fbb_push_i64(fbb_t *fb, int64_t v) { fbb_prep(fb, 8, 8); fbb_push_bytes(fb, &v, 8); }
static void fbb_push_f32(fbb_t *fb, float v)   { fbb_prep(fb, 4, 4); fbb_push_bytes(fb, &v, 4); }
static void fbb_push_f64(fbb_t *fb, double v)  { fbb_prep(fb, 8, 8); fbb_push_bytes(fb, &v, 8); }

static void fbb_push_uoff(fbb_t *fb, uint32_t target_off) {
    fbb_prep(fb, 4, 4);
    uint32_t rel = (fbb_offset(fb) + 4) - target_off;
    fbb_push_bytes(fb, &rel, 4);
}

static uint32_t fbb_create_string(fbb_t *fb, const char *s) {
    if (!s) return 0;
    size_t slen = strlen(s);
    fbb_prep(fb, 4, slen + 5);
    uint8_t zero = 0;
    fbb_push_bytes(fb, &zero, 1);
    if (slen > 0) fbb_push_bytes(fb, s, slen);
    uint32_t ulen = (uint32_t)slen;
    fbb_push_bytes(fb, &ulen, 4);
    return fbb_offset(fb);
}

static uint32_t fbb_create_u64_vec(fbb_t *fb, const uint64_t *vals, size_t n) {
    fbb_prep(fb, 8, n * 8);
    if (n > 0) fbb_push_bytes(fb, vals, n * 8);
    uint32_t cnt = (uint32_t)n;
    fbb_push_bytes(fb, &cnt, 4);
    return fbb_offset(fb);
}

static uint32_t fbb_create_off_vec(fbb_t *fb, const uint32_t *offs, size_t n) {
    fbb_prep(fb, 4, n * 4 + 4);
    for (size_t i = n; i > 0; i--) {
        fbb_push_uoff(fb, offs[i - 1]);
    }
    uint32_t cnt = (uint32_t)n;
    fbb_push_u32(fb, cnt);
    return fbb_offset(fb);
}

static void fbb_start_table(fbb_t *fb, uint32_t num_fields) {
    memset(fb->cur_vtable, 0, sizeof(fb->cur_vtable));
    fb->cur_vtable_max_field = num_fields;
    fb->cur_table_start = fbb_offset(fb);
}

static void fbb_slot(fbb_t *fb, uint16_t vt) {
    uint32_t idx = (vt - 4) / 2;
    if (idx < 64) fb->cur_vtable[idx] = fbb_offset(fb);
}

static void fbb_add_u8(fbb_t *fb, uint16_t vt, uint8_t v)  { fbb_push_u8(fb, v);  fbb_slot(fb, vt); }
static void fbb_add_u16(fbb_t *fb, uint16_t vt, uint16_t v){ fbb_push_u16(fb, v); fbb_slot(fb, vt); }
static void fbb_add_u32(fbb_t *fb, uint16_t vt, uint32_t v){ fbb_push_u32(fb, v); fbb_slot(fb, vt); }
static void fbb_add_u64(fbb_t *fb, uint16_t vt, uint64_t v){ fbb_push_u64(fb, v); fbb_slot(fb, vt); }
static void fbb_add_i64(fbb_t *fb, uint16_t vt, int64_t v) { fbb_push_i64(fb, v); fbb_slot(fb, vt); }
static void fbb_add_f32(fbb_t *fb, uint16_t vt, float v)   { fbb_push_f32(fb, v); fbb_slot(fb, vt); }
static void fbb_add_f64(fbb_t *fb, uint16_t vt, double v)  { fbb_push_f64(fb, v); fbb_slot(fb, vt); }
static void fbb_add_off(fbb_t *fb, uint16_t vt, uint32_t o){ if (o) { fbb_push_uoff(fb, o); fbb_slot(fb, vt); } }
static void fbb_add_rect(fbb_t *fb, uint16_t vt, const wire_rect_t *r) {
    fbb_prep(fb, 8, sizeof(wire_rect_t));
    fbb_push_bytes(fb, r, sizeof(wire_rect_t));
    fbb_slot(fb, vt);
}

static uint32_t fbb_end_table(fbb_t *fb) {
    fbb_push_i32(fb, 0); /* placeholder for soffset to vtable */
    uint32_t tbl_off = fbb_offset(fb);

    /* Trim trailing absent fields */
    uint32_t nf = fb->cur_vtable_max_field;
    while (nf > 0 && fb->cur_vtable[nf - 1] == 0) nf--;

    uint16_t vtable_size = (uint16_t)(4 + nf * 2);
    uint16_t object_size = (uint16_t)(tbl_off - fb->cur_table_start);

    fbb_prep(fb, 2, vtable_size);
    for (uint32_t i = nf; i > 0; i--) {
        uint32_t fpos = fb->cur_vtable[i - 1];
        uint16_t rel = fpos ? (uint16_t)(tbl_off - fpos) : 0;
        fbb_push_u16(fb, rel);
    }
    fbb_push_u16(fb, object_size);
    fbb_push_u16(fb, vtable_size);

    uint32_t vtbl_off = fbb_offset(fb);
    int32_t vrel = (int32_t)(vtbl_off - tbl_off);
    if (!fb->oom) {
        size_t tbl_idx = fb->cap - tbl_off;
        memcpy(fb->buf + tbl_idx, &vrel, 4);
    }
    return tbl_off;
}

static void fbb_finish_denw(fbb_t *fb, uint32_t root_off) {
    size_t align = fb->min_align < 8 ? 8 : fb->min_align;
    fbb_prep(fb, align, 8);
    fbb_push_bytes(fb, "DENW", 4);
    uint32_t uoff = (fbb_offset(fb) + 4) - root_off;
    fbb_push_bytes(fb, &uoff, 4);
}

/* -------------------------------------------------------------------------- */
/* Serializers for SurfaceLayer, ClientTexture, Window, WindowSnapshot        */
/* -------------------------------------------------------------------------- */

static uint32_t build_surface_layer(fbb_t *fb, const fb_surface_layer_t *s) {
    fbb_start_table(fb, 21);
    if (s->has_window_geometry) fbb_add_rect(fb, VT_SL_WINDOW_GEOMETRY, &s->window_geometry);
    fbb_add_u64(fb, VT_SL_SURFACE_ID,            s->surface_id);
    fbb_add_u64(fb, VT_SL_PARENT_SURFACE_ID,     s->parent_surface_id);
    fbb_add_u64(fb, VT_SL_POPUP_ROOT_SURFACE_ID, s->popup_root_surface_id);
    fbb_add_u64(fb, VT_SL_TEXTURE_ID,            s->texture_id);
    fbb_add_f64(fb, VT_SL_SURFACE_X,             s->surface_x);
    fbb_add_f64(fb, VT_SL_SURFACE_Y,             s->surface_y);
    fbb_add_f64(fb, VT_SL_SURFACE_WIDTH,         s->surface_width);
    fbb_add_f64(fb, VT_SL_SURFACE_HEIGHT,        s->surface_height);
    fbb_add_f64(fb, VT_SL_TEXTURE_SOURCE_X,      s->texture_source_x);
    fbb_add_f64(fb, VT_SL_TEXTURE_SOURCE_Y,      s->texture_source_y);
    fbb_add_f64(fb, VT_SL_TEXTURE_SOURCE_WIDTH,  s->texture_source_width);
    fbb_add_f64(fb, VT_SL_TEXTURE_SOURCE_HEIGHT, s->texture_source_height);
    fbb_add_u32(fb, VT_SL_WIDTH,                 s->width);
    fbb_add_u32(fb, VT_SL_HEIGHT,                s->height);
    fbb_add_u32(fb, VT_SL_TRANSFORM,             s->transform);
    fbb_add_u32(fb, VT_SL_SCALE_120,             s->scale_120);
    fbb_add_u32(fb, VT_SL_COMPOSITION_ORDER,     s->composition_order);
    fbb_add_f32(fb, VT_SL_OPACITY,               s->opacity);
    fbb_add_u8 (fb, VT_SL_ROLE,                  s->role);
    fbb_add_u8 (fb, VT_SL_OPAQUE,                s->opaque);
    return fbb_end_table(fb);
}

static uint32_t build_client_texture(fbb_t *fb, const fb_client_texture_t *ct) {
    if (!ct->present) return 0;
    fbb_start_table(fb, 5);
    fbb_add_u64(fb, VT_CT_TEXTURE_ID,    ct->texture_id);
    fbb_add_f64(fb, VT_CT_SOURCE_WIDTH,  ct->source_width);
    fbb_add_f64(fb, VT_CT_SOURCE_HEIGHT, ct->source_height);
    fbb_add_u32(fb, VT_CT_WIDTH,         ct->width);
    fbb_add_u32(fb, VT_CT_HEIGHT,        ct->height);
    return fbb_end_table(fb);
}

static uint32_t build_window(fbb_t *fb, const fb_window_t *w,
                             const fb_surface_layer_t *extra_layers, size_t extra_count) {
    size_t total_layers = w->surface_count + extra_count;
    uint32_t *layer_offs = NULL;
    uint32_t surfaces_vec = 0;
    if (total_layers > 0) {
        layer_offs = (uint32_t *)malloc(total_layers * sizeof(uint32_t));
        if (!layer_offs) {
            fb->oom = true;
            return 0;
        }
        for (size_t i = 0; i < w->surface_count; i++) {
            layer_offs[i] = build_surface_layer(fb, &w->surfaces[i]);
        }
        for (size_t i = 0; i < extra_count; i++) {
            layer_offs[w->surface_count + i] = build_surface_layer(fb, &extra_layers[i]);
        }
        surfaces_vec = fbb_create_off_vec(fb, layer_offs, total_layers);
        free(layer_offs);
    } else {
        surfaces_vec = fbb_create_off_vec(fb, NULL, 0);
    }

    uint32_t title_off = fbb_create_string(fb, w->title ? w->title : "");
    uint32_t app_id_off = fbb_create_string(fb, w->app_id ? w->app_id : "");
    uint32_t ct_off = build_client_texture(fb, &w->client_texture);

    fbb_start_table(fb, 54);
    /* 8-byte fields */
    fbb_add_u64(fb, VT_W_OBJECT_ID,             w->object_id);
    fbb_add_u64(fb, VT_W_SURFACE_ID,            w->surface_id);
    fbb_add_u64(fb, VT_W_WINDOW_ID,             w->window_id);
    fbb_add_u64(fb, VT_W_TEXTURE_ID,            w->texture_id);
    fbb_add_f64(fb, VT_W_SURFACE_X,             w->surface_x);
    fbb_add_f64(fb, VT_W_SURFACE_Y,             w->surface_y);
    fbb_add_f64(fb, VT_W_SURFACE_WIDTH,         w->surface_width);
    fbb_add_f64(fb, VT_W_SURFACE_HEIGHT,        w->surface_height);
    fbb_add_f64(fb, VT_W_TEXTURE_SOURCE_X,      w->texture_source_x);
    fbb_add_f64(fb, VT_W_TEXTURE_SOURCE_Y,      w->texture_source_y);
    fbb_add_f64(fb, VT_W_TEXTURE_SOURCE_WIDTH,  w->texture_source_width);
    fbb_add_f64(fb, VT_W_TEXTURE_SOURCE_HEIGHT, w->texture_source_height);
    fbb_add_f64(fb, VT_W_GEOMETRY_X,            w->geometry_x);
    fbb_add_f64(fb, VT_W_GEOMETRY_Y,            w->geometry_y);
    fbb_add_f64(fb, VT_W_GEOMETRY_WIDTH,        w->geometry_width);
    fbb_add_f64(fb, VT_W_GEOMETRY_HEIGHT,       w->geometry_height);
    fbb_add_i64(fb, VT_W_MONITOR_ID,            w->monitor_id);
    fbb_add_f64(fb, VT_W_CONTENT_X,             w->content_x);
    fbb_add_f64(fb, VT_W_CONTENT_Y,             w->content_y);
    fbb_add_f64(fb, VT_W_CONTENT_WIDTH,         w->content_width);
    fbb_add_f64(fb, VT_W_CONTENT_HEIGHT,        w->content_height);
    fbb_add_i64(fb, VT_W_WORKSPACE_ID,          w->workspace_id);
    fbb_add_u64(fb, VT_W_TRANSIENT_PARENT_ID,   w->transient_parent_id);
    fbb_add_u64(fb, VT_W_HELD_BY_WINDOW_ID,     w->held_by_window_id);
    fbb_add_f64(fb, VT_W_HELD_SHARE,            w->held_share);
    fbb_add_f64(fb, VT_W_PET_ANCHOR_X,          w->pet_anchor_x);
    fbb_add_f64(fb, VT_W_PET_ANCHOR_Y,          w->pet_anchor_y);
    /* 4-byte fields & offsets */
    fbb_add_off(fb, VT_W_TITLE,                 title_off);
    fbb_add_off(fb, VT_W_APP_ID,                app_id_off);
    fbb_add_off(fb, VT_W_SURFACES,              surfaces_vec);
    fbb_add_off(fb, VT_W_CLIENT_TEXTURE,        ct_off);
    fbb_add_u32(fb, VT_W_WIDTH,                 w->width);
    fbb_add_u32(fb, VT_W_HEIGHT,                w->height);
    fbb_add_u32(fb, VT_W_TRANSFORM,             w->transform);
    fbb_add_u32(fb, VT_W_SCALE_120,             w->scale_120);
    fbb_add_u32(fb, VT_W_STATUS_COLOR_ARGB,     w->status_color_argb);
    fbb_add_f32(fb, VT_W_OPACITY,               w->opacity);
    fbb_add_u32(fb, VT_W_HELD_HOLD,             w->held_hold);
    fbb_add_u32(fb, VT_W_PET_HOLDS,             w->pet_holds);
    /* 1-byte fields */
    fbb_add_u8 (fb, VT_W_OBJECT_KIND,           w->object_kind);
    fbb_add_u8 (fb, VT_W_HAS_STATUS_COLOR,      w->has_status_color);
    fbb_add_u8 (fb, VT_W_PINNED,                w->pinned);
    fbb_add_u8 (fb, VT_W_SUPPRESS_ANIMATIONS,   w->suppress_animations);
    fbb_add_u8 (fb, VT_W_SERVER_SIDE_DECORATED, w->server_side_decorated);
    fbb_add_u8 (fb, VT_W_CONTENT_KIND,          w->content_kind);
    fbb_add_u8 (fb, VT_W_OPACITY_CLASS,         w->opacity_class);
    fbb_add_u8 (fb, VT_W_MINIMIZED,             w->minimized);
    fbb_add_u8 (fb, VT_W_FULLSCREEN,            w->fullscreen);
    fbb_add_u8 (fb, VT_W_MAXIMIZED,             w->maximized);
    fbb_add_u8 (fb, VT_W_PET_BELOW,             w->pet_below);
    fbb_add_u8 (fb, VT_W_PET,                   w->pet);
    fbb_add_u8 (fb, VT_W_PET_DRAGGED,           w->pet_dragged);
    fbb_add_u8 (fb, VT_W_KEYBOARD_INSET,        w->keyboard_inset);
    fbb_add_u8 (fb, VT_W_CLIENT_TITLE_BAR,      w->client_title_bar);
    return fbb_end_table(fb);
}

/* -------------------------------------------------------------------------- */
/* Bridge State                                                               */
/* -------------------------------------------------------------------------- */

#define MAX_CACHED_WINDOWS 64

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static bool g_is_deniald = false;
static bool g_debug = false;

static fb_window_t g_cache[MAX_CACHED_WINDOWS];
static bool g_cache_used[MAX_CACHED_WINDOWS];
static uint64_t g_window_order[MAX_CACHED_WINDOWS];
static size_t g_window_order_len = 0;

static bool g_mobile_mode = false;
static bool g_have_active_region = false;
static uint64_t g_active_window_id = 0;
static wire_rect_t g_active_rect = {0};
static wire_rect_t g_active_source_rect = {0};
static uint64_t g_last_activated_window_id = 0;

/* Track explicit user DismissPanel serial so mobile auto-focused editors
 * (e.g. DroidLoom Android Activities whose EditText gains focus without a
 * prior touch on the new surface) can open the OSK without fighting manual dismissal. */
static bool g_has_dismissed_ti_serial = false;
static uint64_t g_dismissed_ti_serial = 0;

/* Currently injected popup tracking (for clean teardown + touch rescaling) */
static uint64_t g_injected_window_id = 0;
static uint64_t g_injected_popup_surface_id = 0;
static double g_injected_popup_logical_w = 0.0;
static double g_injected_popup_logical_h = 0.0;
static double g_injected_popup_win_w = 0.0;
static double g_injected_popup_win_h = 0.0;

/* Real function pointers */
static void *(*g_real_dlsym)(void *, const char *) = NULL;
static FlutterEngineGetProcAddressesFnPtr g_real_get_proc_addresses = NULL;
static FlutterEngineRunFnPtr g_real_run = NULL;
static FlutterEngineInitializeFnPtr g_real_init = NULL;
static FlutterEngineSendPlatformMessageFnPtr g_real_send_msg = NULL;
static FlutterEngineSendPlatformMessageResponseFnPtr g_real_send_resp = NULL;
static FlutterPlatformMessageCallback g_real_platform_cb = NULL;

static fb_window_t *cache_find(uint64_t object_id) {
    if (object_id == 0) return NULL;
    for (size_t i = 0; i < MAX_CACHED_WINDOWS; i++) {
        if (g_cache_used[i] && g_cache[i].object_id == object_id) {
            return &g_cache[i];
        }
    }
    return NULL;
}

static void cache_clear(void) {
    for (size_t i = 0; i < MAX_CACHED_WINDOWS; i++) {
        if (g_cache_used[i]) {
            fb_window_free(&g_cache[i]);
            g_cache_used[i] = false;
        }
    }
}

static void cache_upsert(const fb_window_t *w) {
    if (w->object_id == 0) return;
    for (size_t i = 0; i < MAX_CACHED_WINDOWS; i++) {
        if (g_cache_used[i] && g_cache[i].object_id == w->object_id) {
            fb_window_free(&g_cache[i]);
            if (!fb_window_copy(&g_cache[i], w)) g_cache_used[i] = false;
            return;
        }
    }
    for (size_t i = 0; i < MAX_CACHED_WINDOWS; i++) {
        if (!g_cache_used[i]) {
            if (fb_window_copy(&g_cache[i], w)) g_cache_used[i] = true;
            return;
        }
    }
}

static void cache_prune(const uint64_t *order, size_t order_len) {
    for (size_t i = 0; i < MAX_CACHED_WINDOWS; i++) {
        if (!g_cache_used[i]) continue;
        bool keep = false;
        for (size_t j = 0; j < order_len; j++) {
            if (order[j] == g_cache[i].object_id) {
                keep = true;
                break;
            }
        }
        if (!keep) {
            fb_window_free(&g_cache[i]);
            g_cache_used[i] = false;
        }
    }
}

static bool is_user_surface_window(const fb_window_t *w) {
    if (!w) return false;
    if (w->content_kind != WCK_SURFACE_TREE) return false;
    if (w->minimized) return false;
    if (w->surface_count == 0) return false;
    if (w->app_id) {
        if (strcmp(w->app_id, "denia-home") == 0) return false;
        if (strncmp(w->app_id, "denia-systemui", 14) == 0) return false;
    }
    return true;
}

static bool is_ime_popup_window(const fb_window_t *w) {
    if (!w) return false;
    if (w->content_kind != WCK_POPUP_SURFACE) return false;
    if (w->surface_count == 0) return false;
    if (!w->app_id || strcmp(w->app_id, "denia-systemui-input-method") != 0) return false;
    return true;
}

static fb_window_t *find_live_ime_popup(void) {
    /* Prefer newest in window_order */
    for (size_t i = g_window_order_len; i > 0; i--) {
        fb_window_t *w = cache_find(g_window_order[i - 1]);
        if (is_ime_popup_window(w)) return w;
    }
    for (size_t i = 0; i < MAX_CACHED_WINDOWS; i++) {
        if (g_cache_used[i] && is_ime_popup_window(&g_cache[i])) return &g_cache[i];
    }
    return NULL;
}

static fb_window_t *find_target_app_window(void) {
    fb_window_t *w = cache_find(g_active_window_id);
    if (is_user_surface_window(w)) return w;
    w = cache_find(g_last_activated_window_id);
    if (is_user_surface_window(w)) return w;
    for (size_t i = g_window_order_len; i > 0; i--) {
        w = cache_find(g_window_order[i - 1]);
        if (is_user_surface_window(w)) return w;
    }
    return NULL;
}

static void update_cache_from_snapshot(const uint8_t *buf, size_t len, size_t snap_tbl,
                                       uint64_t *out_ids, size_t *out_id_count, size_t max_out_ids,
                                       uint64_t **out_restored, size_t *out_restored_len,
                                       bool *out_delta,
                                       uint64_t **out_order, size_t *out_order_len) {
    bool delta = fb_get_u8(buf, len, snap_tbl, VT_WS_DELTA, 0) != 0;
    if (out_delta) *out_delta = delta;

    size_t r_data = 0;
    uint32_t r_cnt = 0;
    if (out_restored && out_restored_len) {
        *out_restored = NULL;
        *out_restored_len = 0;
        if (fb_get_vector(buf, len, snap_tbl, VT_WS_RESTORED_WINDOW_IDS, &r_data, &r_cnt) &&
            r_cnt > 0 && r_data + (size_t)r_cnt * 8 <= len) {
            *out_restored = (uint64_t *)malloc((size_t)r_cnt * 8);
            if (*out_restored) {
                memcpy(*out_restored, buf + r_data, (size_t)r_cnt * 8);
                *out_restored_len = r_cnt;
            }
        }
    }

    size_t o_data = 0;
    uint32_t o_cnt = 0;
    uint64_t *order_copy = NULL;
    size_t order_len = 0;
    if (fb_get_vector(buf, len, snap_tbl, VT_WS_WINDOW_ORDER, &o_data, &o_cnt) &&
        o_cnt > 0 && o_data + (size_t)o_cnt * 8 <= len) {
        order_copy = (uint64_t *)malloc((size_t)o_cnt * 8);
        if (order_copy) {
            memcpy(order_copy, buf + o_data, (size_t)o_cnt * 8);
            order_len = o_cnt;
        }
    }

    if (!delta) {
        cache_clear();
        g_window_order_len = 0;
    }

    size_t w_data = 0;
    uint32_t w_cnt = 0;
    size_t id_n = 0;
    if (fb_get_vector(buf, len, snap_tbl, VT_WS_WINDOWS, &w_data, &w_cnt) &&
        w_cnt > 0 && w_data + (size_t)w_cnt * 4 <= len) {
        for (uint32_t i = 0; i < w_cnt; i++) {
            size_t epos = w_data + (size_t)i * 4;
            uint32_t euoff = 0;
            if (!rd_u32(buf, len, epos, &euoff) || epos + euoff >= len) continue;
            fb_window_t tmp;
            if (parse_window(buf, len, epos + euoff, &tmp)) {
                cache_upsert(&tmp);
                if (out_ids && id_n < max_out_ids) out_ids[id_n++] = tmp.object_id;
                if (!delta && g_window_order_len < MAX_CACHED_WINDOWS) {
                    g_window_order[g_window_order_len++] = tmp.object_id;
                }
                fb_window_free(&tmp);
            }
        }
    }
    if (out_id_count) *out_id_count = id_n;

    if (delta && order_copy) {
        cache_prune(order_copy, order_len);
        g_window_order_len = order_len < MAX_CACHED_WINDOWS ? order_len : MAX_CACHED_WINDOWS;
        memcpy(g_window_order, order_copy, g_window_order_len * sizeof(uint64_t));
    }

    if (out_order && out_order_len) {
        *out_order = order_copy;
        *out_order_len = order_len;
    } else {
        free(order_copy);
    }
}

/* -------------------------------------------------------------------------- */
/* Flutter -> Native Hook: InputLayout observer & popup touch rescaler        */
/* -------------------------------------------------------------------------- */

static void haotian_platform_message_callback(const FlutterPlatformMessage *msg, void *user_data) {
    if (!g_real_platform_cb) return;

    if (!msg || !msg->channel || strcmp(msg->channel, "denial/wire/to_native") != 0 ||
        !msg->message || msg->message_size < 16 || memcmp(msg->message + 4, "DENW", 4) != 0) {
        g_real_platform_cb(msg, user_data);
        return;
    }

    const uint8_t *buf = msg->message;
    size_t len = msg->message_size;
    uint32_t root_off = 0;
    if (!rd_u32(buf, len, 0, &root_off) || root_off >= len) {
        g_real_platform_cb(msg, user_data);
        return;
    }

    uint8_t ptype = fb_get_u8(buf, len, root_off, VT_ENV_PAYLOAD_TYPE, PAYLOAD_NONE);
    if (ptype == PAYLOAD_KEYBOARD_COMMAND) {
        size_t kc_tbl = fb_get_table(buf, len, root_off, VT_ENV_PAYLOAD);
        if (kc_tbl) {
            uint8_t kind = fb_get_u8(buf, len, kc_tbl, VT_KC_KIND, 0);
            if (kind == KC_KIND_DISMISS_PANEL) {
                uint64_t serial = fb_get_u64(buf, len, kc_tbl, VT_KC_ACTIVATION_SERIAL, 0);
                pthread_mutex_lock(&g_lock);
                g_dismissed_ti_serial = serial;
                g_has_dismissed_ti_serial = true;
                pthread_mutex_unlock(&g_lock);
                if (g_debug) {
                    fprintf(stderr, "haotian-denial-ime: observed DismissPanel serial=%llu\n",
                            (unsigned long long)serial);
                }
            }
        }
        g_real_platform_cb(msg, user_data);
        return;
    }

    if (ptype != PAYLOAD_INPUT_LAYOUT) {
        g_real_platform_cb(msg, user_data);
        return;
    }

    size_t il_tbl = fb_get_table(buf, len, root_off, VT_ENV_PAYLOAD);
    if (!il_tbl) {
        g_real_platform_cb(msg, user_data);
        return;
    }

    uint8_t *patched_buf = NULL;
    pthread_mutex_lock(&g_lock);

    uint32_t flags = fb_get_u32(buf, len, il_tbl, VT_IL_FLAGS, 0);
    g_mobile_mode = ((flags & (1u << 4)) != 0);

    size_t w_data = 0;
    uint32_t w_cnt = 0;
    if (fb_get_vector(buf, len, il_tbl, VT_IL_WINDOWS, &w_data, &w_cnt) &&
        w_cnt > 0 && w_data + (size_t)w_cnt * sizeof(input_window_region_t) <= len) {
        bool found_base = false;
        for (uint32_t i = 0; i < w_cnt; i++) {
            input_window_region_t reg;
            memcpy(&reg, buf + w_data + (size_t)i * sizeof(reg), sizeof(reg));
            if (reg.z == 0 && reg.object_id != 0 && reg.surface_id == reg.object_id &&
                reg.rect.width > 1.0 && reg.rect.height > 1.0 &&
                reg.source_rect.width > 1.0 && reg.source_rect.height > 1.0) {
                g_active_window_id = reg.object_id;
                g_active_rect = reg.rect;
                g_active_source_rect = reg.source_rect;
                g_have_active_region = true;
                found_base = true;
            }
            /* Rescale popup region's source_rect from window units back to fcitx5 logical units */
            if (g_mobile_mode && g_injected_popup_surface_id != 0 &&
                reg.surface_id == g_injected_popup_surface_id &&
                g_injected_popup_win_w > 1.0 && g_injected_popup_win_h > 1.0 &&
                g_injected_popup_logical_w > 1.0 && g_injected_popup_logical_h > 1.0) {
                double rx = g_injected_popup_logical_w / g_injected_popup_win_w;
                double ry = g_injected_popup_logical_h / g_injected_popup_win_h;
                if (fabs(rx - 1.0) > 0.005 || fabs(ry - 1.0) > 0.005) {
                    if (!patched_buf) {
                        patched_buf = (uint8_t *)malloc(len);
                        if (patched_buf) memcpy(patched_buf, buf, len);
                    }
                    if (patched_buf) {
                        reg.source_rect.x *= rx;
                        reg.source_rect.y *= ry;
                        reg.source_rect.width *= rx;
                        reg.source_rect.height *= ry;
                        memcpy(patched_buf + w_data + (size_t)i * sizeof(reg), &reg, sizeof(reg));
                    }
                }
            }
        }
        if (!found_base) {
            /* If shell currently owns full canvas (overview/shade), keep last known active id */
        }
    }

    pthread_mutex_unlock(&g_lock);

    if (patched_buf) {
        FlutterPlatformMessage copy = *msg;
        copy.message = patched_buf;
        g_real_platform_cb(&copy, user_data);
        free(patched_buf);
    } else {
        g_real_platform_cb(msg, user_data);
    }
}

/* -------------------------------------------------------------------------- */
/* Native -> Flutter Hook: Fold fcitx5 IME popup into foreground app window   */
/* -------------------------------------------------------------------------- */

static FlutterEngineResult haotian_send_platform_message(
    FlutterEngine engine, const FlutterPlatformMessage *msg) {
    if (!g_real_send_msg) return 0;

    if (!msg || !msg->channel || strcmp(msg->channel, "denial/wire/to_flutter") != 0 ||
        !msg->message || msg->message_size < 16 || memcmp(msg->message + 4, "DENW", 4) != 0) {
        return g_real_send_msg(engine, msg);
    }

    const uint8_t *buf = msg->message;
    size_t len = msg->message_size;
    uint32_t root_off = 0;
    if (!rd_u32(buf, len, 0, &root_off) || root_off >= len) {
        return g_real_send_msg(engine, msg);
    }

    uint8_t ptype = fb_get_u8(buf, len, root_off, VT_ENV_PAYLOAD_TYPE, PAYLOAD_NONE);
    if (ptype == PAYLOAD_TEXT_INPUT_STATE) {
        size_t ti_tbl = fb_get_table(buf, len, root_off, VT_ENV_PAYLOAD);
        if (ti_tbl) {
            uint8_t active       = fb_get_u8 (buf, len, ti_tbl, VT_TI_ACTIVE, 0);
            uint8_t panel_vis    = fb_get_u8 (buf, len, ti_tbl, VT_TI_INPUT_PANEL_VISIBLE, 0);
            uint8_t legacy       = fb_get_u8 (buf, len, ti_tbl, VT_TI_LEGACY, 0);
            uint32_t hint        = fb_get_u32(buf, len, ti_tbl, VT_TI_CONTENT_HINT, 0);
            uint32_t purpose     = fb_get_u32(buf, len, ti_tbl, VT_TI_CONTENT_PURPOSE, 0);
            uint64_t act_serial  = fb_get_u64(buf, len, ti_tbl, VT_TI_ACTIVATION_SERIAL, 0);
            uint8_t input_method = fb_get_u8 (buf, len, ti_tbl, VT_TI_INPUT_METHOD, 0);

            bool promote = false;
            pthread_mutex_lock(&g_lock);
            if (!active) {
                g_has_dismissed_ti_serial = false;
            } else if (panel_vis) {
                g_has_dismissed_ti_serial = false;
            } else if (g_mobile_mode && !legacy) {
                if (!g_has_dismissed_ti_serial || g_dismissed_ti_serial != act_serial) {
                    promote = true;
                }
            }
            pthread_mutex_unlock(&g_lock);

            if (promote) {
                uint16_t proto_ver = fb_get_u16(buf, len, root_off, VT_ENV_PROTOCOL_VERSION, 1);
                uint64_t seq       = fb_get_u64(buf, len, root_off, VT_ENV_SEQUENCE, 0);
                uint64_t req_id    = fb_get_u64(buf, len, root_off, VT_ENV_REQUEST_ID, 0);

                fbb_t fbb;
                fbb_init(&fbb, 256);
                fbb_start_table(&fbb, 7);
                fbb_add_u64(&fbb, VT_TI_ACTIVATION_SERIAL,   act_serial);
                fbb_add_u32(&fbb, VT_TI_CONTENT_PURPOSE,     purpose);
                fbb_add_u32(&fbb, VT_TI_CONTENT_HINT,        hint);
                fbb_add_u8 (&fbb, VT_TI_INPUT_METHOD,        input_method);
                fbb_add_u8 (&fbb, VT_TI_LEGACY,              legacy);
                fbb_add_u8 (&fbb, VT_TI_INPUT_PANEL_VISIBLE, 1);
                fbb_add_u8 (&fbb, VT_TI_ACTIVE,              active);
                uint32_t ti_off = fbb_end_table(&fbb);

                fbb_start_table(&fbb, 5);
                fbb_add_u64(&fbb, VT_ENV_SEQUENCE,         seq);
                fbb_add_u64(&fbb, VT_ENV_REQUEST_ID,       req_id);
                fbb_add_off(&fbb, VT_ENV_PAYLOAD,          ti_off);
                fbb_add_u16(&fbb, VT_ENV_PROTOCOL_VERSION, proto_ver);
                fbb_add_u8 (&fbb, VT_ENV_PAYLOAD_TYPE,     PAYLOAD_TEXT_INPUT_STATE);
                uint32_t env_off = fbb_end_table(&fbb);
                fbb_finish_denw(&fbb, env_off);

                if (!fbb.oom) {
                    if (g_debug) {
                        fprintf(stderr,
                                "haotian-denial-ime: promoted mobile TextInputState input_panel_visible=1 (serial=%llu, im=%u)\n",
                                (unsigned long long)act_serial, (unsigned)input_method);
                    }
                    FlutterPlatformMessage out_msg = *msg;
                    out_msg.message = fbb.buf + fbb.head;
                    out_msg.message_size = fbb.cap - fbb.head;
                    FlutterEngineResult res = g_real_send_msg(engine, &out_msg);
                    fbb_free(&fbb);
                    return res;
                }
                fbb_free(&fbb);
            }
        }
        return g_real_send_msg(engine, msg);
    }

    if (ptype == PAYLOAD_WINDOW_EVENT) {
        size_t we_tbl = fb_get_table(buf, len, root_off, VT_ENV_PAYLOAD);
        if (we_tbl) {
            uint8_t kind = fb_get_u8(buf, len, we_tbl, VT_WE_KIND, 0);
            if (kind == 1) { /* WindowEventKind::Activated */
                uint64_t wid = fb_get_u64(buf, len, we_tbl, VT_WE_WINDOW_ID, 0);
                if (wid != 0) {
                    pthread_mutex_lock(&g_lock);
                    g_last_activated_window_id = wid;
                    pthread_mutex_unlock(&g_lock);
                }
            }
        }
        return g_real_send_msg(engine, msg);
    }

    if (ptype != PAYLOAD_WINDOW_SNAPSHOT) {
        return g_real_send_msg(engine, msg);
    }

    size_t snap_tbl = fb_get_table(buf, len, root_off, VT_ENV_PAYLOAD);
    if (!snap_tbl) {
        return g_real_send_msg(engine, msg);
    }

    uint16_t proto_ver = fb_get_u16(buf, len, root_off, VT_ENV_PROTOCOL_VERSION, 1);
    uint64_t seq       = fb_get_u64(buf, len, root_off, VT_ENV_SEQUENCE, 0);
    uint64_t req_id    = fb_get_u64(buf, len, root_off, VT_ENV_REQUEST_ID, 0);

    pthread_mutex_lock(&g_lock);

    uint64_t orig_ids[MAX_CACHED_WINDOWS];
    size_t orig_id_count = 0;
    uint64_t *restored = NULL;
    size_t restored_len = 0;
    bool delta = false;
    uint64_t *order = NULL;
    size_t order_len = 0;

    update_cache_from_snapshot(buf, len, snap_tbl,
                               orig_ids, &orig_id_count, MAX_CACHED_WINDOWS,
                               &restored, &restored_len, &delta, &order, &order_len);

    fb_window_t *popup = g_mobile_mode ? find_live_ime_popup() : NULL;
    fb_window_t *target = (popup != NULL) ? find_target_app_window() : NULL;
    uint64_t prev_injected = g_injected_window_id;

    if (!popup || !target) {
        /* Fast path: nothing to inject and nothing previously injected */
        if (prev_injected == 0) {
            pthread_mutex_unlock(&g_lock);
            free(restored);
            free(order);
            return g_real_send_msg(engine, msg);
        }
        /* Popup just closed (or switched out of mobile): ensure clean prev_injected is sent */
        g_injected_window_id = 0;
        g_injected_popup_surface_id = 0;
        g_injected_popup_logical_w = 0.0;
        g_injected_popup_logical_h = 0.0;
        g_injected_popup_win_w = 0.0;
        g_injected_popup_win_h = 0.0;

        bool already_in = false;
        for (size_t i = 0; i < orig_id_count; i++) {
            if (orig_ids[i] == prev_injected) { already_in = true; break; }
        }
        if (already_in || !cache_find(prev_injected)) {
            pthread_mutex_unlock(&g_lock);
            free(restored);
            free(order);
            return g_real_send_msg(engine, msg);
        }
        if (orig_id_count < MAX_CACHED_WINDOWS) {
            orig_ids[orig_id_count++] = prev_injected;
        }
    }

    /* Build augmented WindowSnapshot */
    fbb_t fbb;
    fbb_init(&fbb, len + 8192);

    /* Determine final list of window IDs to emit */
    uint64_t emit_ids[MAX_CACHED_WINDOWS];
    size_t emit_count = 0;
    for (size_t i = 0; i < orig_id_count && emit_count < MAX_CACHED_WINDOWS; i++) {
        emit_ids[emit_count++] = orig_ids[i];
    }

    fb_surface_layer_t *extra_layers = NULL;
    size_t extra_count = 0;
    uint64_t target_id = 0;

    if (popup && target) {
        target_id = target->object_id;
        /* Ensure target window is included in this snapshot */
        bool has_target = false;
        for (size_t i = 0; i < emit_count; i++) {
            if (emit_ids[i] == target_id) { has_target = true; break; }
        }
        if (!has_target && emit_count < MAX_CACHED_WINDOWS) {
            emit_ids[emit_count++] = target_id;
        }
        /* If focus moved to a different window, also emit clean previous window */
        if (prev_injected != 0 && prev_injected != target_id && cache_find(prev_injected)) {
            bool has_prev = false;
            for (size_t i = 0; i < emit_count; i++) {
                if (emit_ids[i] == prev_injected) { has_prev = true; break; }
            }
            if (!has_prev && emit_count < MAX_CACHED_WINDOWS) {
                emit_ids[emit_count++] = prev_injected;
            }
        }

        /* Compute coordinate transform from output logical px to target window coordinates */
        double win_src_x = target->surface_width > 0.0 ? target->surface_x : target->content_x;
        double win_src_y = target->surface_height > 0.0 ? target->surface_y : target->content_y;
        double win_src_w = target->surface_width > 0.0 ? target->surface_width
                         : (target->content_width > 0.0 ? target->content_width : (double)target->width);
        double win_src_h = target->surface_height > 0.0 ? target->surface_height
                         : (target->content_height > 0.0 ? target->content_height : (double)target->height);

        double vis_x = win_src_x;
        double vis_y = win_src_y;
        double vis_w = win_src_w;
        double vis_h = win_src_h * 0.62;
        double scale_x = 1.0;
        double scale_y = 1.0;

        if (g_have_active_region && g_active_window_id == target_id &&
            g_active_rect.width > 1.0 && g_active_rect.height > 1.0 &&
            g_active_source_rect.width > 1.0 && g_active_source_rect.height > 1.0) {
            vis_x = g_active_source_rect.x;
            vis_y = g_active_source_rect.y;
            vis_w = g_active_source_rect.width;
            vis_h = g_active_source_rect.height;
            scale_x = g_active_rect.width / g_active_source_rect.width;
            scale_y = g_active_rect.height / g_active_source_rect.height;
        }

        double pop_log_w = popup->surface_width > 1.0 ? popup->surface_width : (double)popup->width;
        double pop_log_h = popup->surface_height > 1.0 ? popup->surface_height : (double)popup->height;

        double max_win_w = vis_w - (8.0 / scale_x);
        if (max_win_w < 16.0) max_win_w = vis_w;
        double pop_win_w = pop_log_w / scale_x;
        double pop_win_h = pop_log_h / scale_y;
        double fit_ratio = 1.0;
        if (pop_win_w > max_win_w && pop_win_w > 1.0) {
            fit_ratio = max_win_w / pop_win_w;
            pop_win_w = max_win_w;
            pop_win_h *= fit_ratio;
        }

        /* Dock horizontally centered right above the virtual keyboard (bottom of visible rect) */
        double px = vis_x + (vis_w - pop_win_w) * 0.5;
        double py = vis_y + vis_h - pop_win_h - (6.0 / scale_y);
        double min_y = vis_y + (4.0 / scale_y);
        if (py < min_y) py = min_y;

        uint32_t max_order = 0;
        for (size_t i = 0; i < target->surface_count; i++) {
            if (target->surfaces[i].composition_order >= max_order) {
                max_order = target->surfaces[i].composition_order + 1;
            }
        }

        extra_layers = (fb_surface_layer_t *)malloc(popup->surface_count * sizeof(fb_surface_layer_t));
        if (extra_layers) {
            extra_count = popup->surface_count;
            for (size_t i = 0; i < popup->surface_count; i++) {
                fb_surface_layer_t l = popup->surfaces[i];
                l.role = (i == 0) ? SROLE_POPUP : SROLE_SUBSURFACE;
                l.parent_surface_id = (i == 0) ? target->surface_id : popup->surface_id;
                l.popup_root_surface_id = popup->surface_id;
                l.surface_x = px + ((l.surface_x - popup->surface_x) / scale_x) * fit_ratio;
                l.surface_y = py + ((l.surface_y - popup->surface_y) / scale_y) * fit_ratio;
                l.surface_width = (l.surface_width / scale_x) * fit_ratio;
                l.surface_height = (l.surface_height / scale_y) * fit_ratio;
                l.composition_order = max_order + (uint32_t)i;
                l.has_window_geometry = false;
                extra_layers[i] = l;
            }
        }

        g_injected_window_id = target_id;
        g_injected_popup_surface_id = popup->surface_id;
        g_injected_popup_logical_w = pop_log_w;
        g_injected_popup_logical_h = pop_log_h;
        g_injected_popup_win_w = pop_win_w;
        g_injected_popup_win_h = pop_win_h;

        if (g_debug) {
            fprintf(stderr,
                    "haotian-denial-ime: folded popup sid=%llu (%.0fx%.0f) into win=%llu at (%.1f,%.1f %.1fx%.1f) scale=(%.3f,%.3f)\n",
                    (unsigned long long)popup->surface_id, pop_log_w, pop_log_h,
                    (unsigned long long)target_id, px, py, pop_win_w, pop_win_h, scale_x, scale_y);
        }
    }

    uint32_t win_offs[MAX_CACHED_WINDOWS];
    size_t built_wins = 0;
    for (size_t i = 0; i < emit_count; i++) {
        fb_window_t *w = cache_find(emit_ids[i]);
        if (!w) continue;
        if (target_id != 0 && w->object_id == target_id && extra_layers && extra_count > 0) {
            win_offs[built_wins++] = build_window(&fbb, w, extra_layers, extra_count);
        } else {
            win_offs[built_wins++] = build_window(&fbb, w, NULL, 0);
        }
    }
    free(extra_layers);

    uint32_t wins_vec = fbb_create_off_vec(&fbb, win_offs, built_wins);
    uint32_t rest_vec = fbb_create_u64_vec(&fbb, restored, restored_len);
    uint32_t ord_vec  = (delta && order) ? fbb_create_u64_vec(&fbb, order, order_len) : 0;

    fbb_start_table(&fbb, 4);
    fbb_add_off(&fbb, VT_WS_WINDOWS,             wins_vec);
    fbb_add_off(&fbb, VT_WS_RESTORED_WINDOW_IDS, rest_vec);
    fbb_add_off(&fbb, VT_WS_WINDOW_ORDER,        ord_vec);
    fbb_add_u8 (&fbb, VT_WS_DELTA,               delta ? 1 : 0);
    uint32_t snap_off = fbb_end_table(&fbb);

    fbb_start_table(&fbb, 5);
    fbb_add_u64(&fbb, VT_ENV_SEQUENCE,         seq);
    fbb_add_u64(&fbb, VT_ENV_REQUEST_ID,       req_id);
    fbb_add_off(&fbb, VT_ENV_PAYLOAD,          snap_off);
    fbb_add_u16(&fbb, VT_ENV_PROTOCOL_VERSION, proto_ver);
    fbb_add_u8 (&fbb, VT_ENV_PAYLOAD_TYPE,     PAYLOAD_WINDOW_SNAPSHOT);
    uint32_t env_off = fbb_end_table(&fbb);
    fbb_finish_denw(&fbb, env_off);

    pthread_mutex_unlock(&g_lock);
    free(restored);
    free(order);

    if (fbb.oom) {
        fbb_free(&fbb);
        return g_real_send_msg(engine, msg);
    }

    FlutterPlatformMessage out_msg = *msg;
    out_msg.message = fbb.buf + fbb.head;
    out_msg.message_size = fbb.cap - fbb.head;
    FlutterEngineResult res = g_real_send_msg(engine, &out_msg);
    fbb_free(&fbb);
    return res;
}

/* Seed window cache from initial WindowResponse(Windows) */
static FlutterEngineResult haotian_send_platform_message_response(
    FlutterEngine engine, const FlutterPlatformMessageResponseHandle *handle,
    const uint8_t *data, size_t data_length) {
    if (data && data_length >= 16 && memcmp(data + 4, "DENW", 4) == 0) {
        uint32_t root_off = 0;
        if (rd_u32(data, data_length, 0, &root_off) && root_off < data_length) {
            uint8_t ptype = fb_get_u8(data, data_length, root_off, VT_ENV_PAYLOAD_TYPE, PAYLOAD_NONE);
            if (ptype == PAYLOAD_WINDOW_RESPONSE) {
                size_t wr_tbl = fb_get_table(data, data_length, root_off, VT_ENV_PAYLOAD);
                if (wr_tbl && fb_get_u8(data, data_length, wr_tbl, VT_WR_KIND, 255) == 0) {
                    size_t snap_tbl = fb_get_table(data, data_length, wr_tbl, VT_WR_WINDOWS);
                    if (snap_tbl) {
                        pthread_mutex_lock(&g_lock);
                        update_cache_from_snapshot(data, data_length, snap_tbl,
                                                   NULL, NULL, 0, NULL, NULL, NULL, NULL, NULL);
                        pthread_mutex_unlock(&g_lock);
                    }
                }
            }
        }
    }
    return g_real_send_resp ? g_real_send_resp(engine, handle, data, data_length) : 0;
}

/* -------------------------------------------------------------------------- */
/* Flutter Engine Proc Table Hook                                             */
/* -------------------------------------------------------------------------- */

static FlutterEngineResult haotian_engine_run(
    size_t version, const void *config, const void *args, void *user_data, FlutterEngine *engine_out) {
    if (!g_real_run) return 1;
    if (args) {
        const FlutterProjectArgsHeader *hdr = (const FlutterProjectArgsHeader *)args;
        if (hdr->struct_size >= sizeof(FlutterProjectArgsHeader) && hdr->struct_size <= 4096) {
            uint8_t *copy = (uint8_t *)malloc(hdr->struct_size);
            if (copy) {
                memcpy(copy, args, hdr->struct_size);
                FlutterProjectArgsHeader *chdr = (FlutterProjectArgsHeader *)copy;
                if (chdr->platform_message_callback) {
                    g_real_platform_cb = chdr->platform_message_callback;
                    chdr->platform_message_callback = haotian_platform_message_callback;
                }
                FlutterEngineResult r = g_real_run(version, config, copy, user_data, engine_out);
                free(copy);
                return r;
            }
        }
    }
    return g_real_run(version, config, args, user_data, engine_out);
}

static FlutterEngineResult haotian_engine_init(
    size_t version, const void *config, const void *args, void *user_data, FlutterEngine *engine_out) {
    if (!g_real_init) return 1;
    if (args) {
        const FlutterProjectArgsHeader *hdr = (const FlutterProjectArgsHeader *)args;
        if (hdr->struct_size >= sizeof(FlutterProjectArgsHeader) && hdr->struct_size <= 4096) {
            uint8_t *copy = (uint8_t *)malloc(hdr->struct_size);
            if (copy) {
                memcpy(copy, args, hdr->struct_size);
                FlutterProjectArgsHeader *chdr = (FlutterProjectArgsHeader *)copy;
                if (chdr->platform_message_callback) {
                    g_real_platform_cb = chdr->platform_message_callback;
                    chdr->platform_message_callback = haotian_platform_message_callback;
                }
                FlutterEngineResult r = g_real_init(version, config, copy, user_data, engine_out);
                free(copy);
                return r;
            }
        }
    }
    return g_real_init(version, config, args, user_data, engine_out);
}

static FlutterEngineResult haotian_get_proc_addresses(void *table_ptr) {
    if (!g_real_get_proc_addresses) return 1;
    FlutterEngineResult r = g_real_get_proc_addresses(table_ptr);
    if (r == 0 && table_ptr) {
        FlutterEngineProcTablePrefix *tbl = (FlutterEngineProcTablePrefix *)table_ptr;
        if (tbl->struct_size >= sizeof(FlutterEngineProcTablePrefix)) {
            if (tbl->Run) {
                g_real_run = tbl->Run;
                tbl->Run = haotian_engine_run;
            }
            if (tbl->Initialize) {
                g_real_init = tbl->Initialize;
                tbl->Initialize = haotian_engine_init;
            }
            if (tbl->SendPlatformMessage) {
                g_real_send_msg = tbl->SendPlatformMessage;
                tbl->SendPlatformMessage = haotian_send_platform_message;
            }
            if (tbl->SendPlatformMessageResponse) {
                g_real_send_resp = tbl->SendPlatformMessageResponse;
                tbl->SendPlatformMessageResponse = haotian_send_platform_message_response;
            }
            fprintf(stderr, "haotian-denial-ime: hooked FlutterEngineProcTable for mobile IME popup bridge\n");
        }
    }
    return r;
}

static void init_real_dlsym(void) {
    if (g_real_dlsym) return;
    g_real_dlsym = (void *(*)(void *, const char *))dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.34");
    if (!g_real_dlsym) {
        g_real_dlsym = (void *(*)(void *, const char *))dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.17");
    }
}

void *dlsym(void *handle, const char *symbol) {
    init_real_dlsym();
    if (!g_real_dlsym) return NULL;
    void *sym = g_real_dlsym(handle, symbol);
    if (g_is_deniald && sym && strcmp(symbol, "FlutterEngineGetProcAddresses") == 0) {
        g_real_get_proc_addresses = (FlutterEngineGetProcAddressesFnPtr)sym;
        return (void *)haotian_get_proc_addresses;
    }
    return sym;
}

static void strip_self_from_ld_preload(void) {
    const char *lp = getenv("LD_PRELOAD");
    if (!lp || !*lp) return;
    const char *needle = "libhaotian-denial-ime.so";
    if (!strstr(lp, needle)) return;
    char *copy = strdup(lp);
    if (!copy) return;
    char *out = (char *)calloc(1, strlen(lp) + 1);
    if (!out) { free(copy); return; }
    char *saveptr = NULL;
    for (char *tok = strtok_r(copy, ": ", &saveptr); tok; tok = strtok_r(NULL, ": ", &saveptr)) {
        if (strstr(tok, needle)) continue;
        if (out[0]) strcat(out, ":");
        strcat(out, tok);
    }
    if (out[0]) setenv("LD_PRELOAD", out, 1);
    else unsetenv("LD_PRELOAD");
    free(out);
    free(copy);
}

__attribute__((constructor))
static void haotian_denial_ime_ctor(void) {
    init_real_dlsym();
    FILE *f = fopen("/proc/self/comm", "r");
    if (f) {
        char comm[64] = {0};
        if (fgets(comm, sizeof(comm), f)) {
            char *nl = strchr(comm, '\n');
            if (nl) *nl = '\0';
            if (strcmp(comm, "deniald") == 0) {
                g_is_deniald = true;
            }
        }
        fclose(f);
    }
    if (g_is_deniald) {
        const char *prof = getenv("DENIAL_SHELL_PROFILE");
        if (prof && strcmp(prof, "mobile") == 0) {
            g_mobile_mode = true;
        }
        const char *dbg = getenv("HAOTIAN_IME_DEBUG");
        g_debug = (dbg && dbg[0] == '1');
        strip_self_from_ld_preload();
    }
}
