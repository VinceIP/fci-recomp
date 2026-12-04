/* Raw hard disk partitions: <save>\PartitionN.img starts empty and grows as the game writes; a partition
 * has its table length and no end of file, so never-written sectors read as zeros. Also movie skipping. */
#include <windows.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <ctype.h>

#include "recomp_types.h"
#include "fci_image.h"

/* ── RECOMP_FCI_PAK_LOG=<file>: a JSON-lines trace of pak lookups and .dat reads ─────────────────
 * The name→hash step (sub_002ACAF0) names the file the game wants; the .dat read that follows it
 * lands at the entry's offset. tools/pak_pairs.py pairs the two to recover the name→hash function.
 * Inert unless the variable is set; each line is flushed (a debug trace). */
static FILE *pak_log;
static volatile LONG pak_seq;
static SRWLOCK pak_lock = SRWLOCK_INIT;

void fci_pak_log_init(void)
{
    const char *path = getenv("RECOMP_FCI_PAK_LOG");
    if (path && *path)
        pak_log = fopen(path, "w");
}

/* a JSON string literal (quoted, escaped) for a UTF-8 C string */
static size_t pak_json_str(char *out, size_t cap, const char *s)
{
    size_t o = 0;
    if (o < cap)
        out[o++] = '"';
    for (const unsigned char *p = (const unsigned char *)s; *p && o < cap - 7; p++) {
        if (*p == '"' || *p == '\\') {
            out[o++] = '\\';
            if (o < cap - 1)
                out[o++] = (char)*p;
        } else if (*p < 0x20) {
            o += (size_t)snprintf(out + o, cap - o, "\\u%04x", *p);
        } else if (o < cap - 1) {
            out[o++] = (char)*p;
        }
    }
    if (o < cap)
        out[o++] = '"';
    if (o < cap)
        out[o] = 0;
    return o;
}

/* one JSON line: seq (global counter), tid (host thread), ev (event), then the caller's extra fields */
static void pak_log_line(const char *ev, const char *extra)
{
    if (!pak_log)
        return;
    AcquireSRWLockExclusive(&pak_lock);
    fprintf(pak_log, "{\"seq\": %ld, \"tid\": %lu, \"ev\": \"%s\"%s}\n", (long)InterlockedIncrement(&pak_seq),
            (unsigned long)GetCurrentThreadId(), ev, extra);
    fflush(pak_log);
    ReleaseSRWLockExclusive(&pak_lock);
}

/* the file name behind a handle (the same FILE_NAME_INFO lookup partition_of uses) */
static int pak_file_name(HANDLE h, char *out, size_t cap)
{
    union {
        FILE_NAME_INFO info;
        uint8_t raw[sizeof(FILE_NAME_INFO) + MAX_PATH * sizeof(wchar_t)];
    } u;
    wchar_t w[MAX_PATH];
    size_t chars;
    if (!h || h == INVALID_HANDLE_VALUE || !GetFileInformationByHandleEx(h, FileNameInfo, &u, sizeof u))
        return 0;
    chars = u.info.FileNameLength / sizeof(wchar_t);
    if (chars >= MAX_PATH)
        return 0;
    memcpy(w, u.info.FileName, chars * sizeof(wchar_t));
    w[chars] = 0;
    return WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)cap, NULL, NULL) != 0;
}

/* pak name→hash (recomp_0043.c:23244, sub_002ACAF0): thiscall, ecx = the pak object; esi = output
 * (fastcall); 1 stack param: a UTF-8 file name. The body normalizes the name (appends ".xgb", strips
 * the extension) and hashes it (sub_0023FA10), then the caller passes the hash to the .fat binary
 * search (sub_002B09F0 → sub_002B9E10). This is on every pak-lookup path, including boot/menu, unlike
 * the vtable FindFile (sub_002DFD20) which is never dispatched during boot. Log the name here. */
void fci_prehook_002ACAF0(void)
{
    uint32_t name;
    int i, ro;
    char raw[768], rj[1024], extra[2048];
    if (!pak_log)
        return;
    name = MEM32(g_esp + 4); /* the UTF-8 file name (first stack param) */
    ro = 0;
    for (i = 0; i < 255; i++) {
        char c = (char)MEM8(name + (size_t)i);
        if (!c || ro + 1 >= (int)sizeof raw)
            break;
        raw[ro++] = c;
    }
    raw[ro] = 0;
    pak_json_str(rj, sizeof rj, raw);
    snprintf(extra, sizeof extra, ", \"name\": %s", rj);
    pak_log_line("findfile", extra);
}

/* a .dat read (bridge_NtReadFile -> fci_partition_read_fill): the file, offset and length. When the
 * read is position-based (off == NULL, bridge_NtReadFile with no explicit offset), the file pointer
 * has already advanced past the data, so the start is the current position minus the bytes read. */
static void fci_pak_log_read(HANDLE h, const LARGE_INTEGER *off, uint32_t length, uint32_t status,
                             uint32_t got)
{
    char name[MAX_PATH], nj[MAX_PATH + 16], extra[2 * (MAX_PATH + 16) + 64];
    const char *dot;
    LONGLONG start;
    LARGE_INTEGER pos;
    if (!pak_log || status != 0)
        return;
    if (off)
        start = off->QuadPart;
    else if (SetFilePointerEx(h, (LARGE_INTEGER){0}, &pos, FILE_CURRENT))
        start = pos.QuadPart - (LONGLONG)got;
    else
        return;
    if (start < 0)
        return;
    if (!pak_file_name(h, name, sizeof name))
        return;
    dot = strrchr(name, '.');
    if (!dot || _stricmp(dot, ".dat"))
        return;
    pak_json_str(nj, sizeof nj, name);
    snprintf(extra, sizeof extra, ", \"file\": %s, \"offset\": %lld, \"length\": %u, \"got\": %u", nj,
             (long long)start, length, got);
    pak_log_line("read", extra);
}

static const ULONGLONG part_sectors[6] = {
        0, 0x00465400ull, 0x000FA000ull, 0x00177000ull, 0x00177000ull, 0x00177000ull,
};

/* FileNameInfo needs no rights on the parent directories, unlike GetFinalPathNameByHandleW */
static int partition_of(HANDLE h)
{
    union {
        FILE_NAME_INFO info;
        uint8_t raw[sizeof(FILE_NAME_INFO) + MAX_PATH * sizeof(wchar_t)];
    } u;
    wchar_t path[MAX_PATH];
    size_t chars;
    const wchar_t *name;
    if (!h || h == INVALID_HANDLE_VALUE)
        return -1;
    if (!GetFileInformationByHandleEx(h, FileNameInfo, &u, sizeof u))
        return -1;
    chars = u.info.FileNameLength / sizeof(wchar_t);
    if (chars >= MAX_PATH)
        return -1;
    memcpy(path, u.info.FileName, chars * sizeof(wchar_t));
    path[chars] = 0;
    if (!(name = wcsrchr(path, L'\\')))
        return -1;
    if (_wcsnicmp(name, L"\\Partition", 10) || !iswdigit(name[10]) || _wcsicmp(name + 11, L".img"))
        return -1;
    return name[10] - L'0';
}

