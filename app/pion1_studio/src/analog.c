/* PION/1 Studio -- the board's output stage, emulated (see analog.h). */

#include "analog.h"

#include <math.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define FS_BITS   500000.0
#define FS_S1      62500.0        /* FS_BITS / 8: one sample per byte */
#define S1_CUTOFF  30000.0
#define S1_BETA       10.0        /* ~100 dB stopband */
#define S2_CUTOFF  22000.0
#define S2_BETA        9.0        /* ~90 dB stopband */

/* Zeroth-order modified Bessel function, for the Kaiser window. */
static double bessel_i0(double x)
{
    double sum = 1.0, term = 1.0, q = x * x / 4.0;
    int k;

    for (k = 1; k < 50; k++) {
        term *= q / ((double)k * (double)k);
        sum += term;
        if (term < sum * 1e-17) {
            break;
        }
    }
    return sum;
}

/* Kaiser-windowed sinc at offset `tau` samples from the centre, for a
 * window reaching +-`half` samples and a cutoff `fc` (fraction of fs). */
static double kaiser_sinc(double tau, double half, double fc, double beta)
{
    double r = tau / half;
    double x = 2.0 * fc * tau;
    double s = (fabs(x) < 1e-12) ? 1.0 : sin(M_PI * x) / (M_PI * x);

    if (r <= -1.0 || r >= 1.0) {
        return 0.0;
    }
    return 2.0 * fc * s * bessel_i0(beta * sqrt(1.0 - r * r)) / bessel_i0(beta);
}

/* The band-limit kernel's length; the rest of PION1_OUT_S1_TAPS holds the
 * output circuit's impulse tail (128 bits = 256 us, by when two 9 kHz
 * poles have fallen below 1e-5). */
#define S1_LP_TAPS 256
#define S1_TAIL (PION1_OUT_S1_TAPS - S1_LP_TAPS + 1)

static void bq_set(pion1_biquad_t *q, double b0, double b1, double b2,
                   double a0, double a1, double a2);
static void lp1(pion1_biquad_t *q, double fc, double fs);
static double bq_run(pion1_biquad_t *q, double x);

/* The stage-1 kernel: the band limit convolved with the profile's corner
 * poles, which are discretised here at the bit rate. */
static void build_stage1(pion1_out_t *o)
{
    double lp[S1_LP_TAPS];
    double g[S1_TAIL];
    double h[PION1_OUT_S1_TAPS];
    pion1_biquad_t pole[2];
    uint32_t n_pole = 0u, i;
    double sum = 0.0;
    const double half = S1_LP_TAPS / 2.0;
    int n, m, t, v, k;

    for (n = 0; n < S1_LP_TAPS; n++) {
        lp[n] = kaiser_sinc((double)n - (half - 0.5), half,
                            S1_CUTOFF / FS_BITS, S1_BETA);
    }

    if (o->profile == PION1_OUT_RC) {
        lp1(&pole[n_pole++], 9000.0, FS_BITS);
        lp1(&pole[n_pole++], 9000.0, FS_BITS);
    } else if (o->profile == PION1_OUT_PIEZO) {
        lp1(&pole[n_pole++], 16000.0, FS_BITS);
    }
    for (n = 0; n < S1_TAIL; n++) {
        double y = (n == 0) ? 1.0 : 0.0;

        for (i = 0; i < n_pole; i++) {
            y = bq_run(&pole[i], y);
        }
        g[n] = y;
    }

    for (n = 0; n < PION1_OUT_S1_TAPS; n++) {
        double acc = 0.0;

        for (m = 0; m < S1_TAIL; m++) {
            if (n - m >= 0 && n - m < S1_LP_TAPS) {
                acc += g[m] * lp[n - m];
            }
        }
        h[n] = acc;
        sum += acc;
    }
    /* Unity DC gain: a stream of all ones reads as exactly +1. */
    for (n = 0; n < PION1_OUT_S1_TAPS; n++) {
        h[n] /= sum;
    }
    for (t = 0; t < PION1_OUT_S1_TAPS / 8; t++) {
        for (v = 0; v < 256; v++) {
            double acc = 0.0;

            for (k = 0; k < 8; k++) {
                acc += ((v >> k) & 1) ? h[8 * t + k] : -h[8 * t + k];
            }
            o->lut[t][v] = (float)acc;
        }
    }
}

