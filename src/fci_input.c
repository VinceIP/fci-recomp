/* Mouse and keyboard as the controller on port 0, merged over a real pad: bindable controls, direct aim
 * on foot (fci_aim.c), the mouse as the right stick elsewhere. Options: src/fci.ini. */
#include <windows.h>
#include <ctype.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fci_image.h"

/* src/input/xinput_xbox.h, the state the runtime fills */
typedef struct {
    uint16_t wButtons;
    uint8_t analog[8]; /* A B X Y Black White LT RT */
    int16_t lx, ly, rx, ry;
} fci_gamepad;
typedef struct {
    uint32_t packet;
    fci_gamepad g;
} fci_input_state;

/* ---- controls and inputs ---- */
enum {
    C_A,
    C_B,
    C_X,
    C_Y,
    C_BLACK,
    C_WHITE,
    C_LT,
    C_RT, /* analog buttons, in order */
    C_DPAD_UP,
    C_DPAD_DOWN,
    C_DPAD_LEFT,
    C_DPAD_RIGHT,
    C_START,
    C_BACK,
    C_LS,
    C_RS, /* wButtons bits */
    C_FORWARD,
    C_BACKWARD,
    C_STRAFE_LEFT,
    C_STRAFE_RIGHT,
    C_LOOK_UP,
    C_LOOK_DOWN,
    C_LOOK_LEFT,
    C_LOOK_RIGHT,
    C_WALK,
    C_COUNT
};
static const char *const control_names[C_COUNT] = {
        "A",         "B",         "X",          "Y",         "BLACK",       "WHITE",        "LT",
        "RT",        "DPAD_UP",   "DPAD_DOWN",  "DPAD_LEFT", "DPAD_RIGHT",  "START",        "BACK",
        "LS",        "RS",        "FORWARD",    "BACKWARD",  "STRAFE_LEFT", "STRAFE_RIGHT", "LOOK_UP",
        "LOOK_DOWN", "LOOK_LEFT", "LOOK_RIGHT", "WALK",
};
/* defaults, a PC shooter's layout over the controller; every one can be rebound */
static const char *const control_defaults[C_COUNT] = {
        "SPACE,ENTER", "C,MOUSE4,BACKSPACE",
        "E,R",         "Q,WHEELUP,WHEELDOWN",
        "F",           "G",
        "MOUSE2",      "MOUSE1",
        "UP,1",        "DOWN,3",
        "LEFT,4",      "RIGHT,2",
        "ESCAPE",      "TAB",
        "LSHIFT",      "MOUSE3",
        "W",           "S",
        "A",           "D",
        "NONE",        "NONE",
        "NONE",        "NONE",
        "LCTRL",
};

/* inputs: virtual keys 0-255, then the mouse */
enum { IN_MOUSE1 = 256, IN_MOUSE2, IN_MOUSE3, IN_MOUSE4, IN_MOUSE5, IN_WHEELUP, IN_WHEELDOWN, IN_COUNT };

static const struct {
    const char *name;
    int code;
} input_names[] = {
        {"SPACE", VK_SPACE},     {"ENTER", VK_RETURN},
        {"ESCAPE", VK_ESCAPE},   {"ESC", VK_ESCAPE},
        {"TAB", VK_TAB},         {"BACKSPACE", VK_BACK},
        {"SHIFT", VK_SHIFT},     {"LSHIFT", VK_LSHIFT},
        {"RSHIFT", VK_RSHIFT},   {"CTRL", VK_CONTROL},
        {"LCTRL", VK_LCONTROL},  {"RCTRL", VK_RCONTROL},
        {"ALT", VK_MENU},        {"LALT", VK_LMENU},
        {"RALT", VK_RMENU},      {"CAPSLOCK", VK_CAPITAL},
        {"UP", VK_UP},           {"DOWN", VK_DOWN},
        {"LEFT", VK_LEFT},       {"RIGHT", VK_RIGHT},
        {"INSERT", VK_INSERT},   {"DELETE", VK_DELETE},
        {"HOME", VK_HOME},       {"END", VK_END},
        {"PGUP", VK_PRIOR},      {"PGDN", VK_NEXT},
        {"MINUS", VK_OEM_MINUS}, {"EQUALS", VK_OEM_PLUS},
        {"LBRACKET", VK_OEM_4},  {"RBRACKET", VK_OEM_6},
        {"SEMICOLON", VK_OEM_1}, {"APOSTROPHE", VK_OEM_7},
        {"COMMA", VK_OEM_COMMA}, {"PERIOD", VK_OEM_PERIOD},
        {"SLASH", VK_OEM_2},     {"BACKSLASH", VK_OEM_5},
        {"GRAVE", VK_OEM_3},     {"MOUSE1", IN_MOUSE1},
        {"MOUSE2", IN_MOUSE2},   {"MOUSE3", IN_MOUSE3},
        {"MOUSE4", IN_MOUSE4},   {"MOUSE5", IN_MOUSE5},
        {"WHEELUP", IN_WHEELUP}, {"WHEELDOWN", IN_WHEELDOWN},
};

