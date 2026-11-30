/*
 * Fast PTY color-remapping wrapper for Antigravity CLI (`agy`) -> Gruvbox Light.
 *
 * Portable C99/POSIX (Linux & macOS). Replaces the Python `agy-gruvbox` wrapper
 * with SIMD memchr() scanning, zero-allocation SGR parsing, pre-formatted RGB
 * lookup tables, an L1-resident direct-mapped SGR cache, full-duplex poll() I/O,
 * and race-free single-SIGWINCH forwarding.
 */

#if !defined(__APPLE__)
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#include <util.h>
#else
#include <pty.h>
#endif

/* ---- Gruvbox Light Palette ---- */

typedef struct {
    uint8_t r, g, b;
} rgb_t;

typedef struct {
    const char *fg;
    uint8_t fg_len;
    const char *bg;
    uint8_t bg_len;
} color_str_t;

#define CSTR(r, g, b) \
    { "38;2;" #r ";" #g ";" #b, (uint8_t)(sizeof("38;2;" #r ";" #g ";" #b) - 1), \
      "48;2;" #r ";" #g ";" #b, (uint8_t)(sizeof("48;2;" #r ";" #g ";" #b) - 1) }

enum {
    C_BG0 = 0,
    C_BG1,
    C_BG2,
    C_FG0,
    C_FG1,
    C_FG2,
    C_FG3,
    C_FG4,
    C_GRAY,
    C_GRAY_LIGHT,
    C_RED,
    C_GREEN,
    C_YELLOW,
    C_BLUE,
    C_PURPLE,
    C_AQUA,
    C_ORANGE,
    C_DIFF_ADD_BG,
    C_DIFF_DEL_BG,
    C_COUNT
};

static const color_str_t PALETTE[C_COUNT] = {
    [C_BG0]         = CSTR(251, 241, 199), /* #fbf1c7 */
    [C_BG1]         = CSTR(235, 219, 178), /* #ebdbb2 */
    [C_BG2]         = CSTR(213, 196, 161), /* #d5c4a1 */
    [C_FG0]         = CSTR(40, 40, 40),    /* #282828 */
    [C_FG1]         = CSTR(60, 56, 54),    /* #3c3836 */
    [C_FG2]         = CSTR(80, 73, 69),    /* #504945 */
    [C_FG3]         = CSTR(102, 92, 84),   /* #665c54 */
    [C_FG4]         = CSTR(124, 111, 100), /* #7c6f64 */
    [C_GRAY]        = CSTR(146, 131, 116), /* #928374 */
    [C_GRAY_LIGHT]  = CSTR(168, 153, 132), /* #a89984 */
    [C_RED]         = CSTR(157, 0, 6),     /* #9d0006 */
    [C_GREEN]       = CSTR(121, 116, 14),  /* #79740e */
    [C_YELLOW]      = CSTR(181, 118, 20),  /* #b57614 */
    [C_BLUE]        = CSTR(7, 102, 120),   /* #076678 */
    [C_PURPLE]      = CSTR(143, 63, 113),  /* #8f3f71 */
    [C_AQUA]        = CSTR(66, 123, 88),   /* #427b58 */
    [C_ORANGE]      = CSTR(175, 58, 3),    /* #af3a03 */
    [C_DIFF_ADD_BG] = CSTR(226, 229, 181), /* #e2e5b5 */
    [C_DIFF_DEL_BG] = CSTR(242, 208, 196), /* #f2d0c4 */
};

static const uint8_t ANSI16_FG_IDX[16] = {
    C_FG1, C_RED, C_GREEN, C_YELLOW, C_BLUE, C_PURPLE, C_AQUA, C_FG4,
    C_GRAY, C_RED, C_AQUA, C_ORANGE, C_ORANGE, C_PURPLE, C_AQUA, C_FG0,
};

static const uint8_t ANSI16_BG_IDX[16] = {
    C_BG1, C_DIFF_DEL_BG, C_DIFF_ADD_BG, C_BG2, C_BG1, C_BG1, C_BG1, C_BG2,
    C_BG2, C_DIFF_DEL_BG, C_DIFF_ADD_BG, C_BG2, C_BG1, C_BG1, C_BG1, C_BG1,
};

static uint8_t xterm256_fg_idx[256];
static uint8_t xterm256_bg_idx[256];
static int remap_truecolor = 0;

static inline int
solarized_light_lookup(int r, int g, int b)
{
    uint32_t key = ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
    switch (key) {
    case (253U << 16) | (246U << 8) | 227U: return C_BG0;
    case (238U << 16) | (232U << 8) | 213U: return C_BG1;
    case (  7U << 16) | ( 54U << 8) |  66U: return C_FG1;
    case (  0U << 16) | ( 43U << 8) |  54U: return C_FG0;
    case ( 88U << 16) | (110U << 8) | 117U: return C_FG2;
    case (101U << 16) | (123U << 8) | 131U: return C_FG3;
    case (131U << 16) | (148U << 8) | 150U: return C_GRAY;
    case (147U << 16) | (161U << 8) | 161U: return C_GRAY_LIGHT;
    case ( 38U << 16) | (139U << 8) | 210U: return C_BLUE;
    case ( 42U << 16) | (161U << 8) | 152U: return C_AQUA;
    case (133U << 16) | (153U << 8) |   0U: return C_GREEN;
    case (181U << 16) | (137U << 8) |   0U: return C_YELLOW;
    case (203U << 16) | ( 75U << 8) |  22U: return C_ORANGE;
    case (220U << 16) | ( 50U << 8) |  47U: return C_RED;
    case (211U << 16) | ( 54U << 8) | 130U: return C_PURPLE;
    case (108U << 16) | (113U << 8) | 196U: return C_PURPLE;
    case (205U << 16) | (224U << 8) | 180U: return C_DIFF_ADD_BG;
    case (242U << 16) | (198U << 8) | 190U: return C_DIFF_DEL_BG;
    case (232U << 16) | (240U << 8) | 254U: return C_BG1;
    case (174U << 16) | (203U << 8) | 250U: return C_BG2;
    default: return -1;
    }
}

/* Matches Python colorsys.rgb_to_hsv hue in degrees [0, 360). */
static double
rgb_hue_deg(int r, int g, int b)
{
    double rf = r / 255.0;
    double gf = g / 255.0;
    double bf = b / 255.0;
    double maxc = rf > gf ? (rf > bf ? rf : bf) : (gf > bf ? gf : bf);
    double minc = rf < gf ? (rf < bf ? rf : bf) : (gf < bf ? gf : bf);
    if (minc == maxc)
        return 0.0;
    double diff = maxc - minc;
    double rc = (maxc - rf) / diff;
    double gc = (maxc - gf) / diff;
    double bc = (maxc - bf) / diff;
    double h;
    if (rf == maxc)
        h = bc - gc;
    else if (gf == maxc)
        h = 2.0 + rc - bc;
    else
        h = 4.0 + gc - rc;
    h /= 6.0;
    /* Python: h = (h / 6.0) % 1.0 */
    while (h < 0.0)
        h += 1.0;
    while (h >= 1.0)
        h -= 1.0;
    return h * 360.0;
}

static uint8_t
map_rgb_to_gruvbox_fg(int r, int g, int b)
{
    int max_c = r > g ? (r > b ? r : b) : (g > b ? g : b);
    int min_c = r < g ? (r < b ? r : b) : (g < b ? g : b);
    int delta = max_c - min_c;
    double lum = (0.2126 * r + 0.7152 * g + 0.0722 * b) / 255.0;

    if (delta < 28 || (max_c > 0 && ((double)delta / (double)max_c) < 0.14)) {
        if (lum >= 0.72)
            return C_FG1;
        if (lum >= 0.45)
            return C_GRAY;
        return C_FG4;
    }

    double deg = rgb_hue_deg(r, g, b);
    if (deg < 18.0 || deg >= 335.0) return C_RED;
    if (deg < 42.0)  return C_ORANGE;
    if (deg < 72.0)  return C_YELLOW;
    if (deg < 145.0) return C_GREEN;
    if (deg < 200.0) return C_AQUA;
    if (deg < 255.0) return C_BLUE;
    return C_PURPLE;
}

static uint8_t
map_rgb_to_gruvbox_bg(int r, int g, int b)
{
    int max_c = r > g ? (r > b ? r : b) : (g > b ? g : b);
    int min_c = r < g ? (r < b ? r : b) : (g < b ? g : b);
    int delta = max_c - min_c;
    if (delta < 24)
        return C_BG1;

    double deg = rgb_hue_deg(r, g, b);
    if (deg < 25.0 || deg >= 330.0) return C_DIFF_DEL_BG;
    if (deg >= 70.0 && deg < 170.0) return C_DIFF_ADD_BG;
    return C_BG1;
}

static void
init_tables(void)
{
    static const uint8_t cube[6] = { 0, 95, 135, 175, 215, 255 };
    for (int i = 0; i < 256; i++) {
        if (i < 16) {
            xterm256_fg_idx[i] = ANSI16_FG_IDX[i];
            xterm256_bg_idx[i] = ANSI16_BG_IDX[i];
        } else if (i <= 231) {
            int n = i - 16;
            int r = cube[n / 36];
            int g = cube[(n / 6) % 6];
            int b = cube[n % 6];
            xterm256_fg_idx[i] = map_rgb_to_gruvbox_fg(r, g, b);
            xterm256_bg_idx[i] = map_rgb_to_gruvbox_bg(r, g, b);
        } else {
            int v = 8 + (i - 232) * 10;
            xterm256_fg_idx[i] = map_rgb_to_gruvbox_fg(v, v, v);
            xterm256_bg_idx[i] = map_rgb_to_gruvbox_bg(v, v, v);
        }
    }
}

/* ---- Direct-Mapped L1-Resident SGR Cache ---- */

#define SGR_CACHE_BITS 9
#define SGR_CACHE_SIZE (1U << SGR_CACHE_BITS)
#define SGR_CACHE_MASK (SGR_CACHE_SIZE - 1U)
#define SGR_CACHE_MAX_IN  44
#define SGR_CACHE_MAX_OUT 96

typedef struct {
    uint8_t in_len;
    uint8_t out_len;
    uint8_t in_buf[SGR_CACHE_MAX_IN];
    uint8_t out_buf[SGR_CACHE_MAX_OUT];
} sgr_cache_entry_t;

static sgr_cache_entry_t sgr_cache[SGR_CACHE_SIZE];

static inline uint32_t
hash_bytes(const uint8_t *p, size_t n)
{
    uint32_t h = 2166136261U;
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 16777619U;
    }
    return h;
}

