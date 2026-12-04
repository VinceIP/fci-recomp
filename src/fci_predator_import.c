/* Predator map import: Win32 glue around fci_predator_convert.c (n270). */
#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <winsock2.h>
#include <windows.h>

#include "fci_image.h"
#include "fci_predator_convert.h"
#include "fci_turn_wire.h"

static const wchar_t *EVOLUTION_TITLE_ID = L"55530060";
static const wchar_t *MANIFEST_NAME = L"predator-imports.txt";
static const wchar_t *DROP_FOLDER_NAME = L"PredatorMaps";

#define MAX_PATH_LEN      4096
#define PKG_SIZE_LIMIT    (64 * 1024 * 1024)
#define MAX_RECURSE_DEPTH 4

/* ------------------------------------------------------------------ */
/* read a file into a malloc'd buffer (wide path)                      */
/* ------------------------------------------------------------------ */
static int read_file_w(const wchar_t *path, uint8_t **out, size_t *out_len)
{
    FILE *f = _wfopen(path, L"rb");
    if (!f)
        return -1;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0 || (size_t)sz > PKG_SIZE_LIMIT) {
        fclose(f);
        return -1;
    }
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) {
        fclose(f);
        return -1;
    }
    if (sz > 0 && fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        free(buf);
        fclose(f);
        return -1;
    }
    fclose(f);
    *out = buf;
    *out_len = (size_t)sz;
    return 0;
}

/* ------------------------------------------------------------------ */
/* write a buffer to a file (wide path)                                */
/* ------------------------------------------------------------------ */
static int write_file_w(const wchar_t *path, const uint8_t *buf, size_t len)
{
    FILE *f = _wfopen(path, L"wb");
    if (!f)
        return -1;
    if (len > 0 && fwrite(buf, 1, len, f) != len) {
        fclose(f);
        return -1;
    }
    fclose(f);
    return 0;
}