static int parse_input(const char *s)
{
    size_t i;
    if (!s[0])
        return -1;
    if (!s[1] && ((s[0] >= 'A' && s[0] <= 'Z') || (s[0] >= '0' && s[0] <= '9')))
        return s[0];
    if ((s[0] == 'F') && s[1] >= '1' && s[1] <= '9') {
        int n = atoi(s + 1);
        if (n >= 1 && n <= 24)
            return VK_F1 + n - 1;
    }
    if (!strncmp(s, "NUMPAD", 6) && s[6] >= '0' && s[6] <= '9' && !s[7])
        return VK_NUMPAD0 + (s[6] - '0');
    for (i = 0; i < sizeof input_names / sizeof input_names[0]; i++)
        if (!strcmp(s, input_names[i].name))
            return input_names[i].code;
    return -1;
}

/* a single-key option (quicksave-key and the like): NONE turns it off, and so does a bad name, said in the log */
static int key_option(const char *env, const char *fallback)
{
    const char *v = getenv(env);
    if (!v || !*v)
        v = fallback;
    int code = parse_input(v);
    if (code < 0 && strcmp(v, "NONE"))
        fprintf(stderr, "[FCI] input: %s=%s is not a key name; that key stays off\n", env, v);
    return code;
}

#define MAX_BINDS 4
static int binds[C_COUNT][MAX_BINDS];
static struct {
    double sens, degrees, y_scale, curve, deadzone, walk;
    int aim, invert_y, window_ms, capture, wheel_ms, log, kbm, assist;
    int quicksave_key, quickload_key, fog_key, record_key; /* virtual key codes, -1 when unset */
} opt;

static double opt_num(const char *name, double fallback)
{
    const char *e = getenv(name);
    return e && *e ? atof(e) : fallback;
}

static void bind_control(int c, const char *spec)
{
    char buf[256], *tok, *next = NULL;
    int n = 0;
    for (int k = 0; k < MAX_BINDS; k++)
        binds[c][k] = -1;
    snprintf(buf, sizeof buf, "%s", spec);
    for (char *p = buf; *p; p++)
        *p = (char)toupper((unsigned char)*p);
    for (tok = strtok_s(buf, ", ", &next); tok; tok = strtok_s(NULL, ", ", &next)) {
        int code;
        if (!strcmp(tok, "NONE"))
            continue;
        if ((code = parse_input(tok)) < 0) {
            fprintf(stderr, "[FCI] input: RECOMP_BIND_%s: unknown input %s (ignored)\n", control_names[c],
                    tok);
            continue;
        }
        if (n < MAX_BINDS)
            binds[c][n++] = code;
    }
}