int fci_partition_length(HANDLE h, LARGE_INTEGER *length)
{
    int p = partition_of(h);
    if (p < 1 || p > 5)
        return 0;
    length->QuadPart = (LONGLONG)(part_sectors[p] * 512ull);
    return 1;
}

/* QUIT GAME on the main menu: the hidden CHEATS (DEBUG) item of each title's main menu layout
 * (magma/crypregame.mgb in common.dat) becomes B_Quit: its element ID at every site, same size, and its
 * position lined up with the items above. Only a read that is exactly that file, with the old ID and
 * position at every site, is changed; the archive on disk is not. Evidence: re/notes/MENUS.md. */
#define MGB_CHEATS_DEBUG 0xE5B2EC52u /* CRC-32 of the element name */
#define MGB_QUIT         0x8BCDF569u
static const struct quit_layout {
    const char *title;
    uint32_t size, record, sites[3], old_x, old_y, x, y;
} quit_layouts[] = {
        {"Instincts", 62654, 0xA24, {0x4C7, 0xA24, 0xA33}, 0x00460000u, 0x17C, 0x003E0000u, 0x181},
        {"Evolution", 68737, 0xB05, {0x4C7, 0xB05, 0xB14}, 0x00400000u, 0x162, 0x00300000u, 0x162},
};

static void add_quit_item(void *buffer, uint32_t bytes)
{
    static const uint32_t pos[] = {0x30, 0x54, 0x78}; /* the record's three X, Y pairs */
    uint8_t *b = buffer;
    extern int fci_menu_quit_enabled(void);
    if (bytes < 16 || memcmp(b, "MAGMA", 5) || !fci_menu_quit_enabled())
        return;
    for (size_t l = 0; l < sizeof quit_layouts / sizeof *quit_layouts; l++) {
        const struct quit_layout *q = &quit_layouts[l];
        uint32_t v;
        int ok = bytes == q->size;
        for (int i = 0; ok && i < 3; i++) {
            memcpy(&v, b + q->sites[i], 4);
            ok = v == MGB_CHEATS_DEBUG;
        }
        for (int i = 0; ok && i < 3; i++) {
            uint32_t xy[2];
            memcpy(xy, b + q->record + pos[i], 8);
            ok = xy[0] == q->old_x && xy[1] == q->old_y;
        }
        if (!ok)
            continue;
        for (int i = 0; i < 3; i++) {
            const uint32_t id = MGB_QUIT, xy[2] = {q->x, q->y};
            memcpy(b + q->sites[i], &id, 4);
            memcpy(b + q->record + pos[i], xy, 8);
        }
        fprintf(stderr, "[FCI] menu: QUIT GAME added to the %s main menu\n", q->title);
        fflush(stderr);
        return;
    }
}

/* GRAPHICS on the options screens (P_EditProfile: the profile's, magma/cryprofile.mgb, and the pause
 * menu's, magma/cryingame.mgb; all in common.dat, both titles): one more button, a copy of DISPLAY's record named
 * B_ControllerScheme (labelled GRAPHICS), after DISPLAY. The file grows, so common.fat's entry for it is
 * lengthened and the longer read of common.dat is rebuilt from the original bytes. Layout: re/notes/MENUS.md. */
#define MGB_VIDEO    0xC8040339u
#define MGB_GRAPHICS 0xE87CB6E7u /* CRC-32 of "B_ControllerScheme" */
static const struct gfx_layout {
    const char *screen;
    uint32_t offset, size, hash; /* the file in common.dat and its common.fat hash */
    uint32_t count_at;           /* the screen's child count (a byte) */
    uint8_t count;
    uint32_t copy_from, insert_at; /* DISPLAY's record from the "01 <id>" before it to its up link's end */
    uint32_t up_link;              /* the copy's up link (last 4 bytes) as found: the button above DISPLAY */
    uint32_t link_site;            /* the link that pointed back to DISPLAY and now points to GRAPHICS */
    uint8_t x;                     /* the buttons' x */
    uint16_t y_old, y_new;         /* the copy's position; the step to the next button is y_new - y_old */
    uint32_t below_to;             /* the records after it, moved down one step, end here (0: none) */
} gfx_layouts[] = {
        {"Instincts profile", 0x55F7FF, 65434, 0x64D56760, 0x1B90, 10, 0x20CE, 0x21B6, 0x5FC27D09, 0x22AE,
         0x3C, 0xF5, 0x118, 0x22B7},
        {"Instincts pause options", 0x4B8647, 30236, 0x14653EE6, 0x54E3, 6, 0x57B4, 0x58AE, 0x7765E2D2,
         0x57B0, 0x3E, 0xAF, 0xD2, 0},
        /* Evolution's DISPLAY is GAME OPTIONS, with MULTIPLAYER OPTIONS and RESET DEFAULTS below it */
        {"Evolution profile", 0x6E93BC, 75837, 0x64D56760, 0x1FF0, 10, 0x242A, 0x251B, 0x7765E2D2, 0x2610,
         0x30, 0xC3, 0xE6, 0x2744},
        {"Evolution pause options", 0x63061E, 34349, 0x14653EE6, 0x571B, 7, 0x5B00, 0x5C29, 0x7765E2D2,
         0x5AFC, 0x30, 0xAF, 0xD2, 0},
};
#define N_GFX_LAYOUTS (sizeof gfx_layouts / sizeof *gfx_layouts)

static uint32_t get32(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }

/* the (x, y, float 1.0) position sub-records in [from, to) with y >= y_min move down by step; how many */
static int move_records(uint8_t *b, uint32_t from, uint32_t to, uint8_t x, uint16_t y_min, uint16_t step)
{
    int n = 0;
    for (uint32_t i = from; i + 8 <= to; i++) {
        const uint16_t y = (uint16_t)(b[i + 2] | b[i + 3] << 8);
        if (b[i] == x && b[i + 1] == 0 && y >= y_min && y < 0x200 && get32(b + i + 4) == 0x3F800000u) {
            b[i + 2] = (uint8_t)((y + step) & 0xFF);
            b[i + 3] = (uint8_t)((y + step) >> 8);
            n++;
            i += 7;
        }
    }
    return n;
}

