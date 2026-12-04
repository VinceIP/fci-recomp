/* predator_convert CLI: convert a Predator package to an Evolution save folder.
 *
 * Usage: predator_convert <package-or-zip> <outdir> [--allow-oversize]
 *
 * Built only by the test harness, not by tools/compile.py.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

#ifdef _WIN32
#include <direct.h>
#define MKDIR(path) _mkdir(path)
#else
#include <sys/stat.h>
#include <sys/types.h>
#define MKDIR(path) mkdir((path), 0755)
#endif

#include "fci_predator_convert.h"

static int write_file(const char *path, const uint8_t *data, size_t len)
{
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    size_t w = len > 0 ? fwrite(data, 1, len, f) : 0;
    fclose(f);
    return w == len ? 0 : -1;
}

static int mkdirs(const char *path)
{
    char tmp[4096];
    size_t len = strlen(path);
    if (len >= sizeof(tmp)) return -1;
    memcpy(tmp, path, len + 1);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/' || *p == '\\') {
            char saved = *p;
            *p = 0;
            MKDIR(tmp);
            *p = saved;
        }
    }
    return MKDIR(tmp) == 0 || errno == EEXIST ? 0 : -1;
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "Usage: %s <package-or-zip> <outdir> [--allow-oversize]\n", argv[0]);
        return 1;
    }

    const char *pkg_path = argv[1];
    const char *outdir = argv[2];
    int allow_oversize = 0;
    for (int i = 3; i < argc; i++)
        if (strcmp(argv[i], "--allow-oversize") == 0) allow_oversize = 1;

    /* Read the package */
    FILE *f = fopen(pkg_path, "rb");
    if (!f) {
        fprintf(stderr, "error: cannot open %s\n", pkg_path);
        return 1;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *data = malloc((size_t)sz);
    if (!data || fread(data, 1, (size_t)sz, f) != (size_t)sz) {
        fprintf(stderr, "error: cannot read %s\n", pkg_path);
        free(data);
        fclose(f);
        return 1;
    }
    fclose(f);

    /* Convert: if the input is a zip with multiple packages, convert each one.
     * Otherwise, pass the raw data to fci_pred_convert (handles bare STFS or
     * single-package zips). */
    int total_files = 0;
    fci_pred_zip_pkg *pkgs = NULL;
    int npkgs = 0;

    if (fci_pred_zip_list_packages(data, (size_t)sz, &pkgs, &npkgs) == 0 && npkgs > 0) {
        for (int p = 0; p < npkgs; p++) {
            pred_outfile *files = NULL;
            int nfiles = 0;
            const char *reason = NULL;
            int rc = fci_pred_convert(pkgs[p].data, pkgs[p].len, allow_oversize,
                                      &files, &nfiles, &reason);
            if (rc != 0) {
                fprintf(stderr, "error: package %d: %s\n", p + 1, reason ? reason : "unknown");
                fci_pred_zip_free_packages(pkgs, npkgs);
                free(data);
                return 1;
            }
            for (int i = 0; i < nfiles; i++) {
                char path[600];
                snprintf(path, sizeof(path), "%s/%s", outdir, files[i].relpath);
                char *slash = strrchr(path, '/');
                if (slash) { *slash = 0; mkdirs(path); *slash = '/'; }
                if (write_file(path, files[i].data, files[i].len) != 0) {
                    fprintf(stderr, "error: cannot write %s\n", path);
                    fci_pred_convert_free_files(files, nfiles);
                    fci_pred_zip_free_packages(pkgs, npkgs);
                    free(data);
                    return 1;
                }
                printf("  %s (%zu bytes)\n", files[i].relpath, files[i].len);
                total_files++;
            }
            fci_pred_convert_free_files(files, nfiles);
        }
        fci_pred_zip_free_packages(pkgs, npkgs);
    } else {
        /* Not a zip (or zip with no packages): convert the raw data directly */
        if (pkgs) fci_pred_zip_free_packages(pkgs, npkgs);
        pred_outfile *files = NULL;
        int nfiles = 0;
        const char *reason = NULL;
        int rc = fci_pred_convert(data, (size_t)sz, allow_oversize, &files, &nfiles, &reason);
        if (rc != 0) {
            fprintf(stderr, "error: %s\n", reason ? reason : "unknown");
            free(data);
            return 1;
        }
        for (int i = 0; i < nfiles; i++) {
            char path[600];
            snprintf(path, sizeof(path), "%s/%s", outdir, files[i].relpath);
            char *slash = strrchr(path, '/');
            if (slash) { *slash = 0; mkdirs(path); *slash = '/'; }
            if (write_file(path, files[i].data, files[i].len) != 0) {
                fprintf(stderr, "error: cannot write %s\n", path);
                fci_pred_convert_free_files(files, nfiles);
                free(data);
                return 1;
            }
            printf("  %s (%zu bytes)\n", files[i].relpath, files[i].len);
            total_files++;
        }
        fci_pred_convert_free_files(files, nfiles);
    }
    free(data);
    printf("ok: %d files written to %s\n", total_files, outdir);
    return 0;
}