/* Parse a parameter token `p[0..len)` into an integer.
 * Returns -1 if empty or overflow (valid SGR integers are small non-negative). */
static inline int
parse_param_int(const uint8_t *p, size_t len)
{
    if (len == 0)
        return -1;
    int val = 0;
    for (size_t i = 0; i < len; i++) {
        if (val > 1000000)
            return 1000000;
        val = val * 10 + (int)(p[i] - '0');
    }
    return val;
}

typedef struct {
    const uint8_t *ptr;
    size_t len;
    int val; /* -1 if empty */
} sgr_tok_t;

static inline void
buf_append(uint8_t **dst, const void *src, size_t len)
{
    memcpy(*dst, src, len);
    *dst += len;
}

/* Rewrite SGR parameters `params[0..plen)` into `dst` (including ESC [ ... m).
 * Caller guarantees `dst` has at least `plen * 6 + 32` bytes available.
 * Returns number of bytes written to `dst`. */
static size_t
rewrite_sgr_uncached(const uint8_t *params, size_t plen, uint8_t *dst)
{
    sgr_tok_t stack_toks[64];
    sgr_tok_t *toks = stack_toks;
    size_t tok_cap = 64;
    size_t ntok = 0;

    /* Split on ';' preserving empty tokens identically to Python str.split(";") */
    size_t start = 0;
    for (size_t i = 0; i <= plen; i++) {
        if (i == plen || params[i] == ';') {
            if (ntok == tok_cap) {
                size_t new_cap = tok_cap * 2;
                sgr_tok_t *nt = (toks == stack_toks)
                    ? malloc(new_cap * sizeof *nt)
                    : realloc(toks, new_cap * sizeof *nt);
                if (!nt) {
                    if (toks != stack_toks) free(toks);
                    /* OOM fallback: pass original sequence verbatim */
                    dst[0] = 0x1b;
                    dst[1] = '[';
                    memcpy(dst + 2, params, plen);
                    dst[2 + plen] = 'm';
                    return plen + 3;
                }
                if (toks == stack_toks)
                    memcpy(nt, stack_toks, ntok * sizeof *nt);
                toks = nt;
                tok_cap = new_cap;
            }
            size_t tlen = i - start;
            toks[ntok].ptr = params + start;
            toks[ntok].len = tlen;
            toks[ntok].val = parse_param_int(params + start, tlen);
            ntok++;
            start = i + 1;
        }
    }

    uint8_t *w = dst;
    *w++ = 0x1b;
    *w++ = '[';
    bool changed = false;
    bool first_out = true;

    for (size_t i = 0; i < ntok; ) {
        if (!first_out)
            *w++ = ';';
        first_out = false;

        int code = toks[i].val;
        if (code < 0) {
            /* Empty token */
            i++;
            continue;
        }

        /* Extended foreground (38) or background (48) */
        if ((code == 38 || code == 48) && i + 1 < ntok && toks[i + 1].len == 1) {
            uint8_t mode_ch = toks[i + 1].ptr[0];
            if (mode_ch == '5' && i + 2 < ntok && toks[i + 2].len > 0) {
                int idx = toks[i + 2].val;
                if (idx >= 0 && idx < 256) {
                    uint8_t ci = (code == 38) ? xterm256_fg_idx[idx] : xterm256_bg_idx[idx];
                    const color_str_t *cs = &PALETTE[ci];
                    if (code == 38)
                        buf_append(&w, cs->fg, cs->fg_len);
                    else
                        buf_append(&w, cs->bg, cs->bg_len);
                    changed = true;
                    i += 3;
                    continue;
                }
            } else if (mode_ch == '2' && i + 4 < ntok &&
                       toks[i + 2].len > 0 && toks[i + 3].len > 0 && toks[i + 4].len > 0) {
                int r = toks[i + 2].val;
                int g = toks[i + 3].val;
                int b = toks[i + 4].val;
                int mapped = (r >= 0 && r <= 255 && g >= 0 && g <= 255 && b >= 0 && b <= 255)
                    ? solarized_light_lookup(r, g, b) : -1;
                if (mapped >= 0) {
                    if (code == 48 && mapped == C_BG0) {
                        *w++ = '4';
                        *w++ = '9';
                    } else {
                        const color_str_t *cs = &PALETTE[mapped];
                        if (code == 38)
                            buf_append(&w, cs->fg, cs->fg_len);
                        else
                            buf_append(&w, cs->bg, cs->bg_len);
                    }
                    changed = true;
                } else if (remap_truecolor && r >= 0 && r <= 255 && g >= 0 && g <= 255 && b >= 0 && b <= 255) {
                    uint8_t ci = (code == 38)
                        ? map_rgb_to_gruvbox_fg(r, g, b)
                        : map_rgb_to_gruvbox_bg(r, g, b);
                    const color_str_t *cs = &PALETTE[ci];
                    if (code == 38)
                        buf_append(&w, cs->fg, cs->fg_len);
                    else
                        buf_append(&w, cs->bg, cs->bg_len);
                    changed = true;
                } else {
                    /* Preserve exact original 5 tokens */
                    const uint8_t *s0 = toks[i].ptr;
                    const uint8_t *s1 = toks[i + 4].ptr + toks[i + 4].len;
                    buf_append(&w, s0, (size_t)(s1 - s0));
                }
                i += 5;
                continue;
            }
        }

        if (code >= 30 && code <= 37) {
            const color_str_t *cs = &PALETTE[ANSI16_FG_IDX[code - 30]];
            buf_append(&w, cs->fg, cs->fg_len);
            changed = true;
        } else if (code >= 90 && code <= 97) {
            const color_str_t *cs = &PALETTE[ANSI16_FG_IDX[8 + (code - 90)]];
            buf_append(&w, cs->fg, cs->fg_len);
            changed = true;
        } else if (code >= 40 && code <= 47) {
            const color_str_t *cs = &PALETTE[ANSI16_BG_IDX[code - 40]];
            buf_append(&w, cs->bg, cs->bg_len);
            changed = true;
        } else if (code >= 100 && code <= 107) {
            const color_str_t *cs = &PALETTE[ANSI16_BG_IDX[8 + (code - 100)]];
            buf_append(&w, cs->bg, cs->bg_len);
            changed = true;
        } else {
            buf_append(&w, toks[i].ptr, toks[i].len);
        }
        i++;
    }

    if (toks != stack_toks)
        free(toks);

    if (!changed) {
        dst[0] = 0x1b;
        dst[1] = '[';
        memcpy(dst + 2, params, plen);
        dst[2 + plen] = 'm';
        return plen + 3;
    }

    *w++ = 'm';
    return (size_t)(w - dst);
}

