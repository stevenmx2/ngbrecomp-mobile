/*
 * Touch controls (Android): an Xbox 360 pad laid over the screen -- the two sticks, the d-pad, A B X Y in their
 * colours, the bumpers and triggers, Back and Start and the stick clicks -- read from the screen's touches and
 * merged into the pad state the keyboard gives (src/keyboard.c, xbox_keyboard_map), which the game reads while
 * no controller is connected. With a controller connected the virtual buttons stay hidden; the UI-only gear
 * remains available to open the editor.
 *
 * The picture is made here, at half the window's size, premultiplied BGRA, again whenever something on it
 * changes; the presenter blends it over each frame (xboxrecomp's present_sdl.c, nv2a_overlay_picture). The
 * face buttons, shoulders, system buttons, sticks and d-pad use the user-supplied control artwork embedded
 * from assets/touch; original Xbox prompts remain for controls without an equivalent in that pack.
 * Controls are drawn translucent at rest and become fully visible while held. Input mappings are unchanged.
 *
 * Places are in screen heights from the left or right edge (a tall screen keeps its controls in the corners;
 * a less wide one draws the d-pad and right stick in towards the middle).
 *
 * Threads: the touches arrive on Android's UI thread (SDL's event watch, run as they are sent); the pad state
 * is read wherever the input is polled; the picture is made by whichever thread presents (the PFIFO thread or
 * the renderer's), one at a time under the presenter's lock. s_lock keeps the state short-held: the picture is
 * drawn from a copy, outside it.
 * NGB_TOUCH_LOG=1 logs each control a finger lands on.
 */
#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <SDL.h>
#include "port.h"
#include "platform/xbox_winnt.h"
#include "input/xinput_xbox.h"
#include "game_prompts.h"

int xbox_InputControllerPresent(void);
void xbox_InputTouchUsed(void);   /* xboxrecomp input/xinput_device.c */
unsigned char *stbi_load_from_memory(const unsigned char *buf, int len, int *x, int *y, int *comp, int req);
void stbi_image_free(void *p);
extern const struct { const char *name; const unsigned char *data; const unsigned int *len; } ngb_touch_pngs[];
extern const int ngb_touch_png_count;   /* (CMakeLists.txt: the embedded pictures by file name) */

enum Kind { BUTTON, STICK, DPAD };
enum Id { LSTICK, RSTICK, DPAD_ID, BA, BB, BX, BY, LB, RB, LT, RT, BACK, START, LS, RS, GEAR, NCTRL };

typedef struct {
    enum Kind kind;
    int right;           /* x measured from the right edge */
    float x, y, r;       /* centre and radius, in screen heights */
    const char *name;    /* (the log's) */
    const char *sprite;  /* the button's picture, looked up by embedded PNG filename */
} Ctrl;

static const Ctrl s_game_defaults[NCTRL] = {
    [LSTICK]  = { STICK,  0, 0.30f, 0.70f, 0.17f,  "left stick", "analog_base" },
    [RSTICK]  = { STICK,  1, 0.72f, 0.66f, 0.12f,  "right stick", "analog_base" },   /* (above the game's
                                                       prompts, at the picture's lower right) */
    [DPAD_ID] = { DPAD,   0, 0.74f, 0.84f, 0.12f,  "d-pad", "dpad_4way" },
    [BA]      = { BUTTON, 1, 0.28f, 0.70f, 0.07f,  "A", "action_run_or_evade" },
    [BB]      = { BUTTON, 1, 0.16f, 0.58f, 0.07f,  "B", "action_shuriken" },
    [BX]      = { BUTTON, 1, 0.40f, 0.58f, 0.07f,  "X", "action_sword" },
    [BY]      = { BUTTON, 1, 0.28f, 0.46f, 0.07f,  "Y", "action_ninja_silhouette" },
    [LB]      = { BUTTON, 0, 0.30f, 0.28f, 0.075f, "LB", "shoulder_LB" },
    [RB]      = { BUTTON, 1, 0.30f, 0.28f, 0.075f, "RB", "shoulder_RB" },
    [LT]      = { BUTTON, 0, 0.13f, 0.14f, 0.085f, "LT", "shoulder_LT" },
    [RT]      = { BUTTON, 1, 0.13f, 0.14f, 0.085f, "RT", "shoulder_RT" },
    [BACK]    = { BUTTON, 0, 0.09f, 0.37f, 0.06f,  "BACK", "system_back" },
    [START]   = { BUTTON, 1, 0.09f, 0.37f, 0.06f,  "START", "system_start" },
    [LS]      = { BUTTON, 0, 0.09f, 0.90f, 0.055f, "L3", "shoulder_L" },
    [RS]      = { BUTTON, 1, 0.09f, 0.90f, 0.055f, "R3", "shoulder_R" },
    [GEAR]    = { BUTTON, 0, 0.50f, 0.09f, 0.055f, "gear", "gear_192" },
};

/* MENU: the original 1.0.4 classic layout.  Edge 2 means an offset from the
 * screen centre, keeping Back and Start as two independent controls. */
static const Ctrl s_menu_defaults[NCTRL] = {
    [LSTICK]  = { STICK,  0, 0.34f, 0.70f, 0.17f, "left stick", "pad" },
    [RSTICK]  = { STICK,  1, 0.72f, 0.66f, 0.12f, "right stick", "pad" },
    [DPAD_ID] = { DPAD,   0, 0.74f, 0.84f, 0.12f, "d-pad", "dpad" },
    [BA]      = { BUTTON, 1, 0.28f, 0.78f, 0.075f, "A", "button_a" },
    [BB]      = { BUTTON, 1, 0.16f, 0.66f, 0.07f, "B", "button_b" },
    [BX]      = { BUTTON, 1, 0.40f, 0.66f, 0.075f, "X", "button_x" },
    [BY]      = { BUTTON, 1, 0.28f, 0.54f, 0.075f, "Y", "button_y" },
    [LB]      = { BUTTON, 0, 0.33f, 0.30f, 0.05f, "LB", "button_black" },
    [RB]      = { BUTTON, 1, 0.30f, 0.28f, 0.05f, "RB", "button_white" },
    [LT]      = { BUTTON, 0, 0.19f, 0.15f, 0.10f, "LT", "trigger_l" },
    [RT]      = { BUTTON, 1, 0.13f, 0.14f, 0.085f, "RT", "trigger_r" },
    [BACK]    = { BUTTON, 2, -0.085f, 0.89f, 0.055f, "BACK", "back" },
    [START]   = { BUTTON, 2,  0.085f, 0.89f, 0.055f, "START", "start" },
    [LS]      = { BUTTON, 0, 0.09f, 0.90f, 0.04f, "LS", "click_l" },
    [RS]      = { BUTTON, 1, 0.09f, 0.30f, 0.045f, "RS", "click_r" },
    [GEAR]    = { BUTTON, 0, 0.50f, 0.09f, 0.055f, "gear", "classic_handle" },
};
static Ctrl s_game_ctrl[NCTRL], s_menu_ctrl[NCTRL];
static bool s_layout_custom[2][NCTRL];
static float s_opacity[2][NCTRL];
static bool s_visible[2][NCTRL];
static bool s_editor_collapsed, s_grid_enabled = true, s_snap_enabled = true;
static int s_grid_size = 1; /* 0=small, 1=medium, 2=large */
static pthread_once_t s_layout_once = PTHREAD_ONCE_INIT;
static void layout_init(void);
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static float s_aspect = 16.0f / 9;            /* the window's width over its height */
static uint32_t s_last_win_w, s_last_win_h;
static bool s_down[NCTRL];
static float s_stick[2][2];                   /* each stick's knob, -1..1 (y down) */
static int s_dpad;                            /* XBOX_GAMEPAD_DPAD_* bits */
static unsigned s_serial = 1;                 /* +1 each change of what the picture shows */
static int s_overlay_controller = -1;          /* renderer thread: redraw when gear-only mode changes */
static bool s_layout_menu = true, s_layout_ready;
static bool s_cut;   /* a cutscene or movie: only Start is shown (GAMEPLAY profile) */
static bool s_layout_transition;
static int s_layout_from = 1;
static uint64_t s_layout_transition_ms;
static bool s_edit_mode, s_edit_startup_request, s_edit_gesture_fired;
static int s_edit_profile = -1, s_edit_selected = -1;
static bool s_edit_group_mode;
static bool s_editor_settings_open;
static unsigned s_layout_revision[2] = { 1, 1 };
static unsigned s_edit_content_revision = 1;
static Ctrl s_edit_backup[2][NCTRL];
static float s_edit_backup_opacity[2][NCTRL];
static bool s_edit_backup_custom[2][NCTRL], s_edit_backup_visible[2][NCTRL];
static bool s_edit_backup_collapsed, s_edit_backup_grid, s_edit_backup_snap;
static int s_edit_backup_grid_size;
static Ctrl s_edit_anchor[NCTRL];
static bool s_edit_anchor_custom[NCTRL];
static float s_edit_start_x, s_edit_start_y, s_edit_start_distance;
static int s_edit_pinch_finger[2] = { -1, -1 };
static bool s_edit_pinch_active;
static float s_edit_pinch_distance;
static int s_edit_value_kind;
static uint64_t s_edit_value_until;
static int s_repeat_action = -1;
static uint64_t s_repeat_next_ms;
static unsigned s_repeat_count;
static bool s_reset_confirm;
static uint64_t s_edit_gesture_since;
static struct { SDL_FingerID id; float x, y; bool used; } s_edit_gesture[2];

static const Ctrl *ctrls_for(int menu)
{
    pthread_once(&s_layout_once, layout_init);
    return menu ? s_menu_ctrl : s_game_ctrl;
}

static int forced_layout(void)
{
    static int force = -2;
    if (force == -2) {
        const char *v = getenv("NGB_TOUCH_LAYOUT");
        force = v && !strcmp(v, "menu") ? 1 : v && (!strcmp(v, "gameplay") || !strcmp(v, "game")) ? 0 : -1;
    }
    return force;
}

static bool animations_enabled(void)
{
    static int enabled = -1;
    if (enabled < 0) {
        const char *v = getenv("NGB_TOUCH_ANIMATIONS");
        enabled = !(v && (!strcmp(v, "0") || !strcmp(v, "off")));
    }
    return enabled != 0;
}

static uint64_t touch_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

#define FADE_MS 180   /* the light fade-in of a profile's art when the controls change (MENU <-> GAMEPLAY) */
static float transition_progress(uint64_t now)
{
    if (!s_layout_transition)
        return 1.0f;
    float t = (float)(now - s_layout_transition_ms) / (float)FADE_MS;
    if (t >= 1.0f)
        return 1.0f;
    if (t < 0.0f)
        t = 0.0f;
    return t * t * (3.0f - 2.0f * t);   /* smoothstep, approximately ease-in-out */
}

#define MAX_FINGERS 10
static struct {
    SDL_FingerID id;
    int ctrl;
    int ui_action;
    bool used, editing, resizing;
    float x, y;
    uint64_t pressed_ms;
} s_finger[MAX_FINGERS];

static void layout_file_path(char *out, size_t n, int make_dir)
{
    char dir[1024];
    ngb_config_dir(dir, sizeof dir, make_dir);
    snprintf(out, n, "%s/touch-layout.ini", dir);
}

static void layout_init(void)
{
    memcpy(s_game_ctrl, s_game_defaults, sizeof s_game_ctrl);
    memcpy(s_menu_ctrl, s_menu_defaults, sizeof s_menu_ctrl);
    for (int p = 0; p < 2; p++)
        for (int i = 0; i < NCTRL; i++) {
            s_opacity[p][i] = 1.0f;
            s_visible[p][i] = true;
        }
    s_opacity[0][GEAR] = s_opacity[1][GEAR] = 0.25f;
    char path[1200], line[256];
    layout_file_path(path, sizeof path, 0);
    FILE *f = fopen(path, "r");
    if (f) {
        bool layout_v8 = false;
        while (fgets(line, sizeof line, f)) {
            if (!strncmp(line, "# NGB virtual controls layout, version 8", 40))
                layout_v8 = true;
            if (!strncmp(line, "pref ", 5)) {
                int collapsed, grid, snap, grid_size;
                if (sscanf(line + 5, "%d %d %d %d", &collapsed, &grid, &snap, &grid_size) == 4) {
                    s_editor_collapsed = collapsed != 0;
                    s_grid_enabled = grid != 0;
                    s_snap_enabled = snap != 0;
                    s_grid_size = grid_size < 0 ? 0 : grid_size > 2 ? 2 : grid_size;
                }
                continue;
            }
            int profile, id, custom, fields;
            float x, y, r, opacity = 1.0f;
            int visible = 1;
            if (line[0] == '#')
                continue;
            fields = sscanf(line, "%d %d %f %f %f %d %f %d", &profile, &id, &x, &y, &r, &custom, &opacity, &visible);
            if (fields < 6 ||
                profile < 0 || profile > 1 || id < 0 || id >= NCTRL || !isfinite(x) || !isfinite(y) || !isfinite(r) ||
                x < 0.02f || x > 3.0f || y < 0.02f || y > 0.98f || r < 0.025f || r > 0.40f ||
                (custom != 0 && custom != 1) || !isfinite(opacity) || opacity < 0.10f || opacity > 1.0f ||
                (visible != 0 && visible != 1))
                continue;
            /* Older overlays used incompatible coordinates/IDs and must never
             * override the official MENU or VER40 GAMEPLAY defaults. */
            if (!layout_v8)
                continue;
            Ctrl *c = profile ? &s_menu_ctrl[id] : &s_game_ctrl[id];
            c->x = x; c->y = y; c->r = r;
            s_layout_custom[profile][id] = custom != 0;
            s_opacity[profile][id] = fields >= 7 ? opacity : 1.0f;
            s_visible[profile][id] = fields >= 8 ? visible != 0 : true;
        }
        fclose(f);
    }
    const char *edit = getenv("NGB_TOUCH_EDIT");
    s_edit_startup_request = edit && !strcmp(edit, "1");
}

