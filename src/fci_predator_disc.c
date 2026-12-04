/* Files from a Far Cry Instincts Predator disc copy the player points predator-disc at (docs/rendering.md,
 * Predator water). common.fat indexes common.dat by CRC-32 of the path; entries are stored or LZMA-alone. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fci_lzma.h"

#define DAT_MAX (64u << 20) /* larger entries are not ours to load */

static char s_dir[520];
static uint8_t *s_fat;
static uint32_t s_count;

static uint32_t crc32_bytes(const char *s)
{
    uint32_t c = 0xFFFFFFFFu;
    for (; *s; s++) {
        c ^= (uint8_t)*s;
        for (int k = 0; k < 8; k++)
            c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}

static uint8_t *slurp(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    uint8_t *b = NULL;
    long n;
    if (!f)
        return NULL;
    if (fseek(f, 0, SEEK_END) == 0 && (n = ftell(f)) > 0 && n < (1L << 24) && fseek(f, 0, SEEK_SET) == 0
        && (b = malloc((size_t)n)) != NULL && fread(b, 1, (size_t)n, f) != (size_t)n) {
        free(b);
        b = NULL;
    }
    fclose(f);
    if (b)
        *len = (size_t)n;
    return b;
}

static int load_index(const char *dir)
{
    char p[600];
    size_t n = 0;
    if (s_fat && !strcmp(dir, s_dir))
        return 1;
    free(s_fat);
    s_fat = NULL;
    snprintf(s_dir, sizeof s_dir, "%s", dir);
    snprintf(p, sizeof p, "%s/common.fat", dir);
    if (!(s_fat = slurp(p, &n)) || n < 8 || memcmp(s_fat, "DAT2", 4)) {
        fprintf(stderr, "[FCI] predator-disc: %s missing or not a DAT2 index\n", p);
        free(s_fat);
        s_fat = NULL;
        return 0;
    }
    memcpy(&s_count, s_fat + 4, 4);
    if (s_count > (n - 8) / 16)
        s_count = (uint32_t)((n - 8) / 16);
    return 1;
}

uint8_t *fci_predator_disc_read(const char *dir, const char *path, size_t *len)
{
    char key[300], p[600];
    uint32_t hash, e[4];
    uint8_t *raw = NULL, *out = NULL;
    size_t k = 0;
    FILE *f;
    if (!dir || !*dir || !load_index(dir))
        return NULL;
    key[k++] = '\\';
    for (const char *s = path; *s == '\\' || *s == '/'; path = ++s)
        ;
    for (; *path && k < sizeof key - 1; path++)
        key[k++] = *path == '/' ? '\\' : (char)(*path >= 'A' && *path <= 'Z' ? *path + 32 : *path);
    key[k] = 0;
    hash = crc32_bytes(key);
    for (uint32_t i = 0;; i++) {
        if (i == s_count) {
            fprintf(stderr, "[FCI] predator-disc: %s not in common.fat\n", key);
            return NULL;
        }
        memcpy(e, s_fat + 8 + 16 * i, 16);
        if (e[3] == hash)
            break;
    }
    if (e[1] == 0 || e[1] > DAT_MAX || e[2] > DAT_MAX) {
        fprintf(stderr, "[FCI] predator-disc: %s has sizes %u/%u\n", key, e[1], e[2]);
        return NULL;
    }
    snprintf(p, sizeof p, "%s/common.dat", s_dir);
    if ((f = fopen(p, "rb")) != NULL) {
        if ((raw = malloc(e[1])) != NULL
            && (_fseeki64(f, e[0], SEEK_SET) != 0 || fread(raw, 1, e[1], f) != e[1])) {
            free(raw);
            raw = NULL;
        }
        fclose(f);
    }
    if (!raw) {
        fprintf(stderr, "[FCI] predator-disc: %s unreadable from %s\n", key, p);
        return NULL;
    }
    if (e[1] == e[2]) { /* stored */
        *len = e[1];
        return raw;
    }
    if (raw[0] == 0 && (out = malloc(e[2] ? e[2] : 1)) != NULL
        && fci_lzma_alone_decode(raw + 1, e[1] - 1, out, e[2]) == 0) {
        free(raw);
        *len = e[2];
        return out;
    }
    fprintf(stderr, "[FCI] predator-disc: %s does not unpack (%u to %u bytes)\n", key, e[1], e[2]);
    free(out);
    free(raw);
    return NULL;
}