static inline size_t
rewrite_sgr(const uint8_t *params, size_t plen, uint8_t *dst)
{
    if (plen <= SGR_CACHE_MAX_IN) {
        uint32_t idx = hash_bytes(params, plen) & SGR_CACHE_MASK;
        sgr_cache_entry_t *e = &sgr_cache[idx];
        if (e->out_len != 0 && e->in_len == plen && memcmp(e->in_buf, params, plen) == 0) {
            memcpy(dst, e->out_buf, e->out_len);
            return e->out_len;
        }
        size_t out_len = rewrite_sgr_uncached(params, plen, dst);
        if (out_len > 0 && out_len <= SGR_CACHE_MAX_OUT) {
            e->in_len = (uint8_t)plen;
            e->out_len = (uint8_t)out_len;
            memcpy(e->in_buf, params, plen);
            memcpy(e->out_buf, dst, out_len);
        }
        return out_len;
    }
    return rewrite_sgr_uncached(params, plen, dst);
}

/* Output buffer that grows if ever needed (normal 64 KiB read never reallocs). */
typedef struct {
    uint8_t *data;
    size_t off;
    size_t len;
    size_t cap;
} outbuf_t;

static void
outbuf_reserve(outbuf_t *ob, size_t extra)
{
    if (ob->off > 0 && ob->off == ob->len) {
        ob->off = 0;
        ob->len = 0;
    }
    if (ob->cap - ob->len >= extra)
        return;
    if (ob->off > 0) {
        size_t rem = ob->len - ob->off;
        memmove(ob->data, ob->data + ob->off, rem);
        ob->off = 0;
        ob->len = rem;
        if (ob->cap - ob->len >= extra)
            return;
    }
    size_t need = ob->len + extra;
    size_t new_cap = ob->cap ? ob->cap : (512U * 1024U);
    while (new_cap < need)
        new_cap *= 2;
    uint8_t *nd = realloc(ob->data, new_cap);
    if (!nd)
        _exit(1);
    ob->data = nd;
    ob->cap = new_cap;
}

