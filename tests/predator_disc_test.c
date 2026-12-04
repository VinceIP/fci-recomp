/* Driver for test_predator_disc_c.py: unpacks every packed entry of <dir>/common.dat with the shipping
 * decoder and prints "<index> <crc32>" (or "<index> FAIL"), then reads one path through
 * fci_predator_disc_read and a truncated and a flipped stream that must fail. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fci_lzma.h"

uint8_t *fci_predator_disc_read(const char *dir, const char *path, size_t *len);

static uint32_t crc(const uint8_t *b, size_t n)
{
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) {
        c ^= b[i];
        for (int k = 0; k < 8; k++)
            c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}

static uint8_t *slurp(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    uint8_t *b;
    if (!f)
        return NULL;
    _fseeki64(f, 0, SEEK_END);
    *len = (size_t)_ftelli64(f);
    _fseeki64(f, 0, SEEK_SET);
    b = malloc(*len);
    if (b && fread(b, 1, *len, f) != *len) {
        free(b);
        b = NULL;
    }
    fclose(f);
    return b;
}

int main(int argc, char **argv)
{
    char p[600];
    size_t fn, dn, n;
    uint8_t *fat, *dat, *one;
    uint32_t count, e[4], big = 0;
    if (argc < 3)
        return 2;
    snprintf(p, sizeof p, "%s/common.fat", argv[1]);
    fat = slurp(p, &fn);
    snprintf(p, sizeof p, "%s/common.dat", argv[1]);
    dat = slurp(p, &dn);
    if (!fat || !dat)
        return 2;
    memcpy(&count, fat + 4, 4);
    for (uint32_t i = 0; i < count; i++) {
        uint8_t *out;
        memcpy(e, fat + 8 + 16 * i, 16);
        if (e[1] == e[2] || dat[e[0]] != 0)
            continue;
        out = malloc(e[2] ? e[2] : 1);
        if (fci_lzma_alone_decode(dat + e[0] + 1, e[1] - 1, out, e[2]) == 0)
            printf("%u %08x\n", i, crc(out, e[2]));
        else
            printf("%u FAIL\n", i);
        if (e[2] > 1000000 && !big)
            big = i + 1;
        free(out);
    }
    /* corrupt copies of the first large entry: cut short, and one byte flipped mid-stream */
    if (big) {
        uint8_t *buf, *out;
        memcpy(e, fat + 8 + 16 * (big - 1), 16);
        buf = malloc(e[1]);
        out = malloc(e[2]);
        memcpy(buf, dat + e[0], e[1]);
        printf("truncated %s\n", fci_lzma_alone_decode(buf + 1, e[1] / 2, out, e[2]) ? "rejected" : "ACCEPTED");
        buf[e[1] / 2] ^= 0x5A;
        printf("flipped %s\n", fci_lzma_alone_decode(buf + 1, e[1] - 1, out, e[2]) ? "rejected" : "ACCEPTED");
        free(buf);
        free(out);
    }
    one = fci_predator_disc_read(argv[1], argv[2], &n);
    printf("read %s %zu %08x\n", one ? "ok" : "FAIL", one ? n : 0, one ? crc(one, n) : 0);
    free(one);
    return 0;
}