static void build_stage2(pion1_out_t *o)
{
    const int center = PION1_OUT_S2_TAPS / 2 - 1;
    const double half = PION1_OUT_S2_TAPS / 2.0;
    int p, j;

    for (p = 0; p <= PION1_OUT_S2_PHASES; p++) {
        double frac = (double)p / PION1_OUT_S2_PHASES;
        double sum = 0.0;

        for (j = 0; j < PION1_OUT_S2_TAPS; j++) {
            double tau = (double)(j - center) - frac;
            double h = kaiser_sinc(tau, half, S2_CUTOFF / FS_S1, S2_BETA);

            o->h2[p][j] = (float)h;
            sum += h;
        }
        /* Every phase at unity DC gain, so the fractional position never
         * shows up as a level ripple. */
        for (j = 0; j < PION1_OUT_S2_TAPS; j++) {
            o->h2[p][j] = (float)(o->h2[p][j] / sum);
        }
    }
}

/* ---- analog sections (bilinear, prewarped to land on the corner) ---- */

static void bq_set(pion1_biquad_t *q, double b0, double b1, double b2,
                   double a0, double a1, double a2)
{
    q->b0 = b0 / a0;
    q->b1 = b1 / a0;
    q->b2 = b2 / a0;
    q->a1 = a1 / a0;
    q->a2 = a2 / a0;
    q->z1 = q->z2 = 0.0;
}

static void lp1(pion1_biquad_t *q, double fc, double fs)
{
    double k = tan(M_PI * fc / fs);
    bq_set(q, k, k, 0.0, 1.0 + k, k - 1.0, 0.0);
}

static void hp1(pion1_biquad_t *q, double fc, double fs)
{
    double k = tan(M_PI * fc / fs);
    bq_set(q, 1.0, -1.0, 0.0, 1.0 + k, k - 1.0, 0.0);
}

/* RBJ cookbook high-pass and peaking sections. */
static void hp2(pion1_biquad_t *q, double fc, double qv, double fs)
{
    double w = 2.0 * M_PI * fc / fs, c = cos(w), al = sin(w) / (2.0 * qv);
    bq_set(q, (1.0 + c) / 2.0, -(1.0 + c), (1.0 + c) / 2.0,
           1.0 + al, -2.0 * c, 1.0 - al);
}

static void peak(pion1_biquad_t *q, double fc, double qv, double db, double fs)
{
    double a = pow(10.0, db / 40.0);
    double w = 2.0 * M_PI * fc / fs, c = cos(w), al = sin(w) / (2.0 * qv);
    bq_set(q, 1.0 + al * a, -2.0 * c, 1.0 - al * a,
           1.0 + al / a, -2.0 * c, 1.0 - al / a);
}

static double bq_run(pion1_biquad_t *q, double x)
{
    double y = q->b0 * x + q->z1;

    q->z1 = q->b1 * x - q->a1 * y + q->z2;
    q->z2 = q->b2 * x - q->a2 * y;
    return y;
}