static void add_graphics_button(void *buffer, uint32_t bytes)
{
    uint8_t *b = buffer;
    for (size_t l = 0; l < N_GFX_LAYOUTS; l++) {
        const struct gfx_layout *g = &gfx_layouts[l];
        const uint32_t rec = g->insert_at - g->copy_from, grown = g->size + rec;
        /* common.fat: the game reads the header, then each 12-byte entry (offset, size, hash) on its own */
        if (bytes == 12) {
            if (get32(b) == g->offset && get32(b + 4) == g->size && get32(b + 8) == g->hash) {
                put32(b + 4, grown);
                fprintf(stderr, "[FCI] menu: %s screen file lengthened for GRAPHICS\n", g->screen);
                return;
            }
            continue;
        }
        /* common.dat: the longer read holds the original file and the next file's first bytes */
        if (bytes != grown || memcmp(b, "MAGMA", 5) || b[g->count_at] != g->count || b[g->copy_from] != 1
            || get32(b + g->copy_from + 1) != MGB_VIDEO || get32(b + g->insert_at - 4) != g->up_link
            || b[g->insert_at] != 1 || get32(b + g->link_site) != MGB_VIDEO)
            continue;
        memmove(b + g->insert_at + rec, b + g->insert_at, g->size - g->insert_at);
        memcpy(b + g->insert_at, b + g->copy_from, rec);
        uint8_t *c = b + g->insert_at;
        put32(c + 1, MGB_GRAPHICS);    /* DISPLAY's down link, and the record's id */
        put32(c + 0x10, MGB_GRAPHICS); /* the record's id again */
        put32(c + rec - 4, MGB_VIDEO); /* its up link: DISPLAY */
        put32(b + g->link_site + (g->link_site > g->insert_at ? rec : 0), MGB_GRAPHICS);
        b[g->count_at] = (uint8_t)(g->count + 1);
        const uint16_t step = (uint16_t)(g->y_new - g->y_old);
        int moved = move_records(b, g->insert_at, g->insert_at + rec, g->x, g->y_old, step);
        if (g->below_to)
            moved += move_records(b, g->insert_at + rec, g->below_to + rec, g->x, g->y_new, step);
        fprintf(stderr, "[FCI] menu: GRAPHICS added to the %s screen (%d positions)\n", g->screen, moved);
        fflush(stderr);
        return;
    }
}

/* the pause menu's string table has no spare row for GRAPHICS: the unused CHEATS (DEBUG) row (same length)
 * moves into the P_EditProfile section after DISPLAY's, the rows between shifting up */
static void label_pause_graphics(void *buffer, uint32_t bytes)
{
    static const char cheat[] = "<string enum=\"B_CheatDebug\" value=\"CHEATS (DEBUG)\"/>";
    static const char gfx[] = "<string enum=\"B_ControllerScheme\" value=\"GRAPHICS\"/>";
    static const char *const videos[] = {"<string enum=\"B_Video\" value=\"DISPLAY\"/>",
                                         "<string enum=\"B_Video\" value=\"GAME OPTIONS\"/>"};
    _Static_assert(sizeof cheat == sizeof gfx, "Menu XML row size changed");
    char *b = buffer, *end = b + bytes, *row = NULL, *section = NULL, *after = NULL;
    if (bytes > 4096 || bytes < sizeof cheat || memcmp(b, "<stringtable", 12))
        return;
    for (char *p = b; !after && p + sizeof cheat <= end; p++) {
        if (!row && !memcmp(p, cheat, sizeof cheat - 1))
            row = p;
        else if (row && !section && !memcmp(p, "<section name=\"P_EditProfile\">", 30))
            section = p;
        else if (section && !memcmp(p, "</section>", 10))
            break;
        else if (section)
            for (int v = 0; v < 2; v++)
                if ((size_t)(end - p) >= strlen(videos[v]) && !memcmp(p, videos[v], strlen(videos[v])))
                    after = p + strlen(videos[v]);
    }
    if (!after)
        return;
    memmove(row, row + sizeof cheat - 1, (size_t)(after - row) - (sizeof cheat - 1));
    memcpy(after - (sizeof gfx - 1), gfx, sizeof gfx - 1);
    fprintf(stderr, "[FCI] menu: GRAPHICS label added to the pause menu's strings\n");
}

/* Patch the copied XML before the UI caches its glyphs. Keep archive offsets and lengths intact.
 * mp: the multiplayer rows (menu mode); quit: QUIT GAME's label and tooltip. */
