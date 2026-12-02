#define _GNU_SOURCE

#include "desperateOverview_core_state_internal.h"

#include "desperateOverview_core.h"
#include "desperateOverview_types.h"
#include "desperateOverview_thumbnail_capture.h"
#include "desperateOverview_core_json.h"
#include "desperateOverview_core_utils.h"

#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include <glib.h>
#include "yyjson.h"

typedef struct {
    const char *command;
    yyjson_doc *doc;
    bool started;
} HyprctlFetchTask;

static void *hyprctl_fetch_thread(void *arg) {
    HyprctlFetchTask *task = (HyprctlFetchTask *)arg;
    task->doc = desperateOverview_read_json_from_cmd(task->command);
    return NULL;
}

static int  g_mon_id        = 0;
static int  g_mon_w         = 1920;
static int  g_mon_h         = 1080;
static int  g_mon_x         = 0;
static int  g_mon_y         = 0;
static int  g_mon_transform = 0;
static char g_mon_name[64]  = {0};
static int  g_active_ws     = 1;

static WorkspaceWindows g_ws[MAX_WS];
static CoreMonitor      g_monitors[MAX_MONITORS];
static int              g_monitor_count = 0;
static int              g_active_list[MAX_WS];
static int              g_active_count = 0;

static pthread_mutex_t g_state_lock = PTHREAD_MUTEX_INITIALIZER;
static bool g_capture_enabled = true;
static bool g_state_dirty = true;

static pthread_mutex_t g_monitor_target_lock = PTHREAD_MUTEX_INITIALIZER;
static CoreMonitorTargetMode g_monitor_target_mode = CORE_MONITOR_TARGET_CURSOR;
static char g_monitor_target_name[64] = {0};

void desperateOverview_core_set_monitor_target(CoreMonitorTargetMode mode, const char *name) {
    pthread_mutex_lock(&g_monitor_target_lock);
    g_monitor_target_mode = mode;
    if (name && *name)
        g_strlcpy(g_monitor_target_name, name, sizeof(g_monitor_target_name));
    else
        g_monitor_target_name[0] = '\0';
    pthread_mutex_unlock(&g_monitor_target_lock);
}

static void snapshot_monitor_target(CoreMonitorTargetMode *mode, char *name_out, size_t name_cap) {
    pthread_mutex_lock(&g_monitor_target_lock);
    *mode = g_monitor_target_mode;
    if (name_out && name_cap > 0)
        g_strlcpy(name_out, g_monitor_target_name, name_cap);
    pthread_mutex_unlock(&g_monitor_target_lock);
}

static void free_window(WindowInfo *win) {
    if (!win)
        return;
    free(win->thumb_b64);
    win->thumb_b64 = NULL;
    free(win->class_name);
    win->class_name = NULL;
    free(win->initial_class);
    win->initial_class = NULL;
    free(win->title);
    win->title = NULL;
    win->addr[0] = '\0';
    win->x = win->y = win->w = win->h = 0;
}

static void clear_all_windows(void) {
    for (int wsid = 0; wsid < MAX_WS; ++wsid) {
        WorkspaceWindows *W = &g_ws[wsid];
        for (int i = 0; i < W->count; ++i)
            free_window(&W->wins[i]);
        W->count = 0;
        W->name[0] = '\0';
        W->mon_id = -1;
    }
    memset(g_active_list, 0, sizeof(g_active_list));
    g_active_count = 0;
}

static void ensure_workspace_name(int wsid) {
    if (wsid <= 0 || wsid >= MAX_WS)
        return;
    if (!g_ws[wsid].name[0])
        snprintf(g_ws[wsid].name, CORE_WS_NAME_LEN, "%d", wsid);
}

static void update_workspace_names(void) {
    yyjson_doc *doc = desperateOverview_read_json_from_cmd("hyprctl -j workspaces 2>/dev/null");
    if (!doc)
        return;

    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!yyjson_is_arr(root)) {
        yyjson_doc_free(doc);
        return;
    }

    yyjson_val *entry;
    size_t idx, max;
    yyjson_arr_foreach(root, idx, max, entry) {
        int id = desperateOverview_json_get_int(yyjson_obj_get(entry, "id"), -1);
        if (id <= 0 || id >= MAX_WS)
            continue;
        yyjson_val *name_val = yyjson_obj_get(entry, "name");
        const char *name = (name_val && yyjson_is_str(name_val)) ? yyjson_get_str(name_val) : NULL;
        if (name && *name)
            snprintf(g_ws[id].name, CORE_WS_NAME_LEN, "%s", name);
        else
            snprintf(g_ws[id].name, CORE_WS_NAME_LEN, "%d", id);
    }

    yyjson_doc_free(doc);
    ensure_workspace_name(g_active_ws);
}