/* Transform `in[0..in_len)` (which already includes prior pending prefix) into `ob`.
 * Any incomplete trailing ESC or CSI SGR prefix (<= 256 bytes) is copied into `pending`. */
#define PENDING_MAX 256

static void
transform_into(const uint8_t *in, size_t in_len, outbuf_t *ob,
               uint8_t pending[PENDING_MAX], size_t *pending_len)
{
    *pending_len = 0;
    if (in_len == 0)
        return;

    /* Worst-case expansion across any byte sequence is < 5.67x (repeated `41;`
     * -> `48;2;242;208;196;`). Reserve once up front so the hot loop writes
     * directly through a register pointer with zero per-SGR bounds checks. */
    outbuf_reserve(ob, in_len * 6 + 64);
    uint8_t *w = ob->data + ob->len;

    const uint8_t *p = in;
    const uint8_t *end = in + in_len;

    while (p < end) {
        const uint8_t *esc = memchr(p, 0x1b, (size_t)(end - p));
        if (!esc) {
            size_t n = (size_t)(end - p);
            memcpy(w, p, n);
            w += n;
            break;
        }

        /* Bulk copy plain bytes before ESC */
        if (esc > p) {
            size_t n = (size_t)(esc - p);
            memcpy(w, p, n);
            w += n;
        }

        /* Trailing bare ESC at chunk boundary */
        if (esc + 1 == end) {
            pending[0] = 0x1b;
            *pending_len = 1;
            break;
        }

        /* Non-CSI escape (e.g. OSC, ST, SS3) */
        if (esc[1] != '[') {
            *w++ = 0x1b;
            *w++ = esc[1];
            p = esc + 2;
            continue;
        }

        /* Ultra-fast path for empty reset ESC [ m (~50% of all SGRs) */
        if (esc + 2 < end && esc[2] == 'm') {
            *w++ = 0x1b;
            *w++ = '[';
            *w++ = 'm';
            p = esc + 3;
            continue;
        }

        /* Scan SGR parameter bytes [0-9;]* */
        const uint8_t *q = esc + 2;
        while (q < end && ((*q >= '0' && *q <= '9') || *q == ';'))
            q++;

        if (q == end) {
            size_t rem = (size_t)(end - esc);
            if (rem <= PENDING_MAX) {
                memcpy(pending, esc, rem);
                *pending_len = rem;
                break;
            }
            /* Unterminated >PENDING_MAX digit/semicolon run: copy verbatim */
            memcpy(w, esc, rem);
            w += rem;
            break;
        }

        if (*q != 'm') {
            /* Non-SGR CSI sequence (e.g. ESC[K, ESC[?7h, ESC[2J): copy verbatim */
            size_t n = (size_t)((q + 1) - esc);
            memcpy(w, esc, n);
            w += n;
            p = q + 1;
            continue;
        }

        /* Complete SGR: ESC [ params m */
        size_t plen = (size_t)(q - (esc + 2));
        w += rewrite_sgr(esc + 2, plen, w);
        p = q + 1;
    }

    ob->len = (size_t)(w - ob->data);
}