static void relabel_xml(HANDLE h, void *buffer, uint32_t bytes, int mp, int quit, int gfx)
{
    // clang-format off: the menu rows stay one per line (tests/test_lan_menu.py reads them).
    static const char live[] = "<string enum=\"B_Live\" value=\"XBOX LIVE\"/>";
    static const char internet[] = "<string enum=\"B_Live\" value=\"INTERNET\" />";
    static const char system_link[] = "<string enum=\"B_SystemLink\" value=\"SYSTEM LINK\"/>";
    static const char lan[] = "<string enum=\"B_SystemLink\" value=\"LAN\"        />";
    static const char live_fci_desc_old[] = "<string enum=\"B_Live\" value=\"Prove your skills to the world in four exciting game modes\"/>";
    static const char live_fci_desc_new[] = "<string enum=\"B_Live\" value=\"Connect and play with fci-recomp players across the world\" />";
    static const char live_evo_desc_old[] = "<string enum=\"B_Live\" value=\"Prove your skills to the world in five exciting game modes\"/>";
    static const char live_evo_desc_new[] = "<string enum=\"B_Live\" value=\"Connect and play with fci-recomp players across the world\" />";
    static const char lan_desc_old[] = "<string enum=\"B_SystemLink\" value=\"Link 2 to 16 Xbox video game systems for multiplayer mayhem\"/>";
    static const char lan_desc_new[] = "<string enum=\"B_SystemLink\" value=\"Play with other players across your local network.\"         />";
    static const char lan_alt_desc_old[] = "<string enum=\"B_SystemLink_Alt\" value=\"Link 2 to 14 Xbox video game systems for multiplayer mayhem\"/>";
    static const char lan_alt_desc_new[] = "<string enum=\"B_SystemLink_Alt\" value=\"Play with other players across your local network.\"         />";
    _Static_assert(sizeof live == sizeof internet, "Menu XML row size changed");
    _Static_assert(sizeof system_link == sizeof lan, "Menu XML row size changed");
    _Static_assert(sizeof live_fci_desc_old == sizeof live_fci_desc_new, "Menu XML row size changed");
    _Static_assert(sizeof live_evo_desc_old == sizeof live_evo_desc_new, "Menu XML row size changed");
    _Static_assert(sizeof lan_desc_old == sizeof lan_desc_new, "Menu XML row size changed");
    _Static_assert(sizeof lan_alt_desc_old == sizeof lan_alt_desc_new, "Menu XML row size changed");
    static const char quit_old[] = "<string enum=\"B_CheatsDebug\" value=\"CHEATS (DEBUG)\"/>";
    static const char quit_new[] = "<string enum=\"B_Quit\" value=\"QUIT GAME\"            />";
    static const char quit_desc_old[] = "<string enum=\"B_CheatsDebug\" value=\"Debugging Cheats (DEBUG)\"/>";
    static const char quit_desc_new[] = "<string enum=\"B_Quit\" value=\"Exit the game\"                  />";
    _Static_assert(sizeof quit_old == sizeof quit_new, "Menu XML row size changed");
    _Static_assert(sizeof quit_desc_old == sizeof quit_desc_new, "Menu XML row size changed");
    static const char gfx_old[] = "<string enum=\"B_ControllerScheme\" value=\"CONTROLLER SCHEME\"/>";
    static const char gfx_new[] = "<string enum=\"B_ControllerScheme\" value=\"GRAPHICS\"         />";
    _Static_assert(sizeof gfx_old == sizeof gfx_new, "Menu XML row size changed");
    // clang-format on
    static const struct {
        const char *old, *replacement;
        size_t bytes;
        int kind; /* 0: a multiplayer row, 1: QUIT GAME, 2: the profile screen's GRAPHICS button */
    } rows[] = {
            {live, internet, sizeof live - 1, 0},
            {system_link, lan, sizeof system_link - 1, 0},
            {live_fci_desc_old, live_fci_desc_new, sizeof live_fci_desc_old - 1, 0},
            {live_evo_desc_old, live_evo_desc_new, sizeof live_evo_desc_old - 1, 0},
            {lan_desc_old, lan_desc_new, sizeof lan_desc_old - 1, 0},
            {lan_alt_desc_old, lan_alt_desc_new, sizeof lan_alt_desc_old - 1, 0},
            {quit_old, quit_new, sizeof quit_old - 1, 1},
            {quit_desc_old, quit_desc_new, sizeof quit_desc_old - 1, 1},
            {gfx_old, gfx_new, sizeof gfx_old - 1, 2},
    };
    char *cursor = buffer;
    const char *end = cursor + bytes;
    int common_dat = 0;
    while (end - cursor >= (ptrdiff_t)(sizeof live - 1)) { /* the shortest row */
        cursor = memchr(cursor, '<', (size_t)(end - cursor));
        if (!cursor)
            break;
        const char *replacement = NULL;
        size_t row_size = 0;
        for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
            if (!(rows[i].kind == 2 ? gfx : rows[i].kind ? quit : mp))
                continue;
            if ((size_t)(end - cursor) >= rows[i].bytes && !memcmp(cursor, rows[i].old, rows[i].bytes)) {
                replacement = rows[i].replacement;
                row_size = rows[i].bytes;
                break;
            }
        }
        if (replacement) {
            if (!common_dat) {
                char path[MAX_PATH];
                if (!pak_file_name(h, path, sizeof path))
                    return;
                const char *base = strrchr(path, '\\');
                if (_stricmp(base ? base + 1 : path, "common.dat"))
                    return;
                common_dat = 1;
            }
            memcpy(cursor, replacement, row_size);
        }
        cursor++;
    }
}

uint32_t fci_partition_read_fill(HANDLE h, void *buf, uint32_t length, const LARGE_INTEGER *off,
                                 uint32_t status, uint32_t *got)
{
    int p;
    ULONGLONG end;
    extern int fci_nic_menu_mode(void);
    extern int fci_menu_quit_enabled(void);
    if (status == 0 && *got) {
        extern int fci_settings_profile_button(void);
        int mp = fci_nic_menu_mode(), quit = fci_menu_quit_enabled(), gfx = fci_settings_profile_button();
        if (mp || quit || gfx)
            relabel_xml(h, buf, *got, mp, quit, gfx);
        add_quit_item(buf, *got);
        if (gfx) {
            add_graphics_button(buf, *got);
            label_pause_graphics(buf, *got);
        }
    }
    fci_pak_log_read(h, off, length, status, *got); /* inert unless RECOMP_FCI_PAK_LOG */
    if (*got >= length || (status != 0 && status != 0xC0000011u /* END_OF_FILE */) || !off)
        return status;
    if ((p = partition_of(h)) < 1 || p > 5)
        return status;
    end = (ULONGLONG)off->QuadPart + length;
    if (off->QuadPart < 0 || end > part_sectors[p] * 512ull)
        return status;
    memset((uint8_t *)buf + *got, 0, length - *got);
    *got = length;
    return 0;
}

/* FSCTL_DISMOUNT_VOLUME on a raw partition succeeds (no mounted state is kept); any other FSCTL is left
 * to the runtime, which fails it */
static int s_utility_partition; /* last dismounted cache partition (3..5) */
static wchar_t s_save_dir[MAX_PATH];

void fci_disk_init(const char *save_dir)
{
    MultiByteToWideChar(CP_UTF8, 0, save_dir, -1, s_save_dir, MAX_PATH);
    if (strstr(FCI_TITLE_NAME, "Evolution")) { /* the stock templates' time-of-day presets (stock_missions) */
        extern void xbox_path_set_fallback(const wchar_t *host_dir);
        wchar_t dir[MAX_PATH];
        swprintf_s(dir, MAX_PATH, L"%s\\fci-generated", s_save_dir);
        xbox_path_set_fallback(dir);
    }
}

int fci_partition_fsctl(HANDLE h, uint32_t fsctl, uint32_t *status)
{
    int p = partition_of(h);
    if (p < 1 || p > 5 || fsctl != 0x00090020u)
        return 0;
    if (p >= 3)
        s_utility_partition = p;
    fprintf(stderr, "  [FCI] FSCTL_DISMOUNT_VOLUME on partition %d\n", p);
    *status = 0;
    return 1;
}

/* FileFsSizeInformation for the utility volume, from the FATX superblock XAPI wrote: it checks the cluster
 * size it formatted (004AC838). Free space counts the host directory's files (approximate). */
static int is_cache_dir(HANDLE h)
{
    union {
        FILE_NAME_INFO info;
        uint8_t raw[sizeof(FILE_NAME_INFO) + MAX_PATH * sizeof(wchar_t)];
    } u;
    size_t chars;
    if (!GetFileInformationByHandleEx(h, FileNameInfo, &u, sizeof u))
        return 0;
    chars = u.info.FileNameLength / sizeof(wchar_t);
    return chars >= 6 && !_wcsnicmp(u.info.FileName + chars - 6, L"\\Cache", 6);
}