static void apply_monitor_entry(yyjson_val *entry) {
    int w = desperateOverview_json_get_int(yyjson_obj_get(entry, "width"),  g_mon_w);
    int h = desperateOverview_json_get_int(yyjson_obj_get(entry, "height"), g_mon_h);
    if (w <= 0 || h <= 0)
        return;
    g_mon_id        = desperateOverview_json_get_int(yyjson_obj_get(entry, "id"),        g_mon_id);
    g_mon_w         = w;
    g_mon_h         = h;
    g_mon_x         = desperateOverview_json_get_int(yyjson_obj_get(entry, "x"),         g_mon_x);
    g_mon_y         = desperateOverview_json_get_int(yyjson_obj_get(entry, "y"),         g_mon_y);
    g_mon_transform = desperateOverview_json_get_int(yyjson_obj_get(entry, "transform"), 0);
    yyjson_val *name_v = yyjson_obj_get(entry, "name");
    const char *n = (name_v && yyjson_is_str(name_v)) ? yyjson_get_str(name_v) : NULL;
    if (n)
        g_strlcpy(g_mon_name, n, sizeof(g_mon_name));
}

/* Remember every output, not just the one the grid is shown on, so the UI
 * can put a single-workspace panel on the others. */
static void record_all_monitors(yyjson_val *root) {
    g_monitor_count = 0;
    yyjson_val *entry;
    size_t idx, max;
    yyjson_arr_foreach(root, idx, max, entry) {
        if (g_monitor_count >= MAX_MONITORS)
            break;
        int w = desperateOverview_json_get_int(yyjson_obj_get(entry, "width"),  0);
        int h = desperateOverview_json_get_int(yyjson_obj_get(entry, "height"), 0);
        if (w <= 0 || h <= 0)
            continue;
        if (desperateOverview_json_is_true(yyjson_obj_get(entry, "disabled")))
            continue;
        CoreMonitor *m = &g_monitors[g_monitor_count];
        memset(m, 0, sizeof(*m));
        m->id        = desperateOverview_json_get_int(yyjson_obj_get(entry, "id"), -1);
        m->width     = w;
        m->height    = h;
        m->x         = desperateOverview_json_get_int(yyjson_obj_get(entry, "x"), 0);
        m->y         = desperateOverview_json_get_int(yyjson_obj_get(entry, "y"), 0);
        m->transform = desperateOverview_json_get_int(yyjson_obj_get(entry, "transform"), 0);
        m->focused   = desperateOverview_json_is_true(yyjson_obj_get(entry, "focused"));
        yyjson_val *aws = yyjson_obj_get(entry, "activeWorkspace");
        m->active_workspace = desperateOverview_json_get_int(aws ? yyjson_obj_get(aws, "id") : NULL, -1);
        yyjson_val *name_v = yyjson_obj_get(entry, "name");
        if (name_v && yyjson_is_str(name_v))
            g_strlcpy(m->name, yyjson_get_str(name_v), sizeof(m->name));
        g_monitor_count++;
    }
}

/* True if `wsid` is the workspace currently shown on some output. */
static bool workspace_is_visible_on_any_monitor(int wsid) {
    for (int i = 0; i < g_monitor_count; ++i) {
        if (g_monitors[i].active_workspace == wsid)
            return true;
    }
    return false;
}