static INIT_ONCE config_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK load_config(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
    (void)once;
    (void)param;
    (void)ctx;
    for (int c = 0; c < C_COUNT; c++) {
        char name[64];
        const char *e;
        snprintf(name, sizeof name, "RECOMP_BIND_%s", control_names[c]);
        e = getenv(name);
        bind_control(c, e && *e ? e : control_defaults[c]);
    }
    opt.sens = opt_num("RECOMP_MOUSE_SENSITIVITY", 1.0);
    opt.degrees = opt_num("RECOMP_MOUSE_DEGREES", 0.05);
    opt.aim = opt_num("RECOMP_MOUSE_AIM", 1) != 0;
    opt.y_scale = opt_num("RECOMP_MOUSE_Y_SCALE", 1.0);
    opt.invert_y = opt_num("RECOMP_MOUSE_INVERT_Y", 0) != 0;
    opt.curve = opt_num("RECOMP_MOUSE_CURVE", 1.0);
    opt.deadzone = opt_num("RECOMP_MOUSE_DEADZONE", 0.0);
    opt.window_ms = (int)opt_num("RECOMP_MOUSE_WINDOW_MS", 33);
    opt.capture = opt_num("RECOMP_MOUSE_CAPTURE", 1) != 0;
    opt.walk = opt_num("RECOMP_WALK_SCALE", 0.5);
    opt.wheel_ms = (int)opt_num("RECOMP_WHEEL_HOLD_MS", 80);
    opt.log = opt_num("RECOMP_INPUT_LOG", 0) != 0;
    opt.kbm = opt_num("RECOMP_KEYBOARD", 0) != 0;
    opt.assist = opt_num("RECOMP_MOUSE_AIM_ASSIST", 0) != 0;
    opt.quicksave_key = key_option("RECOMP_QUICKSAVE_KEY", "F5");
    opt.quickload_key = key_option("RECOMP_QUICKLOAD_KEY", "F9");
    opt.record_key = key_option("RECOMP_FCI_RECORD_KEY", "F6");
    opt.fog_key = key_option("RECOMP_FOG_TOGGLE_KEY", "F8");
    if (opt.curve <= 0)
        opt.curve = 1.0;
    if (opt.window_ms < 4)
        opt.window_ms = 4;
    if (opt.window_ms > 500)
        opt.window_ms = 500;
    fprintf(stderr,
            "[FCI] input: mouse sensitivity %.2f (y %.2f%s), aim %s (%.4f degrees per count), stick "
            "curve %.2f, dead zone %.2f, window %d ms, capture %s\n",
            opt.sens, opt.y_scale, opt.invert_y ? ", inverted" : "", opt.aim ? "direct" : "stick",
            opt.degrees * opt.sens, opt.curve, opt.deadzone, opt.window_ms, opt.capture ? "on" : "off");
    fprintf(stderr, "[FCI] input: bindings");
    for (int c = 0; c < C_COUNT; c++) {
        fprintf(stderr, " %s=", control_names[c]);
        for (int k = 0, any = 0; k < MAX_BINDS; k++) {
            if (binds[c][k] < 0)
                continue;
            fprintf(stderr, "%s%d", any++ ? "+" : "", binds[c][k]);
        }
    }
    fprintf(stderr, "\n");
    return TRUE;
}

static void config(void) { InitOnceExecuteOnce(&config_once, load_config, NULL, NULL); }

/* ---- state from the window (its thread) ---- */
static volatile LONG down[IN_COUNT];
static volatile LONGLONG wheel_until[2]; /* up, down: held until this tick (ms) */
static volatile LONG captured;

#define MOTION_RING 1024
static struct {
    ULONGLONG t;
    int dx, dy;
} motion[MOTION_RING];
static unsigned motion_head;
static SRWLOCK motion_lock = SRWLOCK_INIT;

/* The device in use, for the aim assist (fci_aim.c):
 * the one with input now while the other has been idle a moment; both at once keep the last choice. */
#define DEVICE_IDLE_MS   250
#define MOUSE_DELIBERATE 4 /* mouse counts within 100 ms */
static volatile LONGLONG kbm_at, pad_at;

/* the real pad on port 0, before the keyboard is merged over it (patches/runtime/0036-pad-activity.patch).
 * Only a change counts: a press, or a stick or trigger crossing its threshold, so a resting thumb or a
 * drifting stick does not hold the pad as the device in use. */