static ULONGLONG used_clusters(const wchar_t *dir, ULONGLONG cluster, int depth)
{
    wchar_t pattern[MAX_PATH];
    WIN32_FIND_DATAW fd;
    HANDLE f;
    ULONGLONG n = 0;
    swprintf_s(pattern, MAX_PATH, L"%s\\*", dir);
    if ((f = FindFirstFileW(pattern, &fd)) == INVALID_HANDLE_VALUE)
        return 0;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L".."))
            continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            wchar_t sub[MAX_PATH];
            swprintf_s(sub, MAX_PATH, L"%s\\%s", dir, fd.cFileName);
            n += 1 + (depth < 8 ? used_clusters(sub, cluster, depth + 1) : 0);
        } else {
            ULONGLONG bytes = ((ULONGLONG)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
            n += (bytes + cluster - 1) / cluster;
        }
    } while (FindNextFileW(f, &fd));
    FindClose(f);
    return n;
}

int fci_volume_size(HANDLE h, void *out, uint32_t length, uint32_t cls, uint32_t *status, uint32_t *written)
{
    wchar_t image[MAX_PATH], dir[MAX_PATH];
    uint8_t super[12];
    DWORD got = 0;
    HANDLE f;
    uint32_t spc;
    ULONGLONG bytes, cluster, clusters, fat, total, used;
    uint8_t *o = (uint8_t *)out;

    if (cls != 3 || !s_utility_partition || !s_save_dir[0] || !h || h == INVALID_HANDLE_VALUE
        || !is_cache_dir(h))
        return 0;
    swprintf_s(image, MAX_PATH, L"%s\\Partition%d.img", s_save_dir, s_utility_partition);
    f = CreateFileW(image, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE)
        return 0;
    ReadFile(f, super, sizeof super, &got, NULL);
    CloseHandle(f);
    memcpy(&spc, super + 8, 4);
    if (got != sizeof super || memcmp(super, "FATX", 4) || !spc || (spc & (spc - 1)) || spc > 1024) {
        fprintf(stderr, "  [FCI] utility partition %d has no FATX superblock\n", s_utility_partition);
        return 0;
    }
    if (length < 24) {
        *status = 0xC0000023u;
        *written = 0; /* BUFFER_TOO_SMALL */
        return 1;
    }
    bytes = part_sectors[s_utility_partition] * 512ull;
    cluster = (ULONGLONG)spc * 512u;
    clusters = bytes / cluster;
    fat = (clusters < 0xFFF0u ? 2 : 4) * clusters;
    fat = (fat + 4095) & ~4095ull;
    total = (bytes - 4096 - fat) / cluster;
    swprintf_s(dir, MAX_PATH, L"%s\\Cache", s_save_dir);
    used = 1 + used_clusters(dir, cluster, 0);
    *(ULONGLONG *)(o + 0) = total;
    *(ULONGLONG *)(o + 8) = used < total ? total - used : 0;
    *(uint32_t *)(o + 16) = spc;
    *(uint32_t *)(o + 20) = 512;
    *status = 0;
    *written = 24;
    fprintf(stderr, "  [FCI] utility volume P%d: %u-sector clusters, %llu total, %llu free\n",
            s_utility_partition, spc, total, total - (used < total ? used : total));
    return 1;
}

/* Skipped movies return from the game's movie player (00220200; Evolution's 00196D41) as if played:
 * RECOMP_FCI_SKIP_INTROS=1 (startup logos and intro, and Evolution's attract video, which also plays on every
 * return to the main menu), RECOMP_FCI_SKIP_MOVIES=<name>[,...] (re/notes/MOVIES.md) */
static int movie_listed(const char *list, const char *name, size_t len)
{
    while (list && *list) {
        const char *end = strchr(list, ',');
        size_t n = end ? (size_t)(end - list) : strlen(list);
        if (n == len && !_strnicmp(list, name, len))
            return 1;
        list = end ? end + 1 : NULL;
    }
    return 0;
}

/* Evolution's other video player (0019674C: PREY.bik and videos named by data), cdecl, the path first:
 * logged and counted like Movie_Play's (re/notes/MOVIES.md) */
void fci_prehook_0019674C(void)
{
    extern void fci_status_movie(const char *path); /* RECOMP_FCI_STATUS (fci_threads.c) */
    char path[260];
    uint32_t arg = MEM32(g_esp + 4), i;
    for (i = 0; arg && i < sizeof path - 1 && MEM8(arg + i); i++)
        path[i] = (char)MEM8(arg + i);
    path[i] = 0;
    fci_status_movie(path);
    fprintf(stderr, "  [FCI] video opened: %s\n", path);
}

int fci_gate_00220200(void)
{
    static const char intros[] = "Ubisoft,Crytek,Intro_FCI,Attract_Mode";
    static int skip_intros = -1;
    const char *custom = getenv("RECOMP_FCI_SKIP_MOVIES"), *name, *dot;
    char path[260];
    uint32_t arg, i;
    if (skip_intros < 0) {
        const char *e = getenv("RECOMP_FCI_SKIP_INTROS");
        skip_intros = e && *e == '1';
    }
    arg = MEM32(g_esp + 4);
    for (i = 0; arg && i < sizeof path - 1 && MEM8(arg + i); i++)
        path[i] = (char)MEM8(arg + i);
    path[i] = 0;
    {
        extern void fci_status_movie(const char *path); /* RECOMP_FCI_STATUS (fci_threads.c) */
        fci_status_movie(path);
    }
    fprintf(stderr, "  [FCI] movie: %s\n", path);
    if (!skip_intros && !custom)
        return 0;
    name = strrchr(path, '\\');
    name = name ? name + 1 : path;
    dot = strrchr(name, '.');
    if (!dot)
        dot = name + strlen(name);
    if (!(skip_intros && movie_listed(intros, name, (size_t)(dot - name)))
        && !movie_listed(custom, name, (size_t)(dot - name)))
        return 0;
    fprintf(stderr, "  [FCI] movie skipped: %s\n", path);
    g_eax = 0;
    g_esp += 4; /* ret: the caller pops the arguments */
    return 1;
}

/* Delete a directory and its contents; log and leave anything that cannot be deleted. A junction or
 * symbolic link is removed as a link, never followed. */