static void update_monitor_geometry_from_doc(yyjson_doc *doc, int cursor_x, int cursor_y) {
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!yyjson_is_arr(root))
        return;

    record_all_monitors(root);

    CoreMonitorTargetMode mode;
    char target_name[64];
    snapshot_monitor_target(&mode, target_name, sizeof(target_name));

    yyjson_val *entry;
    size_t idx, max;
    bool found = false;

    /* Named-output mode: match the exact monitor name first. */
    if (mode == CORE_MONITOR_TARGET_NAMED && target_name[0]) {
        yyjson_arr_foreach(root, idx, max, entry) {
            yyjson_val *name_v = yyjson_obj_get(entry, "name");
            const char *n = (name_v && yyjson_is_str(name_v)) ? yyjson_get_str(name_v) : NULL;
            if (!n || strcmp(n, target_name) != 0)
                continue;
            int w = desperateOverview_json_get_int(yyjson_obj_get(entry, "width"),  0);
            int h = desperateOverview_json_get_int(yyjson_obj_get(entry, "height"), 0);
            if (w <= 0 || h <= 0)
                continue;
            apply_monitor_entry(entry);
            found = true;
            break;
        }
    }

    /* Cursor mode: prefer the monitor that contains the cursor. */
    if (!found && mode == CORE_MONITOR_TARGET_CURSOR && cursor_x >= 0 && cursor_y >= 0) {
        yyjson_arr_foreach(root, idx, max, entry) {
            int x  = desperateOverview_json_get_int(yyjson_obj_get(entry, "x"),  -1);
            int y  = desperateOverview_json_get_int(yyjson_obj_get(entry, "y"),  -1);
            int w  = desperateOverview_json_get_int(yyjson_obj_get(entry, "width"),  0);
            int h  = desperateOverview_json_get_int(yyjson_obj_get(entry, "height"), 0);
            int tr = desperateOverview_json_get_int(yyjson_obj_get(entry, "transform"), 0);
            if (w <= 0 || h <= 0 || x < 0 || y < 0)
                continue;
            /* width/height in JSON are physical; swap for odd transforms. */
            int eff_w = (tr % 2 == 0) ? w : h;
            int eff_h = (tr % 2 == 0) ? h : w;
            if (cursor_x >= x && cursor_x < x + eff_w &&
                cursor_y >= y && cursor_y < y + eff_h) {
                apply_monitor_entry(entry);
                found = true;
                break;
            }
        }
    }

    /* Universal fallback: the focused monitor. */
    if (!found) {
        yyjson_arr_foreach(root, idx, max, entry) {
            if (!desperateOverview_json_is_true(yyjson_obj_get(entry, "focused")))
                continue;
            int w = desperateOverview_json_get_int(yyjson_obj_get(entry, "width"),  0);
            int h = desperateOverview_json_get_int(yyjson_obj_get(entry, "height"), 0);
            if (w > 0 && h > 0) {
                apply_monitor_entry(entry);
                found = true;
                break;
            }
        }
    }

    if (!found)
        g_warning("desperateOverview: could not select a monitor");
}

static void update_monitor_geometry(int cursor_x, int cursor_y) {
    yyjson_doc *doc = desperateOverview_read_json_from_cmd("hyprctl -j monitors 2>/dev/null");
    if (!doc)
        return;
    update_monitor_geometry_from_doc(doc, cursor_x, cursor_y);
    yyjson_doc_free(doc);
}

static void update_active_workspace_from_doc(yyjson_doc *doc) {
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!yyjson_is_obj(root))
        return;

    int id = desperateOverview_json_get_int(yyjson_obj_get(root, "id"), -1);
    if (id >= 1 && id < MAX_WS)
        g_active_ws = id;
}

static void update_active_workspace(void) {
    yyjson_doc *doc = desperateOverview_read_json_from_cmd("hyprctl -j activeworkspace 2>/dev/null");
    if (!doc)
        return;
    update_active_workspace_from_doc(doc);
    yyjson_doc_free(doc);
}