static void save_control_layouts(void)
{
    pthread_once(&s_layout_once, layout_init);
    Ctrl game[NCTRL], menu[NCTRL];
    bool game_custom[NCTRL], menu_custom[NCTRL];
    float game_opacity[NCTRL], menu_opacity[NCTRL];
    bool game_visible[NCTRL], menu_visible[NCTRL];
    bool collapsed, grid, snap;
    int grid_size;
    pthread_mutex_lock(&s_lock);
    memcpy(game, s_game_ctrl, sizeof game); memcpy(menu, s_menu_ctrl, sizeof menu);
    memcpy(game_custom, s_layout_custom[0], sizeof game_custom);
    memcpy(menu_custom, s_layout_custom[1], sizeof menu_custom);
    memcpy(game_opacity, s_opacity[0], sizeof game_opacity);
    memcpy(menu_opacity, s_opacity[1], sizeof menu_opacity);
    memcpy(game_visible, s_visible[0], sizeof game_visible);
    memcpy(menu_visible, s_visible[1], sizeof menu_visible);
    collapsed = s_editor_collapsed; grid = s_grid_enabled; snap = s_snap_enabled; grid_size = s_grid_size;
    pthread_mutex_unlock(&s_lock);
    char path[1200], tmp[1280];
    layout_file_path(path, sizeof path, 1);
    snprintf(tmp, sizeof tmp, "%s.tmp.%ld", path, (long)getpid());
    FILE *f = fopen(tmp, "w");
    if (!f)
        return;
    fprintf(f, "# NGB virtual controls layout, version 8; profile 0=gameplay, 1=menu\n");
    fprintf(f, "pref %d %d %d %d\n", collapsed ? 1 : 0, grid ? 1 : 0, snap ? 1 : 0, grid_size);
    for (int profile = 0; profile < 2; profile++) {
        const Ctrl *list = profile ? menu : game;
        const bool *custom = profile ? menu_custom : game_custom;
        const float *opacity = profile ? menu_opacity : game_opacity;
        const bool *visible = profile ? menu_visible : game_visible;
        for (int i = 0; i < NCTRL; i++)
            fprintf(f, "%d %d %.6f %.6f %.6f %d %.4f %d\n", profile, i, list[i].x, list[i].y, list[i].r,
                    custom[i] ? 1 : 0, opacity[i], visible[i] ? 1 : 0);
    }
    int ok = fflush(f) == 0 && fsync(fileno(f)) == 0;
    if (fclose(f) != 0)
        ok = 0;
    if (!ok || rename(tmp, path) != 0)
        unlink(tmp);
}

static float centre_x_at(const Ctrl *c, float aspect, int menu, int id, bool custom)
{
    float x = c->x;
    if (!custom && id == GEAR) {
        x = aspect * 0.5f;
    } else if (!custom && (c->kind == DPAD || id == RSTICK)) {
        float most = aspect / 2 - 0.16f;
        x = x < most ? x : most;
    } else if (custom) {
        float art = c->kind == BUTTON ? 1.25f : c->kind == DPAD ? 1.1f : 1.0f;
        float half = art * c->r + 0.02f;
        float max = aspect - half;
        x = max < half ? aspect / 2 : fminf(fmaxf(x, half), max);
    }
    if (c->right == 2)
        return aspect * 0.5f + x;
    return c->right ? aspect - x : x;
}

static float centre_x(const Ctrl *c, int menu, int id)
{
    return centre_x_at(c, s_aspect, menu, id, s_layout_custom[menu][id]);
}

static void editor_control_bounds(const Ctrl *c, int id, int menu, bool custom, float aspect,
                                 float *cx, float *cy, float *hw, float *hh, bool *circle)
{
    *cx = centre_x_at(c, aspect, menu, id, custom);
    *cy = c->y;
    *circle = true;
    if (c->kind == STICK) {
        *hw = *hh = c->r * 1.70f;
    } else if (c->kind == DPAD) {
        *hw = *hh = c->r * (menu ? 1.40f : 1.10f);
        *circle = false;
    } else if (id == LB || id == RB || id == LT || id == RT) {
        *hw = c->r * 1.55f; *hh = c->r * 1.15f; *circle = false;
    } else {
        *hw = *hh = c->r * (id == GEAR ? 1.25f : 1.35f);
    }
}

/* The control under (x, y) (screen heights), the sticks and pad found from a little way off */
static int hit(float x, float y, bool buttons_only)
{
    const int menu = s_edit_mode ? s_edit_profile : s_layout_menu;
    const Ctrl *list = ctrls_for(menu);
    int best = -1;
    float best_d = 1e9f;
    for (int i = 0; i < NCTRL; i++) {
        const Ctrl *c = &list[i];
        if ((!s_edit_mode && (!s_visible[menu][i] || i == GEAR || (s_cut && !menu && i != START))) ||
            (s_edit_mode && c->r <= 0))
            continue;
        if (c->r <= 0)
            continue;
        if (buttons_only && c->kind != BUTTON)
            continue;
        float cx, cy, hw, hh; bool circle;
        editor_control_bounds(c, i, menu, s_layout_custom[menu][i], s_aspect, &cx, &cy, &hw, &hh, &circle);
        float dx = x - cx, dy = y - cy, d;
        if (circle) {
            d = sqrtf(dx * dx + dy * dy);
            if (d > hw) continue;
            d /= hw;
        } else {
            if (fabsf(dx) > hw || fabsf(dy) > hh) continue;
            d = fmaxf(fabsf(dx) / hw, fabsf(dy) / hh);
        }
        if (d < best_d) {
            best_d = d;
            best = i;
        }
    }
    return best;
}

static void set_stick(int i, float x, float y)
{
    int menu = s_edit_mode ? s_edit_profile : s_layout_menu;
    const Ctrl *c = &ctrls_for(menu)[i];
    float dx = (x - centre_x(c, menu, i)) / c->r, dy = (y - c->y) / c->r, m = sqrtf(dx * dx + dy * dy);
    if (m > 1) {
        dx /= m;
        dy /= m;
    }
    int s = i == LSTICK ? 0 : 1;
    s_stick[s][0] = dx;
    s_stick[s][1] = dy;
}

static int dpad_dirs(float x, float y)
{
    int menu = s_edit_mode ? s_edit_profile : s_layout_menu;
    const Ctrl *c = &ctrls_for(menu)[DPAD_ID];
    float dx = x - centre_x(c, menu, DPAD_ID), dy = y - c->y;
    float dead = c->r * (menu ? 0.25f : 0.22f);
    if (dx * dx + dy * dy < dead * dead)
        return 0;
    float a = atan2f(-dy, dx) * 180.0f / (float)M_PI;   /* 0 right, 90 up */
    int d = 0;
    if (a > -67.5f && a < 67.5f) d |= XBOX_GAMEPAD_DPAD_RIGHT;
    if (a > 22.5f && a < 157.5f) d |= XBOX_GAMEPAD_DPAD_UP;
    if (a > 112.5f || a < -112.5f) d |= XBOX_GAMEPAD_DPAD_LEFT;
    if (a < -22.5f && a > -157.5f) d |= XBOX_GAMEPAD_DPAD_DOWN;
    return d;
}

static void finger_on(int ctrl, float x, float y)
{
    if (ctrl == LSTICK || ctrl == RSTICK)
        set_stick(ctrl, x, y);
    else if (ctrl == DPAD_ID)
        s_dpad = dpad_dirs(x, y);
    else
        s_down[ctrl] = true;
    if (ctrl == LSTICK || ctrl == RSTICK || ctrl == DPAD_ID)
        s_down[ctrl] = true;
}

/* What the fingers hold now, from scratch (a button let go is up unless another finger holds it) */
static void finger_off(int ctrl)
{
    for (int f = 0; f < MAX_FINGERS; f++)
        if (s_finger[f].used && s_finger[f].ctrl == ctrl)
            return;
    s_down[ctrl] = false;
    if (ctrl == LSTICK || ctrl == RSTICK)
        s_stick[ctrl == LSTICK ? 0 : 1][0] = s_stick[ctrl == LSTICK ? 0 : 1][1] = 0;
    if (ctrl == DPAD_ID)
        s_dpad = 0;
}

static float art_scale(const Ctrl *c)
{
    return c->kind == BUTTON ? 1.25f : c->kind == DPAD ? 1.1f : 1.0f;
}

static int edit_gesture_count(void)
{
    return (int)s_edit_gesture[0].used + (int)s_edit_gesture[1].used;
}

static int edit_gesture_slot(SDL_FingerID id)
{
    for (int i = 0; i < 2; i++)
        if (s_edit_gesture[i].used && s_edit_gesture[i].id == id)
            return i;
    return -1;
}

static bool edit_gesture_zone(float x, float y, float aspect)
{
    return y < 0.20f && x > aspect * 0.38f && x < aspect * 0.62f;
}

/* UI-only shortcut: a 48 dp-class hit target around a compact icon at top center. */
static bool gear_hit(float x, float y, float aspect)
{
    int p = s_layout_menu;
    if (!s_visible[p][GEAR]) return false;
    const Ctrl *c = &ctrls_for(p)[GEAR];
    float dx = x - centre_x_at(c, aspect, p, GEAR, s_layout_custom[p][GEAR]);
    float dy = y - c->y;
    float reach = fmaxf(0.070f, c->r * 1.25f);
    return dx * dx + dy * dy <= reach * reach;
}

static void clear_touch_locked(void)
{
    memset(s_finger, 0, sizeof s_finger);
    s_edit_pinch_active = false;
    s_edit_pinch_finger[0] = s_edit_pinch_finger[1] = -1;
    memset(s_down, 0, sizeof s_down);
    memset(s_stick, 0, sizeof s_stick);
    s_dpad = 0;
}

static void editor_begin_locked(int profile)
{
    profile = profile != 0;
    memcpy(s_edit_backup[0], s_game_ctrl, sizeof s_edit_backup[0]);
    memcpy(s_edit_backup[1], s_menu_ctrl, sizeof s_edit_backup[1]);
    memcpy(s_edit_backup_custom, s_layout_custom, sizeof s_edit_backup_custom);
    memcpy(s_edit_backup_opacity, s_opacity, sizeof s_edit_backup_opacity);
    memcpy(s_edit_backup_visible, s_visible, sizeof s_edit_backup_visible);
    s_edit_backup_collapsed = s_editor_collapsed;
    s_edit_backup_grid = s_grid_enabled; s_edit_backup_snap = s_snap_enabled;
    s_edit_backup_grid_size = s_grid_size;
    s_edit_profile = profile;
    s_edit_selected = -1;
    s_edit_group_mode = false;
    s_editor_settings_open = false;
    s_edit_value_kind = 0; s_edit_value_until = 0;
    s_repeat_action = -1; s_repeat_count = 0; s_reset_confirm = false;
    s_edit_mode = true;
    s_layout_transition = false;
    s_edit_content_revision++;
    clear_touch_locked();
    s_serial++;
}

static void editor_end_locked(bool save)
{
    if (!save && s_edit_profile >= 0) {
        memcpy(s_game_ctrl, s_edit_backup[0], sizeof s_game_ctrl);
        memcpy(s_menu_ctrl, s_edit_backup[1], sizeof s_menu_ctrl);
        memcpy(s_layout_custom, s_edit_backup_custom, sizeof s_layout_custom);
        memcpy(s_opacity, s_edit_backup_opacity, sizeof s_opacity);
        memcpy(s_visible, s_edit_backup_visible, sizeof s_visible);
        s_editor_collapsed = s_edit_backup_collapsed;
        s_grid_enabled = s_edit_backup_grid; s_snap_enabled = s_edit_backup_snap;
        s_grid_size = s_edit_backup_grid_size;
    }
    s_edit_mode = false;
    s_edit_profile = -1;
    s_edit_selected = -1;
    s_editor_settings_open = false;
    s_edit_value_kind = 0; s_repeat_action = -1; s_reset_confirm = false;
    s_layout_transition = false;
    s_layout_revision[0]++; s_layout_revision[1]++;
    s_edit_content_revision++;
    clear_touch_locked();
    s_serial++;
}

static void editor_reset_locked(void)
{
    if (s_edit_profile < 0)
        return;
    if (s_edit_selected < 0 && !s_reset_confirm) {
        s_reset_confirm = true;
        s_serial++;
        return;
    }
    const int p = s_edit_profile;
    Ctrl *list = p ? s_menu_ctrl : s_game_ctrl;
    const Ctrl *defaults = p ? s_menu_defaults : s_game_defaults;
    bool all = s_edit_selected < 0;
    for (int i = 0; i < NCTRL; i++) {
        if (!all && i != s_edit_selected) continue;
        list[i] = defaults[i];
        s_layout_custom[p][i] = false;
        s_opacity[p][i] = i == GEAR ? 0.25f : 1.0f;
        s_visible[p][i] = true;
    }
    s_layout_revision[p]++;
    s_reset_confirm = false;
    s_edit_content_revision++;
    clear_touch_locked();
    s_serial++;
}

enum {
    EDIT_UI_PROFILE,
    EDIT_UI_SIZE_DEC, EDIT_UI_SIZE_INC, EDIT_UI_HIDE,
    EDIT_UI_OPACITY_DEC, EDIT_UI_OPACITY_INC,
    EDIT_UI_RESET, EDIT_UI_CANCEL, EDIT_UI_SAVE, EDIT_UI_COLLAPSE,
    EDIT_UI_SETTINGS, EDIT_UI_GRID, EDIT_UI_SNAP, EDIT_UI_GRID_SIZE, EDIT_UI_ALL,
    EDIT_UI_SIZE_VALUE, EDIT_UI_OPACITY_VALUE
};

static void editor_step_size_locked(float delta);
static void editor_step_opacity_locked(float delta);
static void editor_toggle_visible_locked(void);

static void editor_ui_geometry(float aspect, float *x0, float *panel_w, float *button_w)
{
    *panel_w = fmaxf(0.30f, aspect - 0.05f);
    *x0 = 0.025f;
    *button_w = *panel_w / 13.0f;
}

