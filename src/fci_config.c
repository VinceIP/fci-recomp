/* fci.ini (template: src/fci.ini), read when the game starts without arguments: each key becomes the
 * RECOMP_* option the code reads. Also the session logs, one per session in log-dir. */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "fci_display.h"
#include "fci_image.h"

#define SESSION_END "[FCI] session ended normally"
/* the project's match list, as the fci.ini template shows it; a player's network-list replaces it */
#define FCI_NET_LIST_DEFAULT "https://fci-hostlist.fci-recomp.workers.dev"

/* what fci.ini got wrong, printed once the log is open */
static char warnings[2048];

static void warn(const char *what, const char *key)
{
    size_t used = strlen(warnings);
    snprintf(warnings + used, sizeof warnings - used, "[FCI] fci.ini: %s %s\n", what, key);
}

/* ini key -> runtime option, value passed on unchanged unless noted in translate() */
static const struct {
    const char *key, *option;
} keys[] = {
        {"log-input", "RECOMP_INPUT_LOG"},
        {"game-log", "RECOMP_FCI_GAME_LOG"},
        {"display-borderless", "RECOMP_FCI_FULLSCREEN"},
        {"display-dimensions", "RECOMP_FCI_WINDOW"},
        {"display-aspect", "RECOMP_FCI_ASPECT"},
        {"display-vsync", "RECOMP_FCI_VSYNC"},
        {"display-show-fps", "RECOMP_FCI_SHOW_FPS"},
        {"display-fov", "RECOMP_FCI_FOV"},
        {"skip-intro-movies", "RECOMP_FCI_SKIP_INTROS"},
        {"instincts-maps", "RECOMP_FCI_INSTINCTS_MAPS"},
        {"gfx-res-scale", "RECOMP_FCI_XBR_SCALE"},
        {"gfx-anisotropic-filtering", "RECOMP_FCI_XBR_ANISO"},
        {"gfx-ssao", "RECOMP_FCI_XBR_AO"},
        {"gfx-ssao-strength", "RECOMP_FCI_XBR_AO_STRENGTH"},
        {"gfx-ssao-radius", "RECOMP_FCI_XBR_AO_RADIUS"},
        {"gfx-aa", "RECOMP_FCI_XBR_AA"},
        {"gfx-shadow-scale", "RECOMP_FCI_XBR_SHADOW_SCALE"},
        {"gfx-shadow-filter", "RECOMP_FCI_XBR_SHADOW_FILTER"},
        {"texture-dump", "RECOMP_FCI_XBR_TEXTURE_DUMP"},
        {"texture-packs", "RECOMP_FCI_XBR_TEXTURE_PACKS"},
        {"gfx-fog", "RECOMP_FCI_XBR_FOG"},
        {"gfx-water", "RECOMP_FCI_XBR_WATER"},
        {"gfx-water-reflection", "RECOMP_FCI_XBR_WATER_REFLECT"},
        {"predator-disc", "RECOMP_FCI_PREDATOR_DISC"},
        {"gfx-bloom", "RECOMP_CVAR_r_glow"},
        {"gfx-player-shadow", "RECOMP_FCI_PLAYER_SHADOW"},
        {"gfx-damage-blur", "RECOMP_FCI_BLUR_TEXTURE"},
        {"debug-shadow-volume", "RECOMP_FCI_XBR_SHADOW_VOLUME"},
        {"gfx-object-draw-distance", "RECOMP_CVAR_e_obj_view_dist_ratio"},
        {"gfx-object-lod-distance", "RECOMP_CVAR_e_obj_lod_ratio"},
        {"gfx-foliage-lod", "RECOMP_CVAR_e_obj_sprite_switch_dist_ratio"},
        {"audio-reverb", "RECOMP_FCI_REVERB"},
        {"gfx-grass-distance", "RECOMP_FCI_GRASS_DISTANCE"},
        {"gfx-terrain-distance", "RECOMP_FCI_TERRAIN_DISTANCE"},
        {"controls-mouse-keyboard", "RECOMP_KEYBOARD"},
        {"controls-vibration", "RECOMP_VIBRATION"},
        {"quicksave-key", "RECOMP_QUICKSAVE_KEY"},
        {"quickload-key", "RECOMP_QUICKLOAD_KEY"},
        {"fog-toggle-key", "RECOMP_FOG_TOGGLE_KEY"},
        {"input-recording", "RECOMP_FCI_INPUT_RECORDING"},
        {"record-key", "RECOMP_FCI_RECORD_KEY"},
        {"controls-walk-speed", "RECOMP_WALK_SCALE"},
        {"controls-wheel-hold-ms", "RECOMP_WHEEL_HOLD_MS"},
        {"controls-mouse-sensitivity", "RECOMP_MOUSE_SENSITIVITY"},
        {"controls-mouse-degrees", "RECOMP_MOUSE_DEGREES"},
        {"controls-mouse-aim", "RECOMP_MOUSE_AIM"},
        {"controls-mouse-aim-assist", "RECOMP_MOUSE_AIM_ASSIST"},
        {"controls-mouse-y-scale", "RECOMP_MOUSE_Y_SCALE"},
        {"controls-mouse-invert-y", "RECOMP_MOUSE_INVERT_Y"},
        {"controls-mouse-capture", "RECOMP_MOUSE_CAPTURE"},
        {"controls-mouse-stick-curve", "RECOMP_MOUSE_CURVE"},
        {"controls-mouse-stick-deadzone", "RECOMP_MOUSE_DEADZONE"},
        {"controls-mouse-stick-window-ms", "RECOMP_MOUSE_WINDOW_MS"},
        {"predator-drop-folder", "RECOMP_FCI_PREDATOR_DROP"},
};