static void update_workspace_windows_from_doc(yyjson_doc *doc) {
    clear_all_windows();

    int used_ws[MAX_WS] = {0};
    WindowInfo *capture_targets[MAX_WS * MAX_WINS_PER_WS];
    int capture_count = 0;
    bool need_workspace_names = false;

    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!yyjson_is_arr(root)) {
        return;
    }

    yyjson_val *entry;
    size_t idx, max;
    yyjson_arr_foreach(root, idx, max, entry) {
        if (!desperateOverview_json_is_true(yyjson_obj_get(entry, "mapped")))
            continue;
        if (desperateOverview_json_is_true(yyjson_obj_get(entry, "hidden")))
            continue;

        yyjson_val *ws_obj = yyjson_obj_get(entry, "workspace");
        int wsid = desperateOverview_json_get_int(ws_obj ? yyjson_obj_get(ws_obj, "id") : NULL, -1);
        if (wsid <= 0 || wsid >= MAX_WS)
            continue;

        /* Windows on the grid's monitor, plus whatever another monitor is
         * currently showing (for the secondary-monitor panels). */
        int mon = desperateOverview_json_get_int(yyjson_obj_get(entry, "monitor"), -1);
        if (mon != g_mon_id && !workspace_is_visible_on_any_monitor(wsid))
            continue;

        WorkspaceWindows *W = &g_ws[wsid];
        if (W->count >= MAX_WINS_PER_WS)
            continue;
        W->mon_id = mon;

        if (ws_obj) {
            yyjson_val *ws_name_val = yyjson_obj_get(ws_obj, "name");
            const char *ws_name = (ws_name_val && yyjson_is_str(ws_name_val)) ? yyjson_get_str(ws_name_val) : NULL;
            if (ws_name && *ws_name)
                g_strlcpy(W->name, ws_name, CORE_WS_NAME_LEN);
            else if (!W->name[0])
                need_workspace_names = true;
        } else if (!W->name[0]) {
            need_workspace_names = true;
        }

        yyjson_val *addr_val = yyjson_obj_get(entry, "address");
        const char *addr_raw = (addr_val && yyjson_is_str(addr_val)) ? yyjson_get_str(addr_val) : NULL;
        if (!addr_raw || !*addr_raw)
            continue;

        WindowInfo *win = &W->wins[W->count];
        snprintf(win->addr, sizeof(win->addr), "%s", addr_raw);
        desperateOverview_core_sanitize_addr(win->addr);
        if (win->addr[0] == '\0' || strcmp(win->addr, "0x0") == 0)
            continue;

        if (!desperateOverview_json_get_vec2(yyjson_obj_get(entry, "at"), &win->x, &win->y))
            continue;
        if (!desperateOverview_json_get_vec2(yyjson_obj_get(entry, "size"), &win->w, &win->h))
            continue;

        win->class_name = desperateOverview_json_dup_str(yyjson_obj_get(entry, "class"));
        win->initial_class = desperateOverview_json_dup_str(yyjson_obj_get(entry, "initialClass"));
        win->title = desperateOverview_json_dup_str(yyjson_obj_get(entry, "title"));
        win->thumb_b64 = NULL;

        if (capture_count < (int)(MAX_WS * MAX_WINS_PER_WS))
            capture_targets[capture_count++] = win;

        W->count++;
        used_ws[wsid] = 1;
    }

    if (g_capture_enabled && capture_count > 0)
        capture_thumbnails_parallel(capture_targets, capture_count);

    if (g_active_ws > 0 && g_active_ws < MAX_WS)
        used_ws[g_active_ws] = 1;

    if (!g_ws[g_active_ws].name[0])
        need_workspace_names = true;
    if (need_workspace_names)
        update_workspace_names();

    g_active_count = 0;
    for (int wsid = 1; wsid < MAX_WS; ++wsid) {
        if (!used_ws[wsid])
            continue;

        if (wsid != g_active_ws) {
            WorkspaceWindows *W = &g_ws[wsid];
            if (!W || W->count <= 0)
                continue;
        }

        ensure_workspace_name(wsid);
        g_active_list[g_active_count++] = wsid;
    }

    if (g_active_ws > 0 && g_active_ws < MAX_WS) {
        bool present = false;
        for (int i = 0; i < g_active_count; ++i) {
            if (g_active_list[i] == g_active_ws) {
                present = true;
                break;
            }
        }
        if (!present) {
            ensure_workspace_name(g_active_ws);
            g_active_list[g_active_count++] = g_active_ws;
        }
    } else if (g_active_count == 0) {
        ensure_workspace_name(1);
        g_active_list[0] = 1;
        g_active_count = 1;
    }
}

static void update_workspace_windows(void) {
    yyjson_doc *doc = desperateOverview_read_json_from_cmd("hyprctl -j clients 2>/dev/null");
    if (!doc)
        return;
    update_workspace_windows_from_doc(doc);
    yyjson_doc_free(doc);
}