static int editor_ui_hit(float x, float y, float aspect)
{
    float x0, panel_w, button_w;
    editor_ui_geometry(aspect, &x0, &panel_w, &button_w);
    (void)button_w;
    if (s_editor_settings_open && y >= 0.13f && y <= 0.23f && x >= x0 && x <= x0 + panel_w) {
        float rel = (x - x0) / panel_w;
        if (rel < 0.34f) return EDIT_UI_GRID;
        if (rel < 0.67f) return EDIT_UI_SNAP;
        return EDIT_UI_GRID_SIZE;
    }
    const float top = 0.018f, h = s_editor_collapsed ? 0.060f : 0.105f;
    if (y < top - 0.015f || y > top + h + 0.015f || x < x0 || x > x0 + panel_w) return -1;
    if (s_editor_collapsed)
        return fabsf(x - aspect * 0.5f) < 0.08f ? EDIT_UI_COLLAPSE : -1;
    static const float width[13] = {0.18f,0.06f,0.04f,0.10f,0.04f,0.07f,
                                    0.04f,0.16f,0.04f,0.07f,0.07f,0.07f,0.06f};
    static const int action[13] = {EDIT_UI_ALL,EDIT_UI_PROFILE,EDIT_UI_SIZE_DEC,EDIT_UI_SIZE_VALUE,EDIT_UI_SIZE_INC,
        EDIT_UI_HIDE,EDIT_UI_OPACITY_DEC,EDIT_UI_OPACITY_VALUE,EDIT_UI_OPACITY_INC,EDIT_UI_RESET,EDIT_UI_CANCEL,
        EDIT_UI_SAVE,EDIT_UI_COLLAPSE};
    float t = (x - x0) / panel_w, edge = 0;
    for (int i = 0; i < 13; i++) {
        edge += width[i];
        if (t <= edge) {
            return action[i];
        }
    }
    return -1;
}

static void editor_action_locked(int action, bool down, uint64_t held_ms, bool *save)
{
    if (down) {
        if (action == EDIT_UI_SIZE_DEC || action == EDIT_UI_SIZE_INC) {
            editor_step_size_locked(action == EDIT_UI_SIZE_INC ? 0.05f : -0.05f);
            s_repeat_action = action; s_repeat_count = 0; s_repeat_next_ms = touch_now_ms() + 420;
        } else if (action == EDIT_UI_OPACITY_DEC || action == EDIT_UI_OPACITY_INC) {
            editor_step_opacity_locked(action == EDIT_UI_OPACITY_INC ? 0.05f : -0.05f);
            s_repeat_action = action; s_repeat_count = 0; s_repeat_next_ms = touch_now_ms() + 420;
        }
        s_serial++;
        return;
    }
    if (s_repeat_action == action) s_repeat_action = -1;
    switch (action) {
    case EDIT_UI_ALL:
        s_edit_selected = -1; s_edit_content_revision++; break;
    case EDIT_UI_PROFILE:
        s_edit_profile = !s_edit_profile; s_edit_selected = -1; s_reset_confirm = false;
        s_edit_content_revision++; break;
    case EDIT_UI_HIDE:
        editor_toggle_visible_locked(); break;
    case EDIT_UI_RESET:
        editor_reset_locked(); break;
    case EDIT_UI_CANCEL:
        editor_end_locked(false); break;
    case EDIT_UI_SAVE:
        editor_end_locked(true); *save = true; break;
    case EDIT_UI_COLLAPSE:
        if (held_ms >= 500) s_editor_settings_open = !s_editor_settings_open;
        else { s_editor_collapsed = !s_editor_collapsed; s_editor_settings_open = false; }
        break;
    case EDIT_UI_GRID:
        s_grid_enabled = !s_grid_enabled; s_edit_content_revision++; break;
    case EDIT_UI_SNAP:
        s_snap_enabled = !s_snap_enabled; break;
    case EDIT_UI_GRID_SIZE:
        s_grid_size = (s_grid_size + 1) % 3; s_edit_content_revision++; break;
    default:
        break;
    }
    s_serial++;
}

static void editor_clamp_control_locked(int profile, int id)
{
    Ctrl *c = profile ? &s_menu_ctrl[id] : &s_game_ctrl[id];
    const Ctrl *defaults = profile ? s_menu_defaults : s_game_defaults;
    if (c->r < defaults[id].r * 0.50f) c->r = defaults[id].r * 0.50f;
    if (c->r > defaults[id].r * 2.00f) c->r = defaults[id].r * 2.00f;
    float half = art_scale(c) * c->r + 0.02f;
    float max_x = s_aspect - half;
    c->x = max_x < half ? s_aspect * 0.5f : fminf(fmaxf(c->x, half), max_x);
    c->y = fminf(fmaxf(c->y, half), 1.0f - half);
    s_layout_custom[profile][id] = true;
}

static bool editor_member(int selected, int id)
{
    return selected == id || (s_edit_group_mode && selected >= BA && selected <= BY && id >= BA && id <= BY);
}

static void editor_capture_anchor_locked(float x, float y)
{
    const int p = s_edit_profile;
    memcpy(s_edit_anchor, ctrls_for(p), sizeof s_edit_anchor);
    memcpy(s_edit_anchor_custom, s_layout_custom[p], sizeof s_edit_anchor_custom);
    s_edit_start_x = x; s_edit_start_y = y; s_edit_start_distance = 0;
    if (s_edit_selected >= 0) {
        const Ctrl *c = &s_edit_anchor[s_edit_selected];
        float cx = centre_x_at(c, s_aspect, p, s_edit_selected, s_edit_anchor_custom[s_edit_selected]);
        s_edit_start_distance = sqrtf((x - cx) * (x - cx) + (y - c->y) * (y - c->y));
    }
}

static void editor_move_locked(float x, float y)
{
    const int p = s_edit_profile;
    Ctrl *list = p ? s_menu_ctrl : s_game_ctrl;
    float dx = x - s_edit_start_x, dy = y - s_edit_start_y;
    for (int i = 0; i < NCTRL; i++) {
        if (!editor_member(s_edit_selected, i)) continue;
        float cx = centre_x_at(&s_edit_anchor[i], s_aspect, p, i, s_edit_anchor_custom[i]) + dx;
        float cy = s_edit_anchor[i].y + dy;
        if (s_snap_enabled) {
            static const float grid[3] = {0.045f, 0.067f, 0.089f};
            float step = grid[s_grid_size], tol = 0.012f;
            float nx = s_aspect * 0.5f + roundf((cx - s_aspect * 0.5f) / step) * step;
            float ny = 0.5f + roundf((cy - 0.5f) / step) * step;
            if (fabsf(nx - cx) <= tol) cx = nx;
            if (fabsf(ny - cy) <= tol) cy = ny;
            if (fabsf(cx - s_aspect * 0.5f) <= tol) cx = s_aspect * 0.5f;
        }
        list[i].x = list[i].right == 2 ? cx - s_aspect * 0.5f : list[i].right ? s_aspect - cx : cx;
        list[i].y = cy;
        list[i].r = s_edit_anchor[i].r;
        editor_clamp_control_locked(p, i);
    }
}

static void editor_size_locked(float factor)
{
    const int p = s_edit_profile;
    Ctrl *list = p ? s_menu_ctrl : s_game_ctrl;
    const Ctrl *defaults = p ? s_menu_defaults : s_game_defaults;
    factor = fminf(fmaxf(factor, 0.50f), 2.00f);
    factor = roundf(factor * 100.0f) * 0.01f;
    if (s_edit_selected < 0) {
        for (int i = 0; i < NCTRL; i++) {
            list[i].r = defaults[i].r * factor;
            editor_clamp_control_locked(p, i);
        }
        s_edit_content_revision++;
        return;
    }
    float old_factor = s_edit_anchor[s_edit_selected].r / defaults[s_edit_selected].r;
    if (old_factor < 0.01f) old_factor = 1.0f;
    float ratio = factor / old_factor, cx = 0, cy = 0, n = 0;
    for (int i = 0; i < NCTRL; i++) if (editor_member(s_edit_selected, i)) {
        cx += centre_x_at(&s_edit_anchor[i], s_aspect, p, i, s_edit_anchor_custom[i]);
        cy += s_edit_anchor[i].y; n++;
    }
    if (n > 0) { cx /= n; cy /= n; }
    for (int i = 0; i < NCTRL; i++) {
        if (!editor_member(s_edit_selected, i)) continue;
        float ox = centre_x_at(&s_edit_anchor[i], s_aspect, p, i, s_edit_anchor_custom[i]);
        float nx = cx + (ox - cx) * ratio;
        list[i].x = list[i].right == 2 ? nx - s_aspect * 0.5f : list[i].right ? s_aspect - nx : nx;
        list[i].y = cy + (s_edit_anchor[i].y - cy) * ratio;
        list[i].r = defaults[i].r * factor;
        editor_clamp_control_locked(p, i);
    }
}

static void editor_mark_value_locked(int kind, uint64_t now)
{
    s_edit_value_kind = kind;
    s_edit_value_until = now + 1350;
}

static void editor_step_size_locked(float delta)
{
    const int p = s_edit_profile;
    Ctrl *list = p ? s_menu_ctrl : s_game_ctrl;
    const Ctrl *defaults = p ? s_menu_defaults : s_game_defaults;
    for (int i = 0; i < NCTRL; i++) {
        if (s_edit_selected >= 0 && !editor_member(s_edit_selected, i)) continue;
        float factor = fminf(fmaxf(list[i].r / defaults[i].r + delta, 0.50f), 2.00f);
        list[i].r = defaults[i].r * factor;
        editor_clamp_control_locked(p, i);
    }
    s_layout_revision[p]++;
    s_edit_content_revision++;
    editor_mark_value_locked(1, touch_now_ms());
}

static void editor_step_opacity_locked(float delta)
{
    for (int i = 0; i < NCTRL; i++)
        if (s_edit_selected < 0 || editor_member(s_edit_selected, i))
            s_opacity[s_edit_profile][i] = fminf(fmaxf(s_opacity[s_edit_profile][i] + delta, 0.10f), 1.0f);
    s_edit_content_revision++;
    editor_mark_value_locked(2, touch_now_ms());
}

static void editor_toggle_visible_locked(void)
{
    const int p = s_edit_profile;
    if (s_edit_selected < 0) {
        bool show_all = false;
        for (int i = 0; i < NCTRL; i++) if (!s_visible[p][i]) { show_all = true; break; }
        for (int i = 0; i < NCTRL; i++) s_visible[p][i] = show_all;
    } else {
        s_visible[p][s_edit_selected] = !s_visible[p][s_edit_selected];
    }
    s_layout_revision[p]++;
    s_edit_content_revision++;
}

static int editor_handle_hit(float x, float y)
{
    if (s_edit_profile < 0 || s_edit_selected < 0)
        return -1;
    const Ctrl *c = &ctrls_for(s_edit_profile)[s_edit_selected];
    float cx, cy, hw, hh; bool circle;
    editor_control_bounds(c, s_edit_selected, s_edit_profile, s_layout_custom[s_edit_profile][s_edit_selected],
                          s_aspect, &cx, &cy, &hw, &hh, &circle);
    (void)circle;
    float hx = cx + hw, hy = cy + hh;
    if (hx + 0.055f > s_aspect) hx = cx - hw;
    float dx = x - hx, dy = y - hy;
    return dx * dx + dy * dy < 0.060f * 0.060f ? s_edit_selected : -1;
}