#ifdef AGY_GRUVBOX_FILTER_TEST
/* Standalone filter mode for exact byte-for-byte differential & throughput testing. */
int
main(int argc, char **argv)
{
    const char *env_tc = getenv("AGY_GRUVBOX_REMAP_TRUECOLOR");
    remap_truecolor = (env_tc != NULL && strcmp(env_tc, "1") == 0);
    init_tables();

    size_t chunk_sz = 65536;
    if (argc > 1) {
        long v = strtol(argv[1], NULL, 10);
        if (v >= 1 && v <= 262144)
            chunk_sz = (size_t)v;
    }

    uint8_t *in_buf = malloc(PENDING_MAX + chunk_sz);
    uint8_t pending[PENDING_MAX];
    size_t pending_len = 0;
    outbuf_t ob = { 0 };
    if (!in_buf)
        return 1;

    for (;;) {
        ssize_t n = read(STDIN_FILENO, in_buf + PENDING_MAX, chunk_sz);
        if (n < 0) {
            if (errno == EINTR) continue;
            return 1;
        }
        if (n == 0) break;
        if (pending_len > 0)
            memcpy(in_buf + PENDING_MAX - pending_len, pending, pending_len);
        transform_into(in_buf + PENDING_MAX - pending_len, pending_len + (size_t)n, &ob, pending, &pending_len);
        while (ob.off < ob.len) {
            ssize_t w = write(STDOUT_FILENO, ob.data + ob.off, ob.len - ob.off);
            if (w < 0) {
                if (errno == EINTR) continue;
                return 1;
            }
            ob.off += (size_t)w;
        }
        ob.off = ob.len = 0;
    }
    if (pending_len > 0) {
        size_t off = 0;
        while (off < pending_len) {
            ssize_t w = write(STDOUT_FILENO, pending + off, pending_len - off);
            if (w < 0) {
                if (errno == EINTR) continue;
                return 1;
            }
            off += (size_t)w;
        }
    }
    free(ob.data);
    free(in_buf);
    return 0;
}
#else

/* ---- Signal Self-Pipe (async-signal-safe SIGWINCH / SIGTERM / SIGHUP) ---- */

static int sig_pipe[2] = { -1, -1 };
static volatile sig_atomic_t got_winch = 0;
static volatile sig_atomic_t got_term_sig = 0;

static void
on_signal(int sig)
{
    int saved = errno;
    if (sig == SIGWINCH)
        got_winch = 1;
    else
        got_term_sig = sig;
    if (sig_pipe[1] >= 0) {
        char b = (char)sig;
        ssize_t r = write(sig_pipe[1], &b, 1);
        (void)r;
    }
    errno = saved;
}

