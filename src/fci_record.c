/* Input recording and replay for tests and benchmarks (tools/record2script.py, re/notes/FRAME-RATE.md).
 *
 * Every input is stamped with host milliseconds since the process started and replayed at the same time
 * from launch: menus, loading screens and play alike. The game's state plays no part in the timing.
 * RECOMP_FCI_RECORD=<file>: each controller report the title reads (when it changes), the direct mouse aim
 * of each game frame, keys and mouse buttons, the on-screen keyboard's keys and characters, a user exit,
 * and ten times a second the game's state (frames, polls, videos, clock, player and position: for reading
 * a run, not for the replay).
 * RECOMP_FCI_PLAYBACK=<file>: a replay (record2script.py) replaces the live controller reports and aim, and
 * presses its keys and closes the game at their recorded times. With both options the recording logs what
 * the replay did.
 * input-recording = 1 (RECOMP_FCI_INPUT_RECORDING): a player's own recordings. Every session records from
 * boot into <save>\..\recordings\session.rec beside a copy of the save as it was at boot; the record key
 * (record-key, F6) or L3+R3 marks a start and a stop on screen, and the stop keeps both in
 * recordings\<date-time>\. A user exit stops and keeps a recording in progress.
 * The game relaunches itself (story level starts, the map editor): each process is an instance,
 * RECOMP_FCI_REC_INSTANCE counts them, a recording appends an "instance" line and a replay plays only its
 * own instance's part, timed from that process's start. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <timeapi.h>

#include "recomp_types.h"

void fci_status_counts(long *presents, long *polls, long *frames3d, long *movies); /* fci_threads.c */
double fci_game_clock(void);                                                       /* fci_trace.c */
uint32_t fci_trace_player(void);                                                   /* fci_trace.c */
int fci_player_position(float xyz[3]);                                             /* fci_trace.c */

uint32_t fci_game_view(void); /* fci_threads.c */

/* the id of the entity the game view controls (Camera_BuildViews, re/notes/INPUT-CAMERA.md) and the player's
 * own entity's id; the same in both games (re/notes/FRAME-RATE.md) */
#ifndef FCI_VIEW_CONTROLLED
#define FCI_VIEW_CONTROLLED 0x30u
#endif
#ifndef FCI_ACTOR_ENTITY
#define FCI_ACTOR_ENTITY 0x4u
#endif
#ifndef FCI_ENTITY_ID
#define FCI_ENTITY_ID 0xA4u
#endif

#define REPORT 20
#define PADS   4

static SRWLOCK lock = SRWLOCK_INIT;
static FILE *rec;
static LARGE_INTEGER freq, start;
static int mode = -1; /* RECORDING | REPLAYING */
#define RECORDING 1
#define REPLAYING 2

/* replay: this instance's part, times in host ms from the process's start */
typedef struct {
    double ms;
    int pad;
    uint8_t report[REPORT];
} PadEntry;
typedef struct {
    double ms;
    float yaw, pitch;
} AimEntry;
typedef struct {
    double ms;
    char kind; /* k: key or mouse button (fci_input_key), v: on-screen keyboard key, c: typed character */
    int code, down;
} KeyEntry;
static PadEntry *pads;
static AimEntry *aims;
static KeyEntry *keys;
static int npads, naims, nkeys;
static double replay_end = 0.0, replay_quit = -1.0;
static int cursor[PADS] = {-1, -1, -1, -1}; /* each pad's report now */

static int instance = 1, last_instance = 1;         /* this process's instance and the replay's last */
static double window_ms0 = -1.0, window_ms1 = -1.0; /* the replay's marked window */
static int session, marking; /* input-recording's session file; between start and stop */
static HANDLE keeping;       /* the last stop's save copy, waited for at a quit */
static wchar_t rec_dir[MAX_PATH], session_rec[MAX_PATH], session_save[MAX_PATH];

