/* Minimal mock of windows.h for the fci_config.c unit test (tests/test_damage_blur_key.py).
 *
 * fci_config.c is a Windows host file; the test compiles it natively to drive its fci.ini
 * dedup pass, so this supplies just the types and functions it names. The driver
 * (tests/damage_blur_test.c) defines the stub bodies. localtime_s and _putenv are the
 * MSVC/MinGW CRT functions glibc leaves undeclared.
 */
#ifndef FCI_TEST_WINDOWS_H
#define FCI_TEST_WINDOWS_H

#include <stddef.h>
#include <stdint.h>
#include <time.h>

#define MAX_PATH 260
typedef uint32_t DWORD;
typedef void *HANDLE;
#define INVALID_HANDLE_VALUE ((HANDLE)(intptr_t)-1)
#define STD_ERROR_HANDLE 3u
#define FILE_TYPE_UNKNOWN 0
#define FILE_TYPE_CHAR 2
#define MOVEFILE_REPLACE_EXISTING 1

typedef struct {
    char cFileName[MAX_PATH];
} WIN32_FIND_DATAA;

DWORD GetModuleFileNameA(void *mod, char *out, DWORD size);
DWORD ExpandEnvironmentStringsA(const char *in, char *out, DWORD size);
int CreateDirectoryA(const char *path, void *sa);
HANDLE FindFirstFileA(const char *pattern, WIN32_FIND_DATAA *fd);
int FindNextFileA(HANDLE h, WIN32_FIND_DATAA *fd);
int FindClose(HANDLE h);
int DeleteFileA(const char *path);
int MoveFileExA(const char *from, const char *to, DWORD flags);
int SetEnvironmentVariableA(const char *name, const char *value);
/* a console handle: open_session_log then leaves the log on the console (no freopen), so the
 * test's stdout is not redirected into a log file */
HANDLE GetStdHandle(DWORD which);
DWORD GetFileType(HANDLE h);
/* the CRT stand-ins match the mingw declarations (stdlib.h, time.h, string.h) */
int localtime_s(struct tm *tm, const time_t *time);
int _putenv(const char *nv);
int _putenv_s(const char *name, const char *value);
int _stricmp(const char *a, const char *b);

#endif
