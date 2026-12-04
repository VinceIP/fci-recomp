/* The generated Tessendorf ocean (src/fci_ocean.h): the maths are pinned there and tested
 * against the numpy reference in tests/test_ocean_c.py. Portable C11, no dependencies, no
 * allocation in fci_ocean_frame. */
#include <math.h>
#include <stdint.h>
#include <string.h>

#include "fci_ocean.h"

/* The in-place iterative radix-2 FFT. sgn < 0: forward (e^{-2 pi i n k / N}), no scaling;
 * sgn > 0: inverse (e^{+2 pi i n k / N}), scaled by 1/N (the numpy convention). */
static void fft1d(fci_ocean_cplx *a, int n, int sgn)
{
    int i, j, k;
    for (i = 1, j = 0; i < n; i++) {
        int t = n >> 1;
        for (; j & t; t >>= 1)
            j ^= t;
        j ^= t;
        if (i < j) {
            fci_ocean_cplx c = a[i];
            a[i] = a[j];
            a[j] = c;
        }
    }
    for (int len = 2; len <= n; len <<= 1) {
        double wr = cos(sgn * 2.0 * M_PI / len), wi = sin(sgn * 2.0 * M_PI / len);
        for (i = 0; i < n; i += len) {
            double cr = 1.0, ci = 0.0;
            for (k = 0; k < len / 2; k++) {
                fci_ocean_cplx u = a[i + k], v;
                v.re = cr * a[i + k + len / 2].re - ci * a[i + k + len / 2].im;
                v.im = cr * a[i + k + len / 2].im + ci * a[i + k + len / 2].re;
                a[i + k].re = u.re + v.re;
                a[i + k].im = u.im + v.im;
                a[i + k + len / 2].re = u.re - v.re;
                a[i + k + len / 2].im = u.im - v.im;
                double nr = cr * wr - ci * wi;
                ci = cr * wi + ci * wr;
                cr = nr;
            }
        }
    }
    if (sgn > 0) {
        double s = 1.0 / n;
        for (j = 0; j < n; j++) {
            a[j].re *= s;
            a[j].im *= s;
        }
    }
}

/* The 2D inverse transform, rows then columns (the columns are independent, so the
 * row/row order is harmless and the result is exact). */
static void ifft2d(fci_ocean_cplx *a, int n)
{
    for (int j = 0; j < n; j++)
        fft1d(a + (size_t)j * n, n, +1);
    fci_ocean_cplx col[n];
    for (int i = 0; i < n; i++) {
        for (int j = 0; j < n; j++)
            col[j] = a[(size_t)j * n + i];
        fft1d(col, n, +1);
        for (int j = 0; j < n; j++)
            a[(size_t)j * n + i] = col[j];
    }
}

size_t fci_ocean_mem(int n)
{
    /* 3 complex blocks (h0, hbuf, sbuf) + 6 float blocks + the omega doubles, per n*n. */
    return (size_t)n * n * 80;
}

int fci_ocean_init(fci_ocean *o, const fci_ocean_params *p, void *mem, size_t mem_size)
{
    if (p->n < 16 || p->n > 512 || (p->n & (p->n - 1)) != 0)
        return FCI_OCEAN_BAD_N;
    if (!(p->patch_m > 0.0f && p->wind_ms > 0.0f && p->amp > 0.0f && p->period_s > 0.0f))
        return FCI_OCEAN_BAD_PARAM;
    if (mem_size < fci_ocean_mem(p->n))
        return FCI_OCEAN_BAD_MEM;

    o->n = p->n;
    o->patch_m = p->patch_m;
    o->wind_ms = p->wind_ms;
    o->wind_dir = p->wind_dir;
    o->amp = p->amp;
    o->small_m = p->small_m;
    o->chop = p->chop;
    o->period_s = p->period_s;
    unsigned char *m = mem;
    size_t nn = (size_t)p->n * p->n;
    o->h0 = (fci_ocean_cplx *)m;
    o->hbuf = (fci_ocean_cplx *)(m + 16 * nn);
    o->sbuf = (fci_ocean_cplx *)(m + 32 * nn);
    o->f_h = (float *)(m + 48 * nn);
    o->f_dx = o->f_h + nn;
    o->f_dy = o->f_dx + nn;
    o->f_ax = o->f_dy + nn;
    o->f_by = o->f_ax + nn;
    o->f_c = o->f_by + nn;
    o->om = (double *)(m + 72 * nn);

    /* h0: the random field, row-major (j, i), xr then xi per texel. */
    uint64_t state = p->seed;
    const uint64_t GOLDEN = 0x9E3779B97F4A7C15ULL;
    for (int j = 0; j < p->n; j++) {
        double ky = 2.0 * M_PI * (j < p->n / 2 ? j : j - p->n) / p->patch_m;
        for (int i = 0; i < p->n; i++) {
            state += GOLDEN;
            uint64_t z = state;
            z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
            z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
            uint64_t z1 = z ^ (z >> 31);
            state += GOLDEN;
            z = state;
            z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
            z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
            uint64_t z2 = z ^ (z >> 31);
            double u1 = ((double)(z1 >> 11) + 0.5) * 0x1p-53;
            double u2 = (double)(z2 >> 11) * 0x1p-53;
            double r = sqrt(-2.0 * log(u1));
            double th = 2.0 * M_PI * u2;
            double xr = r * cos(th), xi = r * sin(th);

            double kx = 2.0 * M_PI * (i < p->n / 2 ? i : i - p->n) / p->patch_m;
            fci_ocean_cplx *h = &o->h0[(size_t)j * p->n + i];
            if (kx == 0.0 && ky == 0.0) {
                h->re = 0.0;
                h->im = 0.0;
                continue;
            }
            double k = sqrt(kx * kx + ky * ky);
            double wdotk = kx * cos(p->wind_dir) + ky * sin(p->wind_dir);
            double L = (double)p->wind_ms * (double)p->wind_ms / 9.81;
            double P = (double)p->amp * exp(-1.0 / (k * L * k * L)) / (k * k * k * k) * wdotk * wdotk
                       * exp(-k * k * (double)p->small_m * (double)p->small_m);
            if (wdotk < 0.0)
                P *= 0.07;
            double s = sqrt(P / 2.0);
            h->re = xr * s;
            h->im = xi * s;
        }
    }

    /* omega(k) = floor(sqrt(9.81 k) / w0) * w0: every frame loops exactly on period_s. */
    double w0 = 2.0 * M_PI / (double)p->period_s;
    for (int j = 0; j < p->n; j++) {
        double ky = 2.0 * M_PI * (j < p->n / 2 ? j : j - p->n) / p->patch_m;
        for (int i = 0; i < p->n; i++) {
            double kx = 2.0 * M_PI * (i < p->n / 2 ? i : i - p->n) / p->patch_m;
            double k = sqrt(kx * kx + ky * ky);
            o->om[(size_t)j * p->n + i] = k == 0.0 ? 0.0 : floor(sqrt(9.81 * k) / w0) * w0;
        }
    }
    return FCI_OCEAN_OK;
}