static void fci_remove_tree(const char *path)
{
    WIN32_FIND_DATAA fd;
    char sub[MAX_PATH], pattern[MAX_PATH];
    HANDLE h;
    snprintf(pattern, sizeof(pattern), "%s\\*", path);
    h = FindFirstFileA(pattern, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (lstrcmpA(fd.cFileName, ".") == 0 || lstrcmpA(fd.cFileName, "..") == 0)
                continue;
            snprintf(sub, sizeof(sub), "%s\\%s", path, fd.cFileName);
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
                fci_remove_tree(sub);
            else if (!((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? RemoveDirectoryA(sub)
                                                                        : DeleteFileA(sub)))
                fprintf(stderr, "[FCI] cache heal: cannot delete %s (err %lu)\n", sub, GetLastError());
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    if (!RemoveDirectoryA(path))
        fprintf(stderr, "[FCI] cache heal: cannot remove %s (err %lu)\n", path, GetLastError());
}

/* Remove the Z: cache (<save>\Cache) when the disc time changed since it was built, so the game
 * re-copies it under the new time; the marker records the disc time. Why: research/docs/internals.md. */
void fci_disk_cache_heal(const char *save_dir, uint64_t disc_time)
{
    char cache_dir[MAX_PATH], marker[MAX_PATH], buf[32];
    DWORD written;
    HANDLE hf;

    if (!save_dir || !*save_dir)
        return;
    snprintf(cache_dir, sizeof(cache_dir), "%s\\Cache", save_dir);
    snprintf(marker, sizeof(marker), "%s\\fci-cache-disc-time.txt", save_dir);

    /* Current marker: the cache was built under this disc time, so leave it. */
    hf = CreateFileA(marker, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (hf != INVALID_HANDLE_VALUE) {
        DWORD got = 0;
        if (ReadFile(hf, buf, sizeof(buf) - 1, &got, NULL)) {
            buf[got] = 0;
            if (strtoull(buf, NULL, 16) == disc_time) {
                CloseHandle(hf);
                return;
            }
        }
        CloseHandle(hf);
    }

    /* Stale, or first boot: clear the cache and record the disc time it is built under. */
    if (GetFileAttributesA(cache_dir) != INVALID_FILE_ATTRIBUTES) {
        fprintf(stderr, "[FCI] cache heal: removing %s\n", cache_dir);
        fci_remove_tree(cache_dir);
    }
    CreateDirectoryA(cache_dir, NULL);
    hf = CreateFileA(marker, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    if (hf != INVALID_HANDLE_VALUE) {
        int len = snprintf(buf, sizeof(buf), "%llX\n", (unsigned long long)disc_time);
        if (len > 0)
            WriteFile(hf, buf, len, &written, NULL);
        CloseHandle(hf);
    }
}

/* Evolution offers every map its registry names once D:\Levels\<map> exists, the Instincts ones included
 * (shipped later as content); instincts-maps shows an Instincts install's Mnn_ folders there, unchanged. */
static int instincts_map_name(const wchar_t *name)
{
    return (name[0] == L'M' || name[0] == L'm') && iswdigit(name[1]) && iswdigit(name[2]) && name[3] == L'_'
           && name[4];
}

void xbox_path_set_overlay(const wchar_t *game_sub, const wchar_t *host_dir,
                           int (*accept)(const wchar_t *name));

void fci_instincts_maps_init(void)
{
    static const wchar_t *subs[] = {L"\\game\\levels", L"\\levels", L""};
    const char *opt = getenv("RECOMP_FCI_INSTINCTS_MAPS");
    wchar_t base[MAX_PATH], dir[MAX_PATH], *slash;
    int found = 0;
    if (!strstr(FCI_TITLE_NAME, "Evolution") || (opt && (!*opt || !strcmp(opt, "0"))))
        return;
    if (opt && _stricmp(opt, "auto")) {
        MultiByteToWideChar(CP_UTF8, 0, opt, -1, base, MAX_PATH);
    } else { /* auto: the Instincts install beside this one, as the release and the launcher place them */
        GetModuleFileNameW(NULL, base, MAX_PATH);
        for (int up = 0; up < 2 && (slash = wcsrchr(base, L'\\')) != NULL; up++)
            *slash = L'\0';
        wcscat_s(base, MAX_PATH, L"\\FarCryInstincts");
    }
    for (size_t i = 0; i < sizeof subs / sizeof subs[0]; i++) {
        WIN32_FIND_DATAW fd;
        HANDLE h;
        swprintf_s(dir, MAX_PATH, L"%s%s\\M*", base, subs[i]);
        if ((h = FindFirstFileW(dir, &fd)) == INVALID_HANDLE_VALUE)
            continue;
        do
            found += (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && instincts_map_name(fd.cFileName);
        while (FindNextFileW(h, &fd));
        FindClose(h);
        if (found) {
            swprintf_s(dir, MAX_PATH, L"%s%s", base, subs[i]);
            xbox_path_set_overlay(L"Levels", dir, instincts_map_name);
            fprintf(stderr, "[FCI] Instincts multiplayer maps: %d from %ls\n", found, dir);
            return;
        }
    }
    if (opt && _stricmp(opt, "auto"))
        fprintf(stderr, "[FCI] instincts-maps: no Instincts levels (Mnn_ folders) under %s\n", opt);
}

/* Evolution's editor mounts farcryed.dat, which holds every MET_ template's level pak, and reads a map's
 * template files from it before the template pak itself; mounting the shipped multiplayer levels' paks beside
 * it lets a map built on one of them load (backlog 100). Called where the editor has just opened farcryed.dat. */
typedef void (*recomp_func_t)(void);
extern recomp_func_t recomp_lookup(uint32_t va);

/* call a lifted thiscall function with a string argument (copied below the stack, between the callee's frame
 * and ours) and one more dword; the caller's registers are kept. Returns eax. */
static uint32_t guest_call_str(uint32_t va, uint32_t this_, const char *text, uint32_t arg2)
{
    const uint32_t sp = g_esp, a = g_eax, c = g_ecx, d = g_edx, b = g_ebx, si = g_esi, di = g_edi;
    const uint32_t str = (g_esp - 0x100) & ~3u;
    recomp_func_t fn = recomp_lookup(va);
    uint32_t result;
    if (!fn || strlen(text) >= 0xC0)
        return 0;
    memcpy((void *)XBOX_PTR(str), text, strlen(text) + 1);
    g_esp = str - 16;
    g_esp -= 4, MEM32(g_esp) = arg2;
    g_esp -= 4, MEM32(g_esp) = str;
    g_esp -= 4, MEM32(g_esp) = 0xFE0F0000u; /* a return address no code has: the lifted ret pops it */
    g_ecx = this_;
    fn();
    result = g_eax;
    g_esp = sp;
    g_eax = a, g_ecx = c, g_edx = d, g_ebx = b, g_esi = si, g_edi = di;
    return result;
}

#define FS_OBJECT                                                                                            \
    0x00679708u /* the file system (sub_00180CC0 returns it): archive slots, +0x80 current, +0x88 */
static uint32_t s_stock_paks[64];
static int s_stock_count;

static int stock_open(const char *name)
{
    char path[160];
    uint32_t pak;
    snprintf(path, sizeof path, "D:\\Levels\\%s\\%s.dat", name, name);
    /* sub_00181640 opens an archive: (path, flags 0 as sub_0007AB40 passes) */
    pak = guest_call_str(0x00181640, MEM32(FS_OBJECT), path, 0);
    if (pak && s_stock_count < 64)
        s_stock_paks[s_stock_count++] = pak;
    return pak != 0;
}

/* The template loader (sub_0007AB40) opens levels\<template>\<template>.dat, reads its missions from the
 * current archive, then closes it. Opening a stock pak that is already open returns it without making it
 * current, and the close would free it: so it becomes current here, and the close puts the previous one back. */
static uint32_t s_borrowed, s_saved_current, s_saved_flag;

void fci_template_opened(uint32_t pak)
{
    const uint32_t fs = MEM32(FS_OBJECT);
    for (int i = 0; pak && fs && i < s_stock_count; i++)
        if (s_stock_paks[i] == pak) {
            s_borrowed = pak;
            s_saved_current = MEM32(fs + 0x80);
            s_saved_flag = MEM8(fs + 0x88);
            MEM32(fs + 0x80) = pak;
            MEM8(fs + 0x88) = 1;
            return;
        }
}

int fci_template_closing(uint32_t pak)
{
    const uint32_t fs = MEM32(FS_OBJECT);
    if (!pak || pak != s_borrowed)
        return 0;
    MEM32(fs + 0x80) = s_saved_current;
    MEM8(fs + 0x88) = (uint8_t)s_saved_flag;
    s_borrowed = 0;
    return 1; /* skip the close: the stock pak stays open */
}

/* the stock levels opened beside farcryed.dat: folder name and host folder, for reading their own files */
static struct stock_level {
    char name[64];
    wchar_t dir[MAX_PATH];
    int biome; /* -2 unknown, -1 none, else the editor's biome table index */
} s_stock_levels[64];
static int s_stock_level_count;

static uint32_t crc32_text(const char *s)
{
    uint32_t c = 0xFFFFFFFFu;
    for (; *s; s++) {
        c ^= (uint8_t)*s;
        for (int k = 0; k < 8; k++)
            c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}

/* one file of the pak <dir>\<stem>.dat/.fat (entries by CRC-32 of the file's lower-case game path, key),
 * malloc'd and NUL-terminated; NULL when absent */
static char *pak_read(const wchar_t *dir, const char *stem, const char *key)
{
    wchar_t path[MAX_PATH];
    uint8_t *fat = NULL;
    char *data = NULL;
    DWORD got;
    HANDLE h;
    uint32_t i, n, hash = crc32_text(key), fat_size;
    swprintf_s(path, MAX_PATH, L"%s\\%hs.fat", dir, stem);
    h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return NULL;
    fat_size = GetFileSize(h, NULL);
    if (fat_size >= 8 && fat_size < (1u << 24) && (fat = malloc(fat_size)) != NULL
        && (!ReadFile(h, fat, fat_size, &got, NULL) || got != fat_size)) {
        free(fat);
        fat = NULL;
    }
    CloseHandle(h);
    if (!fat)
        return NULL;
    memcpy(&n, fat + 4, 4);
    for (i = 0; i < n && 8 + 12 * (i + 1) <= fat_size; i++) {
        uint32_t e[3];
        memcpy(e, fat + 8 + 12 * i, 12);
        if (e[2] != hash || e[1] >= (1u << 24))
            continue;
        swprintf_s(path, MAX_PATH, L"%s\\%hs.dat", dir, stem);
        h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
        if (h != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER at;
            at.QuadPart = e[0];
            if ((data = malloc(e[1] + 1)) != NULL && SetFilePointerEx(h, at, NULL, FILE_BEGIN)
                && ReadFile(h, data, e[1], &got, NULL) && got == e[1]) {
                data[e[1]] = 0;
            } else {
                free(data);
                data = NULL;
            }
            CloseHandle(h);
        }
        break;
    }
    free(fat);
    return data;
}

static char *stock_read(const struct stock_level *lv, const char *file)
{
    char key[160], lower[64];
    size_t i;
    for (i = 0; lv->name[i] && i < sizeof lower - 1; i++)
        lower[i] = (char)tolower((unsigned char)lv->name[i]);
    lower[i] = 0;
    snprintf(key, sizeof key, "\\levels\\%s\\%s", lower, file);
    for (i = 0; key[i]; i++)
        key[i] = (char)tolower((unsigned char)key[i]);
    return pak_read(lv->dir, lower, key);
}

static struct stock_level *stock_find(const char *name)
{
    for (int i = 0; i < s_stock_level_count; i++)
        if (!_stricmp(s_stock_levels[i].name, name))
            return &s_stock_levels[i];
    return NULL;
}

/* The editor picks its terrain paint textures by the template's biome, testing the level name for MET_Beach,
 * MET_Jungle, MET_Swamp and MET_Forest (sub_00088F60..sub_00088FF0, table 0x64C158). A stock level's biome
 * is the one its own terrain detail textures name most (leveldata.xml); none named counts as Beach. */
static int stock_biome(struct stock_level *lv)
{
    static const char *words[4] = {"beach", "jungle", "swamp", "forest"};
    int count[4] = {0}, best = 0;
    char *xml, *p;
    if (lv->biome != -2)
        return lv->biome;
    lv->biome = 0;
    if ((xml = stock_read(lv, "leveldata.xml")) == NULL)
        return lv->biome;
    for (p = xml; *p; p++)
        *p = (char)tolower((unsigned char)*p);
    for (p = strstr(xml, "detailtexture=\""); p; p = strstr(p + 1, "detailtexture=\"")) {
        char *end = strchr(p + 15, '"');
        if (!end)
            break;
        for (int k = 0; k < 4; k++) {
            char *w = strstr(p + 15, words[k]);
            if (w && w < end)
                count[k]++;
        }
    }
    free(xml);
    for (int k = 1; k < 4; k++)
        if (count[k] > count[best])
            best = k;
    lv->biome = best;
    fprintf(stderr, "[FCI] stock templates: %s counts as %s\n", lv->name, words[best]);
    return lv->biome;
}

/* gate for the four biome tests: (std::string *name), cdecl; a stock level answers by its own biome */
static int biome_gate(int k)
{
    const uint32_t s = MEM32(g_esp + 4);
    const uint32_t text
            = MEM32(s + 0x18) >= 0x10 ? MEM32(s + 4) : s + 4; /* std::string: heap past 15 chars */
    char name[64];
    struct stock_level *lv;
    uint32_t i;
    for (i = 0; i < sizeof name - 1 && MEM8(text + i); i++)
        name[i] = (char)MEM8(text + i);
    name[i] = 0;
    if ((lv = stock_find(name)) == NULL)
        return 0;
    g_eax = stock_biome(lv) == k;
    g_esp += 4; /* ret */
    return 1;
}

int fci_gate_00088F60(void) { return biome_gate(0); }
int fci_gate_00088F90(void) { return biome_gate(1); }
int fci_gate_00088FC0(void) { return biome_gate(2); }
int fci_gate_00088FF0(void) { return biome_gate(3); }

/* The editor's template loader reads four time-of-day presets, levels\<template>\mission_{sunrise,daytime,
 * sunset,nightime}.xml, and a missing one is fatal (its error screen halts); a stock level has none. They are
 * made here from the biome's MET_<biome>_Military preset (Editor equip pack, weapons, map fence) with the
 * level's own environment and script, into <save>\fci-generated, which the path layer falls back to. */
static const char *text_between(const char *s, const char *from, const char *to, size_t *len)
{
    const char *a = strstr(s, from), *b = a ? strstr(a, to) : NULL;
    if (!b)
        return NULL;
    *len = (size_t)(b + strlen(to) - a);
    return a;
}

static void stock_missions(struct stock_level *lv)
{
    static const char *tods[4] = {"sunrise", "daytime", "sunset", "nightime"};
    static const char *biomes[4] = {"beach", "jungle", "swamp", "forest"};
    static const char *own[] = {"mission_ffa.xml", "mission_tdm.xml", "mission_ctf.xml", "mission_sas.xml"};
    extern BOOL xbox_translate_path(const char *xbox_path, WCHAR *host_path_buf, DWORD buf_size);
    wchar_t game[MAX_PATH], path[MAX_PATH], *slash;
    char lower[64], *mission = NULL;
    size_t i;
    if (!s_save_dir[0] || !xbox_translate_path("D:\\farcryed.fat", game, MAX_PATH)
        || (slash = wcsrchr(game, L'\\')) == NULL)
        return;
    *slash = 0;
    for (i = 0; lv->name[i] && i < sizeof lower - 1; i++)
        lower[i] = (char)tolower((unsigned char)lv->name[i]);
    lower[i] = 0;
    for (i = 0; i < sizeof own / sizeof own[0] && !mission; i++)
        mission = stock_read(lv, own[i]);
    if (!mission)
        return;
    for (int t = 0; t < 4; t++) {
        char key[128], *preset;
        const char *env, *penv, *script, *pscript, *end, *pend;
        size_t env_len = 0, penv_len = 0;
        FILE *f;
        swprintf_s(path, MAX_PATH, L"%s\\fci-generated\\levels\\%hs\\mission_%hs.xml", s_save_dir, lower,
                   tods[t]);
        if (GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES)
            continue; /* made by an earlier start */
        snprintf(key, sizeof key, "\\levels\\met_%s_military\\mission_%s.xml", biomes[stock_biome(lv)],
                 tods[t]);
        preset = pak_read(game, "farcryed", key);
        penv = preset ? text_between(preset, "<Environment>", "</Environment>", &penv_len) : NULL;
        env = text_between(mission, "<Environment>", "</Environment>", &env_len);
        script = preset ? strstr(preset, " Script=\"") : NULL;
        pscript = strstr(mission, " Script=\"");
        end = script ? strchr(script + 9, '"') : NULL;
        pend = pscript ? strchr(pscript + 9, '"') : NULL;
        if (!penv || !env || !end || !pend || end > penv) {
            fprintf(stderr, "[FCI] stock templates: no %s preset for %s\n", tods[t], lv->name);
            free(preset);
            continue;
        }
        for (wchar_t *p = path + wcslen(s_save_dir) + 1; (p = wcschr(p, L'\\')) != NULL; p++) {
            *p = 0;
            CreateDirectoryW(path, NULL);
            *p = L'\\';
        }
        if (!_wfopen_s(&f, path, L"wb") && f) {
            fwrite(preset, 1, (size_t)(script - preset), f);     /* the preset up to its script */
            fwrite(pscript, 1, (size_t)(pend + 1 - pscript), f); /* the level's script */
            fwrite(end + 1, 1, (size_t)(penv - end - 1), f);     /* the preset up to its environment */
            fwrite(env, 1, env_len, f);                          /* the level's environment */
            fputs(penv + penv_len, f);                           /* the rest of the preset */
            fclose(f);
        }
        free(preset);
    }
    free(mission);
}

static int stock_scan(const wchar_t *dir, int *opened)
{
    WIN32_FIND_DATAW fd;
    wchar_t pattern[MAX_PATH];
    HANDLE h;
    int seen = 0;
    swprintf_s(pattern, MAX_PATH, L"%s\\M*", dir);
    if ((h = FindFirstFileW(pattern, &fd)) == INVALID_HANDLE_VALUE)
        return 0;
    do {
        char name[64];
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || !instincts_map_name(fd.cFileName)
            || !WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, name, sizeof name, NULL, NULL))
            continue;
        seen++;
        if (stock_open(name)) {
            (*opened)++;
            if (s_stock_level_count < 64) {
                struct stock_level *lv = &s_stock_levels[s_stock_level_count++];
                strcpy_s(lv->name, sizeof lv->name, name);
                swprintf_s(lv->dir, MAX_PATH, L"%s\\%s", dir, fd.cFileName);
                lv->biome = -2;
                stock_missions(lv);
            }
        } else
            fprintf(stderr, "[FCI] stock templates: %s did not open\n", name);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return seen;
}

void fci_stock_templates_mount(void)
{
    extern BOOL xbox_translate_path(const char *xbox_path, WCHAR *host_path_buf, DWORD buf_size);
    static int done;
    wchar_t levels[MAX_PATH];
    int seen = 0, opened = 0;
    if (done) /* the editor reopens farcryed.dat after a map; the paks stay open */
        return;
    done = 1;
    /* the disc's own levels only: the Instincts ones (instincts-maps) are untested here, and the file
     * system has 32 archive slots */
    if (xbox_translate_path("D:\\Levels", levels, MAX_PATH))
        seen += stock_scan(levels, &opened);
    fprintf(stderr, "[FCI] stock templates: %d of %d level paks opened beside farcryed.dat\n", opened, seen);
}

/* RECOMP_FCI_NEW_MAP_TEMPLATE=<level> (debugging): a new map takes that level as its template whatever the
 * picker chose; called with the template name std::string sub_00089160 has just built */
void fci_new_map_template(uint32_t name_string)
{
    const char *t = getenv("RECOMP_FCI_NEW_MAP_TEMPLATE");
    if (!t || !*t)
        return;
    guest_call_str(0x000436D0, name_string, t, (uint32_t)strlen(t)); /* std::string::assign(text, length) */
    fprintf(stderr, "[FCI] new map template: %s\n", t);
}