void fci_input_pad(const fci_input_state *s)
{
    static uint32_t was;
    const fci_gamepad *g = &s->g;
    uint32_t now = g->wButtons & 0xFFu;
    for (int i = 0; i < 8; i++)
        if (g->analog[i] > 30) /* XInput's trigger threshold; the face buttons are 0 or 255 */
            now |= 1u << (8 + i);
    /* XInput's dead zones: left 7849, right 8689 */
    now |= (abs(g->lx) > 7849) << 16 | (abs(g->ly) > 7849) << 17 | (abs(g->rx) > 8689) << 18
           | (abs(g->ry) > 8689) << 19;
    if (now & ~was)
        pad_at = (LONGLONG)GetTickCount64();
    was = now;
}

/* 1 while the player uses mouse and keyboard, 0 on the pad (or before either was used) */
int fci_input_on_kbm(void)
{
    static volatile LONG on_kbm; /* the game thread (aim assist) and the render thread (prompts) both ask */
    LONGLONG now = (LONGLONG)GetTickCount64(), k = kbm_at, p = pad_at;
    config();
    if (!opt.kbm)
        return 0;
    if (!on_kbm && k && now - k < DEVICE_IDLE_MS && now - p >= DEVICE_IDLE_MS)
        on_kbm = 1;
    else if (on_kbm && p && now - p < DEVICE_IDLE_MS && now - k >= DEVICE_IDLE_MS)
        on_kbm = 0;
    return on_kbm;
}

/* a control's first input by the control's name ("A", "DPAD_UP"): a virtual key or IN_MOUSE1 on, -1 when
 * unbound; the button prompts show it (src/xbr/fci_glyphs.cpp) */
int fci_input_binding(const char *control)
{
    config();
    for (int c = 0; c < C_COUNT; c++)
        if (!strcmp(control, control_names[c]))
            return binds[c][0];
    return -1;
}

/* RECOMP_MOUSE_AIM_ASSIST=1 keeps the game's aim assist with mouse and keyboard */
int fci_input_assist_kept(void)
{
    config();
    return opt.assist;
}

/* a key the on-screen keyboard took for typing (fci_vkb.c): the keyboard is in use all the same */
void fci_input_typed(void) { kbm_at = (LONGLONG)GetTickCount64(); }

/* quick save and quick load: the configured key sets a one-shot request the frame boundary takes
 * (src/xbr/fci_quicksave.cpp). A press, not a hold: the flag is set on the key-down edge only. */
static volatile LONG quicksave_request, quickload_request, fog_request, record_request;

int fci_input_take_quicksave_request(void) { return InterlockedExchange(&quicksave_request, 0) != 0; }
int fci_input_take_quickload_request(void) { return InterlockedExchange(&quickload_request, 0) != 0; }
/* the fog toggle is taken at the frame boundary too, so a mode never changes inside a frame */
int fci_input_take_fog_request(void) { return InterlockedExchange(&fog_request, 0) != 0; }
/* input-recording's start and stop key (fci_record.c) */
int fci_input_take_record_request(void) { return InterlockedExchange(&record_request, 0) != 0; }
/* Instincts' game image (not its map editor): fci_quicksave.cpp has its addresses */
int fci_input_quicksave_supported(void)
{ return !_stricmp(FCI_IMAGE_FILENAME, "default.xbe") && !strcmp(FCI_TITLE_NAME, "Far Cry Instincts"); }

/* Evolution's game image (not its map editor): fci_quicksave.cpp has its addresses too */
int fci_input_evolution_game(void)
{
    return !_stricmp(FCI_IMAGE_FILENAME, "default.xbe")
           && !strcmp(FCI_TITLE_NAME, "Far Cry Instincts Evolution");
}