/* One derived field in Fourier space, from h(k, t) in hbuf: mode 0..4 are i kx h, i ky h,
 * (kx^2/k) h, (ky^2/k) h and (kx ky/k) h (the k = 0 term is zero in all of them). */
static void fourier_field(const fci_ocean *o, int mode, fci_ocean_cplx *out)
{
    int n = o->n;
    size_t nn = (size_t)n * n;
    const fci_ocean_cplx *h = o->hbuf;
    for (size_t idx = 0; idx < nn; idx++) {
        int j = (int)(idx / n), i = (int)(idx % n);
        double kx = 2.0 * M_PI * (i < n / 2 ? i : i - n) / o->patch_m;
        double ky = 2.0 * M_PI * (j < n / 2 ? j : j - n) / o->patch_m;
        double k = sqrt(kx * kx + ky * ky), c = 0.0;
        if (mode == 0) {
            out[idx].re = -kx * h[idx].im; /* i kx h */
            out[idx].im = kx * h[idx].re;
        } else if (mode == 1) {
            out[idx].re = -ky * h[idx].im; /* i ky h */
            out[idx].im = ky * h[idx].re;
        } else if (k > 0.0) {
            c = (mode == 2 ? kx * kx : mode == 3 ? ky * ky : kx * ky) / k;
            out[idx].re = c * h[idx].re;
            out[idx].im = c * h[idx].im;
        } else {
            out[idx].re = 0.0;
            out[idx].im = 0.0;
        }
    }
}

void fci_ocean_frame(const fci_ocean *o, float t, float *out)
{
    int n = o->n;
    size_t nn = (size_t)n * n;
    double tt = (double)t, c;
    fci_ocean_cplx *h = o->hbuf, *s = o->sbuf, *h0 = o->h0;
    const double *om = o->om;

    /* h(k, t) = h0 e^{i omega t} + conj(h0(-k)) e^{-i omega t}; the IFFT is real. */
    for (size_t idx = 0; idx < nn; idx++) {
        int j = (int)(idx / n), i = (int)(idx % n);
        fci_ocean_cplx a = h0[idx];
        fci_ocean_cplx b = h0[((size_t)(n - j) % n) * n + ((n - i) % n)];
        double w = om[idx] * tt;
        c = cos(w);
        double sn = sin(w);
        h[idx].re = (a.re + b.re) * c - (a.im + b.im) * sn;
        h[idx].im = (a.re - b.re) * sn + (a.im - b.im) * c;
    }

    /* Six inverse transforms: the height, the two slopes and the three J fields, each
     * stored as floats as soon as its transform is done. */
    memcpy(s, h, nn * sizeof(fci_ocean_cplx));
    ifft2d(s, n);
    for (size_t idx = 0; idx < nn; idx++)
        o->f_h[idx] = (float)s[idx].re;
    for (int mode = 0; mode < 5; mode++) {
        float *dst = mode == 0   ? o->f_dx
                     : mode == 1 ? o->f_dy
                     : mode == 2 ? o->f_ax
                     : mode == 3 ? o->f_by
                                 : o->f_c;
        fourier_field(o, mode, s);
        ifft2d(s, n);
        for (size_t idx = 0; idx < nn; idx++)
            dst[idx] = (float)s[idx].re;
    }

    /* J = (1 + lambda dDx/dx)(1 + lambda dDy/dy) - (lambda dDx/dy)^2, lambda = chop. */
    float l = o->chop;
    for (size_t idx = 0; idx < nn; idx++) {
        float ax = o->f_ax[idx], by = o->f_by[idx], cxy = l * o->f_c[idx];
        out[4 * idx + 0] = o->f_dx[idx];
        out[4 * idx + 1] = o->f_dy[idx];
        out[4 * idx + 2] = o->f_h[idx];
        out[4 * idx + 3] = (1.0f + l * ax) * (1.0f + l * by) - cxy * cxy;
    }
}