static void
set_nonblock(int fd)
{
    int fl = fcntl(fd, F_GETFL);
    if (fl >= 0 && !(fl & O_NONBLOCK))
        (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

static void
set_cloexec(int fd)
{
    int fl = fcntl(fd, F_GETFD);
    if (fl >= 0)
        (void)fcntl(fd, F_SETFD, fl | FD_CLOEXEC);
}

static int
copy_winsize(int src_fd, int dst_fd, struct winsize *last_ws, bool force)
{
    struct winsize ws;
    if (ioctl(src_fd, TIOCGWINSZ, &ws) != 0)
        return -1;
    if (!force && last_ws != NULL &&
        ws.ws_row == last_ws->ws_row &&
        ws.ws_col == last_ws->ws_col &&
        ws.ws_xpixel == last_ws->ws_xpixel &&
        ws.ws_ypixel == last_ws->ws_ypixel)
        return 0;
    if (ioctl(dst_fd, TIOCSWINSZ, &ws) == 0 && last_ws != NULL)
        *last_ws = ws;
    return 0;
}

static void
resolve_self_path(const char *argv0, char out[PATH_MAX])
{
    out[0] = '\0';
#if defined(__APPLE__)
    char raw[PATH_MAX];
    uint32_t sz = sizeof(raw);
    if (_NSGetExecutablePath(raw, &sz) == 0 && realpath(raw, out) != NULL)
        return;
#else
    if (realpath("/proc/self/exe", out) != NULL)
        return;
#endif
    if (argv0 && realpath(argv0, out) != NULL)
        return;
}

static bool
is_exec_file_not_self(const char *path, const char *self_real)
{
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) || access(path, X_OK) != 0)
        return false;
    char rp[PATH_MAX];
    if (self_real[0] != '\0' && realpath(path, rp) != NULL) {
        if (strcmp(rp, self_real) == 0)
            return false;
    }
    return true;
}

static void
find_agy_bin(const char *argv0, char out[PATH_MAX])
{
    const char *explicit_bin = getenv("AGY_REAL_BIN");
    if (explicit_bin && explicit_bin[0] != '\0') {
        snprintf(out, PATH_MAX, "%s", explicit_bin);
        return;
    }

    char self_real[PATH_MAX];
    resolve_self_path(argv0, self_real);

    const char *home = getenv("HOME");
    if (home && home[0] != '\0') {
        char cand[PATH_MAX];
        int n = snprintf(cand, sizeof(cand), "%s/.local/bin/agy", home);
        if (n > 0 && (size_t)n < sizeof(cand) && is_exec_file_not_self(cand, self_real)) {
            memcpy(out, cand, (size_t)n + 1);
            return;
        }
    }

    const char *path_env = getenv("PATH");
    if (path_env) {
        const char *p = path_env;
        while (*p) {
            const char *colon = strchr(p, ':');
            size_t dlen = colon ? (size_t)(colon - p) : strlen(p);
            if (dlen > 0 && dlen + 5 < PATH_MAX) {
                char cand[PATH_MAX];
                memcpy(cand, p, dlen);
                memcpy(cand + dlen, "/agy", 5);
                if (is_exec_file_not_self(cand, self_real)) {
                    snprintf(out, PATH_MAX, "%s", cand);
                    return;
                }
            }
            if (!colon) break;
            p = colon + 1;
        }
    }

    snprintf(out, PATH_MAX, "agy");
}

static void
drain_outbuf_blocking(int fd, outbuf_t *ob)
{
    while (ob->off < ob->len) {
        ssize_t w = write(fd, ob->data + ob->off, ob->len - ob->off);
        if (w > 0) {
            ob->off += (size_t)w;
            continue;
        }
        if (w < 0 && errno == EINTR)
            continue;
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd pfd = { .fd = fd, .events = POLLOUT };
            int pr = poll(&pfd, 1, 50);
            if (pr > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) &&
                !(pfd.revents & POLLOUT))
                break;
            continue;
        }
        break;
    }
    ob->off = ob->len = 0;
}