/* controls-bind-<name> -> RECOMP_BIND_<CONTROL> (fci_input.c) */
static const struct {
    const char *name, *control;
} binds[] = {
        {"forward", "FORWARD"},
        {"backwards", "BACKWARD"},
        {"strafe-left", "STRAFE_LEFT"},
        {"strafe-right", "STRAFE_RIGHT"},
        {"walk", "WALK"},
        {"look-up", "LOOK_UP"},
        {"look-down", "LOOK_DOWN"},
        {"look-left", "LOOK_LEFT"},
        {"look-right", "LOOK_RIGHT"},
        {"rt", "RT"},
        {"lt", "LT"},
        {"rs", "RS"},
        {"ls", "LS"},
        {"a", "A"},
        {"b", "B"},
        {"x", "X"},
        {"y", "Y"},
        {"black", "BLACK"},
        {"white", "WHITE"},
        {"start", "START"},
        {"back", "BACK"},
        {"dpad-up", "DPAD_UP"},
        {"dpad-right", "DPAD_RIGHT"},
        {"dpad-down", "DPAD_DOWN"},
        {"dpad-left", "DPAD_LEFT"},
};

/* the runtime option for one ini line, in out; 0 when the line sets nothing (auto, an unknown key) */
/* the runtime option an fci.ini key sets (fci_settings_menu.c applies menu changes through it); NULL if none */
const char *fci_config_option_of(const char *key)
{
    for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++)
        if (!_stricmp(key, keys[i].key))
            return keys[i].option;
    return NULL;
}

/* fci.ini beside the executable, where the settings menu saves */
const char *fci_config_ini_path(void)
{
    static char path[MAX_PATH];
    if (!path[0]) {
        char *slash;
        GetModuleFileNameA(NULL, path, sizeof path);
        if ((slash = strrchr(path, '\\')) != NULL)
            slash[1] = 0;
        strncat(path, "fci.ini", sizeof path - strlen(path) - 1);
    }
    return path;
}

static int translate(const char *key, const char *value, char *out, size_t size)
{
    size_t i;
    if (!strncmp(key, "RECOMP_", 7)) {
        snprintf(out, size, "%s=%s", key, value);
        return 1;
    }
    if (!strncmp(key, "controls-bind-", 14)) {
        for (i = 0; i < sizeof binds / sizeof binds[0]; i++)
            if (!_stricmp(key + 14, binds[i].name)) {
                snprintf(out, size, "RECOMP_BIND_%s=%s", binds[i].control, value);
                return 1;
            }
        warn("unknown control", key);
        return 0;
    }
    for (i = 0; i < sizeof keys / sizeof keys[0]; i++) {
        if (_stricmp(key, keys[i].key))
            continue;
        if (!_stricmp(value, "auto")
            && (!strcmp(keys[i].key, "display-dimensions") || !strcmp(keys[i].key, "gfx-shadow-scale")))
            return 0; /* the runtime's own default */
        if (!strcmp(keys[i].key, "display-aspect")) {
            static char aspect[16];
            value = fci_normalize_aspect(value, aspect, sizeof aspect) ? aspect : "4:3";
        }
        if (!strcmp(keys[i].key, "gfx-ssao"))
            value = atoi(value) ? "1" : "0"; /* the debug views (2, 3) stay developer options */
        snprintf(out, size, "%s=%s", keys[i].option, value);
        return 1;
    }
    warn("unknown option", key);
    return 0;
}