/* a key (virtual key, left/right resolved by the caller) or mouse button: the generic Shift/Ctrl/Alt follow */
void fci_input_key(int code, int is_down)
{
    if (code < 0 || code >= IN_COUNT)
        return;
    if (is_down) {
        kbm_at = (LONGLONG)GetTickCount64();
        config();
        if (code == opt.quicksave_key)
            InterlockedExchange(&quicksave_request, 1);
        else if (code == opt.quickload_key)
            InterlockedExchange(&quickload_request, 1);
        else if (code == opt.fog_key)
            InterlockedExchange(&fog_request, 1);
        else if (code == opt.record_key)
            InterlockedExchange(&record_request, 1);
    }
    if (InterlockedExchange(&down[code], is_down ? 1 : 0) != (is_down ? 1 : 0)) {
        extern void fci_record_key(int code, int down); /* fci_record.c: replays press it again */
        fci_record_key(code, is_down ? 1 : 0);
    }
    if (code == VK_LSHIFT || code == VK_RSHIFT)
        InterlockedExchange(&down[VK_SHIFT], down[VK_LSHIFT] | down[VK_RSHIFT]);
    if (code == VK_LCONTROL || code == VK_RCONTROL)
        InterlockedExchange(&down[VK_CONTROL], down[VK_LCONTROL] | down[VK_RCONTROL]);
    if (code == VK_LMENU || code == VK_RMENU)
        InterlockedExchange(&down[VK_MENU], down[VK_LMENU] | down[VK_RMENU]);
}

void fci_input_release_all(void)
{
    for (int i = 0; i < IN_COUNT; i++)
        InterlockedExchange(&down[i], 0);
}

void fci_input_wheel(int notches)
{
    config();
    if (notches)
        kbm_at = (LONGLONG)GetTickCount64();
    if (notches)
        wheel_until[notches > 0 ? 0 : 1] = (LONGLONG)GetTickCount64() + opt.wheel_ms;
}

/* direct aim (fci_aim.c): counts since the player's input step last took them */
#define AIM_LIVE_MS 250 /* the step ran this recently: the mouse aims directly */
static volatile LONG aim_dx, aim_dy;
static volatile LONGLONG aim_seen;

static int aim_live(void) { return opt.aim && (LONGLONG)GetTickCount64() - aim_seen < AIM_LIVE_MS; }

/* the player's input step, once a frame: the turn in degrees since the last one */
int fci_input_aim(float *yaw, float *pitch)
{
    LONGLONG now = (LONGLONG)GetTickCount64(), was = aim_seen;
    LONG dx, dy;
    config();
    if (!opt.aim)
        return 0;
    aim_seen = now;
    dx = InterlockedExchange(&aim_dx, 0);
    dy = InterlockedExchange(&aim_dy, 0);
    if (now - was >= AIM_LIVE_MS || (!dx && !dy))
        return 0; /* resuming: drop what was left over */
    *yaw = (float)(dx * opt.degrees * opt.sens);
    /* screen y grows down, and so does the game's pitch (looking down) */
    *pitch = (float)(dy * opt.degrees * opt.sens * opt.y_scale * (opt.invert_y ? -1 : 1));
    return 1;
}

static void mouse_motion(int dx, int dy)
{
    static LONGLONG bucket_at;
    static int bucket;
    LONGLONG now = (LONGLONG)GetTickCount64();
    if (now - bucket_at > 100) {
        bucket_at = now;
        bucket = 0;
    }
    bucket += abs(dx) + abs(dy);
    if (bucket >= MOUSE_DELIBERATE) /* less in 100 ms is a desk bump, not a player picking up the mouse */
        kbm_at = now;
    if (aim_live()) {
        InterlockedAdd(&aim_dx, dx);
        InterlockedAdd(&aim_dy, dy);
        return;
    }
    AcquireSRWLockExclusive(&motion_lock);
    motion[motion_head % MOTION_RING].t = GetTickCount64();
    motion[motion_head % MOTION_RING].dx = dx;
    motion[motion_head % MOTION_RING].dy = dy;
    motion_head++;
    ReleaseSRWLockExclusive(&motion_lock);
}

void fci_input_mouse_move(int dx, int dy)
{
    if (captured)
        mouse_motion(dx, dy);
}

/* RECOMP_FCI_CONTROL "mouse <dx> <dy>": motion as if from a captured mouse (test drivers) */
void fci_input_mouse_inject(int dx, int dy)
{
    config();
    mouse_motion(dx, dy);
}

int fci_input_capture_enabled(void)
{
    config();
    return opt.capture;
}
void fci_input_set_captured(int on) { InterlockedExchange(&captured, on ? 1 : 0); }
int fci_input_captured(void) { return captured != 0; }