static int SDLCALL touch_watch(void *unused, SDL_Event *ev)
{
    (void)unused;
    if (ev->type != SDL_FINGERDOWN && ev->type != SDL_FINGERMOTION && ev->type != SDL_FINGERUP)
        return 0;
    pthread_mutex_lock(&s_lock);
    {   /* (the window's own shape: the presenter's may not have come, where it cannot draw the picture) */
        SDL_Window *w = SDL_GetWindowFromID(ev->tfinger.windowID);
        int ww = 0, wh = 0;
        if (w)
            SDL_GetWindowSize(w, &ww, &wh);
        if (ww > 0 && wh > 0)
            s_aspect = (float)ww / (float)wh;
    }
    float x = ev->tfinger.x * s_aspect, y = ev->tfinger.y;
    uint64_t tick = touch_now_ms();
    if (!s_edit_mode && ev->type == SDL_FINGERDOWN && gear_hit(x, y, s_aspect)) {
        /* Keep this outside NCTRL/XInput: the tap opens the existing editor, not a game button. */
        editor_begin_locked(s_layout_menu);
        pthread_mutex_unlock(&s_lock);
        return 0;
    }
    int gs = edit_gesture_slot(ev->tfinger.fingerId);
    if (gs >= 0) {
        if (ev->type == SDL_FINGERUP) {
            s_edit_gesture[gs].used = false;
            if (edit_gesture_count() < 2)
                s_edit_gesture_since = 0;
            if (!edit_gesture_count())
                s_edit_gesture_fired = false;
        } else {
            s_edit_gesture[gs].x = x;
            s_edit_gesture[gs].y = y;
            if (edit_gesture_count() == 2 && edit_gesture_zone(s_edit_gesture[0].x, s_edit_gesture[0].y, s_aspect) &&
                edit_gesture_zone(s_edit_gesture[1].x, s_edit_gesture[1].y, s_aspect)) {
                if (!s_edit_gesture_since) s_edit_gesture_since = tick;
            } else {
                s_edit_gesture_since = 0;
            }
        }
        pthread_mutex_unlock(&s_lock);
        return 0;
    }
    if (!s_edit_mode && ev->type == SDL_FINGERDOWN && edit_gesture_zone(x, y, s_aspect)) {
        int slot = !s_edit_gesture[0].used ? 0 : !s_edit_gesture[1].used ? 1 : -1;
        if (slot >= 0) {
            s_edit_gesture[slot].used = true;
            s_edit_gesture[slot].id = ev->tfinger.fingerId;
            s_edit_gesture[slot].x = x;
            s_edit_gesture[slot].y = y;
            if (edit_gesture_count() == 2)
                s_edit_gesture_since = tick;
            pthread_mutex_unlock(&s_lock);
            return 0;
        }
    }
    int f;
    for (f = 0; f < MAX_FINGERS && !(s_finger[f].used && s_finger[f].id == ev->tfinger.fingerId); f++)
        ;
    bool save = false;
    if (s_edit_mode) {
        if (ev->type == SDL_FINGERDOWN && f == MAX_FINGERS) {
            int ui = editor_ui_hit(x, y, s_aspect);
            for (f = 0; f < MAX_FINGERS && s_finger[f].used; f++)
                ;
            if (ui >= 0 && f < MAX_FINGERS) {
                memset(&s_finger[f], 0, sizeof s_finger[f]);
                s_finger[f].used = s_finger[f].editing = true;
                s_finger[f].id = ev->tfinger.fingerId;
                s_finger[f].ui_action = ui;
                s_finger[f].x = x; s_finger[f].y = y;
                s_finger[f].pressed_ms = tick;
                editor_action_locked(ui, true, 0, &save);
            } else if (ui < 0 && f < MAX_FINGERS) {
                int active = -1;
                for (int k = 0; k < MAX_FINGERS; k++)
                    if (s_finger[k].used && s_finger[k].editing && s_finger[k].ui_action < 0) { active = k; break; }
                if (active >= 0 && s_edit_selected >= 0 && !s_edit_pinch_active) {
                    memset(&s_finger[f], 0, sizeof s_finger[f]);
                    s_finger[f].used = s_finger[f].editing = true;
                    s_finger[f].id = ev->tfinger.fingerId;
                    s_finger[f].ctrl = s_edit_selected;
                    s_finger[f].ui_action = -1;
                    s_finger[f].x = x; s_finger[f].y = y;
                    s_finger[active].resizing = false;
                    editor_capture_anchor_locked((s_finger[active].x + x) * 0.5f, (s_finger[active].y + y) * 0.5f);
                    s_edit_pinch_distance = sqrtf((s_finger[active].x - x) * (s_finger[active].x - x) +
                                                  (s_finger[active].y - y) * (s_finger[active].y - y));
                    s_edit_pinch_finger[0] = active; s_edit_pinch_finger[1] = f;
                    s_edit_pinch_active = s_edit_pinch_distance > 0.001f;
                    s_serial++;
                } else {
                int c = editor_handle_hit(x, y);
                bool resize = c >= 0;
                if (c < 0) c = hit(x, y, false);
                if (c >= 0 && f < MAX_FINGERS) {
                    if (s_edit_selected != c) s_edit_content_revision++;
                    s_edit_selected = c;
                    editor_capture_anchor_locked(x, y);
                    s_finger[f].used = true;
                    s_finger[f].editing = true;
                    s_finger[f].resizing = resize;
                    s_finger[f].id = ev->tfinger.fingerId;
                    s_finger[f].ctrl = c;
                    s_finger[f].ui_action = -1;
                    s_finger[f].x = x; s_finger[f].y = y;
                    s_serial++;
                } else if (c < 0 && s_edit_selected >= 0) {
                    s_edit_selected = -1;
                    s_edit_content_revision++;
                    s_serial++;
                }
                }
            }
        } else if (ev->type == SDL_FINGERMOTION && f < MAX_FINGERS && s_finger[f].editing) {
            int action = s_finger[f].ui_action;
            if (action < 0) {
                s_finger[f].x = x; s_finger[f].y = y;
                if (s_edit_pinch_active && (f == s_edit_pinch_finger[0] || f == s_edit_pinch_finger[1])) {
                    float dx = s_finger[s_edit_pinch_finger[0]].x - s_finger[s_edit_pinch_finger[1]].x;
                    float dy = s_finger[s_edit_pinch_finger[0]].y - s_finger[s_edit_pinch_finger[1]].y;
                    float factor = s_edit_anchor[s_edit_selected].r /
                        (s_edit_profile ? s_menu_defaults[s_edit_selected].r : s_game_defaults[s_edit_selected].r);
                    editor_size_locked(factor * sqrtf(dx * dx + dy * dy) / s_edit_pinch_distance);
                    editor_mark_value_locked(1, tick);
                } else if (s_finger[f].resizing && s_edit_selected >= 0 && s_edit_start_distance > 0.001f) {
                    int p = s_edit_profile;
                    const Ctrl *defaults = p ? s_menu_defaults : s_game_defaults;
                    float cx = centre_x_at(&s_edit_anchor[s_edit_selected], s_aspect, p, s_edit_selected,
                                           s_edit_anchor_custom[s_edit_selected]);
                    float dx = x - cx, dy = y - s_edit_anchor[s_edit_selected].y;
                    float factor = (s_edit_anchor[s_edit_selected].r / defaults[s_edit_selected].r) *
                                   (sqrtf(dx * dx + dy * dy) / s_edit_start_distance);
                    editor_size_locked(factor);
                    editor_mark_value_locked(1, tick);
                } else {
                    editor_move_locked(x, y);
                }
                s_serial++;
            }
        } else if (ev->type == SDL_FINGERUP && f < MAX_FINGERS && s_finger[f].editing) {
            int action = s_finger[f].ui_action;
            int released = editor_ui_hit(x, y, s_aspect);
            uint64_t held_ms = tick - s_finger[f].pressed_ms;
            if (s_edit_pinch_active && (f == s_edit_pinch_finger[0] || f == s_edit_pinch_finger[1])) {
                int other = s_edit_pinch_finger[f == s_edit_pinch_finger[0] ? 1 : 0];
                s_finger[f].used = s_finger[f].editing = false;
                s_edit_pinch_active = false; s_edit_pinch_finger[0] = s_edit_pinch_finger[1] = -1;
                if (other >= 0 && other < MAX_FINGERS && s_finger[other].used) {
                    s_finger[other].resizing = false;
                    editor_capture_anchor_locked(s_finger[other].x, s_finger[other].y);
                }
            } else {
                s_finger[f].used = false;
                s_finger[f].editing = false;
                if (action >= 0 && action == released) editor_action_locked(action, false, held_ms, &save);
                else if (s_repeat_action == action) s_repeat_action = -1;
            }
            s_serial++;
        }
        pthread_mutex_unlock(&s_lock);
        if (save)
            save_control_layouts();
        return 0;
    }
    if (ev->type == SDL_FINGERDOWN && f == MAX_FINGERS) {
        int c = hit(x, y, false);
        for (f = 0; c >= 0 && f < MAX_FINGERS && s_finger[f].used; f++)
            ;
        if (c >= 0 && f < MAX_FINGERS) {
            xbox_InputTouchUsed();   /* (the pad's prompts, not the keyboard's) */
            s_finger[f].used = true;
            s_finger[f].id = ev->tfinger.fingerId;
            s_finger[f].ctrl = c;
            finger_on(c, x, y);
            s_serial++;
            static int log = -1;
            if (log < 0)
                log = getenv("NGB_TOUCH_LOG") != NULL;
            if (log)
                fprintf(stderr, "[TOUCH] %s at %.2f, %.2f\n", ctrls_for(s_layout_menu)[c].name, x, y);
        }
    } else if (ev->type == SDL_FINGERMOTION && f < MAX_FINGERS) {
        int c = s_finger[f].ctrl;
        if (ctrls_for(s_layout_menu)[c].kind == BUTTON && c >= BA && c <= BY) {   /* sliding across the face buttons */
            int to = hit(x, y, true);
            if (to >= BA && to <= BY && to != c) {
                s_finger[f].ctrl = to;
                finger_off(c);
                finger_on(to, x, y);
                s_serial++;
            }
        } else if (c == LSTICK || c == RSTICK || c == DPAD_ID) {   /* (the picture again only for a visible change) */
            int s = c == RSTICK, was_dpad = s_dpad;
            float was_x = c == DPAD_ID ? 0 : s_stick[s][0], was_y = c == DPAD_ID ? 0 : s_stick[s][1];
            finger_on(c, x, y);
            if (c == DPAD_ID ? s_dpad != was_dpad
                             : fabsf(s_stick[s][0] - was_x) + fabsf(s_stick[s][1] - was_y) > 1.0f / 32)
                s_serial++;
        }
    } else if (ev->type == SDL_FINGERUP && f < MAX_FINGERS) {
        int c = s_finger[f].ctrl;
        s_finger[f].used = false;
        finger_off(c);
        s_serial++;
    }
    pthread_mutex_unlock(&s_lock);
    return 0;
}

/* A controller connected: everything held let go, so nothing stays down while the touches are ignored, nor
 * comes back down when it goes */
static void let_go(void)
{
    static int had;
    int now = xbox_InputControllerPresent();
    if (now == had)
        return;
    had = now;
    if (!now)
        return;
    pthread_mutex_lock(&s_lock);
    if (s_edit_mode)
        editor_end_locked(false);
    else {
        clear_touch_locked();
        s_serial++;
    }
    memset(s_edit_gesture, 0, sizeof s_edit_gesture);
    s_edit_gesture_since = 0;
    s_edit_gesture_fired = false;
    pthread_mutex_unlock(&s_lock);
}

static void touch_init(void)
{
    static int done;
    pthread_once(&s_layout_once, layout_init);
    if (__atomic_exchange_n(&done, 1, __ATOMIC_ACQ_REL))
        return;
    SDL_AddEventWatch(touch_watch, NULL);
}

/* Merged into the keyboard's pad state (src/keyboard.c) */
void ngb_touch_map(XBOX_INPUT_STATE *st)
{
    touch_init();
    pthread_mutex_lock(&s_lock);
    WORD b = st->Gamepad.wButtons | (WORD)s_dpad;
    if (s_down[BACK]) b |= XBOX_GAMEPAD_BACK;
    if (s_down[START]) b |= XBOX_GAMEPAD_START;
    if (s_down[LS]) b |= XBOX_GAMEPAD_LEFT_THUMB;
    if (s_down[RS]) b |= XBOX_GAMEPAD_RIGHT_THUMB;
    st->Gamepad.wButtons = b;
    static const struct { int ctrl, button; } analog[] = {
        { BA, XBOX_BUTTON_A }, { BB, XBOX_BUTTON_B }, { BX, XBOX_BUTTON_X }, { BY, XBOX_BUTTON_Y },
        { LB, XBOX_BUTTON_BLACK }, { RB, XBOX_BUTTON_WHITE },   /* (as a 360 pad's bumpers are: input/xinput_device.c) */
        { LT, XBOX_BUTTON_LTRIGGER }, { RT, XBOX_BUTTON_RTRIGGER },
    };
    for (size_t i = 0; i < sizeof analog / sizeof analog[0]; i++)
        if (s_down[analog[i].ctrl])
            st->Gamepad.bAnalogButtons[analog[i].button] = 255;
    if (s_down[LSTICK]) {
        st->Gamepad.sThumbLX = (SHORT)(s_stick[0][0] * 32767);
        st->Gamepad.sThumbLY = (SHORT)(-s_stick[0][1] * 32767);
    }
    if (s_down[RSTICK]) {
        st->Gamepad.sThumbRX = (SHORT)(s_stick[1][0] * 32767);
        st->Gamepad.sThumbRY = (SHORT)(-s_stick[1][1] * 32767);
    }
    pthread_mutex_unlock(&s_lock);
}

/* ---- the picture ---- */

static uint32_t *s_px;   /* the picture being drawn (the presenter's buffer), and what it shows */
static int s_w, s_h;
/* Classic Xbox menu prompts must stay at their native sharp sampling; VER40 gameplay art keeps mip filtering. */
static bool s_crisp_menu_art;
static bool d_down[NCTRL];
static float d_stick[2][2], d_aspect;
static int d_dpad;
static int d_layout_menu, d_layout_from, d_layout_transition;
static float d_layout_progress;
static Ctrl d_ctrl[2][NCTRL];
static bool d_layout_custom[2][NCTRL], d_edit_mode;
static int d_edit_profile, d_edit_selected;
static bool d_edit_group_mode;
static float d_opacity[2][NCTRL];
static bool d_visible[2][NCTRL];
static bool d_cut;
#define CUT_HIDES(menu, i) (d_cut && !(menu) && (i) != START)
static bool d_editor_collapsed, d_grid_enabled, d_snap_enabled, d_editor_settings_open;
static int d_grid_size, d_edit_value_kind;
static uint64_t d_edit_value_until;
static bool d_reset_confirm;
static unsigned d_edit_content_revision;
static unsigned d_layout_revision[2];

/* Incremental gameplay redraw: restore only the dynamic boxes that changed. */
static bool s_incremental;
static bool s_render_valid;
static uint32_t *s_render_px;
static int s_render_w, s_render_h, s_render_menu;
static unsigned s_render_bg_revision;
static bool s_render_down[NCTRL];
static float s_render_stick[2][2];
static int s_render_dpad;

#define SPRITE_CACHE_COUNT 64
#define SPRITE_MIP_LEVELS 4
typedef struct {
    uint8_t *px;                 /* straight-alpha RGBA from the embedded PNG */
    int w, h;
    uint8_t *mip[SPRITE_MIP_LEVELS]; /* premultiplied RGBA, area-filtered */
    int mw[SPRITE_MIP_LEVELS], mh[SPRITE_MIP_LEVELS], mip_count;
} Sprite;

static void sprite_build_mips(Sprite *s)
{
    int sw = s->w, sh = s->h;
    const uint8_t *src = s->px;
    for (int level = 0; level < SPRITE_MIP_LEVELS && sw > 32 && sh > 32; level++) {
        int dw = (sw + 1) / 2, dh = (sh + 1) / 2;
        uint8_t *dst = malloc((size_t)dw * dh * 4);
        if (!dst)
            break;
        for (int y = 0; y < dh; y++)
            for (int x = 0; x < dw; x++) {
                float rgba[4] = {0, 0, 0, 0};
                int samples = 0;
                for (int oy = 0; oy < 2; oy++)
                    for (int ox = 0; ox < 2; ox++) {
                        int sx = 2 * x + ox, sy = 2 * y + oy;
                        if (sx >= sw || sy >= sh)
                            continue;
                        const uint8_t *p = &src[((size_t)sy * sw + sx) * 4];
                        float a = p[3] / 255.0f;
                        rgba[0] += p[0] / 255.0f * a;
                        rgba[1] += p[1] / 255.0f * a;
                        rgba[2] += p[2] / 255.0f * a;
                        rgba[3] += a;
                        samples++;
                    }
                uint8_t *d = &dst[((size_t)y * dw + x) * 4];
                for (int c = 0; c < 4; c++)
                    d[c] = (uint8_t)(fminf(1.0f, rgba[c] / samples) * 255.0f + 0.5f);
            }
        s->mip[level] = dst;
        s->mw[level] = dw; s->mh[level] = dh;
        s->mip_count++;
        src = dst; sw = dw; sh = dh;
    }
}

