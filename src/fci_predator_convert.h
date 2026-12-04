#ifndef FCI_PREDATOR_CONVERT_H
#define FCI_PREDATOR_CONVERT_H

#include <stdint.h>
#include <stddef.h>

/* Bump when the converter's output changes: a fail (or an "ok") recorded by an
 * older version is then retried / re-converted by the new one. v2 writes a
 * screenshot.xbt entry from the STFS thumbnail; v3 uses the map's own
 * screenshot embedded in FC2_Save at 0x88 (the thumbnail is only a fallback),
 * so maps imported by v1/v2 are re-converted on drop. */
#define FCI_PRED_CONVERTER_VERSION 3

/* One output file from the converter */
typedef struct {
    char relpath[512]; /* relative path with '/' separators */
    uint8_t *data;
    size_t len;
} pred_outfile;

/* One package extracted from a zip */
typedef struct {
    uint8_t *data;
    size_t len;
} fci_pred_zip_pkg;

/* Convert one Predator package (STFS or zip) to in-memory output files.
 * Returns 0 on success, negative on failure.
 * On success, *out_files points to an array of pred_outfile, *out_nfiles is the count.
 * On failure, *out_reason points to a static string.
 * Caller must call fci_pred_convert_free_files() to release the output. */
int fci_pred_convert(const uint8_t *pkg_data, size_t pkg_len, int allow_oversize, pred_outfile **out_files,
                     int *out_nfiles, const char **out_reason);

/* Free the output files from fci_pred_convert */
void fci_pred_convert_free_files(pred_outfile *files, int nfiles);

/* List the packages inside a zip (file entries whose bytes start with "CON ").
 * Returns 0 on success. Caller must call fci_pred_zip_free_packages(). */
int fci_pred_zip_list_packages(const uint8_t *data, size_t len, fci_pred_zip_pkg **out_pkgs, int *out_npkgs);

/* Free the package list from fci_pred_zip_list_packages */
void fci_pred_zip_free_packages(fci_pred_zip_pkg *pkgs, int npkgs);

/* --- manifest line rule (fci_predator_manifest.c, portable) --- */
/* The manifest is append-only, so the last line for a hash decides.
 * Returns 1=ok (final: skip), 2=fail (final: not retried), 3=ok by an older
 * converter (re-convert, unless the player deleted the map), 0=not found /
 * re-convert (an older fail, or an unrecognised status). */
int fci_pred_manifest_status(const char *text, size_t len, const uint8_t *sha1);

#endif
