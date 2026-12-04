/* Dynamic byte buffer for the Predator map import C port. */
#include "fci_predator_common.h"
#include <stdlib.h>
#include <string.h>

void fci_pred_buf_init(fci_pred_buf *b)
{
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

void fci_pred_buf_free(fci_pred_buf *b)
{
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

void fci_pred_buf_reserve(fci_pred_buf *b, size_t need)
{
    if (need <= b->cap)
        return;
    size_t ncap = b->cap ? b->cap : 256;
    while (ncap < need)
        ncap *= 2;
    uint8_t *nd = realloc(b->data, ncap);
    if (!nd) {
        /* OOM: nothing sensible to do in this context */
        abort();
    }
    b->data = nd;
    b->cap = ncap;
}

void fci_pred_buf_put(fci_pred_buf *b, const void *data, size_t len)
{
    fci_pred_buf_reserve(b, b->len + len);
    memcpy(b->data + b->len, data, len);
    b->len += len;
}

void fci_pred_buf_put_byte(fci_pred_buf *b, uint8_t c)
{
    fci_pred_buf_reserve(b, b->len + 1);
    b->data[b->len++] = c;
}

void fci_pred_buf_put_u16le(fci_pred_buf *b, uint16_t v)
{
    fci_pred_buf_put_byte(b, (uint8_t)(v & 0xFF));
    fci_pred_buf_put_byte(b, (uint8_t)(v >> 8));
}

void fci_pred_buf_put_u32le(fci_pred_buf *b, uint32_t v)
{
    fci_pred_buf_put_byte(b, (uint8_t)(v & 0xFF));
    fci_pred_buf_put_byte(b, (uint8_t)((v >> 8) & 0xFF));
    fci_pred_buf_put_byte(b, (uint8_t)((v >> 16) & 0xFF));
    fci_pred_buf_put_byte(b, (uint8_t)((v >> 24) & 0xFF));
}

void fci_pred_buf_put_u32be(fci_pred_buf *b, uint32_t v)
{
    fci_pred_buf_put_byte(b, (uint8_t)((v >> 24) & 0xFF));
    fci_pred_buf_put_byte(b, (uint8_t)((v >> 16) & 0xFF));
    fci_pred_buf_put_byte(b, (uint8_t)((v >> 8) & 0xFF));
    fci_pred_buf_put_byte(b, (uint8_t)(v & 0xFF));
}

uint8_t *fci_pred_buf_take(fci_pred_buf *b)
{
    uint8_t *d = b->data;
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
    return d;
}