void pion1_out_set_profile(pion1_out_t *o, pion1_out_profile_t p)
{
    double fs = (double)o->host_hz;

    if (p != PION1_OUT_RC && p != PION1_OUT_PIEZO) {
        p = PION1_OUT_IDEAL;
    }
    o->profile = p;
    o->n_bq = 0u;
    o->gain = 1.0;
    build_stage1(o);   /* the corner poles live in the stage-1 kernel */
    switch (p) {
    case PION1_OUT_RC:
        /* The documented reconstruction filter on GP2: two RC poles at
         * 8-10 kHz (in stage 1) into a buffer, AC-coupled (1 uF into
         * 10 k, ~16 Hz). */
        hp1(&o->bq[o->n_bq++], 16.0, fs);
        break;
    case PION1_OUT_PIEZO:
        /* GP15 bare: 1 kOhm into a ~10 nF piezo is one pole at ~16 kHz
         * (in stage 1).  A small disc barely moves air below ~1 kHz and
         * peaks around 3-5 kHz; this is a typical response, not a
         * measured one.  The gain keeps the resonance peak at unity. */
        hp2(&o->bq[o->n_bq++], 700.0, 0.707, fs);
        peak(&o->bq[o->n_bq++], 4000.0, 1.4, 10.0, fs);
        o->gain = pow(10.0, -10.0 / 20.0);
        break;
    case PION1_OUT_IDEAL:
    default:
        o->profile = PION1_OUT_IDEAL;
        break;
    }
}

void pion1_out_init(pion1_out_t *o, uint32_t host_hz, pion1_out_profile_t p)
{
    memset(o, 0, sizeof(*o));
    build_stage2(o);
    /* Silence is the 1-bit zero, 0x55: the history starts there, so the
     * first samples are not a step from -1. */
    memset(o->bytes, 0x55, sizeof(o->bytes));
    o->host_hz = host_hz ? host_hz : 48000u;
    o->step = FS_S1 / (double)o->host_hz;
    o->pos = (double)PION1_OUT_S2_TAPS;   /* history behind it is zeros */
    o->s1_count = (uint64_t)PION1_OUT_S2_TAPS;
    pion1_out_set_profile(o, p);
}

int pion1_out_needs_word(const pion1_out_t *o)
{
    /* The newest tap is PION1_OUT_S2_TAPS/2 samples ahead of pos. */
    return (uint64_t)o->pos + PION1_OUT_S2_TAPS / 2 >= o->s1_count;
}

void pion1_out_push_word(pion1_out_t *o, uint32_t word)
{
    const uint32_t nb = PION1_OUT_S1_TAPS / 8;
    int b;

    for (b = 0; b < 4; b++) {
        float acc = 0.0f;
        uint32_t t;

        o->bytes[o->byte_pos] = (uint8_t)(word >> (8 * b));
        o->byte_pos = (o->byte_pos + 1u) % nb;
        /* byte_pos now indexes the oldest byte: tap block 0. */
        for (t = 0; t < nb; t++) {
            acc += o->lut[t][o->bytes[(o->byte_pos + t) % nb]];
        }
        o->hist[o->s1_count & (PION1_OUT_HIST - 1)] = acc;
        o->s1_count++;
    }
}

double pion1_out_sample(pion1_out_t *o)
{
    const int center = PION1_OUT_S2_TAPS / 2 - 1;
    uint64_t i0 = (uint64_t)o->pos;
    double frac = o->pos - (double)i0;
    double ph = frac * PION1_OUT_S2_PHASES;
    int p = (int)ph;
    double w = ph - p;
    const float *h0 = o->h2[p];
    const float *h1 = o->h2[p + 1];
    double a0 = 0.0, a1 = 0.0, y;
    uint32_t i;
    int j;

    for (j = 0; j < PION1_OUT_S2_TAPS; j++) {
        double x = o->hist[(i0 + (uint64_t)(j - center)) & (PION1_OUT_HIST - 1)];

        a0 += h0[j] * x;
        a1 += h1[j] * x;
    }
    y = a0 + (a1 - a0) * w;
    o->pos += o->step;

    for (i = 0; i < o->n_bq; i++) {
        y = bq_run(&o->bq[i], y);
    }
    return y * o->gain;
}

const char *pion1_out_profile_name(pion1_out_profile_t p)
{
    switch (p) {
    case PION1_OUT_IDEAL: return "Ideal (20 kHz band limit)";
    case PION1_OUT_RC:    return "RC filter (GP2, 2 x 9 kHz)";
    case PION1_OUT_PIEZO: return "Bare piezo (GP15, approx.)";
    default:              return "?";
    }
}