void fci_show_notice(const char *msg);   /* xbr/fci_quicksave.cpp */
int fci_input_take_record_request(void); /* fci_input.c */
void fci_input_key(int code, int down);  /* fci_input.c */
int fci_vkb_key(int vk);                 /* fci_vkb.c */
void fci_vkb_char(unsigned c);           /* fci_vkb.c */
void fci_window_close(void);             /* fci_nv2a.c: QUIT GAME's path */
extern const char *fci_save_dir;         /* fci_main.c */
#ifndef FCI_TITLE_NAME
#define FCI_TITLE_NAME "?"
#endif

static double host_ms(void)
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return (double)(now.QuadPart - start.QuadPart) * 1000.0 / (double)freq.QuadPart;
}

static void remove_tree(const wchar_t *dir)
{
    wchar_t pat[MAX_PATH], path[MAX_PATH];
    WIN32_FIND_DATAW fd;
    HANDLE h;
    swprintf_s(pat, MAX_PATH, L"%s\\*", dir);
    if ((h = FindFirstFileW(pat, &fd)) != INVALID_HANDLE_VALUE) {
        do {
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L".."))
                continue;
            swprintf_s(path, MAX_PATH, L"%s\\%s", dir, fd.cFileName);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                remove_tree(path);
            else
                DeleteFileW(path);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(dir);
}

/* the save without what the game rebuilds (the cache and generated files) */
static void copy_tree(const wchar_t *from, const wchar_t *to, int top)
{
    wchar_t pat[MAX_PATH], a[MAX_PATH], b[MAX_PATH];
    WIN32_FIND_DATAW fd;
    HANDLE h;
    CreateDirectoryW(to, NULL);
    swprintf_s(pat, MAX_PATH, L"%s\\*", from);
    if ((h = FindFirstFileW(pat, &fd)) == INVALID_HANDLE_VALUE)
        return;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L".."))
            continue;
        if (top && (!_wcsicmp(fd.cFileName, L"Cache") || !_wcsicmp(fd.cFileName, L"fci-generated")))
            continue;
        swprintf_s(a, MAX_PATH, L"%s\\%s", from, fd.cFileName);
        swprintf_s(b, MAX_PATH, L"%s\\%s", to, fd.cFileName);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            copy_tree(a, b, 0);
        else
            CopyFileW(a, b, FALSE);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

/* input-recording: recordings\ beside the save folder, the session file and the boot copy of the save */
static int open_session(void)
{
    wchar_t save[MAX_PATH], *slash;
    const char *on = getenv("RECOMP_FCI_INPUT_RECORDING");
    if (!on || atoi(on) != 1 || !fci_save_dir || !*fci_save_dir)
        return 0;
    MultiByteToWideChar(CP_UTF8, 0, fci_save_dir, -1, save, MAX_PATH);
    wcscpy_s(rec_dir, MAX_PATH, save);
    for (size_t n = wcslen(rec_dir); n && (rec_dir[n - 1] == L'\\' || rec_dir[n - 1] == L'/'); n--)
        rec_dir[n - 1] = 0;
    if ((slash = wcsrchr(rec_dir, L'\\')) == NULL && (slash = wcsrchr(rec_dir, L'/')) == NULL)
        return 0;
    wcscpy_s(slash, MAX_PATH - (slash - rec_dir), L"\\recordings");
    swprintf_s(session_rec, MAX_PATH, L"%s\\session.rec", rec_dir);
    swprintf_s(session_save, MAX_PATH, L"%s\\session-save", rec_dir);
    if (instance == 1) {
        CreateDirectoryW(rec_dir, NULL);
        remove_tree(session_save);
        copy_tree(save, session_save, 1);
    }
    rec = _wfopen(session_rec, instance > 1 ? L"a" : L"w");
    if (rec)
        fprintf(stderr, "[FCI] input recording: on, %ls (record key marks a start and a stop)\n",
                session_rec);
    return rec != NULL;
}

static DWORD WINAPI keep_save(void *dir)
{
    wchar_t to[MAX_PATH];
    swprintf_s(to, MAX_PATH, L"%s\\save", (wchar_t *)dir);
    copy_tree(session_save, to, 0);
    fprintf(stderr, "[FCI] input recording: kept %ls\n", (wchar_t *)dir);
    free(dir);
    return 0;
}