void desperateOverview_core_state_refresh_monitor_geometry(void) {
    HyprctlFetchTask monitor_task = { .command = "hyprctl -j monitors 2>/dev/null",  .doc = NULL, .started = false };
    HyprctlFetchTask cursor_task  = { .command = "hyprctl -j cursorpos 2>/dev/null", .doc = NULL, .started = false };
    pthread_t monitor_thread, cursor_thread;

    if (pthread_create(&monitor_thread, NULL, hyprctl_fetch_thread, &monitor_task) == 0) monitor_task.started = true;
    if (pthread_create(&cursor_thread,  NULL, hyprctl_fetch_thread, &cursor_task)  == 0) cursor_task.started  = true;
    if (monitor_task.started) pthread_join(monitor_thread, NULL);
    if (cursor_task.started)  pthread_join(cursor_thread,  NULL);

    int cursor_x = -1, cursor_y = -1;
    if (cursor_task.doc) {
        yyjson_val *root = yyjson_doc_get_root(cursor_task.doc);
        if (yyjson_is_obj(root)) {
            cursor_x = desperateOverview_json_get_int(yyjson_obj_get(root, "x"), -1);
            cursor_y = desperateOverview_json_get_int(yyjson_obj_get(root, "y"), -1);
        }
        yyjson_doc_free(cursor_task.doc);
    }

    pthread_mutex_lock(&g_state_lock);
    if (monitor_task.doc)
        update_monitor_geometry_from_doc(monitor_task.doc, cursor_x, cursor_y);
    else
        update_monitor_geometry(cursor_x, cursor_y);
    if (monitor_task.doc) yyjson_doc_free(monitor_task.doc);
    pthread_mutex_unlock(&g_state_lock);
}

void desperateOverview_core_state_refresh_full(void) {
    pthread_mutex_lock(&g_state_lock);
    HyprctlFetchTask monitor_task   = { .command = "hyprctl -j monitors 2>/dev/null",      .doc = NULL, .started = false };
    HyprctlFetchTask workspace_task = { .command = "hyprctl -j activeworkspace 2>/dev/null",.doc = NULL, .started = false };
    HyprctlFetchTask clients_task   = { .command = "hyprctl -j clients 2>/dev/null",        .doc = NULL, .started = false };
    HyprctlFetchTask cursor_task    = { .command = "hyprctl -j cursorpos 2>/dev/null",      .doc = NULL, .started = false };

    pthread_t monitor_thread, workspace_thread, clients_thread, cursor_thread;

    if (pthread_create(&monitor_thread,   NULL, hyprctl_fetch_thread, &monitor_task)   == 0) monitor_task.started   = true;
    if (pthread_create(&workspace_thread, NULL, hyprctl_fetch_thread, &workspace_task) == 0) workspace_task.started = true;
    if (pthread_create(&clients_thread,   NULL, hyprctl_fetch_thread, &clients_task)   == 0) clients_task.started   = true;
    if (pthread_create(&cursor_thread,    NULL, hyprctl_fetch_thread, &cursor_task)    == 0) cursor_task.started    = true;

    if (workspace_task.started) pthread_join(workspace_thread, NULL);
    if (monitor_task.started)   pthread_join(monitor_thread,   NULL);
    if (clients_task.started)   pthread_join(clients_thread,   NULL);
    if (cursor_task.started)    pthread_join(cursor_thread,    NULL);

    /* Parse cursor position; use -1 sentinels to indicate unavailable. */
    int cursor_x = -1, cursor_y = -1;
    if (cursor_task.doc) {
        yyjson_val *root = yyjson_doc_get_root(cursor_task.doc);
        if (yyjson_is_obj(root)) {
            cursor_x = desperateOverview_json_get_int(yyjson_obj_get(root, "x"), -1);
            cursor_y = desperateOverview_json_get_int(yyjson_obj_get(root, "y"), -1);
        }
        yyjson_doc_free(cursor_task.doc);
    }

    if (workspace_task.doc)
        update_active_workspace_from_doc(workspace_task.doc);
    else
        update_active_workspace();

    if (monitor_task.doc)
        update_monitor_geometry_from_doc(monitor_task.doc, cursor_x, cursor_y);
    else
        update_monitor_geometry(cursor_x, cursor_y);

    if (clients_task.doc)
        update_workspace_windows_from_doc(clients_task.doc);
    else
        update_workspace_windows();

    if (workspace_task.doc) yyjson_doc_free(workspace_task.doc);
    if (monitor_task.doc)   yyjson_doc_free(monitor_task.doc);
    if (clients_task.doc)   yyjson_doc_free(clients_task.doc);

    g_state_dirty = !g_capture_enabled;
    pthread_mutex_unlock(&g_state_lock);
}