static void make_dirs(const char *path)
{
    char buf[MAX_PATH];
    char *p;
    snprintf(buf, sizeof buf, "%s", path);
    for (p = buf + 3; *p; p++) /* past the drive, "C:\" */
        if (*p == '\\' || *p == '/') {
            char c = *p;
            *p = 0;
            CreateDirectoryA(buf, NULL);
            *p = c;
        }
    CreateDirectoryA(buf, NULL);
}

static void expand(const char *in, char *out, size_t size)
{
    size_t n;
    if (!ExpandEnvironmentStringsA(in, out, (DWORD)size))
        snprintf(out, size, "%s", in);
    n = strlen(out);
    while (n > 3 && (out[n - 1] == '\\' || out[n - 1] == '/'))
        out[--n] = 0;
}

static int by_name(const void *a, const void *b) { return strcmp((const char *)a, (const char *)b); }

/* delete the oldest logs until a new one fits in limit; clean exits are kept too, so a tester can
 * send the log of a session that went wrong without crashing */
static void prune_logs(const char *dir, int limit)
{
    static char names[512][MAX_PATH];
    char pattern[MAX_PATH], path[MAX_PATH];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    int n = 0, i, kept = 0;
    snprintf(pattern, sizeof pattern, "%s\\fci-*.log", dir);
    if ((h = FindFirstFileA(pattern, &fd)) == INVALID_HANDLE_VALUE)
        return;
    do {
        if (!strstr(fd.cFileName, "-kernel.log") && n < 512)
            snprintf(names[n++], MAX_PATH, "%s", fd.cFileName);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    qsort(names, (size_t)n, MAX_PATH, by_name); /* the names hold the start time: oldest first */
    for (i = n - 1; i >= 0; i--) {
        int drop;
        snprintf(path, sizeof path, "%s\\%s", dir, names[i]);
        drop = limit > 0 && kept >= limit - 1;
        if (!drop) {
            kept++;
            continue;
        }
        DeleteFileA(path);
        snprintf(path, sizeof path, "%s\\%.*s-kernel.log", dir, (int)(strlen(names[i]) - 4), names[i]);
        DeleteFileA(path);
    }
}

/* log=<file>: the previous sessions move to <file>.1, .2, ... so a new start does not erase them; limit
 * counts the new one too, as for log-dir (0: unlimited, kept to 100) */
static void rotate_log(const char *file, int limit)
{
    char from[MAX_PATH], to[MAX_PATH];
    int keep = limit > 0 ? limit - 1 : 100, i;
    if (keep <= 0) {
        DeleteFileA(file);
        return;
    }
    snprintf(to, sizeof to, "%s.%d", file, keep);
    DeleteFileA(to);
    for (i = keep - 1; i >= 1; i--) {
        snprintf(from, sizeof from, "%s.%d", file, i);
        snprintf(to, sizeof to, "%s.%d", file, i + 1);
        MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING);
    }
    snprintf(to, sizeof to, "%s.1", file);
    MoveFileExA(file, to, MOVEFILE_REPLACE_EXISTING);
}