/* ------------------------------------------------------------------ */
/* create a directory tree (wide path); checks each level's result     */
/* ------------------------------------------------------------------ */
static int mkdirs_w(const wchar_t *path)
{
    wchar_t tmp[MAX_PATH_LEN];
    size_t len = wcslen(path);
    if (len == 0 || len >= MAX_PATH_LEN)
        return -1;
    memcpy(tmp, path, len * sizeof(wchar_t) + sizeof(wchar_t));
    for (wchar_t *p = tmp + 1;; p++) {
        if (*p == L'\\' || *p == L'/' || !*p) {
            wchar_t c = *p;
            *p = 0;
            /* a drive root ("C:") refuses CreateDirectory with access denied: an existing folder is enough */
            DWORD a = GetFileAttributesW(tmp);
            if (!(a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY))
                && !CreateDirectoryW(tmp, NULL) && GetLastError() != ERROR_ALREADY_EXISTS)
                return -1;
            *p = c;
            if (!c)
                break;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* get file size via GetFileAttributesExW (one call, no open/seek)     */
/* returns 0 on success, -1 on failure; *out_size gets the size        */
/* ------------------------------------------------------------------ */
static int file_size_w(const wchar_t *path, size_t *out_size)
{
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &fad))
        return -1;
    if (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
        return -1;
    LARGE_INTEGER sz;
    sz.HighPart = fad.nFileSizeHigh;
    sz.LowPart = fad.nFileSizeLow;
    *out_size = (size_t)sz.QuadPart;
    return 0;
}

/* ------------------------------------------------------------------ */
/* check if a file starts with "CON " (STFS magic)                     */
/* ------------------------------------------------------------------ */
static int is_stfs_package(const wchar_t *path)
{
    FILE *f = _wfopen(path, L"rb");
    if (!f)
        return 0;
    uint8_t hdr[4];
    int n = (int)fread(hdr, 1, 4, f);
    fclose(f);
    return n == 4 && memcmp(hdr, "CON ", 4) == 0;
}

/* ------------------------------------------------------------------ */
/* compute save folder name from package SHA-1 (12 upper hex chars)    */
/* ------------------------------------------------------------------ */
static void save_folder_from_sha1(const uint8_t *sha1, char out[13])
{
    static const char hexd[] = "0123456789ABCDEF";
    for (int i = 0; i < 6; i++) {
        out[i * 2] = hexd[sha1[i] >> 4];
        out[i * 2 + 1] = hexd[sha1[i] & 0xF];
    }
    out[12] = 0;
}

/* 1 if this .fat has a 32800-byte screenshot.xbt entry, 0 if not (or not a DAT2 .fat), -1 if unreadable */
static int fat_has_screenshot(const wchar_t *fat_path)
{
    uint8_t *fat = NULL;
    size_t fat_len = 0;
    if (read_file_w(fat_path, &fat, &fat_len) != 0)
        return -1;
    int has_shot = 0;
    if (fat_len >= 8 && memcmp(fat, "DAT2", 4) == 0) {
        uint32_t count = fat[4] | fat[5] << 8 | fat[6] << 16 | (uint32_t)fat[7] << 24;
        for (uint32_t k = 0; k < count && 8 + (size_t)k * 12 + 12 <= fat_len; k++) {
            size_t off = 8 + (size_t)k * 12;
            uint32_t sz
                    = fat[off + 4] | fat[off + 5] << 8 | fat[off + 6] << 16 | (uint32_t)fat[off + 7] << 24;
            if (sz == 32800) {
                has_shot = 1;
                break;
            }
        }
    }
    free(fat);
    return has_shot;
}

/* ------------------------------------------------------------------ */
/* Does the save folder's map .fat carry a screenshot.xbt entry?       */
/*                                                                     */
/* A map imported before the screenshot fix has a .dat/.fat but no     */
/* 32800-byte screenshot entry. Returns 1 if the .fat has one, 0 if    */
/* the .fat exists but lacks it (re-convert), -1 if no .fat is found.  */
/* ------------------------------------------------------------------ */
static int save_folder_has_screenshot(const wchar_t *save_root, const char *save_folder)
{
    wchar_t sub_pattern[MAX_PATH_LEN];
    _snwprintf(sub_pattern, MAX_PATH_LEN, L"%s\\%hs\\*", save_root, save_folder);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(sub_pattern, &fd);
    if (h == INVALID_HANDLE_VALUE)
        return -1;
    int has_shot = 0;
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0)
            continue;
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
            continue;
        wchar_t fat_pattern[MAX_PATH_LEN];
        _snwprintf(fat_pattern, MAX_PATH_LEN, L"%s\\%hs\\%ls\\*.fat", save_root, save_folder, fd.cFileName);
        WIN32_FIND_DATAW fd2;
        HANDLE h2 = FindFirstFileW(fat_pattern, &fd2);
        if (h2 == INVALID_HANDLE_VALUE)
            continue;
        wchar_t fat_path[MAX_PATH_LEN];
        _snwprintf(fat_path, MAX_PATH_LEN, L"%s\\%hs\\%ls\\%ls", save_root, save_folder, fd.cFileName,
                   fd2.cFileName);
        FindClose(h2);
        if (fat_has_screenshot(fat_path) == 1) {
            has_shot = 1;
            break;
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return has_shot;
}

/* ------------------------------------------------------------------ */
/* recursively delete a directory tree (files then dirs, bottom-up)    */
/*                                                                     */
/* Guard: only the .tmp/.old staging folders are ever deleted, and only */
/* under save_root. Refusing anything else means a wrong path can never */
/* delete a player's save folder (this is a recursive delete).          */
/* returns 0 on success, -1 if anything could not be removed            */
/* ------------------------------------------------------------------ */
static int rmtree_inner(const wchar_t *path)
{
    wchar_t pattern[MAX_PATH_LEN];
    _snwprintf(pattern, MAX_PATH_LEN, L"%s\\*", path);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE)
        return -1;
    int ok = 1;
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0)
            continue;
        wchar_t full[MAX_PATH_LEN];
        _snwprintf(full, MAX_PATH_LEN, L"%s\\%ls", path, fd.cFileName);
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            && (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
            if (!RemoveDirectoryW(full)) /* a junction: remove the link, never what it points to */
                ok = 0;
        } else if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (rmtree_inner(full) != 0)
                ok = 0;
        } else if (!DeleteFileW(full)) {
            ok = 0;
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    if (!RemoveDirectoryW(path))
        ok = 0;
    return ok ? 0 : -1;
}

static int rmdir_w(const wchar_t *path, const wchar_t *save_root)
{
    size_t len = wcslen(path), rootlen = wcslen(save_root);
    int under_root = len > rootlen + 1 && wcsncmp(path, save_root, rootlen) == 0
                     && (path[rootlen] == L'\\' || path[rootlen] == L'/');
    int staging = len > 4 && (wcscmp(path + len - 4, L".tmp") == 0 || wcscmp(path + len - 4, L".old") == 0);
    /* checked once at the top: only a <SAVE>.tmp/.old folder under save_root, never via ".." */
    if (!under_root || !staging || wcsstr(path + rootlen, L".."))
        return -1;
    return rmtree_inner(path);
}