/* ---- the controller state ---- */
static int held(int code)
{
    if (code == IN_WHEELUP || code == IN_WHEELDOWN)
        return (LONGLONG)GetTickCount64() < wheel_until[code - IN_WHEELUP];
    return down[code] != 0;
}

static int control(int c)
{
    for (int k = 0; k < MAX_BINDS; k++)
        if (binds[c][k] >= 0 && held(binds[c][k]))
            return 1;
    return 0;
}

static int16_t to_axis(double v)
{
    if (v > 1)
        v = 1;
    if (v < -1)
        v = -1;
    return (int16_t)lround(v * 32767.0);
}

/* mouse speed over the window, in counts per second, as a stick deflection */
static void mouse_stick(double *x, double *y)
{
    ULONGLONG now = GetTickCount64();
    long sx = 0, sy = 0;
    AcquireSRWLockShared(&motion_lock);
    for (unsigned i = 0; i < MOTION_RING && i < motion_head; i++) {
        unsigned at = (motion_head - 1 - i) % MOTION_RING;
        if (now - motion[at].t > (ULONGLONG)opt.window_ms)
            break;
        sx += motion[at].dx;
        sy += motion[at].dy;
    }
    ReleaseSRWLockShared(&motion_lock);
    {
        double per_s = 1000.0 / opt.window_ms;
        double vx = sx * per_s * opt.sens / 4000.0;
        double vy = -sy * per_s * opt.sens * opt.y_scale / 4000.0; /* screen y grows down, the stick's up */
        double mag = sqrt(vx * vx + vy * vy);
        if (opt.invert_y)
            vy = -vy;
        if (mag > 0) {
            double shaped = pow(mag > 1 ? 1 : mag, opt.curve);
            shaped = opt.deadzone + (1 - opt.deadzone) * shaped; /* a moving mouse is never inside it */
            vx = vx / mag * shaped;
            vy = vy / mag * shaped;
        }
        *x = vx;
        *y = vy;
    }
}

void fci_kbm_state(fci_input_state *s)
{
    static uint32_t packet;
    static ULONGLONG logged;
    double mx = 0, my = 0, lx, ly, len, scale;
    config();
    memset(s, 0, sizeof *s);
    for (int c = C_A; c <= C_RT; c++)
        s->g.analog[c - C_A] = control(c) ? 255 : 0;
    for (int c = C_DPAD_UP; c <= C_RS; c++)
        if (control(c))
            s->g.wButtons |= (uint16_t)(1u << (c - C_DPAD_UP));

    lx = (double)(control(C_STRAFE_RIGHT) - control(C_STRAFE_LEFT));
    ly = (double)(control(C_FORWARD) - control(C_BACKWARD));
    len = sqrt(lx * lx + ly * ly);
    scale = control(C_WALK) ? opt.walk : 1.0;
    if (len > 0) { /* diagonals as far as a stick reaches, not further */
        lx = lx / len * scale;
        ly = ly / len * scale;
    }
    s->g.lx = to_axis(lx);
    s->g.ly = to_axis(ly);

    if (control(C_LOOK_LEFT) || control(C_LOOK_RIGHT) || control(C_LOOK_UP) || control(C_LOOK_DOWN)) {
        mx = (double)(control(C_LOOK_RIGHT) - control(C_LOOK_LEFT));
        my = (double)(control(C_LOOK_UP) - control(C_LOOK_DOWN));
    } else if (!aim_live()) {
        mouse_stick(&mx, &my);
    }
    s->g.rx = to_axis(mx);
    s->g.ry = to_axis(my);
    s->packet = ++packet; /* the title's input layer looks for changes by packet number */

    if (opt.log && GetTickCount64() - logged >= 250) {
        logged = GetTickCount64();
        fprintf(stderr,
                "[FCI] input: buttons %04X analog %02X%02X%02X%02X%02X%02X%02X%02X L %d,%d R %d,%d%s\n",
                s->g.wButtons, s->g.analog[0], s->g.analog[1], s->g.analog[2], s->g.analog[3], s->g.analog[4],
                s->g.analog[5], s->g.analog[6], s->g.analog[7], s->g.lx, s->g.ly, s->g.rx, s->g.ry,
                captured ? " (mouse captured)" : "");
    }
}