/* the record key: a start, or a stop that keeps the session so far and the boot save (lock held); at an
 * exit the save is copied before returning, as the process ends right after */
static void toggle_mark(double now, int exiting)
{
    marking = !marking;
    fprintf(rec, "mark %s %.1f %.4f\n", marking ? "start" : "stop", now, fci_game_clock());
    fflush(rec);
    fprintf(stderr, "[FCI] input recording: %s at %.0f ms\n", marking ? "start" : "stop", now);
    if (marking) {
        fci_show_notice("RECORDING STARTED");
    } else if (session) {
        SYSTEMTIME st;
        wchar_t *dir = malloc(MAX_PATH * sizeof *dir), to[MAX_PATH];
        HANDLE th;
        GetLocalTime(&st);
        swprintf_s(dir, MAX_PATH, L"%s\\%04d%02d%02d-%02d%02d%02d", rec_dir, st.wYear, st.wMonth, st.wDay,
                   st.wHour, st.wMinute, st.wSecond);
        CreateDirectoryW(dir, NULL);
        swprintf_s(to, MAX_PATH, L"%s\\input.rec", dir);
        CopyFileW(session_rec, to, FALSE);
        fci_show_notice("RECORDING SAVED");
        if (exiting) {
            keep_save(dir);
        } else if ((th = CreateThread(NULL, 0, keep_save, dir, 0, NULL)) != NULL) {
            if (keeping)
                CloseHandle(keeping);
            keeping = th;
        } else {
            free(dir);
        }
    } else {
        fci_show_notice("RECORDING STOPPED");
    }
}

static void *grow(void *p, int n, int *cap, size_t size)
{
    if (n < *cap)
        return p;
    *cap = *cap ? *cap * 2 : 1024;
    return realloc(p, size * (size_t)*cap);
}

/* a replay file (record2script.py); 0 when it is not one this runtime plays */
static int load_replay(const char *path)
{
    FILE *f = fopen(path, "r");
    char line[256];
    int cap_p = 0, cap_a = 0, cap_k = 0, part = 1; /* the instance the lines belong to */
    if (!f) {
        fprintf(stderr, "[FCI] replay: cannot read %s\n", path);
        return 0;
    }
    if (!fgets(line, sizeof line, f) || strncmp(line, "# fci-replay 3", 14)) {
        fprintf(stderr,
                "[FCI] replay: %s is not a host-timed replay (fci-replay 3): run record2script.py again\n",
                path);
        fclose(f);
        return 0;
    }
    while (fgets(line, sizeof line, f)) {
        if (!strncmp(line, "instances ", 10)) {
            last_instance = atoi(line + 10);
            continue;
        }
        if (!strncmp(line, "instance ", 9)) {
            part = atoi(line + 9);
            continue;
        }
        if (part != instance)
            continue;
        if (!strncmp(line, "window ", 7)) {
            sscanf(line + 7, "%lf %lf", &window_ms0, &window_ms1);
        } else if (!strncmp(line, "pad ", 4)) {
            PadEntry e;
            char hex[2 * REPORT + 1];
            int i;
            if (sscanf(line + 4, "%lf %d %40s", &e.ms, &e.pad, hex) != 3 || strlen(hex) != 2 * REPORT
                || e.pad < 0 || e.pad >= PADS)
                continue;
            for (i = 0; i < REPORT; i++) {
                unsigned v;
                sscanf(hex + 2 * i, "%2x", &v);
                e.report[i] = (uint8_t)v;
            }
            pads = grow(pads, npads, &cap_p, sizeof *pads);
            pads[npads++] = e;
        } else if (!strncmp(line, "aim ", 4)) {
            AimEntry e;
            if (sscanf(line + 4, "%lf %f %f", &e.ms, &e.yaw, &e.pitch) != 3)
                continue;
            aims = grow(aims, naims, &cap_a, sizeof *aims);
            aims[naims++] = e;
        } else if (!strncmp(line, "key ", 4) || !strncmp(line, "vkb ", 4) || !strncmp(line, "char ", 5)) {
            KeyEntry e = {0, line[0] == 'k' ? 'k' : line[0] == 'v' ? 'v' : 'c', 0, 1};
            if (sscanf(line + (e.kind == 'c' ? 5 : 4), "%lf %d %d", &e.ms, &e.code, &e.down) < 2)
                continue;
            keys = grow(keys, nkeys, &cap_k, sizeof *keys);
            keys[nkeys++] = e;
        } else if (!strncmp(line, "quit ", 5)) {
            replay_quit = atof(line + 5);
        } else if (!strncmp(line, "end ", 4)) {
            replay_end = atof(line + 4);
        }
    }
    fclose(f);
    fprintf(stderr, "[FCI] replay: instance %d of %d: %d reports, %d aim frames, %d keys, %.1f s from %s\n",
            instance, last_instance, npads, naims, nkeys, replay_end / 1000.0, path);
    return 1;
}