/* ------------------------------------------------------------------ */
/* the map id of an existing save folder (the subfolder under <SAVE>/) */
/* returns 0 on success, -1 if no map subfolder is found               */
/* ------------------------------------------------------------------ */
static int save_folder_map_id(const wchar_t *save_root, const char *save_folder, char *out, int out_cap)
{
    wchar_t sub_pattern[MAX_PATH_LEN];
    _snwprintf(sub_pattern, MAX_PATH_LEN, L"%s\\%hs\\*", save_root, save_folder);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(sub_pattern, &fd);
    if (h == INVALID_HANDLE_VALUE)
        return -1;
    int found = -1;
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0)
            continue;
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
            continue;
        int n = WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, out, out_cap, NULL, NULL);
        if (n > 0 && n <= out_cap) {
            found = 0;
            break;
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return found;
}

/* ------------------------------------------------------------------ */
/* manifest: append a line (binary mode, UTF-8)                        */
/* format: <sha1_hex> <status> <detail> <source_path>\n               */
/* ------------------------------------------------------------------ */
static void manifest_append(const wchar_t *manifest_path, const uint8_t *sha1, const char *status,
                            const char *detail, const wchar_t *source_path)
{
    char hash_hex[65];
    for (int i = 0; i < 20; i++)
        sprintf(hash_hex + i * 2, "%02x", sha1[i]);
    hash_hex[40] = 0;

    /* detail: replace spaces with underscores */
    char det[512];
    const char *src = detail;
    int di = 0;
    while (*src && di < (int)sizeof(det) - 1) {
        det[di++] = (*src == ' ') ? '_' : *src;
        src++;
    }
    det[di] = 0;

    /* source path: wide -> UTF-8 */
    char src_utf8[MAX_PATH_LEN];
    int n = WideCharToMultiByte(CP_UTF8, 0, source_path, -1, src_utf8, (int)sizeof(src_utf8), NULL, NULL);
    if (n <= 0)
        src_utf8[0] = 0;

    char line[8192];
    if (strcmp(status, "fail") == 0)
        snprintf(line, sizeof(line), "%s fail@%d %s %s\n", hash_hex, FCI_PRED_CONVERTER_VERSION, det,
                 src_utf8);
    else
        /* "ok" lines carry the converter version ("ok@<v>"), like fail lines do:
         * an ok from an older converter (or the old versionless "ok") is re-converted. */
        snprintf(line, sizeof(line), "%s ok@%d %s %s\n", hash_hex, FCI_PRED_CONVERTER_VERSION, det, src_utf8);

    FILE *f = _wfopen(manifest_path, L"ab");
    if (!f)
        return;
    fputs(line, f);
    fclose(f);
}

/* ------------------------------------------------------------------ */
/* manifest: look up a hash; returns 1=ok, 2=fail, 3=older ok, 0=none  */
/* ------------------------------------------------------------------ */
static int manifest_lookup(const wchar_t *manifest_path, const uint8_t *sha1)
{
    FILE *f = _wfopen(manifest_path, L"rb");
    if (!f)
        return 0;
    /* read the whole file, then apply the portable line rule (last line decides) */
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) {
        fclose(f);
        return 0;
    }
    char *buf = (char *)malloc((size_t)sz + 1);
    if (!buf) {
        fclose(f);
        return 0;
    }
    size_t rd = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[rd] = 0;
    int result = fci_pred_manifest_status(buf, rd, sha1);
    free(buf);
    return result;
}

/* ------------------------------------------------------------------ */
/* get the exe directory                                               */
/* ------------------------------------------------------------------ */
static int get_exe_dir(wchar_t *out, int out_cap)
{
    wchar_t exe_path[MAX_PATH];
    DWORD n = GetModuleFileNameW(NULL, exe_path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH)
        return -1;
    wchar_t *bs = wcsrchr(exe_path, L'\\');
    if (!bs)
        return -1;
    *bs = 0;
    if ((int)wcslen(exe_path) >= out_cap)
        return -1;
    memcpy(out, exe_path, wcslen(exe_path) * sizeof(wchar_t) + sizeof(wchar_t));
    return 0;
}