int
main(int argc, char **argv)
{
    const char *env_tc = getenv("AGY_GRUVBOX_REMAP_TRUECOLOR");
    remap_truecolor = (env_tc != NULL && strcmp(env_tc, "1") == 0);
    init_tables();

    char agy_bin[PATH_MAX];
    find_agy_bin(argc > 0 ? argv[0] : NULL, agy_bin);

    char **child_argv = malloc((size_t)(argc + 1) * sizeof(char *));
    if (!child_argv)
        return 1;
    child_argv[0] = agy_bin;
    for (int i = 1; i < argc; i++)
        child_argv[i] = argv[i];
    child_argv[argc] = NULL;

    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
        execvp(agy_bin, child_argv);
        perror("agy-gruvbox: execvp");
        free(child_argv);
        return 127;
    }

    int master_fd = -1, slave_fd = -1;
    if (openpty(&master_fd, &slave_fd, NULL, NULL, NULL) != 0) {
        perror("agy-gruvbox: openpty");
        free(child_argv);
        return 1;
    }

    struct winsize last_ws;
    memset(&last_ws, 0, sizeof(last_ws));
    copy_winsize(STDIN_FILENO, slave_fd, &last_ws, true);

    pid_t pid = fork();
    if (pid < 0) {
        perror("agy-gruvbox: fork");
        close(master_fd);
        close(slave_fd);
        free(child_argv);
        return 1;
    }
    if (pid == 0) {
        close(master_fd);
        setsid();
        (void)ioctl(slave_fd, TIOCSCTTY, 0);
        dup2(slave_fd, STDIN_FILENO);
        dup2(slave_fd, STDOUT_FILENO);
        dup2(slave_fd, STDERR_FILENO);
        if (slave_fd > STDERR_FILENO)
            close(slave_fd);
        execvp(agy_bin, child_argv);
        perror("agy-gruvbox: execvp");
        _exit(127);
    }

    close(slave_fd);
    free(child_argv);

    if (pipe(sig_pipe) == 0) {
        set_nonblock(sig_pipe[0]);
        set_nonblock(sig_pipe[1]);
        set_cloexec(sig_pipe[0]);
        set_cloexec(sig_pipe[1]);
    }
    set_cloexec(master_fd);

    struct termios orig_termios;
    bool have_termios = (tcgetattr(STDIN_FILENO, &orig_termios) == 0);
    if (have_termios) {
        struct termios raw = orig_termios;
        cfmakeraw(&raw);
        (void)tcsetattr(STDIN_FILENO, TCSANOW, &raw);
    }

    int orig_stdin_fl = fcntl(STDIN_FILENO, F_GETFL);
    int orig_stdout_fl = fcntl(STDOUT_FILENO, F_GETFL);
    set_nonblock(STDIN_FILENO);
    set_nonblock(STDOUT_FILENO);
    set_nonblock(master_fd);

    (void)signal(SIGPIPE, SIG_IGN);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; /* No SA_RESTART so poll() wakes promptly if needed */
    (void)sigaction(SIGWINCH, &sa, NULL);
    (void)sigaction(SIGTERM, &sa, NULL);
    (void)sigaction(SIGHUP, &sa, NULL);

    /* Catch any resize that raced between openpty/fork and installing SIGWINCH. */
    copy_winsize(STDIN_FILENO, master_fd, &last_ws, false);

    /* 64 KiB read window + PENDING_MAX headroom; zero-copy pending prepend. */
    enum {
        READ_CHUNK = 65536,
        STDOUT_HIWATER = 512 * 1024,
        MASTER_HIWATER = 64 * 1024
    };
    uint8_t *in_buf = malloc(PENDING_MAX + READ_CHUNK);
    uint8_t pending[PENDING_MAX];
    size_t pending_len = 0;
    outbuf_t to_stdout = { 0 };
    outbuf_t to_master = { 0 };
    outbuf_reserve(&to_stdout, 512 * 1024);
    outbuf_reserve(&to_master, 16 * 1024);

    bool stdin_open = true;
    bool master_open = true;

    while (master_open) {
        if (got_winch) {
            got_winch = 0;
            /* Kernel TIOCSWINSZ delivers SIGWINCH to child fg pgrp automatically
             * when dimensions change — do NOT send a redundant kill(SIGWINCH). */
            copy_winsize(STDIN_FILENO, master_fd, &last_ws, false);
        }
        if (got_term_sig) {
            int s = (int)got_term_sig;
            got_term_sig = 0;
            (void)kill(s == SIGHUP ? -pid : pid, s);
        }

        struct pollfd pfds[4];
        int nfds = 0;
        int idx_sig = -1, idx_stdin = -1, idx_master = -1, idx_stdout = -1;

        if (sig_pipe[0] >= 0) {
            idx_sig = nfds++;
            pfds[idx_sig].fd = sig_pipe[0];
            pfds[idx_sig].events = POLLIN;
        }
        if (stdin_open && (to_master.len - to_master.off) < MASTER_HIWATER) {
            idx_stdin = nfds++;
            pfds[idx_stdin].fd = STDIN_FILENO;
            pfds[idx_stdin].events = POLLIN;
        }
        {
            short mev = 0;
            if ((to_stdout.len - to_stdout.off) < STDOUT_HIWATER)
                mev |= POLLIN;
            if (to_master.off < to_master.len)
                mev |= POLLOUT;
            if (mev != 0) {
                idx_master = nfds++;
                pfds[idx_master].fd = master_fd;
                pfds[idx_master].events = mev;
            }
        }
        if (to_stdout.off < to_stdout.len) {
            idx_stdout = nfds++;
            pfds[idx_stdout].fd = STDOUT_FILENO;
            pfds[idx_stdout].events = POLLOUT;
        }

        int rc = poll(pfds, (nfds_t)nfds, -1);
        if (rc < 0) {
            if (errno == EINTR)
                continue;
            break;
        }

        if (idx_sig >= 0 && (pfds[idx_sig].revents & POLLIN)) {
            char drain[64];
            while (read(sig_pipe[0], drain, sizeof(drain)) > 0)
                ;
        }

        /* 1. Flush queued stdin -> master first (keeps CPR/DSR replies snappy). */
        if (idx_master >= 0 && (pfds[idx_master].revents & POLLOUT)) {
            while (to_master.off < to_master.len) {
                ssize_t w = write(master_fd, to_master.data + to_master.off,
                                  to_master.len - to_master.off);
                if (w > 0) {
                    to_master.off += (size_t)w;
                } else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                    break;
                } else if (w < 0 && errno == EINTR) {
                    continue;
                } else {
                    master_open = false;
                    break;
                }
            }
            if (to_master.off == to_master.len)
                to_master.off = to_master.len = 0;
        }

        /* 2. Read user input / terminal replies from stdin -> master. */
        if (idx_stdin >= 0 && (pfds[idx_stdin].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))) {
            uint8_t ubuf[4096];
            for (;;) {
                ssize_t n = read(STDIN_FILENO, ubuf, sizeof(ubuf));
                if (n > 0) {
                    outbuf_reserve(&to_master, (size_t)n);
                    memcpy(to_master.data + to_master.len, ubuf, (size_t)n);
                    to_master.len += (size_t)n;
                    /* Immediate opportunistic write to master_fd */
                    while (to_master.off < to_master.len) {
                        ssize_t w = write(master_fd, to_master.data + to_master.off,
                                          to_master.len - to_master.off);
                        if (w > 0) {
                            to_master.off += (size_t)w;
                        } else if (w < 0 && errno == EINTR) {
                            continue;
                        } else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                            break;
                        } else {
                            master_open = false;
                            break;
                        }
                    }
                    if (to_master.off == to_master.len)
                        to_master.off = to_master.len = 0;
                    if (!master_open || (to_master.len - to_master.off) >= MASTER_HIWATER)
                        break;
                } else if (n == 0) {
                    stdin_open = false;
                    break;
                } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    break;
                } else if (errno == EINTR) {
                    continue;
                } else {
                    stdin_open = false;
                    break;
                }
            }
        }

        /* 3. Drain child output from master_fd in batches (up to STDOUT_HIWATER). */
        if (master_open && idx_master >= 0 &&
            (pfds[idx_master].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))) {
            while ((to_stdout.len - to_stdout.off) < STDOUT_HIWATER) {
                ssize_t n = read(master_fd, in_buf + PENDING_MAX, READ_CHUNK);
                if (n > 0) {
                    if (pending_len > 0)
                        memcpy(in_buf + PENDING_MAX - pending_len, pending, pending_len);
                    transform_into(in_buf + PENDING_MAX - pending_len,
                                   pending_len + (size_t)n,
                                   &to_stdout, pending, &pending_len);
                    /* Opportunistic write immediately so we don't pay extra poll()s */
                    while (to_stdout.off < to_stdout.len) {
                        ssize_t w = write(STDOUT_FILENO, to_stdout.data + to_stdout.off,
                                          to_stdout.len - to_stdout.off);
                        if (w > 0) {
                            to_stdout.off += (size_t)w;
                        } else if (w < 0 && errno == EINTR) {
                            continue;
                        } else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                            break;
                        } else {
                            master_open = false;
                            break;
                        }
                    }
                    if (to_stdout.off == to_stdout.len)
                        to_stdout.off = to_stdout.len = 0;
                    if (!master_open)
                        break;
                } else if (n == 0) {
                    master_open = false;
                    break;
                } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    break;
                } else if (errno == EINTR) {
                    continue;
                } else {
                    /* EIO on Linux when slave PTY closes */
                    master_open = false;
                    break;
                }
            }
        }

        /* 4. Flush stdout if POLLOUT fired or stdout hung up. */
        if (master_open && idx_stdout >= 0) {
            if (pfds[idx_stdout].revents & POLLOUT) {
                while (to_stdout.off < to_stdout.len) {
                    ssize_t w = write(STDOUT_FILENO, to_stdout.data + to_stdout.off,
                                      to_stdout.len - to_stdout.off);
                    if (w > 0) {
                        to_stdout.off += (size_t)w;
                    } else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                        break;
                    } else if (w < 0 && errno == EINTR) {
                        continue;
                    } else {
                        master_open = false;
                        break;
                    }
                }
                if (to_stdout.off == to_stdout.len)
                    to_stdout.off = to_stdout.len = 0;
            } else if (pfds[idx_stdout].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                master_open = false;
            }
        }
    }

    if (pending_len > 0) {
        outbuf_reserve(&to_stdout, pending_len);
        memcpy(to_stdout.data + to_stdout.len, pending, pending_len);
        to_stdout.len += pending_len;
    }
    drain_outbuf_blocking(STDOUT_FILENO, &to_stdout);

    /* Always restore original flags & termios before exiting! */
    if (orig_stdin_fl >= 0)
        (void)fcntl(STDIN_FILENO, F_SETFL, orig_stdin_fl);
    if (orig_stdout_fl >= 0)
        (void)fcntl(STDOUT_FILENO, F_SETFL, orig_stdout_fl);
    if (have_termios)
        (void)tcsetattr(STDIN_FILENO, TCSADRAIN, &orig_termios);

    close(master_fd);
    if (sig_pipe[0] >= 0) close(sig_pipe[0]);
    if (sig_pipe[1] >= 0) close(sig_pipe[1]);
    free(in_buf);
    free(to_stdout.data);
    free(to_master.data);

    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
        ;
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    if (WIFSIGNALED(status))
        return 128 + WTERMSIG(status);
    return 0;
}
#endif