/* the replay's marked window: its frame rate between the recorded start and stop (or a quit before it) */
static void replay_window(double now, int quitting)
{
    static int window = 0;
    static long p0;
    static double ms0;
    long presents, polls, frames3d, movies;
    if (window_ms0 < 0.0 || window >= 2 || (quitting ? !window : now < (window ? window_ms1 : window_ms0)))
        return;
    fci_status_counts(&presents, &polls, &frames3d, &movies);
    if (!window++) {
        p0 = presents;
        ms0 = now;
        fprintf(stderr, "[FCI] replay: window start at %.0f ms\n", now);
    } else {
        double s = (now - ms0) / 1000.0;
        fprintf(stderr, "[FCI] replay: window stop at %.0f ms: %ld frames in %.2f s, %.1f fps\n", now,
                presents - p0, s, s > 0 ? (presents - p0) / s : 0.0);
    }
    fflush(stderr);
}

/* the replay's keys, window and quit, at their times (the controller reports and aim are taken by the game) */
static DWORD WINAPI replay_thread(void *unused)
{
    int next = 0, quit = 0;
    (void)unused;
    timeBeginPeriod(1);
    for (;;) {
        double now = host_ms();
        for (; next < nkeys && keys[next].ms <= now; next++) {
            const KeyEntry *k = &keys[next];
            if (k->kind == 'k')
                fci_input_key(k->code, k->down);
            else if (k->kind == 'v')
                fci_vkb_key(k->code);
            else
                fci_vkb_char((unsigned)k->code);
        }
        replay_window(now, 0);
        if (!quit && replay_quit >= 0.0 && now >= replay_quit) {
            quit = 1;
            fprintf(stderr, "[FCI] replay: the recording quits here (%.0f ms), closing\n", now);
            fflush(stderr);
            fci_window_close();
        }
        if (next >= nkeys && (window_ms1 < 0.0 || now > window_ms1) && (quit || replay_quit < 0.0))
            break;
        Sleep(1);
    }
    timeEndPeriod(1);
    return 0;
}

static void setup(void)
{
    const char *r = getenv("RECOMP_FCI_RECORD"), *p = getenv("RECOMP_FCI_PLAYBACK");
    const char *inst = getenv("RECOMP_FCI_REC_INSTANCE");
    char count[16];
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&start);
    mode = 0;
    instance = (inst ? atoi(inst) : 0) + 1; /* a relaunched process inherits its parent's count */
    snprintf(count, sizeof count, "%d", instance);
    SetEnvironmentVariableA("RECOMP_FCI_REC_INSTANCE", count);
    if (p && *p && load_replay(p)) {
        HANDLE th;
        mode = REPLAYING;
        if ((th = CreateThread(NULL, 0, replay_thread, NULL, 0, NULL)) != NULL)
            CloseHandle(th);
    }
    if (r && *r) /* with a replay too: what the replay did */
        rec = fopen(r, instance > 1 ? "a" : "w");
    else
        session = open_session();
    if (rec) {
        if (instance == 1)
            fprintf(rec,
                    "# fci-record 3 (%s): times are host ms from the process's start. pad <ms> <game_s> "
                    "<pad> "
                    "<report>; aim <ms> <game_s> <yaw> <pitch>; key <ms> <code> <down>; vkb <ms> <vk>; "
                    "char <ms> <c>; state <ms> <game_s> <presents> <polls> <frames3d> <movies> <player> "
                    "<player id> <controlled id> <x> <y> <z>; player <ms> <game_s> <actor>; instance <n>; "
                    "mark start|stop <ms> <game_s>; quit <ms> <game_s>\n",
                    FCI_TITLE_NAME);
        fprintf(rec, "instance %d\n", instance);
        fflush(rec);
        mode |= RECORDING;
    }
}