/* ------------------------------------------------------------------ */
/* process one package: convert, write to .tmp, move to final          */
/*                                                                     */
/* save_folder: the 12-char save folder name (pre-computed)            */
/* source_path: full wide path of the source file (for manifest)       */
/* reason_buf: on failure, the reason string (spaces -> underscores)   */
/*                                                                     */
/* Returns 0 on success, -1 on failure.                                */
/* ------------------------------------------------------------------ */
static int process_package(const uint8_t *pkg_data, size_t pkg_len, const wchar_t *save_root,
                           const char *save_folder, const wchar_t *source_path, char *reason_buf,
                           int reason_cap, int *elapsed_ms)
{
    LARGE_INTEGER t0, t1, freq;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);

    pred_outfile *files = NULL;
    int nfiles = 0;
    const char *reason = NULL;
    int rc = fci_pred_convert(pkg_data, pkg_len, 0, &files, &nfiles, &reason);

    QueryPerformanceCounter(&t1);
    *elapsed_ms = (int)((t1.QuadPart - t0.QuadPart) * 1000 / freq.QuadPart);

    if (rc != 0) {
        snprintf(reason_buf, reason_cap, "%s", reason ? reason : "unknown error");
        return -1;
    }

    /* Verify all paths start with "<save_folder>/" and strip that prefix */
    char prefix[16];
    snprintf(prefix, sizeof(prefix), "%s/", save_folder);
    size_t prefix_len = strlen(prefix);
    for (int i = 0; i < nfiles; i++) {
        if (strncmp(files[i].relpath, prefix, prefix_len) != 0) {
            fci_pred_convert_free_files(files, nfiles);
            snprintf(reason_buf, reason_cap, "bad_output_path");
            return -1;
        }
    }

    /* The map id is the subfolder under <SAVE>/ (the first component of any
     * file that has one). It is deterministic from the package, so a re-
     * conversion of the same package yields the same id. */
    char new_map_id[64] = "";
    for (int i = 0; i < nfiles; i++) {
        const char *rel = files[i].relpath + prefix_len;
        const char *slash = strchr(rel, '/');
        if (slash && slash != rel) {
            size_t idlen = (size_t)(slash - rel);
            if (idlen >= sizeof(new_map_id))
                idlen = sizeof(new_map_id) - 1;
            memcpy(new_map_id, rel, idlen);
            new_map_id[idlen] = 0;
            break;
        }
    }

    /* Final dir, and whether it already exists (a re-conversion). A rename
     * cannot overwrite an existing directory, so the two cases branch below. */
    wchar_t final_dir[MAX_PATH_LEN];
    _snwprintf(final_dir, MAX_PATH_LEN, L"%s\\%hs", save_root, save_folder);
    DWORD attrs = GetFileAttributesW(final_dir);
    int exists = (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY)) ? 1 : 0;

    /* Temp dir: <save root>\<SAVE>.tmp. Remove a leftover from a crashed run
     * first so the write below starts from a clean tree. */
    wchar_t tmp_dir[MAX_PATH_LEN];
    _snwprintf(tmp_dir, MAX_PATH_LEN, L"%s\\%hs.tmp", save_root, save_folder);
    DWORD tattrs = GetFileAttributesW(tmp_dir);
    if (tattrs != INVALID_FILE_ATTRIBUTES && (tattrs & FILE_ATTRIBUTE_DIRECTORY))
        rmdir_w(tmp_dir, save_root);
    if (mkdirs_w(tmp_dir) != 0) {
        fci_pred_convert_free_files(files, nfiles);
        snprintf(reason_buf, reason_cap, "cannot_create_tmp_dir");
        return -1;
    }

    /* Write all files, stripping the "<SAVE>/" prefix */
    for (int i = 0; i < nfiles; i++) {
        const char *rel = files[i].relpath + prefix_len;

        wchar_t wrel[512];
        int wn = MultiByteToWideChar(CP_UTF8, 0, rel, -1, wrel, 512);
        if (wn <= 0) {
            fci_pred_convert_free_files(files, nfiles);
            rmdir_w(tmp_dir, save_root);
            snprintf(reason_buf, reason_cap, "path_conversion_failed");
            return -1;
        }

        for (wchar_t *s = wrel; *s; s++)
            if (*s == L'/')
                *s = L'\\'; /* the converter's paths use '/'; the parent split below looks for '\' */
        wchar_t wpath[MAX_PATH_LEN];
        _snwprintf(wpath, MAX_PATH_LEN, L"%s\\%ls", tmp_dir, wrel);

        /* Create parent directory (check result) */
        wchar_t *bs = wcsrchr(wpath, L'\\');
        if (bs) {
            *bs = 0;
            if (mkdirs_w(wpath) != 0) {
                fci_pred_convert_free_files(files, nfiles);
                rmdir_w(tmp_dir, save_root);
                snprintf(reason_buf, reason_cap, "cannot_create_parent_dir");
                return -1;
            }
            *bs = L'\\';
        }

        if (write_file_w(wpath, files[i].data, files[i].len) != 0) {
            fci_pred_convert_free_files(files, nfiles);
            rmdir_w(tmp_dir, save_root);
            snprintf(reason_buf, reason_cap, "cannot_write_file");
            return -1;
        }
    }
    if (exists) {
        /* Re-conversion: the map id must match the existing folder; otherwise
         * something is inconsistent -- leave the old folder untouched. */
        char old_map_id[64] = "";
        if (save_folder_map_id(save_root, save_folder, old_map_id, (int)sizeof(old_map_id)) != 0
            || strcmp(old_map_id, new_map_id) != 0) {
            fci_pred_convert_free_files(files, nfiles);
            rmdir_w(tmp_dir, save_root);
            snprintf(reason_buf, reason_cap, "map_id_mismatch");
            return -1;
        }

        /* Folder swap, which has a clean rollback (a per-file replace could
         * leave a new .dat with an old .dat.sig -- a damaged map). The old
         * folder is moved aside to <SAVE>.old, the new .tmp moved in as <SAVE>,
         * and on failure the old folder is moved back. */
        wchar_t old_dir[MAX_PATH_LEN];
        _snwprintf(old_dir, MAX_PATH_LEN, L"%s\\%hs.old", save_root, save_folder);
        DWORD oattrs = GetFileAttributesW(old_dir);
        if (oattrs != INVALID_FILE_ATTRIBUTES && (oattrs & FILE_ATTRIBUTE_DIRECTORY))
            rmdir_w(old_dir, save_root); /* a leftover <SAVE>.old from a crashed run */

        /* Step 1: move <SAVE> aside to <SAVE>.old (the target does not exist). */
        if (!MoveFileExW(final_dir, old_dir, 0)) {
            DWORD err = GetLastError();
            fci_pred_convert_free_files(files, nfiles);
            rmdir_w(tmp_dir, save_root);
            snprintf(reason_buf, reason_cap, "swap_old_failed_error_%u", (unsigned)err);
            return -1;
        }

        /* Step 2: move the new .tmp in as <SAVE> (the target was just cleared).
         * If this fails, move the old folder back -- the map stays intact. */
        if (!MoveFileExW(tmp_dir, final_dir, 0)) {
            DWORD err = GetLastError();
            if (!MoveFileExW(old_dir, final_dir, 0))
                err = GetLastError(); /* the rollback also failed: report that */
            fci_pred_convert_free_files(files, nfiles);
            rmdir_w(tmp_dir, save_root);
            snprintf(reason_buf, reason_cap, "swap_new_failed_error_%u", (unsigned)err);
            return -1;
        }

        /* Step 3: success -- remove the now-empty <SAVE>.old. */
        fci_pred_convert_free_files(files, nfiles);
        rmdir_w(old_dir, save_root);
        return 0;
    }

    /* New save folder: rename .tmp -> <SAVE> (the target does not exist). */
    fci_pred_convert_free_files(files, nfiles);
    if (!MoveFileExW(tmp_dir, final_dir, MOVEFILE_REPLACE_EXISTING)) {
        DWORD err = GetLastError();
        snprintf(reason_buf, reason_cap, "move_failed_error_%u", (unsigned)err);
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* process a zip: extract packages, convert each, record manifest      */
/*                                                                     */
/* Returns 0 if all packages succeeded (or already existed), -1 if any */
/* failed. reason_buf gets the first failure reason.                   */
/* ------------------------------------------------------------------ */
static int process_zip(const uint8_t *zip_data, size_t zip_len, const wchar_t *save_root,
                       const wchar_t *manifest_path, const uint8_t *zip_sha1, const wchar_t *source_path,
                       char *reason_buf, int reason_cap, int *n_new, int *n_failed)
{
    *n_new = 0;
    *n_failed = 0;

    fci_pred_zip_pkg *pkgs = NULL;
    int npkgs = 0;
    int rc = fci_pred_zip_list_packages(zip_data, zip_len, &pkgs, &npkgs);
    if (rc != 0) {
        snprintf(reason_buf, reason_cap, "cannot_read_zip");
        manifest_append(manifest_path, zip_sha1, "fail", reason_buf,
                        source_path); /* not retried every start */
        return -1;
    }

    if (npkgs == 0) {
        snprintf(reason_buf, reason_cap, "no_packages_in_zip");
        manifest_append(manifest_path, zip_sha1, "fail", reason_buf, source_path);
        fci_pred_zip_free_packages(pkgs, npkgs);
        return -1;
    }

    int first_fail = 0;
    for (int i = 0; i < npkgs; i++) {
        /* Compute this package's SHA-1 and save folder */
        uint8_t pkg_sha1[20];
        fci_tw_sha1(pkgs[i].data, (int)pkgs[i].len, pkg_sha1);
        char save_folder[13];
        save_folder_from_sha1(pkg_sha1, save_folder);

        /* Check if this package's save already exists AND carries the screenshot.
         * A pre-fix import has the save folder but no screenshot.xbt, so it is
         * re-converted (the manifest "ok" for it is versionless/older). */
        wchar_t final_dir[MAX_PATH_LEN];
        _snwprintf(final_dir, MAX_PATH_LEN, L"%s\\%hs", save_root, save_folder);
        DWORD attrs = GetFileAttributesW(final_dir);
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY)
            && save_folder_has_screenshot(save_root, save_folder) == 1) {
            /* Already exists with a screenshot: skip conversion */
            manifest_append(manifest_path, pkg_sha1, "ok", save_folder, source_path);
            (*n_new)++;
            continue;
        }

        /* Check manifest for this package. An "ok" from the current converter is
         * final; an older/versionless "ok" (pre-fix) falls through to re-convert,
         * unless its save is gone: the player deleted the map, and it stays deleted. */
        int status = manifest_lookup(manifest_path, pkg_sha1);
        if (status == 1 || status == 2 || (status == 3 && attrs == INVALID_FILE_ATTRIBUTES)) {
            (*n_new)++; /* already processed */
            continue;
        }

        /* Convert and write */
        char pkg_reason[256];
        int elapsed_ms = 0;
        if (process_package(pkgs[i].data, pkgs[i].len, save_root, save_folder, source_path, pkg_reason,
                            (int)sizeof(pkg_reason), &elapsed_ms)
            == 0) {
            manifest_append(manifest_path, pkg_sha1, "ok", save_folder, source_path);
            (*n_new)++;
            fprintf(stderr, "[FCI] predator import: package %d/%d: ok -> %s (%d ms)\n", i + 1, npkgs,
                    save_folder, elapsed_ms);
        } else {
            manifest_append(manifest_path, pkg_sha1, "fail", pkg_reason, source_path);
            (*n_failed)++;
            if (!first_fail) {
                snprintf(reason_buf, reason_cap, "%s", pkg_reason);
                first_fail = 1;
            }
            fprintf(stderr, "[FCI] predator import: package %d/%d: failed: %s\n", i + 1, npkgs, pkg_reason);
        }
    }

    fci_pred_zip_free_packages(pkgs, npkgs);

    /* Record the zip itself in the manifest */
    if (*n_failed == 0)
        manifest_append(manifest_path, zip_sha1, "ok", "zip", source_path);
    else
        manifest_append(manifest_path, zip_sha1, "fail", reason_buf, source_path);

    return *n_failed == 0 ? 0 : -1;
}