/* An embedded picture by name, decoded the first time (drawing is one thread at a time: the presenter's lock) */
static const Sprite *sprite(const char *name)
{
    /* The key is a COPY of the name. It used to be the caller's pointer, and draw_dynamic() builds "<piece>_lit" in a
     * stack buffer: every later lookup compared that same buffer with itself, always matched the first lit piece
     * cached (X's), and so every button lit up with X's picture. */
    static struct { char name[64]; bool used; Sprite s; } cache[SPRITE_CACHE_COUNT];
    static const char *const classic[] = {
        "button_a", "button_b", "button_x", "button_y", "button_black", "button_white",
        "trigger_l", "trigger_r", "back", "start", "click_l", "click_r", "pad", "pad_lit", "nub", "nub_lit",
        "dpad", "dpad_north_lit", "dpad_south_lit", "dpad_west_lit", "dpad_east_lit",
    };
    if (!name || strlen(name) >= sizeof cache[0].name)
        return NULL;
    int i;
    for (i = 0; i < SPRITE_CACHE_COUNT && cache[i].used && strcmp(cache[i].name, name); i++)
        ;
    if (i == SPRITE_CACHE_COUNT)
        return NULL;
    if (!cache[i].used) {
        const char *found = NULL;
        for (int k = 0; k < ngb_touch_png_count; k++)
            if (!strcmp(ngb_touch_pngs[k].name, name)) {
                int n;
                cache[i].s.px = stbi_load_from_memory(ngb_touch_pngs[k].data, (int)*ngb_touch_pngs[k].len,
                                                      &cache[i].s.w, &cache[i].s.h, &n, 4);
                found = name;
                break;
        }
        if (!found) {
            /* MENU's touch_* pieces come from the original 1.0.4 game-art path;
             * gameplay continues to resolve its VER40 names from embedded PNGs. */
            bool classic_piece = false;
            for (size_t k = 0; k < sizeof classic / sizeof classic[0]; k++) {
                if (!strcmp(name, classic[k])) { classic_piece = true; break; }
                char lit[48];
                snprintf(lit, sizeof lit, "%s_lit", classic[k]);
                if (!strcmp(name, lit)) { classic_piece = true; break; }
            }
            const NgbPic *gp = !strncmp(name, "touch_", 6) ? ngb_gp_touch(name + 6) :
                               classic_piece ? ngb_gp_touch(name) : ngb_gp_prompt(name);
            if (gp && gp->px && gp->w > 0 && gp->h > 0) {
                cache[i].s.px = gp->px;
                cache[i].s.w = gp->w;
                cache[i].s.h = gp->h;
                found = name;
            }
        }
        if (found) {
            snprintf(cache[i].name, sizeof cache[i].name, "%s", name);
            cache[i].used = true;
            if (cache[i].s.px && cache[i].s.w > 0 && cache[i].s.h > 0)
                sprite_build_mips(&cache[i].s);
        }
    }
    return &cache[i].s;
}

/* Bilinear sample one level; mip levels are already premultiplied, the full-resolution image is not. */
static void sample_sprite(const Sprite *sp, int level, float u, float v, float out[4])
{
    const uint8_t *px = level ? sp->mip[level - 1] : sp->px;
    int w = level ? sp->mw[level - 1] : sp->w;
    int h = level ? sp->mh[level - 1] : sp->h;
    u = (u + 0.5f) * ((float)w / sp->w) - 0.5f;
    v = (v + 0.5f) * ((float)h / sp->h) - 0.5f;
    int iu = (int)floorf(u), iv = (int)floorf(v);
    float fu = u - iu, fv = v - iv;
    out[0] = out[1] = out[2] = out[3] = 0;
    for (int k = 0; k < 4; k++) {
        int sx = iu + (k & 1), sy = iv + (k >> 1);
        sx = sx < 0 ? 0 : sx >= w ? w - 1 : sx;
        sy = sy < 0 ? 0 : sy >= h ? h - 1 : sy;
        const uint8_t *p = &px[((size_t)sy * w + sx) * 4];
        float weight = ((k & 1) ? fu : 1.0f - fu) * ((k >> 1) ? fv : 1.0f - fv);
        float a = p[3] / 255.0f;
        out[0] += weight * p[0] / 255.0f * (level ? 1.0f : a);
        out[1] += weight * p[1] / 255.0f * (level ? 1.0f : a);
        out[2] += weight * p[2] / 255.0f * (level ? 1.0f : a);
        out[3] += weight * a;
    }
}

/* Scale-aware trilinear sampling: low-pass mipmaps remove jagged edges on minified touch art.
 *
 * Performance: the trilinear filter is slow (floats, two mip levels, per pixel) and used to run for every control
 * that changed, on every frame a finger moved. A piece is now filtered ONCE per (picture, size) into a ready
 * premultiplied BGRA bitmap kept in a small cache; drawing it afterwards is an integer blend. */
typedef struct {
    const Sprite *sp;
    int w, h;
    bool crisp;
    uint32_t *px;   /* premultiplied, A<<24 | R<<16 | G<<8 | B, the layout of the overlay buffer */
} Scaled;
#define SCALED_CACHE_COUNT 192
#define SCALED_CACHE_MAX_BYTES (64u << 20)
static Scaled s_scaled[SCALED_CACHE_COUNT];
static int s_scaled_n;
static size_t s_scaled_bytes;

static void scaled_cache_flush(void)
{
    for (int i = 0; i < s_scaled_n; i++)
        free(s_scaled[i].px);
    memset(s_scaled, 0, sizeof s_scaled);
    s_scaled_n = 0;
    s_scaled_bytes = 0;
}

static const Scaled *scaled_get(const Sprite *sp, int bw, int bh)
{
    for (int i = 0; i < s_scaled_n; i++)
        if (s_scaled[i].sp == sp && s_scaled[i].w == bw && s_scaled[i].h == bh && s_scaled[i].crisp == s_crisp_menu_art)
            return &s_scaled[i];
    size_t bytes = sizeof(uint32_t) * (size_t)bw * (size_t)bh;
    if (s_scaled_n == SCALED_CACHE_COUNT || s_scaled_bytes + bytes > SCALED_CACHE_MAX_BYTES)
        scaled_cache_flush();   /* (drawing is one thread at a time: nothing holds a pointer into it) */
    uint32_t *out = malloc(bytes);
    if (!out)
        return NULL;
    float ratio = fmaxf((float)sp->w / bw, (float)sp->h / bh);
    float lod = s_crisp_menu_art ? 0.0f : (ratio > 1.0f ? log2f(ratio) : 0.0f);
    if (lod > sp->mip_count) lod = (float)sp->mip_count;
    int level0 = (int)floorf(lod), level1 = level0 < sp->mip_count ? level0 + 1 : level0;
    float blend = lod - level0;
    for (int y = 0; y < bh; y++)
        for (int x = 0; x < bw; x++) {
            float u = ((x + 0.5f) / bw) * sp->w - 0.5f, v = ((y + 0.5f) / bh) * sp->h - 0.5f;
            float acc[4], next[4];
            sample_sprite(sp, level0, u, v, acc);
            if (level1 != level0) {
                sample_sprite(sp, level1, u, v, next);
                for (int k = 0; k < 4; k++)
                    acc[k] = acc[k] * (1.0f - blend) + next[k] * blend;
            }
            for (int k = 0; k < 4; k++)
                acc[k] = acc[k] < 0 ? 0 : acc[k] > 1 ? 1 : acc[k];
            out[(size_t)y * bw + x] = (uint32_t)(acc[2] * 255 + 0.5f) | (uint32_t)(acc[1] * 255 + 0.5f) << 8 |
                                      (uint32_t)(acc[0] * 255 + 0.5f) << 16 | (uint32_t)(acc[3] * 255 + 0.5f) << 24;
        }
    Scaled *e = &s_scaled[s_scaled_n++];
    e->sp = sp; e->w = bw; e->h = bh; e->crisp = s_crisp_menu_art; e->px = out;
    s_scaled_bytes += bytes;
    return e;
}

/* The art's opacity while a profile fades in (1 otherwise): src/touch_pad.c, draw_all */
static float d_fade = 1.0f;

static inline uint32_t div255(uint32_t v) { return ((v + 128) * 257) >> 16; }

static void draw(const char *name, float cx, float cy, float bw, float bh, float a)
{
    a *= d_fade;
    const Sprite *sp = sprite(name);
    if (!sp || !sp->px || bw < 1 || bh < 1 || a <= 0.0f)
        return;
    int iw = (int)lrintf(bw), ih = (int)lrintf(bh);
    if (iw < 1 || ih < 1 || iw > 4096 || ih > 4096)
        return;
    const Scaled *sc = scaled_get(sp, iw, ih);
    if (!sc)
        return;
    int x0 = (int)lrintf(cx - iw / 2.0f), y0 = (int)lrintf(cy - ih / 2.0f);
    uint32_t aq = (uint32_t)(fminf(a, 1.0f) * 256.0f + 0.5f);   /* 0..256 */
    int ys = y0 < 0 ? -y0 : 0, ye = y0 + ih > s_h ? s_h - y0 : ih;
    int xs = x0 < 0 ? -x0 : 0, xe = x0 + iw > s_w ? s_w - x0 : iw;
    for (int y = ys; y < ye; y++) {
        const uint32_t *src = sc->px + (size_t)y * iw;
        uint32_t *dst = s_px + (size_t)(y0 + y) * s_w + x0;
        for (int x = xs; x < xe; x++) {
            uint32_t s = src[x], sa = s >> 24;
            if (!sa)
                continue;
            uint32_t d = dst[x];
            uint32_t inv = 255 - ((sa * aq + 128) >> 8);
            uint32_t b = div255((d & 255) * inv) + (((s & 255) * aq + 128) >> 8);
            uint32_t g = div255((d >> 8 & 255) * inv) + (((s >> 8 & 255) * aq + 128) >> 8);
            uint32_t r = div255((d >> 16 & 255) * inv) + (((s >> 16 & 255) * aq + 128) >> 8);
            uint32_t o = div255((d >> 24) * inv) + ((sa * aq + 128) >> 8);
            dst[x] = (b > 255 ? 255 : b) | (g > 255 ? 255 : g) << 8 | (r > 255 ? 255 : r) << 16 |
                     (o > 255 ? 255 : o) << 24;
        }
    }
}

#define IDLE 0.55f

/* One cached idle picture for each layout. Allocation occurs only on size/orientation changes, never per frame. */
static uint32_t *s_bg[2];
static int s_bg_w, s_bg_h;
static float s_bg_aspect;
static bool s_bg_valid[2];
static unsigned s_bg_revision[2];
static bool s_bg_menu_art_ready;
static uint32_t *s_editor_bg;
static int s_editor_bg_w, s_editor_bg_h, s_editor_bg_profile = -1, s_editor_bg_selected = -2;
static bool s_editor_bg_group;
static bool s_editor_bg_grid;
static int s_editor_bg_grid_size = -1;
static unsigned s_editor_bg_revision;
static bool s_editor_bg_valid;

static const struct { int bit; const char *game, *menu, *menu_lit; float dx, dy; } s_dpad_arms[] = {
    { XBOX_GAMEPAD_DPAD_UP, "arrow_up", "dpad", "dpad_north_lit", 0, -1 },
    { XBOX_GAMEPAD_DPAD_DOWN, "arrow_down", "dpad", "dpad_south_lit", 0, 1 },
    { XBOX_GAMEPAD_DPAD_LEFT, "arrow_left", "dpad", "dpad_west_lit", -1, 0 },
    { XBOX_GAMEPAD_DPAD_RIGHT, "arrow_right", "dpad", "dpad_east_lit", 1, 0 },
};

/* Tiny built-in uppercase font for the four edit actions and property labels. */
static const uint8_t s_font5x7[40][7] = {
    {14,17,17,31,17,17,17}, {30,17,17,30,17,17,30}, {14,17,16,16,16,17,14},
    {30,17,17,17,17,17,30}, {31,16,16,30,16,16,31}, {31,16,16,30,16,16,16},
    {14,17,16,23,17,17,15}, {17,17,17,31,17,17,17}, {14,4,4,4,4,4,14},
    {7,2,2,2,18,18,12}, {17,18,20,24,20,18,17}, {16,16,16,16,16,16,31},
    {17,27,21,21,17,17,17}, {17,25,21,19,17,17,17}, {14,17,17,17,17,17,14},
    {30,17,17,30,16,16,16}, {14,17,17,17,21,18,13}, {30,17,17,30,20,18,17},
    {15,16,16,14,1,1,30}, {31,4,4,4,4,4,4}, {17,17,17,17,17,17,14},
    {17,17,17,17,17,10,4}, {17,17,17,21,21,21,10}, {17,17,10,4,10,17,17},
    {17,17,10,4,4,4,4}, {31,1,2,4,8,16,31},
    {14,17,19,21,25,17,14}, {4,12,4,4,4,4,14}, {14,17,1,2,4,8,31},
    {30,1,1,14,1,1,30}, {2,6,10,18,31,2,2}, {31,16,16,30,1,1,30},
    {14,16,16,30,17,17,14}, {31,1,2,4,8,8,8}, {14,17,17,14,17,17,14},
    {14,17,17,15,1,1,14},
    {0,0,0,31,0,0,0}, {0,4,4,31,4,4,0}, {17,2,4,8,17,0,0}, {14,17,1,2,4,0,4}
};

