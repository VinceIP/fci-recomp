/* Unit test for the damage-blur fci.ini key (B95): gfx-damage-blur, with the pre-rename
 * debug-mystery-blur read as an alias that the new key beats when both are set. Compiles the
 * shipping src/fci_config.c and drives the real fci_config_load.
 *
 * fci_config.c looks for fci.ini next to the executable, so the test runs the built driver
 * from a directory that contains the test fci.ini (the pytest copies the driver in and writes
 * the fci.ini beside it). GetModuleFileNameA is the real one on Windows; on the Linux sandbox
 * the stand-in below reads /proc/self/exe.
 *
 * Vectors (one process run each, the fci.ini content per vector):
 *   alias-only        debug-mystery-blur = 0 alone: applied as gfx-damage-blur
 *   new-only          gfx-damage-blur = 0 alone: applied
 *   both-new-first    both set, the new key first: the new key's value wins
 *   both-alias-first  both set, the alias first: the new key's value still wins
 *
 * The runtime applies the RECOMP_* arguments in order, so the test reports the last
 * RECOMP_FCI_BLUR_TEXTURE argument (the default sets it to 1 first, the ini lines after).
 *
 * On Windows the real headers, CRT and Win32 API are used; the stand-ins below exist only for
 * the Linux sandbox, where fci_config.c's Windows calls have no implementation to link against.
 *
 *   pytest tests/test_damage_blur_key.py
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#include "windows.h" /* the mock (tests/config_mock/): the types the stand-ins below use */
#endif

#ifndef _WIN32
/* --- the Windows API and CRT stand-ins fci_config.c calls, for the Linux sandbox only --- */
DWORD GetModuleFileNameA(void *mod, char *out, DWORD size)
{
    (void)mod;
    ssize_t n = readlink("/proc/self/exe", out, size - 1);
    if (n < 0)
        return 0;
    out[n] = 0;
    char *slash = strrchr(out, '/');
    if (slash)
        *slash = 0; /* fci_config.c expects the directory, the file name stripped */
    return (DWORD)strlen(out);
}
DWORD ExpandEnvironmentStringsA(const char *in, char *out, DWORD size)
{
    snprintf(out, size, "%s", in);
    return (DWORD)strlen(out);
}
int CreateDirectoryA(const char *path, void *sa) { (void)path, (void)sa; return 1; }
HANDLE FindFirstFileA(const char *pattern, WIN32_FIND_DATAA *fd)
{
    (void)pattern, (void)fd;
    return INVALID_HANDLE_VALUE;
}
int FindNextFileA(HANDLE h, WIN32_FIND_DATAA *fd) { (void)h, (void)fd; return 0; }
int FindClose(HANDLE h) { (void)h; return 1; }
int DeleteFileA(const char *path) { (void)path; return 1; }
int MoveFileExA(const char *from, const char *to, DWORD flags)
{
    (void)from, (void)to, (void)flags;
    return 0;
}
int SetEnvironmentVariableA(const char *name, const char *value)
{
    (void)name, (void)value;
    return 1;
}
/* a console: open_session_log then leaves the log on the console (no freopen), so the
 * test's stdout is not redirected into a log file */
HANDLE GetStdHandle(DWORD which) { (void)which; return (HANDLE)1; }
DWORD GetFileType(HANDLE h) { (void)h; return FILE_TYPE_CHAR; }
int localtime_s(struct tm *tm, const time_t *time) { (void)tm, (void)time; return 0; }
int _putenv(const char *nv) { (void)nv; return 0; }
int _putenv_s(const char *name, const char *value) { (void)name, (void)value; return 0; }
int _stricmp(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        int ca = (unsigned char)*a | 0x20, cb = (unsigned char)*b | 0x20;
        if (ca != cb)
            return ca < cb ? -1 : 1;
    }
    return ((unsigned char)*a | 0x20) - ((unsigned char)*b | 0x20);
}
#endif

/* fci_display.c, linked out here */
int fci_normalize_aspect(const char *value, char *out, size_t size)
{
    (void)value;
    snprintf(out, size, "4:3");
    return 1;
}

#include "fci_config.c"

int main(int argc, char **argv)
{
    /* the default launch: fci_config_load fills argv from the fci.ini beside the executable */
    int c = 1;
    char *a[2] = {argv[0], 0};
    char **argvp = a;
    fci_config_load(&c, &argvp);

    /* argv[1] names another argument to report (test_log_verbosity.py); "none" when it is absent */
    const char *prefix = argc > 1 ? argv[1] : "RECOMP_FCI_BLUR_TEXTURE=";
    const char *last = NULL;
    for (int i = 1; i < c; i++)
        if (!strncmp(argvp[i], prefix, strlen(prefix)))
            last = argvp[i] + strlen(prefix);
    if (!last && argc <= 1)
        return printf("FAIL no RECOMP_FCI_BLUR_TEXTURE argument\n"), 1;
    printf("VALUE %s\n", last ? last : "none");
    return 0;
}