/* ------------------------------------------------------------------ */
/* scan a directory for packages and zips, up to max_depth levels      */
/* ------------------------------------------------------------------ */
static void scan_dir(const wchar_t *dir, int depth, const wchar_t *save_root, const wchar_t *manifest_path,
                     int *n_new, int *n_skipped, int *n_failed)
{
    if (depth > MAX_RECURSE_DEPTH)
        return;

    wchar_t pattern[MAX_PATH_LEN];
    _snwprintf(pattern, MAX_PATH_LEN, L"%s\\*", dir);

    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE)
        return;

    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0)
            continue;

        wchar_t full_path[MAX_PATH_LEN];
        _snwprintf(full_path, MAX_PATH_LEN, L"%s\\%ls", dir, fd.cFileName);

        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            /* Recurse into subdirectory */
            scan_dir(full_path, depth + 1, save_root, manifest_path, n_new, n_skipped, n_failed);
            continue;
        }

        /* File: check size */
        size_t fsize;
        if (file_size_w(full_path, &fsize) != 0)
            continue;
        if (fsize == 0 || fsize > PKG_SIZE_LIMIT)
            continue;

        /* Check if zip or STFS package */
        const wchar_t *dot = wcsrchr(fd.cFileName, L'.');
        int is_zip = dot && _wcsicmp(dot, L".zip") == 0;
        int is_stfs = is_stfs_package(full_path);

        if (!is_zip && !is_stfs)
            continue;

        /* Read the file */
        uint8_t *data = NULL;
        size_t data_len = 0;
        if (read_file_w(full_path, &data, &data_len) != 0)
            continue;

        /* Hash the source file and check manifest */
        uint8_t sha1[20];
        fci_tw_sha1(data, (int)data_len, sha1);
        int status = manifest_lookup(manifest_path, sha1);
        if (status == 1 || status == 2) {
            (*n_skipped)++;
            free(data);
            continue;
        }

        if (is_zip) {
            /* Process zip */
            char reason[256];
            int zip_new = 0, zip_failed = 0;
            if (process_zip(data, data_len, save_root, manifest_path, sha1, full_path, reason,
                            (int)sizeof(reason), &zip_new, &zip_failed)
                == 0) {
                (*n_new) += zip_new;
                fprintf(stderr, "[FCI] predator import: %ls: ok (%d packages)\n", fd.cFileName, zip_new);
            } else {
                (*n_failed)++;
                fprintf(stderr, "[FCI] predator import: %ls: failed: %s\n", fd.cFileName, reason);
            }
        } else {
            /* Bare STFS package: compute save folder; skip only if it exists AND
             * carries the screenshot (a pre-fix import is re-converted). */
            char save_folder[13];
            save_folder_from_sha1(sha1, save_folder);

            wchar_t final_dir[MAX_PATH_LEN];
            _snwprintf(final_dir, MAX_PATH_LEN, L"%s\\%hs", save_root, save_folder);
            DWORD attrs = GetFileAttributesW(final_dir);
            if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY)
                && save_folder_has_screenshot(save_root, save_folder) == 1) {
                /* Already exists with a screenshot */
                manifest_append(manifest_path, sha1, "ok", save_folder, full_path);
                (*n_new)++;
                fprintf(stderr, "[FCI] predator import: %ls: ok -> %s (already exists)\n", fd.cFileName,
                        save_folder);
                free(data);
                continue;
            }

            if (status == 3 && attrs == INVALID_FILE_ATTRIBUTES) { /* imported before, deleted since */
                (*n_skipped)++;
                free(data);
                continue;
            }

            /* Convert and write */
            char reason[256];
            int elapsed_ms = 0;
            if (process_package(data, data_len, save_root, save_folder, full_path, reason,
                                (int)sizeof(reason), &elapsed_ms)
                == 0) {
                manifest_append(manifest_path, sha1, "ok", save_folder, full_path);
                (*n_new)++;
                fprintf(stderr, "[FCI] predator import: %ls: ok -> %s (%d ms)\n", fd.cFileName, save_folder,
                        elapsed_ms);
            } else {
                manifest_append(manifest_path, sha1, "fail", reason, full_path);
                (*n_failed)++;
                fprintf(stderr, "[FCI] predator import: %ls: failed: %s\n", fd.cFileName, reason);
            }
        }
        free(data);
    } while (FindNextFileW(h, &fd));

    FindClose(h);
}

