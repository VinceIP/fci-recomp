/* The generated Tessendorf ocean (src/fci_ocean.c): a looping height-field animation for the
 * modern water preset, computed once at start. The numpy reference in tests/test_ocean_c.py
 * re-implements this header, so every choice below is pinned and tested.
 *
 * The grid is n x n texels, x fastest: texel (j, i) is index j*n + i. A texel covers
 * patch_m/n metres on each side; the tile is patch_m metres square.
 *
 * The wave field. Frequencies are k = 2 pi (i, j) / patch_m with i, j in -n/2 .. n/2-1
 * (FFT order: index ii < n/2 is ii, else ii - n), in metres^-1, and k = (0, 0) is zero.
 *   - the Phillips spectrum: P(k) = amp * exp(-1 / (k L)^2) / k^4 * (k . w)^2,
 *     L = wind_ms^2 / 9.81 (the deep-water wavelength), w = (cos wind_dir, sin wind_dir),
 *     multiplied by exp(-k^2 small_m^2) (waves shorter than small_m suppressed), and by
 *     0.07 for waves moving against the wind (k . w < 0).
 *   - the random field: h0(k) = (xr + i xi) * sqrt(P(k) / 2), xr, xi standard normals drawn
 *     from splitmix64(seed) + Box-Muller (below), in row-major (j, i) order of the FFT grid,
 *     xr then xi, one pair per texel; h0(0) = 0.
 *   - the looping frequency: w0 = 2 pi / period_s, omega(k) = floor(sqrt(9.81 k) / w0) * w0,
 *     so every frame at t is exactly equal to the frame at t + period_s.
 *   - the height at time t (in metres):
 *     h(k, t) = h0(k) exp(i omega t) + conj(h0(-k)) exp(-i omega t); the IFFT of this is
 *     real to machine precision (its imaginary part is below 1e-12 of its real part).
 *
 * The frame. fci_ocean_frame writes 4 floats per texel, x fastest:
 *   - channels 0, 1: dh/dx, dh/dy (metres per metre), from i kx h and i ky h in Fourier space.
 *   - channel 2: h (metres).
 *   - channel 3: J, the Jacobian of the choppy-displacement map, for foam where J < 1.
 *     The displacement D = -i (k / |k|) h moves each texel along its wave direction; with the
 *     factor lambda = chop:
 *       J = (1 + lambda dDx/dx)(1 + lambda dDy/dy) - (lambda dDx/dy)^2,
 *     the derivatives taken in Fourier space (dDx/dx from i kx Dx, etc.).
 *
 * The FFT. Iterative radix-2 complex FFT, double inside, float out. Forward sign:
 * X[k] = sum_n x[n] exp(-2 pi i n k / N); the inverse uses +2 pi i and is scaled by 1/N
 * (the numpy convention). The 2D transform is rows then columns; the inverse frame is the
 * inverse transform in the same order (columns are independent, so the row/row order is
 * harmless and the result is exact).
 *
 * The randoms. SplitMix64, the reference implementation:
 *   state += 0x9E3779B97F4A7C15; z = state;
 *   z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9;
 *   z = (z ^ (z >> 27)) * 0x94D049BB133111EB;
 *   return z ^ (z >> 31);
 * all in uint64. Two outputs per normal pair: u1 = ((z1 >> 11) + 0.5) * 2^-53 (in (0, 1)),
 * u2 = (z2 >> 11) * 2^-53 (in [0, 1)), both the exact double conversions of the integer
 * arithmetic; then r = sqrt(-2 ln u1), theta = 2 pi u2, xr = r cos theta, xi = r sin theta.
 *
 * fci_ocean_frame allocates nothing; all memory is the caller's buffer from
 * fci_ocean_mem, sized by fci_ocean_init.
 */
#ifndef FCI_OCEAN_H
#define FCI_OCEAN_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    int n;          /* grid side, a power of two, 16..512 */
    float patch_m;  /* the tile's side in metres */
    float wind_ms;  /* wind speed, m/s */
    float wind_dir; /* radians, the x axis = 0 */
    float amp;      /* the Phillips constant A */
    float small_m;  /* waves shorter than this are suppressed (exp(-k^2 small_m^2)) */
    float chop;     /* the choppy-displacement factor lambda */
    float period_s; /* the loop length T in seconds */
    uint64_t seed;
} fci_ocean_params;

typedef struct {
    double re, im;
} fci_ocean_cplx;

typedef struct fci_ocean {
    int n;
    float patch_m, wind_ms, wind_dir, amp, small_m, chop, period_s;
    fci_ocean_cplx *h0; /* the random field, in FFT order, n*n */
    fci_ocean_cplx *hbuf;
    fci_ocean_cplx *sbuf;
    float *f_h, *f_dx, *f_dy, *f_ax, *f_by, *f_c;
    double *om;
} fci_ocean;

/* FCI_OCEAN_OK and the failure codes (negative). */
#define FCI_OCEAN_OK        0
#define FCI_OCEAN_BAD_N     -1 /* n not a power of two in 16..512 */
#define FCI_OCEAN_BAD_PARAM -2 /* patch_m, wind_ms, amp, period_s <= 0 */
#define FCI_OCEAN_BAD_MEM   -3 /* mem_size < fci_ocean_mem(n) */

#ifdef __cplusplus
extern "C" { /* the runtime (C++) calls the C generator */
#endif

/* The caller's buffer size (h0, omega and the FFT scratch, all double). */
size_t fci_ocean_mem(int n);

/* Fill o from p into mem (at least fci_ocean_mem(p->n) bytes). Returns FCI_OCEAN_OK or a
 * negative code; o is usable only on FCI_OCEAN_OK. */
int fci_ocean_init(fci_ocean *o, const fci_ocean_params *p, void *mem, size_t mem_size);

/* One frame at time t (seconds): out is n*n texels x 4 floats, x fastest (see the header).
 * t may be any real; the frame is exact modulo period_s. No allocation. */
void fci_ocean_frame(const fci_ocean *o, float t, float *out);

#ifdef __cplusplus
}
#endif

#endif
