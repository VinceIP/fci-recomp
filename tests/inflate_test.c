/* Inflate test driver: reads a DEFLATE-compressed file, decompresses it,
 * and prints the output length. Compares against expected length if given.
 *
 * Usage: inflate_test <compressed_file> [expected_length]
 *
 * Note: the input must be a raw DEFLATE stream (no zlib header).
 * To create one from Python: zlib.compress(data)[2:-4]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fci_predator_inflate.h"

static int read_file(const char *path, uint8_t **out, size_t *out_len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0) { fclose(f); return -1; }
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) { fclose(f); return -1; }
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        free(buf);
        fclose(f);
        return -1;
    }
    fclose(f);
    *out = buf;
    *out_len = (size_t)sz;
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <compressed_file> [expected_length]\n", argv[0]);
        return 1;
    }

    /* Read the compressed file */
    uint8_t *in_data = NULL;
    size_t in_len = 0;
    if (read_file(argv[1], &in_data, &in_len) != 0) {
        fprintf(stderr, "FAIL: cannot read %s\n", argv[1]);
        return 1;
    }

    /* Decompress: output buffer is 64x input size + 1 MiB */
    size_t outcap = in_len * 64 + 1048576;
    uint8_t *out_data = (uint8_t *)malloc(outcap);
    if (!out_data) {
        fprintf(stderr, "FAIL: out of memory\n");
        free(in_data);
        return 1;
    }
    size_t out_len = 0;
    int rc = fci_pred_inflate(in_data, in_len, out_data, outcap, &out_len);
    free(in_data);

    if (rc < 0) {
        fprintf(stderr, "FAIL: inflate error %d\n", rc);
        free(out_data);
        return 1;
    }

    printf("%zu\n", out_len);

    if (argc >= 3) {
        size_t expected = (size_t)strtoul(argv[2], NULL, 10);
        if (out_len != expected) {
            fprintf(stderr, "FAIL: length %zu != expected %zu\n", out_len, expected);
            free(out_data);
            return 1;
        }
    }

    free(out_data);
    return 0;
}