/* Replace one editor copy (<sl_root>\<id>) with the save's map files; the same folder swap as a re-conversion. */
static int refresh_editor_copy(const wchar_t *sl_root, const wchar_t *src_dir, const char *map_id)
{
    static const wchar_t *const exts[] = {L".fat", L".fat.sig", L".dat", L".dat.sig"};
    wchar_t dst_dir[MAX_PATH_LEN], tmp_dir[MAX_PATH_LEN], old_dir[MAX_PATH_LEN];
    _snwprintf(dst_dir, MAX_PATH_LEN, L"%s\\%hs", sl_root, map_id);
    _snwprintf(tmp_dir, MAX_PATH_LEN, L"%s\\%hs.tmp", sl_root, map_id);
    _snwprintf(old_dir, MAX_PATH_LEN, L"%s\\%hs.old", sl_root, map_id);
    rmdir_w(tmp_dir, sl_root); /* leftovers from a crashed run */
    rmdir_w(old_dir, sl_root);
    if (!CreateDirectoryW(tmp_dir, NULL))
        return -1;
    for (int i = 0; i < 4; i++) {
        wchar_t from[MAX_PATH_LEN], to[MAX_PATH_LEN];
        _snwprintf(from, MAX_PATH_LEN, L"%s\\%hs%ls", src_dir, map_id, exts[i]);
        _snwprintf(to, MAX_PATH_LEN, L"%s\\%hs%ls", tmp_dir, map_id, exts[i]);
        if (!CopyFileW(from, to, TRUE)) {
            rmdir_w(tmp_dir, sl_root);
            return -1;
        }
    }
    if (!MoveFileExW(dst_dir, old_dir, 0)) {
        rmdir_w(tmp_dir, sl_root);
        return -1;
    }
    if (!MoveFileExW(tmp_dir, dst_dir, 0)) {
        MoveFileExW(old_dir, dst_dir, 0); /* roll back: the old copy stays usable */
        rmdir_w(tmp_dir, sl_root);
        return -1;
    }
    rmdir_w(old_dir, sl_root);
    return 0;
}