static void editor_fill_rect(int x0, int y0, int x1, int y1, uint32_t color)
{
    if (!s_px || x1 <= x0 || y1 <= y0) return;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > s_w) x1 = s_w;
    if (y1 > s_h) y1 = s_h;
    unsigned a = (color >> 24) & 255, inv = 255 - a;
    unsigned sr = ((color >> 16) & 255) * a;
    unsigned sg = ((color >> 8) & 255) * a;
    unsigned sb = (color & 255) * a;
    for (int y = y0; y < y1; y++) for (int x = x0; x < x1; x++) {
        uint32_t *p = &s_px[(size_t)y * s_w + x], c = *p;
        if (a == 255) { *p = color; continue; }
        unsigned b = (sb + (c & 255) * inv + 127) / 255;
        unsigned g = (sg + ((c >> 8) & 255) * inv + 127) / 255;
        unsigned r = (sr + ((c >> 16) & 255) * inv + 127) / 255;
        unsigned oa = a + (((c >> 24) & 255) * inv + 127) / 255;
        *p = b | g << 8 | r << 16 | oa << 24;
    }
}

static void editor_line(int x0, int y0, int x1, int y1, uint32_t color)
{
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    for (;;) {
        editor_fill_rect(x0, y0, x0 + 1, y0 + 1, color);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

static void editor_outline_rect(int x0, int y0, int x1, int y1, uint32_t color)
{
    editor_line(x0, y0, x1, y0, color); editor_line(x1, y0, x1, y1, color);
    editor_line(x1, y1, x0, y1, color); editor_line(x0, y1, x0, y0, color);
}

static void editor_outline_circle(int cx, int cy, int radius, uint32_t color)
{
    if (radius < 2) return;
    int px = cx + radius, py = cy;
    for (int n = 1; n <= 40; n++) {
        float a = (float)n * 6.28318530718f / 40.0f;
        int x = cx + (int)lrintf(cosf(a) * radius), y = cy + (int)lrintf(sinf(a) * radius);
        editor_line(px, py, x, y, color);
        px = x; py = y;
    }
}

static void editor_draw_text(const char *text, int cx, int cy, int scale, uint32_t color)
{
    int len = (int)strlen(text), width = len ? (len * 6 - 1) * scale : 0;
    int x0 = cx - width / 2, y0 = cy - 7 * scale / 2;
    for (int i = 0; i < len; i++) {
        char ch = text[i];
        int gi = ch >= 'A' && ch <= 'Z' ? ch - 'A' : ch >= '0' && ch <= '9' ? 26 + ch - '0' :
                 ch == '-' ? 36 : ch == '+' ? 37 : ch == '%' ? 38 : ch == '?' ? 39 : -1;
        if (gi < 0) continue;
        for (int row = 0; row < 7; row++) for (int col = 0; col < 5; col++)
            if (s_font5x7[gi][row] & (1 << (4 - col)))
                editor_fill_rect(x0 + (i * 6 + col) * scale, y0 + row * scale,
                                 x0 + (i * 6 + col + 1) * scale, y0 + (row + 1) * scale, color);
    }
}

static void draw_idle_layout(int menu)
{
    s_crisp_menu_art = menu != 0;
    float u = (float)s_h;
    size_t count = (size_t)s_w * s_h;
    memset(s_px, 0, sizeof(uint32_t) * count);
    const Ctrl *list = d_ctrl[menu];
    for (int i = 0; i < NCTRL; i++) {
        const Ctrl *c = &list[i];
        if (c->r <= 0 || i == GEAR || !d_visible[menu][i] || CUT_HIDES(menu, i))
            continue;
        float alpha = d_opacity[menu][i];
        float cx = centre_x_at(c, d_aspect, menu, i, d_layout_custom[menu][i]) * u, cy = c->y * u, r = c->r * u;
        if (c->kind == STICK) {
            draw(menu ? "pad" : c->sprite, cx, cy, 2 * r, 2 * r, IDLE * alpha);
            if (menu)
                draw("nub", cx, cy, r, r, (IDLE + 0.2f) * alpha);
            else
                draw("analog_center", cx, cy, 1.15f * r, 1.15f * r, (IDLE + 0.2f) * alpha);
        } else if (c->kind == DPAD) {
            float size = 2.2f * r;
            draw(c->sprite, cx, cy, size, size, IDLE * alpha);
        } else {
            draw(c->sprite, cx, cy, 2.5f * r, 2.5f * r, (IDLE + 0.1f) * alpha);
        }
    }
}

static void ensure_background(int menu)
{
    size_t count = (size_t)s_w * s_h;
    bool menu_art_ready = !menu || ngb_gp_touch("pad") != NULL;
    if (s_bg_w != s_w || s_bg_h != s_h || s_bg_aspect != d_aspect) {
        free(s_bg[0]); free(s_bg[1]);
        s_bg[0] = s_bg[1] = NULL;
        s_bg_valid[0] = s_bg_valid[1] = false;
        s_bg_menu_art_ready = menu_art_ready;
        s_bg_w = s_w; s_bg_h = s_h; s_bg_aspect = d_aspect;
    }
    if (menu && menu_art_ready != s_bg_menu_art_ready) {
        free(s_bg[menu]);
        s_bg[menu] = NULL;
        s_bg_valid[menu] = false;
        s_bg_menu_art_ready = menu_art_ready;
    }
    if (s_bg_valid[menu] && s_bg_revision[menu] == d_layout_revision[menu])
        return;
    free(s_bg[menu]);
    s_bg[menu] = NULL;
    s_bg_valid[menu] = false;
    s_bg[menu] = malloc(sizeof(uint32_t) * count);
    if (!s_bg[menu])
        return;
    uint32_t *presenter_px = s_px;
    float fade = d_fade;
    d_fade = 1.0f;   /* (the cached art is always opaque: a fade is drawn without it) */
    s_px = s_bg[menu];
    draw_idle_layout(menu);
    s_px = presenter_px;
    d_fade = fade;
    s_bg_valid[menu] = true;
    s_bg_revision[menu] = d_layout_revision[menu];
}

static bool dynamic_changed(int id)
{
    if (s_render_down[id] != d_down[id]) return true;
    if ((id == LSTICK || id == RSTICK) &&
        (fabsf(s_render_stick[id == RSTICK][0] - d_stick[id == RSTICK][0]) > 1e-4f ||
         fabsf(s_render_stick[id == RSTICK][1] - d_stick[id == RSTICK][1]) > 1e-4f)) return true;
    if (id == DPAD_ID && s_render_dpad != d_dpad) return true;
    return false;
}

typedef struct { int x0, y0, x1, y1; } Box;

/* Where a control's changing art can reach (clipped to the picture) */
static Box ctrl_box(int menu, int id)
{
    const Ctrl *c = &d_ctrl[menu][id];
    float u = (float)s_h;
    float cx = centre_x_at(c, d_aspect, menu, id, d_layout_custom[menu][id]) * u;
    float cy = c->y * u, r = c->r * u;
    float size = id == GEAR ? 2.0f * r : c->kind == STICK ? 2.1f * r : c->kind == DPAD ? 2.5f * r : 2.9f * r;
    Box b = { (int)floorf(cx - size / 2) - 2, (int)floorf(cy - size / 2) - 2,
              (int)ceilf(cx + size / 2) + 2, (int)ceilf(cy + size / 2) + 2 };
    b.x0 = b.x0 < 0 ? 0 : b.x0; b.y0 = b.y0 < 0 ? 0 : b.y0;
    b.x1 = b.x1 > s_w ? s_w : b.x1; b.y1 = b.y1 > s_h ? s_h : b.y1;
    return b;
}

static bool box_hit(Box a, Box b)
{
    return a.x0 < b.x1 && b.x0 < a.x1 && a.y0 < b.y1 && b.y0 < a.y1;
}

/* What this draw changed in the picture, for the presenter: it copies and uploads only these (src/touch_pad.c's
 * nv2a_overlay_changed); a draw of the whole picture says so with s_frame_full. */
#define MAXBOX 24
static bool s_frame_full;
static Box s_frame_box[MAXBOX];
static int s_frame_nbox;

static void frame_add(Box b)
{
    if (b.x0 >= b.x1 || b.y0 >= b.y1)
        return;
    if (s_frame_nbox == MAXBOX) {
        s_frame_full = true;
        return;
    }
    s_frame_box[s_frame_nbox++] = b;
}

static void restore_box(int menu, Box b)
{
    if (!s_bg[menu] || b.x0 >= b.x1)
        return;
    for (int y = b.y0; y < b.y1; y++)
        memcpy(s_px + (size_t)y * s_w + b.x0, s_bg[menu] + (size_t)y * s_w + b.x0,
               sizeof(uint32_t) * (size_t)(b.x1 - b.x0));
    frame_add(b);
}

static bool s_need[NCTRL];   /* the controls drawn again in an incremental draw (draw_all sets them) */

static void draw_dynamic(int menu)
{
    s_crisp_menu_art = menu != 0;
    float u = (float)s_h;
    const Ctrl *list = d_ctrl[menu];
    for (int i = 0; i < NCTRL; i++) {
        const Ctrl *c = &list[i];
        if (s_incremental && !s_need[i])
            continue;
        if (c->r <= 0 || i == GEAR || !d_visible[menu][i] || CUT_HIDES(menu, i))
            continue;
        float alpha = d_opacity[menu][i];
        float cx = centre_x_at(c, d_aspect, menu, i, d_layout_custom[menu][i]) * u, cy = c->y * u, r = c->r * u;
        bool on = d_down[i];
        if (c->kind == STICK) {
            if (menu) {
                int s = i == RSTICK;
                float nx = cx + d_stick[s][0] * r * 0.55f, ny = cy + d_stick[s][1] * r * 0.55f;
                draw("nub", nx, ny, r, r, on ? 0.95f * alpha : (IDLE + 0.2f) * alpha);
                if (on) {
                    draw("pad_lit", cx, cy, 2 * r, 2 * r, 0.9f * alpha);
                    draw("nub_lit", nx, ny, r, r, 0.9f * alpha);
                }
            } else {
                int s = i == RSTICK;
                float nx = cx + d_stick[s][0] * r * 0.55f, ny = cy + d_stick[s][1] * r * 0.55f;
                if (on)
                    draw("analog_active_ring", cx, cy, 2 * r, 2 * r, 0.95f * alpha);
                draw("analog_center", nx, ny, 1.15f * r, 1.15f * r, on ? alpha : (IDLE + 0.2f) * alpha);
            }
        } else if (c->kind == DPAD && on) {
            float size = 2.2f * r;
            draw(c->sprite, cx, cy, size, size, (menu ? 0.45f : 0.65f) * alpha);
            for (int a = 0; a < 4; a++)
                if (d_dpad & s_dpad_arms[a].bit)
                    draw(menu ? s_dpad_arms[a].menu_lit : s_dpad_arms[a].game,
                         cx + s_dpad_arms[a].dx * size / 3, cy + s_dpad_arms[a].dy * size / 3,
                         menu ? size / 2 : size * 0.35f, menu ? size / 2 : size * 0.35f, 0.95f * alpha);
        } else if (c->kind == BUTTON && on) {
            if (menu) {
                char lit[48];
                snprintf(lit, sizeof lit, "%s_lit", c->sprite);
                draw(lit, cx, cy, 2.7f * r, 2.7f * r, alpha);
            } else {
                draw(c->sprite, cx, cy, 2.5f * r, 2.5f * r, alpha);
            }
        }
    }
}

static void draw_gear_icon(void)
{
    int menu = d_layout_menu;
    const Ctrl *c = &d_ctrl[menu][GEAR];
    if (!d_visible[menu][GEAR] || c->r <= 0) return;
    float u = (float)s_h;
    float size = 2.0f * c->r * u;
    draw("gear_192", centre_x_at(c, d_aspect, menu, GEAR, d_layout_custom[menu][GEAR]) * u,
         c->y * u, size, size, d_opacity[menu][GEAR]);
}

static void editor_draw_art(int profile, int id, float alpha)
{
    const Ctrl *list = d_ctrl[profile];
    const Ctrl *c = &list[id];
    float u = (float)s_h;
    float cx = centre_x_at(c, d_aspect, profile, id, d_layout_custom[profile][id]) * u;
    float cy = c->y * u, r = c->r * u;
    if (c->kind == STICK) {
        draw(profile ? "pad" : c->sprite, cx, cy, 2 * r, 2 * r, alpha);
        draw(profile ? "nub" : "analog_center", cx, cy, profile ? r : 1.15f * r,
             profile ? r : 1.15f * r, alpha);
    } else if (c->kind == DPAD) {
        draw(c->sprite, cx, cy, 2.2f * r, 2.2f * r, alpha);
    } else {
        draw(c->sprite, cx, cy, 2.5f * r, 2.5f * r, alpha);
    }
}

static void editor_grid(void)
{
    if (!d_grid_enabled) return;
    static const float grid[3] = {0.045f, 0.067f, 0.089f};
    int spacing = (int)fmaxf(8.0f, grid[d_grid_size] * s_h);
    int cx = s_w / 2, cy = s_h / 2;
    for (int x = cx; x < s_w; x += spacing) {
        editor_fill_rect(x, 0, x + 1, s_h, x == cx ? 0x3355d6e6 : 0x15ffffff);
        int left = 2 * cx - x;
        if (left != x) editor_fill_rect(left, 0, left + 1, s_h, 0x15ffffff);
    }
    for (int y = cy; y < s_h; y += spacing) {
        editor_fill_rect(0, y, s_w, y + 1, y == cy ? 0x3355d6e6 : 0x15ffffff);
        int top = 2 * cy - y;
        if (top != y) editor_fill_rect(0, top, s_w, top + 1, 0x15ffffff);
    }
}

static const char *editor_control_name(int id)
{
    static const char *const names[NCTRL] = {
        "LEFT STICK", "RIGHT STICK", "D-PAD", "A", "B", "X", "Y", "LB", "RB", "LT", "RT",
        "BACK", "START", "L3", "R3", "GEAR"
    };
    return id >= 0 && id < NCTRL ? names[id] : "ALL";
}

static void editor_value_text(char *out, const char *prefix, int value)
{
    int n = 0;
    while (prefix[n] && n < 12) { out[n] = prefix[n]; n++; }
    out[n++] = ' ';
    if (value < 0) { out[n++] = '-'; out[n++] = '-'; }
    else {
        if (value >= 100) out[n++] = (char)('0' + value / 100);
        if (value >= 10) out[n++] = (char)('0' + (value / 10) % 10);
        out[n++] = (char)('0' + value % 10);
    }
    out[n++] = '%'; out[n] = '\0';
}

static int editor_common_value(int profile, bool opacity)
{
    const Ctrl *defaults = profile ? s_menu_defaults : s_game_defaults;
    int common = -1; bool first = true;
    for (int i = 0; i < NCTRL; i++) {
        bool member = d_edit_selected < 0 || i == d_edit_selected ||
            (d_edit_group_mode && d_edit_selected >= BA && d_edit_selected <= BY && i >= BA && i <= BY);
        if (!member) continue;
        int value = opacity ? (int)lrintf(d_opacity[profile][i] * 100.0f)
                            : (int)lrintf(d_ctrl[profile][i].r / defaults[i].r * 100.0f);
        if (first) { common = value; first = false; }
        else if (common != value) return -1;
    }
    return first ? -1 : common;
}

static void editor_draw_frame(int profile, int id, uint32_t color)
{
    const Ctrl *c = &d_ctrl[profile][id];
    float cx, cy, hw, hh; bool circle;
    editor_control_bounds(c, id, profile, d_layout_custom[profile][id], d_aspect, &cx, &cy, &hw, &hh, &circle);
    int x = (int)lrintf(cx * s_h), y = (int)lrintf(cy * s_h);
    int rx = (int)fmaxf(2.0f, hw * s_h), ry = (int)fmaxf(2.0f, hh * s_h);
    if (circle) editor_outline_circle(x, y, rx, color);
    else editor_outline_rect(x - rx, y - ry, x + rx, y + ry, color);
}

static void draw_editor(void)
{
    int profile = d_edit_profile;
    const Ctrl *list = d_ctrl[profile];
    float u = (float)s_h;
    size_t count = (size_t)s_w * s_h;
    if (s_editor_bg_w != s_w || s_editor_bg_h != s_h) {
        free(s_editor_bg); s_editor_bg = NULL; s_editor_bg_valid = false;
        s_editor_bg_w = s_w; s_editor_bg_h = s_h;
    }
    if (!s_editor_bg) s_editor_bg = malloc(sizeof(uint32_t) * count);
    bool rebuild = !s_editor_bg_valid || s_editor_bg_profile != profile ||
        s_editor_bg_selected != d_edit_selected || s_editor_bg_group != d_edit_group_mode ||
        s_editor_bg_revision != d_edit_content_revision || s_editor_bg_grid != d_grid_enabled ||
        s_editor_bg_grid_size != d_grid_size;
    if (s_editor_bg && rebuild) {
        uint32_t *presenter_px = s_px;
        s_px = s_editor_bg;
        memset(s_px, 0, sizeof(uint32_t) * count);
        editor_fill_rect(0, 0, s_w, s_h, 0xc0000000);
        editor_grid();
        for (int i = 0; i < NCTRL; i++) {
            bool chosen = i == d_edit_selected ||
                (d_edit_group_mode && d_edit_selected >= BA && d_edit_selected <= BY && i >= BA && i <= BY);
            const Ctrl *c = &list[i];
            if (chosen || c->r <= 0) continue;
            float alpha = d_opacity[profile][i] * (d_visible[profile][i] ? 0.52f : 0.22f);
            editor_draw_art(profile, i, alpha);
        }
        s_px = presenter_px;
        s_editor_bg_profile = profile; s_editor_bg_selected = d_edit_selected;
        s_editor_bg_group = d_edit_group_mode; s_editor_bg_revision = d_edit_content_revision;
        s_editor_bg_grid = d_grid_enabled; s_editor_bg_grid_size = d_grid_size;
        s_editor_bg_valid = true;
    }
    if (s_editor_bg) memcpy(s_px, s_editor_bg, sizeof(uint32_t) * count);
    else { editor_fill_rect(0, 0, s_w, s_h, 0xc0000000); editor_grid(); }

    for (int i = 0; i < NCTRL; i++) {
        bool chosen = i == d_edit_selected ||
            (d_edit_group_mode && d_edit_selected >= BA && d_edit_selected <= BY && i >= BA && i <= BY);
        if (!chosen || list[i].r <= 0) continue;
        const Ctrl *c = &list[i];
        float cx = centre_x_at(c, d_aspect, profile, i, d_layout_custom[profile][i]) * u;
        float cy = c->y * u;
        float alpha = d_opacity[profile][i] * (d_visible[profile][i] ? 1.0f : 0.32f);
        editor_draw_art(profile, i, alpha);
        float sx, sy, shw, shh; bool scircle;
        editor_control_bounds(c, i, profile, d_layout_custom[profile][i], d_aspect, &sx, &sy, &shw, &shh, &scircle);
        int ox = (int)(sx * u), oy = (int)(sy * u), orx = (int)(shw * u), ory = (int)(shh * u);
        for (int j = 0; j < NCTRL; j++) {
            if (j == i || !list[j].r) continue;
            float tx, ty, thw, thh; bool tcircle;
            editor_control_bounds(&list[j], j, profile, d_layout_custom[profile][j], d_aspect, &tx, &ty, &thw, &thh, &tcircle);
            (void)tcircle;
            if (fabsf(sx - tx) < shw + thw && fabsf(sy - ty) < shh + thh) {
                editor_draw_frame(profile, j, 0x46e34c4c);
            }
        }
        editor_draw_frame(profile, i, 0x7155d6e6);
        if (i == d_edit_selected) {
            editor_draw_text(editor_control_name(i), ox, (int)(sy * u - ory - 14), 2, 0xffe8f4f5);
            float hx = sx + shw, hy = sy + shh;
            if (hx + 0.055f > d_aspect) hx = sx - shw;
            int ix = (int)(hx * u), iy = (int)(hy * u);
            editor_outline_circle(ix, iy, (int)(0.027f * u), 0xff55d6e6);
            editor_line(ix - 5, iy + 5, ix + 5, iy - 5, 0xffeafcff);
            editor_line(ix + 5, iy - 5, ix + 1, iy - 4, 0xffeafcff);
            editor_line(ix + 5, iy - 5, ix + 4, iy - 1, 0xffeafcff);
        }
    }

    float x0, panel_w, button_w;
    editor_ui_geometry(d_aspect, &x0, &panel_w, &button_w);
    (void)button_w;
    if (d_editor_collapsed) {
        int tab_w = (int)(0.16f * u), tab_h = (int)(0.060f * u), left = (int)(d_aspect * u * 0.5f) - tab_w / 2;
        editor_fill_rect(left, (int)(0.012f * u), left + tab_w, (int)(0.012f * u) + tab_h, 0xd51b2936);
        editor_outline_rect(left, (int)(0.012f * u), left + tab_w, (int)(0.012f * u) + tab_h, 0x9955d6e6);
        editor_draw_text("DOWN", left + tab_w / 2, (int)(0.012f * u) + tab_h / 2, 2, 0xfff0f8fa);
    } else {
        static const float width[13] = {0.18f,0.06f,0.04f,0.10f,0.04f,0.07f,0.04f,0.16f,0.04f,0.07f,0.07f,0.07f,0.06f};
        const char *name = d_edit_selected < 0 ? "ALL" : editor_control_name(d_edit_selected);
        int size_value = editor_common_value(profile, false), opacity_value = editor_common_value(profile, true);
        char size_text[16], opacity_text[16];
        editor_value_text(size_text, "S", size_value);
        editor_value_text(opacity_text, "OPAC", opacity_value);
        bool any_hidden = false;
        for (int i = 0; i < NCTRL; i++) if (!d_visible[profile][i]) { any_hidden = true; break; }
        const char *labels[13] = {name, profile ? "MENU" : "GAME", "-", size_text, "+",
            (d_edit_selected >= 0 ? !d_visible[profile][d_edit_selected] : any_hidden) ? "SHOW" : "HIDE",
            "-", opacity_text, "+", d_reset_confirm ? "RESET?" : "RESET", "CANCEL", "DONE", "UP"};
        int y0 = (int)(0.018f * u), h = (int)(0.105f * u), x = (int)(x0 * u);
        int x1 = (int)((x0 + panel_w) * u);
        editor_fill_rect(x, y0, x1, y0 + h, 0xd6101822);
        editor_outline_rect(x, y0, x1, y0 + h, 0x9955d6e6);
        float pos = x0;
        for (int i = 0; i < 13; i++) {
            int ax = (int)(pos * u), aw = (int)(width[i] * panel_w * u);
            if (i == 11) editor_fill_rect(ax + 1, y0 + 1, ax + aw, y0 + h - 1, 0xd02a8794);
            else if (i == 9 || i == 10) editor_fill_rect(ax + 1, y0 + 1, ax + aw, y0 + h - 1, 0x821b2936);
            if (i > 0) editor_fill_rect(ax, y0 + 3, ax + 1, y0 + h - 3, 0x6655d6e6);
            editor_draw_text(labels[i], ax + aw / 2, y0 + h / 2, 2,
                             i == 0 ? 0xffa9e8ec : 0xfff0f5f8);
            pos += width[i] * panel_w;
        }
        if (d_editor_settings_open) {
            int sy = (int)(0.13f * u), sh = (int)(0.10f * u), sx = (int)(x0 * u), sw = (int)(panel_w * u);
            editor_fill_rect(sx, sy, sx + sw, sy + sh, 0xe0101822);
            editor_outline_rect(sx, sy, sx + sw, sy + sh, 0x9955d6e6);
            editor_draw_text(d_grid_enabled ? "GRID ON" : "GRID OFF", sx + sw / 6, sy + sh / 2, 2, 0xfff0f5f8);
            editor_draw_text(d_snap_enabled ? "SNAP ON" : "SNAP OFF", sx + sw / 2, sy + sh / 2, 2, 0xfff0f5f8);
            static const char *const sizes[3] = {"GRID S", "GRID M", "GRID L"};
            editor_draw_text(sizes[d_grid_size], sx + sw * 5 / 6, sy + sh / 2, 2, 0xfff0f5f8);
        }
    }
    if (d_edit_selected >= 0 && d_edit_value_kind && touch_now_ms() <= d_edit_value_until + 150) {
        int value = d_edit_value_kind == 1 ? editor_common_value(profile, false) : editor_common_value(profile, true);
        char text[20]; editor_value_text(text, d_edit_value_kind == 1 ? "SIZE" : "OPACITY", value);
        int len = (int)strlen(text), scale = 2, bw = (len * 6 + 4) * scale, bh = 11 * scale;
        float cx, cy, hw, hh; bool circle;
        editor_control_bounds(&list[d_edit_selected], d_edit_selected, profile,
                              d_layout_custom[profile][d_edit_selected], d_aspect, &cx, &cy, &hw, &hh, &circle);
        (void)circle;
        int x = (int)(cx * u), y = (int)((cy - hh - 0.08f) * u);
        if (y < bh + 4) y = (int)((cy + hh + 0.08f) * u);
        int alpha = touch_now_ms() > d_edit_value_until ? (int)(255.0f * (d_edit_value_until + 150 - touch_now_ms()) / 150.0f) : 220;
        if (alpha < 0) alpha = 0; if (alpha > 220) alpha = 220;
        editor_fill_rect(x - bw / 2, y - bh / 2, x + bw / 2, y + bh / 2, (uint32_t)alpha << 24 | 0x00101822);
        editor_outline_rect(x - bw / 2, y - bh / 2, x + bw / 2, y + bh / 2, (uint32_t)alpha << 24 | 0x0055d6e6);
        editor_draw_text(text, x, y, scale, (uint32_t)alpha << 24 | 0x00f0f8fa);
    }
}

static bool s_render_fade;

static void draw_all(void)
{
    size_t count = (size_t)s_w * s_h;
    s_frame_full = false;
    s_frame_nbox = 0;
    if (d_edit_mode) {
        s_render_valid = false;
        s_render_fade = false;
        s_frame_full = true;
        d_fade = 1.0f;
        draw_editor();
        return;
    }
    const int menu = d_layout_menu;
    const bool fading = d_layout_transition && d_layout_progress < 1.0f;
    if (fading) {
        /* The light animation of a change of controls: the new profile's art fades in. It is drawn straight (no
         * cached idle picture, which is opaque), the whole picture, for the few frames it lasts. */
        d_fade = d_layout_progress;
        s_incremental = false;
        draw_idle_layout(menu);
        draw_dynamic(menu);
        d_fade = 1.0f;
        draw_gear_icon();
        s_frame_full = true;
        s_render_fade = true;
    } else {
        d_fade = 1.0f;
        ensure_background(menu);
        bool incremental = s_render_valid && !s_render_fade && s_render_px == s_px && s_render_w == s_w &&
            s_render_h == s_h && s_render_menu == menu && s_render_bg_revision == d_layout_revision[menu] &&
            s_bg_valid[menu];
        s_incremental = incremental;
        if (incremental) {
            for (int i = 0; i < NCTRL; i++)
                s_need[i] = i != GEAR && dynamic_changed(i);
            /* a control that overlaps a restored box and is lit (or a stick's knob) has to be drawn again with it */
            for (bool grew = true; grew;) {
                grew = false;
                for (int i = 0; i < NCTRL; i++) {
                    const Ctrl *c = &d_ctrl[menu][i];
                    if (s_need[i] || i == GEAR || c->r <= 0 || !d_visible[menu][i] || CUT_HIDES(menu, i) || !(d_down[i] || c->kind == STICK))
                        continue;
                    Box bi = ctrl_box(menu, i);
                    for (int j = 0; j < NCTRL; j++)
                        if (s_need[j] && box_hit(bi, ctrl_box(menu, j))) {
                            s_need[i] = true;
                            grew = true;
                            break;
                        }
                }
            }
            bool gear_touched = false;
            Box gb = ctrl_box(menu, GEAR);
            for (int i = 0; i < NCTRL; i++)
                if (s_need[i]) {
                    Box b = ctrl_box(menu, i);
                    restore_box(menu, b);
                    if (box_hit(b, gb))
                        gear_touched = true;
                }
            draw_dynamic(menu);
            if (gear_touched && d_visible[menu][GEAR]) {
                restore_box(menu, gb);   /* (the idle picture has no gear: it goes over the restored part again) */
                draw_gear_icon();
            }
        } else {
            s_frame_full = true;
            if (s_bg_valid[menu])
                memcpy(s_px, s_bg[menu], sizeof(uint32_t) * count);
            else
                draw_idle_layout(menu);
            draw_dynamic(menu);
            draw_gear_icon();
        }
        s_render_fade = false;
    }
    s_incremental = false;
    s_render_valid = true;
    s_render_px = s_px;
    s_render_w = s_w; s_render_h = s_h; s_render_menu = menu;
    s_render_bg_revision = d_layout_revision[menu];
    memcpy(s_render_down, d_down, sizeof s_render_down);
    memcpy(s_render_stick, d_stick, sizeof s_render_stick);
    s_render_dpad = d_dpad;
}

/* ---- the picture's hand-over to the presenter ----
 *
 * The presenter keeps two buffers (FRAMES_IN_FLIGHT) and hands us the one of the frame, so "the picture as drawn last
 * time" was never in the buffer we were given: the incremental redraw never applied, and each change drew and
 * uploaded the whole window-sized picture (10 MB at 2400x1080) -- the drop in speed when playing with the
 * controls. The picture is now made in one buffer of our own (s_comp), and each presenter buffer is brought up to date
 * from it by copying only the boxes it has missed (they accumulate per buffer); the presenter uploads only the boxes
 * this draw changed (nv2a_overlay_changed). */
static uint32_t *s_comp;
static int s_comp_w, s_comp_h;
typedef struct {
    uint32_t *px;
    bool full;
    int n;
    Box b[MAXBOX];
} Slot;
static Slot s_slot[4];
static int s_report_n = -1;
static Box s_report[MAXBOX];

static void slots_all_full(void)
{
    for (int i = 0; i < 4; i++) {
        s_slot[i].full = true;
        s_slot[i].n = 0;
    }
}

static Slot *slot_for(uint32_t *px)
{
    for (int i = 0; i < 4; i++)
        if (s_slot[i].px == px)
            return &s_slot[i];
    for (int i = 0; i < 4; i++)
        if (!s_slot[i].px) {
            memset(&s_slot[i], 0, sizeof s_slot[i]);
            s_slot[i].px = px;
            s_slot[i].full = true;
            return &s_slot[i];
        }
    memset(&s_slot[0], 0, sizeof s_slot[0]);
    s_slot[0].px = px;
    s_slot[0].full = true;
    return &s_slot[0];
}

/* The buffer the picture is drawn in: ours, kept between calls; NULL when it can't be had (drawn in the presenter's) */
static uint32_t *comp_buffer(int w, int h)
{
    if (!s_comp || s_comp_w != w || s_comp_h != h) {
        free(s_comp);
        s_comp = calloc((size_t)w * h, sizeof(uint32_t));
        s_comp_w = w;
        s_comp_h = h;
        s_render_valid = false;
        slots_all_full();
    }
    return s_comp;
}

static void comp_sync(uint32_t *px, bool whole)
{
    size_t count = (size_t)s_comp_w * s_comp_h;
    Slot *cur = slot_for(px);
    for (int k = 0; k < 4; k++) {
        Slot *sl = &s_slot[k];
        if (!sl->px)
            continue;
        if (s_frame_full) {
            sl->full = true;
            sl->n = 0;
        } else if (!sl->full) {
            for (int i = 0; i < s_frame_nbox; i++) {
                if (sl->n == MAXBOX) {
                    sl->full = true;
                    sl->n = 0;
                    break;
                }
                sl->b[sl->n++] = s_frame_box[i];
            }
        }
    }
    if (whole || cur->full) {
        memcpy(px, s_comp, sizeof(uint32_t) * count);
        cur->full = false;
        cur->n = 0;
        s_report_n = -1;
        return;
    }
    for (int i = 0; i < cur->n; i++) {
        Box b = cur->b[i];
        for (int y = b.y0; y < b.y1; y++)
            memcpy(px + (size_t)y * s_comp_w + b.x0, s_comp + (size_t)y * s_comp_w + b.x0,
                   sizeof(uint32_t) * (size_t)(b.x1 - b.x0));
    }
    cur->n = 0;
    s_report_n = s_frame_nbox;
    memcpy(s_report, s_frame_box, sizeof(Box) * (size_t)s_frame_nbox);
}

/* The presenter's question right after nv2a_overlay_picture: where the picture differs from the one it last sent */
int nv2a_overlay_changed(int (*box)[4], int max)
{
    if (s_report_n < 0 || s_report_n > max)
        return -1;
    for (int i = 0; i < s_report_n; i++) {
        box[i][0] = s_report[i].x0;
        box[i][1] = s_report[i].y0;
        box[i][2] = s_report[i].x1;
        box[i][3] = s_report[i].y1;
    }
    return s_report_n;
}

/* The controls change between MENU and GAMEPLAY only after the wish has held for a moment: the game's own signals
 * (a menu running, a movie, a 2D frame) can flicker for a few frames, and each change clears the held touches. */
#define MENU_ENTER_MS 60
#define MENU_LEAVE_MS 250
typedef struct { int stable, cand; uint64_t since; } Debounce;
static int debounce(Debounce *d, int raw, uint64_t tick, bool forced, uint64_t enter_ms, uint64_t leave_ms)
{
    if (d->stable < 0 || forced) {
        d->stable = d->cand = raw;
        d->since = tick;
        return raw;
    }
    if (raw != d->cand) {
        d->cand = raw;
        d->since = tick;
    } else if (d->cand != d->stable && tick - d->since >= (d->cand ? enter_ms : leave_ms)) {
        d->stable = d->cand;
    }
    return d->stable;
}

/* Keep the cached gear available in touchscreen mode even when a physical controller hides the virtual pad. */
bool nv2a_layer_wanted(void)
{
    return true;
}

/* The presenter's call (xboxrecomp present_sdl.c), with the window's size: the picture drawn into px (at most
 * max pixels) when it changed since *serial (0: draw it whatever), its size. */
bool nv2a_overlay_picture(uint32_t win_w, uint32_t win_h, uint32_t *px, size_t max, uint32_t *ow, uint32_t *oh,
                          unsigned *serial)
{
    if (!win_w || !win_h)
        return false;
    const unsigned entry_serial = *serial;   /* (0: the presenter holds no picture, and takes this one whole) */
    bool controller = xbox_InputControllerPresent() != 0;
    /* Use native swapchain resolution for sharp controls; retain half-size fallback for >2560x1440. */
    int w = (int)win_w, h = (int)win_h;
    if ((size_t)w * h > max) {
        w = (int)(win_w / 2);
        h = (int)(win_h / 2);
    }
    if (!w || !h || (size_t)w * h > max)
        return false;
    extern int ngb_touch_menu_auto(void);   /* src/pc_menu.c */
    pthread_once(&s_layout_once, layout_init);
    int force = forced_layout();
    uint64_t tick = touch_now_ms();
    static Debounce deb_menu = { -1, -1, 0 }, deb_cut = { -1, -1, 0 };
    extern int ngb_touch_cutscene_auto(void);   /* src/pc_menu.c */
    int raw_menu = force >= 0 ? force : ngb_touch_menu_auto();
    int wanted_menu = debounce(&deb_menu, raw_menu, tick, force >= 0, MENU_ENTER_MS, MENU_LEAVE_MS);
    /* a cutscene or movie (never while a menu is up): only Start stays, to skip */
    int wanted_cut = debounce(&deb_cut, force < 0 && !raw_menu && !wanted_menu && ngb_touch_cutscene_auto(), tick,
                              force >= 0, 120, 250);
    static int logged_mode = -1;
    static int touch_log = -1;
    if (touch_log < 0)
        touch_log = getenv("NGB_TOUCH_LOG") != NULL;
    if (touch_log && logged_mode != wanted_menu) {
        fprintf(stderr, "[TOUCH] mode=%s setA=%d setB=%d\n",
                wanted_menu ? "MENU" : "GAMEPLAY", wanted_menu ? 0 : NCTRL, wanted_menu ? 18 : 0);
        logged_mode = wanted_menu;
    }
    pthread_mutex_lock(&s_lock);
    if (s_overlay_controller != (controller ? 1 : 0)) {
        s_overlay_controller = controller ? 1 : 0;
        s_serial++;
    }
    s_aspect = (float)win_w / (float)win_h;
    if (s_last_win_w != win_w || s_last_win_h != win_h) {
        s_last_win_w = win_w;
        s_last_win_h = win_h;
        s_serial++;
    }
    if (!s_layout_ready) {
        s_layout_menu = wanted_menu != 0;
        s_layout_from = s_layout_menu;
        s_layout_ready = true;
        if (s_edit_startup_request) {
            editor_begin_locked(s_layout_menu);
            s_edit_startup_request = false;
        }
    } else if (!s_edit_mode && wanted_menu != (int)s_layout_menu) {
        s_layout_from = s_layout_menu;
        s_layout_menu = wanted_menu != 0;
        /* Switch profiles atomically -- never blend classic menu art with VER40 gameplay art -- and show the new
         * one with a short fade-in (NGB_TOUCH_ANIMATIONS=0 turns it off). */
        s_layout_transition = animations_enabled();
        s_layout_transition_ms = tick;
        clear_touch_locked();
        s_serial++;
    }
    if (!s_edit_mode && (wanted_cut != 0) != s_cut) {
        s_cut = wanted_cut != 0;
        s_layout_revision[0]++;   /* (the idle picture of the gameplay layout is made again, with or without the rest) */
        if (s_cut)
            clear_touch_locked();
        s_serial++;
    }
    if (!s_edit_mode && !s_edit_gesture_fired && edit_gesture_count() == 2 && s_edit_gesture_since &&
        tick - s_edit_gesture_since >= 1000 && edit_gesture_zone(s_edit_gesture[0].x, s_edit_gesture[0].y, s_aspect) &&
        edit_gesture_zone(s_edit_gesture[1].x, s_edit_gesture[1].y, s_aspect)) {
        s_edit_gesture_fired = true;
        editor_begin_locked(s_layout_menu);
    }
    if (s_edit_mode && s_repeat_action >= 0 && tick >= s_repeat_next_ms) {
        bool held = false;
        for (int i = 0; i < MAX_FINGERS; i++)
            if (s_finger[i].used && s_finger[i].editing && s_finger[i].ui_action == s_repeat_action) { held = true; break; }
        if (held) {
            if (s_repeat_action == EDIT_UI_SIZE_DEC || s_repeat_action == EDIT_UI_SIZE_INC)
                editor_step_size_locked(s_repeat_action == EDIT_UI_SIZE_INC ? 0.05f : -0.05f);
            else
                editor_step_opacity_locked(s_repeat_action == EDIT_UI_OPACITY_INC ? 0.05f : -0.05f);
            s_repeat_count++;
            s_repeat_next_ms = tick + (s_repeat_count < 5 ? 130 : 80);
            s_serial++;
        } else {
            s_repeat_action = -1;
        }
    }
    if (s_edit_mode && s_edit_value_kind && tick >= s_edit_value_until) {
        if (tick >= s_edit_value_until + 150) s_edit_value_kind = 0;
        s_serial++;
    }
    if (s_layout_transition) {
        if (tick - s_layout_transition_ms >= FADE_MS) {
            s_layout_transition = false;
            s_layout_from = s_layout_menu;
            s_serial++;
        } else {
            s_serial++;   /* redraw the cross-fade on each presenter call */
        }
    }
    unsigned now = s_serial;
    bool changed = *serial != now;
    if (changed) {
        memcpy(d_down, s_down, sizeof d_down);
        memcpy(d_stick, s_stick, sizeof d_stick);
        d_dpad = s_dpad;
        d_aspect = s_aspect;
        d_layout_menu = s_layout_menu;
        d_cut = s_cut && !s_edit_mode;
        d_layout_from = s_layout_from;
        d_layout_transition = s_layout_transition;
        d_layout_progress = transition_progress(tick);
        d_edit_mode = s_edit_mode;
        d_edit_profile = s_edit_mode ? s_edit_profile : s_layout_menu;
        d_edit_selected = s_edit_selected;
        d_edit_group_mode = s_edit_group_mode;
        d_edit_content_revision = s_edit_content_revision;
        memcpy(d_visible, s_visible, sizeof d_visible);
        d_editor_collapsed = s_editor_collapsed;
        d_grid_enabled = s_grid_enabled; d_snap_enabled = s_snap_enabled;
        d_editor_settings_open = s_editor_settings_open; d_grid_size = s_grid_size;
        d_edit_value_kind = s_edit_value_kind; d_edit_value_until = s_edit_value_until;
        d_reset_confirm = s_reset_confirm;
        memcpy(d_ctrl[0], s_game_ctrl, sizeof s_game_ctrl);
        memcpy(d_ctrl[1], s_menu_ctrl, sizeof s_menu_ctrl);
        memcpy(d_opacity, s_opacity, sizeof d_opacity);
        memcpy(d_layout_custom, s_layout_custom, sizeof d_layout_custom);
        memcpy(d_layout_revision, s_layout_revision, sizeof d_layout_revision);
    }
    pthread_mutex_unlock(&s_lock);
    *ow = (uint32_t)w;
    *oh = (uint32_t)h;
    if (changed) {
        s_px = px;
        s_w = w;
        s_h = h;
        if (!d_edit_mode && s_editor_bg) {
            free(s_editor_bg);
            s_editor_bg = NULL;
            s_editor_bg_w = s_editor_bg_h = 0;
            s_editor_bg_profile = -1;
            s_editor_bg_valid = false;
        }
        if (controller && !d_edit_mode) {
            memset(s_px, 0, sizeof(uint32_t) * (size_t)s_w * s_h);
            d_fade = 1.0f;
            draw_gear_icon();
            s_render_valid = false;   /* (the presenter's buffer was drawn in: ours no longer matches it) */
            slots_all_full();
            s_report_n = -1;
        } else if (comp_buffer(w, h)) {
            s_px = s_comp;
            draw_all();
            comp_sync(px, entry_serial == 0);
        } else {
            draw_all();   /* (no memory for ours: the presenter's, whole each time) */
            slots_all_full();
            s_report_n = -1;
        }
        *serial = now;
    }
    return true;
}