/* the session's log (and the kernel's trace with verbosity 2), when there is no console to print to */
static void open_session_log(const char *dir, int verbosity, int limit, const char *fixed)
{
    char path[MAX_PATH], kernel[MAX_PATH];
    HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
    if (err && err != INVALID_HANDLE_VALUE && GetFileType(err) != FILE_TYPE_UNKNOWN) {
        if (verbosity == 0)
            _putenv("RECOMP_KERNEL_LOG_FILE=NUL");
        return; /* a console: the log stays there */
    }
    if (verbosity == 0) {
        freopen("NUL", "w", stderr);
        freopen("NUL", "w", stdout);
        _putenv("RECOMP_KERNEL_LOG_FILE=NUL");
        return;
    }
    if (fixed) { /* the older log=<file> */
        rotate_log(fixed, limit);
        snprintf(path, sizeof path, "%s", fixed);
        snprintf(kernel, sizeof kernel, "NUL");
    } else {
        time_t now = time(NULL);
        struct tm t;
        char stem[64];
        localtime_s(&t, &now);
        strftime(stem, sizeof stem, "fci-%Y%m%d-%H%M%S", &t);
        make_dirs(dir);
        prune_logs(dir, limit);
        snprintf(path, sizeof path, "%s\\%s.log", dir, stem);
        if (verbosity >= 2)
            snprintf(kernel, sizeof kernel, "%s\\%s-kernel.log", dir, stem);
        else
            snprintf(kernel, sizeof kernel, "NUL");
    }
    _putenv_s("RECOMP_KERNEL_LOG_FILE", kernel);
    SetEnvironmentVariableA("RECOMP_FCI_RELAUNCH_LOG", path); /* relaunched instances append */
    _putenv("RECOMP_FCI_LOG_SESSION=1");                      /* fci_log_session_end marks a clean exit */
    freopen(path, "w", stderr);
    freopen(path, "a", stdout);
}

/* the window was closed: the log says so, to tell a clean exit from a crash */
void fci_log_session_end(void)
{
    const char *on = getenv("RECOMP_FCI_LOG_SESSION");
    if (on && *on == '1') {
        fprintf(stderr, "%s\n", SESSION_END);
        fflush(stderr);
    }
}

int fci_default_launch;

/* Started without arguments: the arguments come from fci.ini. Defaults: the game files in "game" beside
 * the executable, saves and logs under the title's %APPDATA% folder (FCI_APPDATA), host Direct3D and
 * DirectSound. */