/* The editor lists only its own copies (TDATA ... SyslinkMaps, made by Import Map); a pre-fix copy without
 * screenshot.xbt leaks an archive slot (backlog 117). One without it was never re-saved by the editor. */
static void refresh_editor_copies(const wchar_t *save_root, const wchar_t *manifest_path)
{
    extern const char *fci_save_dir;
    wchar_t sl_root[MAX_PATH_LEN];
    _snwprintf(sl_root, MAX_PATH_LEN, L"%hs\\TDATA\\%ls\\$K\\FarCryEditor\\SyslinkMaps", fci_save_dir,
               EVOLUTION_TITLE_ID);
    DWORD attrs = GetFileAttributesW(sl_root);
    if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY))
        return;
    FILE *mf = _wfopen(manifest_path, L"rb");
    if (!mf)
        return;
    int n_ok = 0, n_failed = 0;
    char line[2048];
    while (fgets(line, sizeof(line), mf)) {
        char sha[64], status[32], save_folder[64];
        if (sscanf(line, "%63s %31s %63s", sha, status, save_folder) != 3 || strncmp(status, "ok", 2) != 0
            || strlen(save_folder) != 12)
            continue; /* only lines naming an imported save folder */
        char map_id[64];
        if (save_folder_map_id(save_root, save_folder, map_id, (int)sizeof(map_id)) != 0
            || strstr(map_id, ".."))
            continue;
        wchar_t src_dir[MAX_PATH_LEN], src_fat[MAX_PATH_LEN], dst_fat[MAX_PATH_LEN];
        _snwprintf(src_dir, MAX_PATH_LEN, L"%s\\%hs\\%hs", save_root, save_folder, map_id);
        _snwprintf(src_fat, MAX_PATH_LEN, L"%s\\%hs.fat", src_dir, map_id);
        _snwprintf(dst_fat, MAX_PATH_LEN, L"%s\\%hs\\%hs.fat", sl_root, map_id, map_id);
        if (fat_has_screenshot(dst_fat) != 0 || fat_has_screenshot(src_fat) != 1)
            continue; /* no editor copy, it is current, or the save itself is not fixed */
        if (refresh_editor_copy(sl_root, src_dir, map_id) == 0) {
            n_ok++;
        } else {
            n_failed++;
            fprintf(stderr, "[FCI] predator import: cannot refresh the editor copy of %s\n", map_id);
        }
    }
    fclose(mf);
    if (n_ok + n_failed > 0)
        fprintf(stderr, "[FCI] predator import: refreshed %d editor map copies, %d failed\n", n_ok, n_failed);
}