static int active(void)
{
    if (mode < 0) {
        AcquireSRWLockExclusive(&lock);
        if (mode < 0)
            setup();
        ReleaseSRWLockExclusive(&lock);
    }
    return mode;
}

/* at start-up (fci_main.c): the replay's clock starts here, and the boot copy of the save comes before the
 * game writes to it */
void fci_record_boot(void) { active(); }

static void write_state(double now)
{
    long presents, polls, frames3d, movies;
    uint32_t player = fci_trace_player();
    float xyz[3] = {0, 0, 0};
    uint32_t view = fci_game_view(), entity = player ? MEM32(player + FCI_ACTOR_ENTITY) : 0;
    uint32_t controlled = view ? MEM32(view + FCI_VIEW_CONTROLLED) : 0;
    entity = entity ? MEM32(entity + FCI_ENTITY_ID) : 0;
    fci_status_counts(&presents, &polls, &frames3d, &movies);
    fci_player_position(xyz);
    fprintf(rec, "state %.1f %.4f %ld %ld %ld %ld %08X %08X %08X %.3f %.3f %.3f\n", now, fci_game_clock(),
            presents, polls, frames3d, movies, player, entity, controlled, xyz[0], xyz[1], xyz[2]);
}

/* the player's actor changed (fci_trace.c, once a game frame at most): logged for reading a run */
void fci_record_player(uint32_t player)
{
    if (active() & RECORDING) {
        AcquireSRWLockExclusive(&lock);
        fprintf(rec, "player %.1f %.4f %08X\n", host_ms(), fci_game_clock(), player);
        fflush(rec);
        ReleaseSRWLockExclusive(&lock);
    }
}

/* for the status file (fci_threads.c): seconds of the replay still to come, -1 without one */
double fci_replay_left(void)
{
    double left;
    if (!(active() & REPLAYING))
        return -1.0;
    if (instance < last_instance)
        return 1e6; /* a later instance has more to play */
    left = (replay_end - host_ms()) / 1000.0;
    return left > 0.0 ? left : 0.0;
}

/* the recording's report for this pad now: the last one recorded at or before this time */
static void replay_report(int pad, uint8_t *report)
{
    double now = host_ms();
    int next;
    for (;;) {
        for (next = cursor[pad] + 1; next < npads && pads[next].pad != pad; next++)
            ;
        if (next >= npads || pads[next].ms > now)
            break;
        cursor[pad] = next;
    }
    if (cursor[pad] >= 0 && now <= replay_end)
        memcpy(report, pads[cursor[pad]].report, REPORT);
    else
        memset(report + 2, 0, REPORT - 2); /* before its first report and after the end: nothing pressed */
}