void desperateOverview_core_state_init(void) {
    pthread_mutex_lock(&g_state_lock);
    clear_all_windows();
    pthread_mutex_unlock(&g_state_lock);
}

void desperateOverview_core_state_shutdown(void) {
    pthread_mutex_lock(&g_state_lock);
    clear_all_windows();
    pthread_mutex_unlock(&g_state_lock);
}

static void copy_window_to_core(const WindowInfo *src, CoreWindow *dst) {
    dst->x = src->x;
    dst->y = src->y;
    dst->w = src->w;
    dst->h = src->h;
    strncpy(dst->addr, src->addr, sizeof(dst->addr));
    dst->addr[sizeof(dst->addr) - 1] = '\0';
    dst->thumb_b64 = src->thumb_b64 ? strdup(src->thumb_b64) : NULL;
    dst->class_name = src->class_name ? strdup(src->class_name) : NULL;
    dst->initial_class = src->initial_class ? strdup(src->initial_class) : NULL;
    dst->title = src->title ? strdup(src->title) : NULL;
}

void desperateOverview_core_copy_state(CoreState *out_state) {
    if (!out_state)
        return;

    desperateOverview_core_free_state(out_state);
    memset(out_state, 0, sizeof(*out_state));

    pthread_mutex_lock(&g_state_lock);

    out_state->mon_id = g_mon_id;
    out_state->mon_width = g_mon_w;
    out_state->mon_height = g_mon_h;
    out_state->mon_off_x = g_mon_x;
    out_state->mon_off_y = g_mon_y;
    out_state->mon_transform = g_mon_transform;
    g_strlcpy(out_state->mon_name, g_mon_name, sizeof(out_state->mon_name));
    out_state->active_workspace = g_active_ws;
    out_state->active_count = g_active_count;
    memcpy(out_state->active_list, g_active_list, sizeof(g_active_list));

    for (int wsid = 0; wsid < MAX_WS; ++wsid) {
        CoreWorkspace *dst_ws = &out_state->workspaces[wsid];
        WorkspaceWindows *src_ws = &g_ws[wsid];
        dst_ws->count = src_ws->count;
        dst_ws->mon_id = src_ws->mon_id;
        g_strlcpy(dst_ws->name, src_ws->name, CORE_WS_NAME_LEN);
        for (int j = 0; j < src_ws->count; ++j)
            copy_window_to_core(&src_ws->wins[j], &dst_ws->wins[j]);
    }

    out_state->monitor_count = g_monitor_count;
    memcpy(out_state->monitors, g_monitors, sizeof(g_monitors));

    pthread_mutex_unlock(&g_state_lock);
}

void desperateOverview_core_free_state(CoreState *state) {
    if (!state)
        return;
    for (int wsid = 0; wsid < MAX_WS; ++wsid) {
        CoreWorkspace *ws = &state->workspaces[wsid];
        for (int j = 0; j < ws->count; ++j) {
            free(ws->wins[j].thumb_b64);
            ws->wins[j].thumb_b64 = NULL;
            free(ws->wins[j].class_name);
            ws->wins[j].class_name = NULL;
            free(ws->wins[j].initial_class);
            ws->wins[j].initial_class = NULL;
            free(ws->wins[j].title);
            ws->wins[j].title = NULL;
        }
        ws->count = 0;
    }
}

void desperateOverview_core_set_thumbnail_capture_enabled(bool enabled) {
    pthread_mutex_lock(&g_state_lock);
    g_capture_enabled = enabled;
    if (!enabled)
        g_state_dirty = true;
    pthread_mutex_unlock(&g_state_lock);
}

bool desperateOverview_core_state_needs_refresh(void) {
    pthread_mutex_lock(&g_state_lock);
    bool dirty = g_state_dirty;
    pthread_mutex_unlock(&g_state_lock);
    return dirty;
}