/* ------------------------------------------------------------------ */
/* main entry point                                                    */
/* ------------------------------------------------------------------ */
void fci_predator_import(void)
{
    /* Gate: Evolution only */
    if (!strstr(FCI_TITLE_NAME, "Evolution"))
        return;

    /* Get fci_save_dir (set by fci_main.c) */
    extern const char *fci_save_dir;
    if (!fci_save_dir || !fci_save_dir[0])
        return;

    /* Get the drop folder */
    wchar_t drop_dir[MAX_PATH_LEN];
    const char *env_drop = getenv("RECOMP_FCI_PREDATOR_DROP");
    if (env_drop && *env_drop) {
        int wlen = MultiByteToWideChar(CP_UTF8, 0, env_drop, -1, NULL, 0);
        if (wlen <= 0 || wlen > MAX_PATH_LEN)
            return;
        MultiByteToWideChar(CP_UTF8, 0, env_drop, -1, drop_dir, wlen);
    } else {
        wchar_t exe_dir[MAX_PATH_LEN];
        if (get_exe_dir(exe_dir, MAX_PATH_LEN) != 0)
            return;
        _snwprintf(drop_dir, MAX_PATH_LEN, L"%s\\%s", exe_dir, DROP_FOLDER_NAME);
        CreateDirectoryW(drop_dir, NULL);
    }

    /* Save root: fci_save_dir\UDATA\55530060, and the manifest in it */
    wchar_t save_root[MAX_PATH_LEN], manifest_path[MAX_PATH_LEN];
    _snwprintf(save_root, MAX_PATH_LEN, L"%hs\\UDATA\\%ls", fci_save_dir, EVOLUTION_TITLE_ID);
    _snwprintf(manifest_path, MAX_PATH_LEN, L"%s\\%s", save_root, MANIFEST_NAME);

    /* Check if drop folder exists; earlier imports' editor copies are refreshed either way */
    DWORD attrs = GetFileAttributesW(drop_dir);
    if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
        refresh_editor_copies(save_root, manifest_path);
        return;
    }
    if (mkdirs_w(save_root) != 0) {
        fprintf(stderr, "[FCI] predator import: cannot create %ls (error %lu); nothing imported\n", save_root,
                GetLastError());
        return;
    }

    /* Scan the drop folder (recursive, up to 4 levels) */
    int n_new = 0, n_skipped = 0, n_failed = 0;
    scan_dir(drop_dir, 1, save_root, manifest_path, &n_new, &n_skipped, &n_failed);

    /* Summary line */
    if (n_new + n_skipped + n_failed > 0)
        fprintf(stderr, "[FCI] predator import: %d new, %d skipped, %d failed\n", n_new, n_skipped, n_failed);
    refresh_editor_copies(save_root, manifest_path);
}