void fci_config_load(int *argc, char ***argv)
{
    static char exe_dir[MAX_PATH], xbe[MAX_PATH], game[MAX_PATH], save[MAX_PATH], log_dir[MAX_PATH];
    static char fixed_log[MAX_PATH], shader_cache[MAX_PATH], shader_cache_arg[MAX_PATH + 32];
    static char mods_dir[MAX_PATH], mods_dir_arg[MAX_PATH + 32];
    static char lines[96][512], rate_arg[64], hub_arg[300], lan_arg[40], list_arg[300], peers_arg[300],
            menu_arg[40];
    static char *args[128];
    int n = 0, opts = 0, i, have_ini = 0, verbosity = 1, limit = 3, cap = 1;
    int network_menu = -1, list_set = 0, blur_set = 0;
    double rate = 30;
    char blur_alias[32] = ""; /* the pre-rename debug-mystery-blur, used only if gfx-damage-blur is absent */
    char ini[MAX_PATH], *slash;
    FILE *f;

    if (*argc >= 4)
        return;
    fci_default_launch = 1;
    GetModuleFileNameA(NULL, exe_dir, sizeof exe_dir);
    if ((slash = strrchr(exe_dir, '\\')) != NULL)
        *slash = 0;
    snprintf(game, sizeof game, "%s\\game", exe_dir);
    expand("%APPDATA%\\" FCI_APPDATA "\\profile", save, sizeof save);
    expand("%APPDATA%\\" FCI_APPDATA "\\logs", log_dir, sizeof log_dir);
    expand("%APPDATA%\\" FCI_APPDATA "\\shader-cache", shader_cache, sizeof shader_cache);
    xbe[0] = fixed_log[0] = mods_dir[0] = 0;
    if (!_stricmp(FCI_IMAGE_FILENAME, "default.xbe")) /* the game, not the map editor */
        snprintf(list_arg, sizeof list_arg, "RECOMP_FCI_NET_LIST=%s", FCI_NET_LIST_DEFAULT);
    snprintf(ini, sizeof ini, "%s\\fci.ini", exe_dir);
    if ((f = fopen(ini, "r")) != NULL) {
        char line[512];
        have_ini = 1;
        while (fgets(line, sizeof line, f)) {
            char *key = line, *v, *e;
            while (*key == ' ' || *key == '\t')
                key++;
            if (!*key || *key == '#' || *key == ';' || !(v = strchr(key, '=')))
                continue;
            for (e = v; e > key && (e[-1] == ' ' || e[-1] == '\t'); e--)
                ;
            *e = 0;
            v++;
            while (*v == ' ' || *v == '\t')
                v++;
            if ((e = strchr(v, ';')) != NULL) /* a note after the value: "MOUSE1 ; fire weapon" */
                *e = 0;
            for (e = v + strlen(v);
                 e > v && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' ' || e[-1] == '\t');)
                *--e = 0;
            if (!_stricmp(key, "save-dir") || !_stricmp(key, "save"))
                expand(v, save, sizeof save);
            else if (!_stricmp(key, "log-dir"))
                expand(v, log_dir, sizeof log_dir);
            else if (!_stricmp(key, "shader-cache"))
                expand(v, shader_cache, sizeof shader_cache);
            else if (!_stricmp(key, "mods-dir"))
                expand(v, mods_dir, sizeof mods_dir);
            else if (!_stricmp(key, "log-verbosity"))
                verbosity = atoi(v);
            else if (!_stricmp(key, "log-limit"))
                limit = atoi(v);
            else if (!_stricmp(key, "log"))
                expand(v, fixed_log, sizeof fixed_log);
            else if (!_stricmp(key, "game-dir") || !_stricmp(key, "game"))
                expand(v, game, sizeof game);
            else if (!_stricmp(key, "xbe"))
                expand(v, xbe, sizeof xbe);
            else if (!_stricmp(key, "display-frame-rate"))
                rate = !strcmp(v, "0") || !_stricmp(v, "unlimited") ? 0 : atof(v) > 0 ? atof(v) : 30;
            else if (!_stricmp(key, "engine-update-cap"))
                cap = atoi(v) != 0;
            else if (!_stricmp(key, "network-hub")) {
                if (v[0])
                    snprintf(hub_arg, sizeof hub_arg, "RECOMP_FCI_NET=%s", v);
            } else if (!_stricmp(key, "network-lan")) {
                if (v[0] && strcmp(v, "0"))
                    snprintf(lan_arg, sizeof lan_arg, "RECOMP_FCI_NET_LAN=1");
            } else if (!_stricmp(key, "network-list")) {
                list_set = 1;
                if (v[0])
                    snprintf(list_arg, sizeof list_arg, "RECOMP_FCI_NET_LIST=%s", v);
                else
                    list_arg[0] = 0; /* "network-list =" turns internet play off */
            } else if (!_stricmp(key, "network-peers")) {
                if (v[0])
                    snprintf(peers_arg, sizeof peers_arg, "RECOMP_FCI_NET_PEERS=%s", v);
            } else if (!_stricmp(key, "network-menu")) {
                network_menu = v[0] && strcmp(v, "0");
            } else if (!_stricmp(key, "gfx-damage-blur")) {
                blur_set = 1;
                if (opts < 96 && translate(key, v, lines[opts], sizeof lines[0]))
                    opts++;
            } else if (!_stricmp(key, "debug-mystery-blur")) {
                /* the pre-rename key: remembered, applied below only if gfx-damage-blur is absent */
                snprintf(blur_alias, sizeof blur_alias, "%s", v);
            } else if (opts < 96 && translate(key, v, lines[opts], sizeof lines[0]))
                opts++;
        }
        fclose(f);
    }
    if (blur_alias[0] && !blur_set && opts < 96
        && translate("gfx-damage-blur", blur_alias, lines[opts], sizeof lines[0]))
        opts++;
    if (verbosity < 0)
        verbosity = 0;
    if (verbosity > 2)
        verbosity = 2;
    if (!xbe[0])
        snprintf(xbe, sizeof xbe, "%s\\%s", game, FCI_IMAGE_FILENAME);
    make_dirs(save);
    open_session_log(log_dir, fixed_log[0] ? 2 : verbosity, limit, fixed_log[0] ? fixed_log : NULL);
    args[n++] = (*argv)[0];
    args[n++] = xbe;
    args[n++] = game;
    args[n++] = save;
    args[n++] = "RECOMP_FCI_XBR=1";
    args[n++] = "RECOMP_USB=1";
    args[n++] = "RECOMP_KEYBOARD=1";
    /* the players' defaults, as fci.ini shows them; tests and tools keep the original game's look */
    args[n++] = "RECOMP_FCI_XBR_SCALE=auto";
    args[n++] = "RECOMP_FCI_XBR_ANISO=16";
    args[n++] = "RECOMP_FCI_XBR_AO=1";
    args[n++] = "RECOMP_FCI_XBR_AA=1";
    args[n++] = "RECOMP_FCI_XBR_SHADOW_FILTER=1";
    args[n++] = "RECOMP_FCI_PLAYER_SHADOW=1"; /* gfx-player-shadow */
    args[n++] = "RECOMP_CVAR_e_obj_view_dist_ratio=64";
    args[n++] = "RECOMP_CVAR_e_obj_lod_ratio=16";
    args[n++] = "RECOMP_CVAR_e_obj_sprite_switch_dist_ratio=16";
    args[n++] = "RECOMP_FCI_GRASS_DISTANCE=64";
    args[n++] = "RECOMP_FCI_TERRAIN_DISTANCE=full";
    /* Verbose also logs the game's own log and the controller (backlog 113) */
    if (verbosity >= 2 || fixed_log[0]) {
        args[n++] = "RECOMP_FCI_GAME_LOG=1";
        args[n++] = "RECOMP_INPUT_LOG=1";
    }
    if (shader_cache[0]) {
        snprintf(shader_cache_arg, sizeof shader_cache_arg, "RECOMP_FCI_XBR_SHADER_CACHE=%s", shader_cache);
        args[n++] = shader_cache_arg;
    }
    if (!mods_dir[0])
        snprintf(mods_dir, sizeof mods_dir, "%s\\mods", exe_dir);
    snprintf(mods_dir_arg, sizeof mods_dir_arg, "RECOMP_FCI_XBR_MODS_DIR=%s", mods_dir);
    args[n++] = mods_dir_arg;
    /* experimental frame rates: capped, the game keeps its 30 updates and the
       frames in between are blended from its last two; uncapped, the game itself runs at the rate */
    /* the network keys: one link at a time (the card refuses two and says so). network-menu is not a
     * link (no transport at boot): it does not set cap, the 30-updates lock engages on the pick. */
    {
        if (!list_set && (hub_arg[0] || lan_arg[0] || peers_arg[0]))
            list_arg[0] = 0; /* the default list gives way to a link the player chose */
        if (network_menu == 1
            || (network_menu < 0 && list_arg[0] && !hub_arg[0] && !lan_arg[0] && !peers_arg[0]
                && !_stricmp(FCI_IMAGE_FILENAME, "default.xbe")))
            snprintf(menu_arg, sizeof menu_arg, "RECOMP_FCI_NET_MENU=1");
        char *nets[] = {hub_arg, lan_arg, list_arg, peers_arg, menu_arg};
        int k;
        for (k = 0; k < 5; k++)
            if (nets[k][0]) {
                args[n++] = nets[k];
                /* online every player runs the Xbox's 30 updates: physics and AI depend on the rate. A list in
                 * menu mode starts no transport at boot; the pacer locks the rate when the pick starts one */
                if (k < 4 && !(k == 2 && menu_arg[0]))
                    cap = 1;
            }
    }
    if (rate == 0 || rate > 30) {
        if (cap)
            snprintf(rate_arg, sizeof rate_arg, "RECOMP_FCI_XBR_REPLAY=%g", rate ? rate : 1000);
        else if (rate)
            snprintf(rate_arg, sizeof rate_arg, "RECOMP_FCI_XBR_FPS=%g", rate);
        else
            snprintf(rate_arg, sizeof rate_arg, "RECOMP_FCI_XBR_UNLOCK=1");
        args[n++] = rate_arg;
    }
    for (i = 0; i < opts; i++)
        args[n++] = lines[i];
    args[n] = NULL;
    *argc = n;
    *argv = args;
    fprintf(stderr, "[FCI] started without arguments: %s (game %s, save %s, log verbosity %d)\n%s",
            have_ini ? ini : "no fci.ini, defaults", game, save, verbosity, warnings);
}