/* usb_gamepad_report's finished report (runtime patch 0021) */
void fci_pad_report(int pad, uint8_t *report)
{
    static uint8_t last[PADS][REPORT], chord[PADS];
    static double last_state = -1e9;
    int m = active(), request = 0;
    if (pad < 0 || pad >= PADS)
        return;
    if (m & REPLAYING) {
        replay_report(pad, report);
    } else if (m & RECORDING) { /* L3+R3 on a pad, as the record key (the game sees the presses too) */
        int both = (report[2] & 0xC0) == 0xC0;
        request = both && !chord[pad];
        chord[pad] = (uint8_t)both;
    }
    request = fci_input_take_record_request() | ((m & REPLAYING) ? 0 : request);
    if ((m & RECORDING) && !(m & REPLAYING) && request) { /* a replay's own record key marks nothing */
        AcquireSRWLockExclusive(&lock);
        toggle_mark(host_ms(), 0);
        ReleaseSRWLockExclusive(&lock);
    }
    if (m & RECORDING) {
        double now = host_ms();
        AcquireSRWLockExclusive(&lock);
        if (memcmp(last[pad], report, REPORT)) {
            int i;
            memcpy(last[pad], report, REPORT);
            fprintf(rec, "pad %.1f %.4f %d ", now, fci_game_clock(), pad);
            for (i = 0; i < REPORT; i++)
                fprintf(rec, "%02X", report[i]);
            fputc('\n', rec);
        }
        if (now - last_state >= 100.0) {
            last_state = now;
            write_state(now);
        }
        fflush(rec);
        ReleaseSRWLockExclusive(&lock);
    }
}

/* a key or mouse button (fci_input.c): recorded so hotkeys (quick save, the fog key) replay too; the
 * buttons it binds reach the game through the reports, which a replay supplies */
void fci_record_key(int code, int down)
{
    if (active() & RECORDING) {
        AcquireSRWLockExclusive(&lock);
        fprintf(rec, "key %.1f %d %d\n", host_ms(), code, down);
        fflush(rec);
        ReleaseSRWLockExclusive(&lock);
    }
}

/* the on-screen keyboard's typing (fci_vkb.c): 'v' a key it took, 'c' a character */
void fci_record_vkb(char kind, unsigned code)
{
    if (active() & RECORDING) {
        AcquireSRWLockExclusive(&lock);
        fprintf(rec, "%s %.1f %u\n", kind == 'v' ? "vkb" : "char", host_ms(), code);
        fflush(rec);
        ReleaseSRWLockExclusive(&lock);
    }
}

/* a user exit (fci_exit.c: QUIT GAME, the window's close, Alt+F4): recorded as the run's end; a recording
 * in progress stops there and is kept before the process ends */
void fci_record_quit(void)
{
    static volatile LONG once;
    if (mode < 0 || InterlockedExchange(&once, 1))
        return;
    if (mode & REPLAYING)
        replay_window(host_ms(), 1);
    if (!(mode & RECORDING))
        return;
    AcquireSRWLockExclusive(&lock);
    fprintf(rec, "quit %.1f %.4f\n", host_ms(), fci_game_clock());
    fflush(rec);
    fprintf(stderr, "[FCI] input recording: quit at %.0f ms\n", host_ms());
    if (marking && !(mode & REPLAYING))
        toggle_mark(host_ms(), 1);
    if (keeping) { /* an earlier stop's copy still running: the process must not end in the middle */
        WaitForSingleObject(keeping, 10000);
        CloseHandle(keeping);
        keeping = NULL;
    }
    ReleaseSRWLockExclusive(&lock);
}

/* the direct aim of this game frame (fci_aim.c): recorded, or replaced by the recording's aim over the same
 * span of host time. Returns whether *yaw and *pitch were replaced. */
int fci_record_aim(float *yaw, float *pitch)
{
    int m = active(), replaced = 0;
    if (m & REPLAYING) {
        static int next;
        double now = host_ms();
        *yaw = *pitch = 0.0f;
        for (; next < naims && aims[next].ms <= now; next++) {
            *yaw += aims[next].yaw;
            *pitch += aims[next].pitch;
        }
        replaced = 1;
    }
    if ((m & RECORDING) && (*yaw != 0.0f || *pitch != 0.0f)) {
        AcquireSRWLockExclusive(&lock);
        fprintf(rec, "aim %.1f %.4f %.5f %.5f\n", host_ms(), fci_game_clock(), *yaw, *pitch);
        fflush(rec);
        ReleaseSRWLockExclusive(&lock);
    }
    return replaced;
}
