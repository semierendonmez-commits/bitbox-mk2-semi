/*
 * Screen saver with a live monitor (bitbox-mk2-semi; idea from vwal's patcher, own code). bitbox MK2 2.3.4.
 *
 * - Settings (Tools -> More, page "Saver"): Saver (Off, 1, 2, 5, 10, 30 min without input), View (Scope: a sweeping
 *   oscilloscope of Out1/2 with level meters; Meters: the meters only; Dark: black; and the DATASCREEN views of the
 *   pads (Ikeda / datamatics style, white on black): Barcode (a scrolling column a block, a band per pad that sounds,
 *   a full white line on a hit), Matrix (16 pads x the last 32 sixteenths), Rain (a falling byte down the pad's
 *   column for every hit), Pulse (up to four of GEN's pads as rings, the playhead going round; with none running, the
 *   16 pads on a ring)).
 * - Display: the LTDC shows two ARGB1555 layers (320 x 240, layer 1 the backgrounds, layer 2 the text; HAL LTDC,
 *   the buffers are set up once). While the saver runs, layer 1 shows a buffer of ours (heap, 150 KB, allocated at
 *   boot) and layer 2 is switched off; on wake both are put back (registers only: the UI's own buffers are never
 *   touched, nothing has to be redrawn). Register reloads at vertical blanking (SRCR = 2).
 * - Drawing runs in the audio block (ss_audio, from master_dist: bus 0 = Out1/2 after the FX returns), one scope
 *   column per block (375 columns/s: a sweep every 0.8 s), the meters every 8 blocks; a few hundred pixel writes.
 * - Wake: a touch (the app dispatcher's touch commands: 3 / 4 on the grid, 0x14d on dial pages, knob, cell select; the
 *   waking touch is swallowed), the two keys (GPIOC
 *   IDR, PC2 / PC3 active low, polled per block), MIDI in (the UARTs' receive ISR, HAL RxISR pointer 0x0804e9c9 at
 *   its two set-up sites, replaced by ss_rx_isr; MIDI clock never wakes it) unless MIDI Wake is Off (Saver page): then
 *   MIDI notes / trigs neither wake it nor hold it off. A MIDI byte also flashes a dot in the corner.
 * - The pad grid (layer 2, every frame): each pad whose generator is on shows it on the pad (pad_panels).
 * - HOME + INFO together: the saver now (also with Saver Off); the next key, touch (or MIDI, with MIDI Wake) wakes.
 *   The keys reach the UI through ss_key (the key poll's HAL_GPIO_ReadPin, 0x080419da): a press is held back 50 ms,
 *   so pressed together neither does its own job (no page change under the saver); while the saver runs, and for a
 *   key that woke it until it is let go, the keys read as released. A short tap still arrives (late, held 40 ms).
 * - While it runs, every block checks the LTDC is still ours (a page change can reconfigure the layers directly, not
 *   through HAL_LTDC_SetAddress): the UI's layer 1 address is noted and ours put back, layer 2 kept off.
 */
#include <stdint.h>

#pragma GCC optimize("O2", "no-tree-loop-distribute-patterns")

#define FN(addr) ((addr) | 1u)
typedef void *(*alloc_fn)(unsigned size, unsigned n);
typedef unsigned (*free_fn)(void);
typedef int (*planes_fn)(void *buf, float **l, float **r);
typedef int (*frames_fn)(void *buf);
typedef void (*isr_fn)(void *huart);
typedef int (*dispatch_fn)(void *app, const uint16_t *msg);
#define fw_alloc      ((alloc_fn)FN(0x08043b4c))      /* [mk2] */
#define fw_heap_free  ((free_fn)FN(0x08043bd0))       /* [mk2] */
#define fw_planes     ((planes_fn)FN(0x080a4630))     /* [mk2] */
#define fw_frames     ((frames_fn)FN(0x080a4588))     /* [mk2] */
#define fw_rx_isr     ((isr_fn)FN(0x0804e9c8))        /* [mk2] HAL UART_RxISR_8BIT */
#define fw_dispatch   ((dispatch_fn)FN(0x0808073c))   /* [mk2] app message dispatcher */
int fast_get(const void *store, unsigned param);
#define fw_store_get fast_get

#define APP       ((uint8_t *)0x24015170u)            /* [mk2] */
#define SETTINGS  (APP + 0x7ed0u)
#define P_SAVER   0x1b8
#define P_SSVIEW  0x1b9
#define P_SSWAKE  0x216                                 /* MIDI Wake: Off / On (master.c) */

#define LTDC      0x50001000u
#define L1_CR     (*(volatile uint32_t *)(LTDC + 0x84u))
#define L1_CFBAR  (*(volatile uint32_t *)(LTDC + 0xacu))
#define L2_CR     (*(volatile uint32_t *)(LTDC + 0x104u))
#define SRCR      (*(volatile uint32_t *)(LTDC + 0x24u))
#define GPIOC_IDR (*(volatile uint32_t *)0x58020810u)

#define W 320
#define H 240
#define SCOPE_W 296                                     /* scope columns; the meters to the right */
#define BLOCKS_PER_MIN (375u * 60u)

static const uint16_t saver_min[] = {0, 1, 2, 5, 10, 30};
#define SAVERS 6
enum { V_SCOPE, V_METERS, V_DARK, V_BARCODE, V_MATRIX, V_RAIN, V_PULSE, VIEWS };

struct ss {
    uint32_t magic;
    uint16_t *fb;              /* our screen (ARGB1555, opaque) */
    uint32_t idle;             /* audio blocks since the last input */
    uint32_t saved_cfbar, saved_l2;
    uint8_t on, swallow, keys, view;
    uint32_t col, blk;
    float peak_l, peak_r;
    volatile uint32_t rx;      /* MIDI bytes (ISR) */
    uint32_t rx_seen;
    uint32_t flash;
};
#define SS ((volatile struct ss *)0x2001c0c0u)         /* [mk2] patch RAM, 0x40 (tests/test_ram.py) */
_Static_assert(sizeof(struct ss) <= 0x40, "saver state fits its slot");
#define SSMAGIC 0x53415652u

#define BLACK  0x8000u
#define DIM    0x8000u | (2u << 10) | (3u << 5) | 3u
#define GRID   0x8000u | (4u << 10) | (5u << 5) | 6u
#define TRACE  0x8000u | (6u << 10) | (28u << 5) | 31u      /* cyan */
#define TRACE2 0x8000u | (31u << 10) | (12u << 5) | 28u     /* pink */
#define MET    0x8000u | (8u << 10) | (30u << 5) | 10u
#define HOT    0x8000u | (31u << 10) | (8u << 5) | 4u
#define DOT    0x8000u | (31u << 10) | (31u << 5) | 31u

/* boot (UI thread, from fx3_label): the screen buffer */
void gen_init(void);                                    /* gen.c: the Learn tables */
void ss_init(void)
{
    gen_init();
    volatile struct ss *s = SS;
    if (s->magic == SSMAGIC)
        return;
    s->fb = 0;
    s->idle = 0;
    s->on = 0;
    s->swallow = 0;
    s->col = 0;
    s->blk = 0;
    s->rx = s->rx_seen = 0;
    s->flash = 0;
    s->keys = 0;
    if (fw_heap_free() >= 2u * 1024u * 1024u)
        s->fb = fw_alloc(W * H * 2, 0);
    s->magic = SSMAGIC;
}

static void fill(uint16_t *fb, uint16_t c)
{
    uint32_t v = (uint32_t)c << 16 | c, *p = (uint32_t *)fb;
    for (int k = 0; k < W * H / 2; k++)
        p[k] = v;
}

static void rect(uint16_t *fb, int x0, int y0, int x1, int y1, uint16_t c)
{
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++)
            fb[y * W + x] = c;
}

static void ds_start(void);

static void wake(void)
{
    volatile struct ss *s = SS;
    s->idle = 0;
    if (!s->on)
        return;
    L1_CFBAR = s->saved_cfbar;
    L2_CR = s->saved_l2;
    SRCR = 2;
    s->on = 0;
}

static void start(void)
{
    volatile struct ss *s = SS;
    uint16_t *fb = s->fb;
    if (!fb || s->on)
        return;
    s->col = 0;
    s->blk = 0;
    s->flash = 0;
    s->view = (uint8_t)fw_store_get(SETTINGS, P_SSVIEW);
    if (s->view >= VIEWS)
        s->view = V_SCOPE;
    fill(fb, BLACK);
    if (s->view >= V_BARCODE)
        ds_start();
    if (s->view == V_SCOPE) {
        rect(fb, 0, H / 2, SCOPE_W, H / 2 + 1, GRID);
        rect(fb, 0, H / 4, SCOPE_W, H / 4 + 1, DIM);
        rect(fb, 0, 3 * H / 4, SCOPE_W, 3 * H / 4 + 1, DIM);
    }
    s->saved_cfbar = L1_CFBAR;
    s->saved_l2 = L2_CR;
    s->on = 1;                                          /* first: a layer address set from now on keeps ours */
    L1_CFBAR = (uint32_t)fb;
    L2_CR = s->saved_l2 & ~1u;
    SRCR = 2;
}

/* while it runs: the screen still ours (the UI may have set the layers up again on a page change) */
static void keep(void)
{
    volatile struct ss *s = SS;
    int moved = 0;
    uint32_t a = L1_CFBAR;
    if (a != (uint32_t)s->fb) {
        s->saved_cfbar = a;
        L1_CFBAR = (uint32_t)s->fb;
        moved = 1;
    }
    uint32_t c = L2_CR;
    if (c & 1u) {
        s->saved_l2 = c;
        L2_CR = c & ~1u;
        moved = 1;
    }
    if (moved)
        SRCR = 2;
}

static int clampy(float v)
{
    int y = (int)(H / 2 - v * (H / 2 - 4));
    return y < 2 ? 2 : y > H - 3 ? H - 3 : y;
}

static void column(uint16_t *fb, int x, float lo, float hi, uint16_t c)
{
    int a = clampy(hi), b = clampy(lo);
    for (int y = a; y <= b; y++)
        fb[y * W + x] = c;
}

static void meters(uint16_t *fb, float l, float r)
{
    for (int m = 0; m < 2; m++) {
        float v = m ? r : l;
        int x0 = SCOPE_W + 4 + m * 10, h = (int)(v * (H - 8));
        h = h < 0 ? 0 : h > H - 8 ? H - 8 : h;
        for (int y = 4; y < H - 4; y++) {
            int lit = (H - 4 - y) <= h;
            uint16_t c = !lit ? BLACK : y < H / 6 ? HOT : MET;
            for (int x = x0; x < x0 + 8; x++)
                fb[y * W + x] = c;
        }
    }
}

/* --- DATASCREEN views: the pads' activity from the engine's pad objects (Sample class: voices +0x6c; Clip / Slicer
   class: the two sub-voices' active bytes +0x260 / +0x670), found once when the saver starts */
struct ds {
    uint8_t *pa[16], *pb[16];
    uint8_t last[16];
    int16_t rain[16][2];
    uint8_t rbits[16][2];
    int32_t step;
    uint32_t lcg;
    int32_t lastpos;           /* Matrix: the song position last block, blocks it has not moved */
    uint32_t still;
};
#define DS ((struct ds *)0x2001c380u)                   /* [mk2] patch RAM, 0x100 (tests/test_ram.py) */
_Static_assert(sizeof(struct ds) <= 0x100, "data view state fits its slot");
#define ENGINE    (*(uint8_t *const *)(0x24023cb8u + 0xa204u))
#define WHITE  0xffffu
#define GREY   0x8000u | (10u << 10) | (10u << 5) | 10u
int gen_lane_view(int l, int *n, int *pos, uint32_t *hits);   /* gen.c */

static void ds_start(void)
{
    struct ds *d = DS;
    uint8_t *eng = ENGINE;
    for (int k = 0; k < 16; k++) {
        d->pa[k] = d->pb[k] = 0;
        d->last[k] = 0;
        d->rain[k][0] = d->rain[k][1] = -1;
    }
    d->step = -1;
    d->lcg = 12345u;
    d->lastpos = 0;
    d->still = 1000;
    if (!eng)
        return;
    uint8_t *p = *(uint8_t *const *)(eng + 0xfaf8 + 8);
    for (int guard = 0; p && guard < 128; guard++, p = *(uint8_t *const *)(p + 0x10)) {
        uint32_t id = *(const uint32_t *)(p + 0x18), row = (id >> 8) & 0xff, col = id & 0xff;
        if (row > 3 || col > 3)
            continue;
        if (*(const uint32_t *)p == 0x080df054u)
            d->pa[row * 4 + col] = p;
        else
            d->pb[row * 4 + col] = p;
    }
}

/* pads sounding (bit k = pad k, k = row * 4 + col, row 0 at the bottom) and the hits since the last block */
static uint32_t ds_pads(uint32_t *hits)
{
    struct ds *d = DS;
    uint32_t on = 0, hit = 0;
    for (int k = 0; k < 16; k++) {
        int v = 0;
        if (d->pa[k]) {
            int x = *(const int32_t *)(d->pa[k] + 0x6c);
            v = x < 0 ? 0 : x > 64 ? 64 : x;
        }
        if (d->pb[k])
            v += (d->pb[k][0x260] ? 1 : 0) + (d->pb[k][0x670] ? 1 : 0);
        if (v)
            on |= 1u << k;
        if (v > d->last[k])
            hit |= 1u << k;
        d->last[k] = (uint8_t)v;
    }
    *hits = hit;
    return on;
}

static void ds_draw(uint16_t *fb, uint32_t blk)
{
    struct ds *d = DS;
    volatile struct ss *s = SS;
    uint32_t hits, on = ds_pads(&hits);
    switch (s->view) {
    case V_BARCODE: {                                   /* a column a block, a band (15 px) per pad from the bottom */
        int x = (int)s->col;
        for (int y = 0; y < H; y++) {
            int k = 15 - y / 15;
            fb[y * W + x] = hits ? WHITE : (on >> k & 1) && (y % 15) ? WHITE : BLACK;
        }
        s->col = (uint32_t)((x + 1) % W);
        break;
    }
    case V_MATRIX: {                                    /* 32 columns of 10 px (sixteenths), 16 rows of 15 px */
        uint8_t *eng = ENGINE;                          /* the song's sixteenths; stopped: free running, 8 a second */
        int32_t pos = eng ? *(volatile int32_t *)(eng + 0x30) : 0;
        d->still = pos != d->lastpos ? 0 : d->still < 100000u ? d->still + 1 : d->still;
        d->lastpos = pos;
        int32_t st = d->still < 200 ? pos / 240 : (int32_t)(blk / 47);
        st = st < 0 ? 0 : st;
        int c = (int)(st % 32);
        if (st != d->step) {
            d->step = st;
            for (int y = 0; y < H; y++)                 /* a new column: clear it, the playhead line after it */
                for (int x = c * 10; x < c * 10 + 10; x++)
                    fb[y * W + x] = BLACK;
            int nx = ((c + 1) % 32) * 10;
            for (int y = 0; y < H; y++)
                fb[y * W + nx] = GREY;
        }
        for (int k = 0; k < 16; k++)
            if (hits >> k & 1)
                rect(fb, c * 10 + 1, (15 - k) * 15 + 2, c * 10 + 9, (15 - k) * 15 + 13, WHITE);
        break;
    }
    case V_RAIN: {                                      /* 16 columns of 20 px: a falling byte for every hit */
        for (int k = 0; k < 16; k++) {
            if (hits >> k & 1) {
                int slot = d->rain[k][0] < 0 ? 0 : 1;
                d->lcg = d->lcg * 1664525u + 1013904223u;
                d->rain[k][slot] = 0;
                d->rbits[k][slot] = (uint8_t)(d->lcg >> 24);
            }
            for (int j = 0; j < 2 && (blk & 1u); j++) {   /* 1 px every other block: ~190 px/s */
                int y = d->rain[k][j];
                if (y < 0)
                    continue;
                int x0 = (k % 4 + (k / 4) * 4) * 20;   /* pad order: bottom row left to right, then up */
                rect(fb, x0 + 2, y, x0 + 18, y + 6 < H ? y + 6 : H, BLACK);
                y += 1;
                if (y + 6 >= H) {
                    d->rain[k][j] = -1;
                    continue;
                }
                d->rain[k][j] = (int16_t)y;
                for (int b = 0; b < 8; b++)            /* the byte: 8 cells of 2 px, lit for a 1 */
                    rect(fb, x0 + 2 + b * 2, y, x0 + 3 + b * 2, y + 6, d->rbits[k][j] >> b & 1 ? WHITE : GREY);
            }
        }
        break;
    }
    case V_PULSE: {                                     /* GEN's pads as rings around the centre (up to 4) */
        static const int8_t sn[32] = {0, 20, 39, 56, 71, 83, 92, 98, 100, 98, 92, 83, 71, 56, 39, 20,
                                      0, -20, -39, -56, -71, -83, -92, -98, -100, -98, -92, -83, -71, -56, -39, -20};
        if ((blk & 7u) != 0)
            break;
        int rings = 0;
        for (int l = 0; l < 16 && rings < 4; l++) {
            int n, pos;
            uint32_t m;
            if (!gen_lane_view(l, &n, &pos, &m))
                continue;
            int rad = 34 + rings++ * 24;
            for (int i = 0; i < n; i++) {
                int a = i * 32 / n, ca = (a + 24) % 32;   /* step 0 at the top, clockwise */
                int x = W / 2 + sn[a] * rad / 100, y = H / 2 - sn[ca] * rad / 100;
                rect(fb, x - 3, y - 3, x + 4, y + 4, BLACK);
                if (i == pos)
                    rect(fb, x - 3, y - 3, x + 4, y + 4, m >> i & 1 ? WHITE : GREY);
                else
                    rect(fb, x - 1, y - 1, x + 2, y + 2, m >> i & 1 ? GREY : DIM);
            }
        }
        if (!rings)                                     /* no generator running: the 16 pads on a ring */
            for (int k = 0; k < 16; k++) {
                int a = k * 2, ca = (a + 24) % 32, x = W / 2 + sn[a] * 90 / 100, y = H / 2 - sn[ca] * 90 / 100;
                int lit = hits >> k & 1 ? 2 : on >> k & 1;
                rect(fb, x - 5, y - 5, x + 6, y + 6, lit == 2 ? WHITE : lit ? GREY : DIM);
            }
        for (int k = 0; k < 16; k++)                    /* the pads that sound: the centre square */
            rect(fb, W / 2 - 8 + (k % 4) * 4, H / 2 + 4 - (k / 4) * 4, W / 2 - 5 + (k % 4) * 4,
                 H / 2 + 7 - (k / 4) * 4, on >> k & 1 ? WHITE : DIM);
        break;
    }
    default:
        break;
    }
}

/* every audio block (master_dist, bus 0 = Out1/2) */
void ss_audio(void *bus0)
{
    volatile struct ss *s = SS;
    (*(volatile uint32_t *)(0x2001c100u + 0x18u))++;   /* struct keyst's clock (below) */
    if (s->magic != SSMAGIC || !s->fb)
        return;
    int t = fw_store_get(SETTINGS, P_SAVER);
    int midi = fw_store_get(SETTINGS, P_SSWAKE) != 0;   /* MIDI Wake */
    uint32_t keys = GPIOC_IDR & 0xcu;
    int rx = s->rx != s->rx_seen;
    if (keys == 0 && !s->on && !s->keys) {              /* HOME + INFO together: the saver now (also with Saver Off) */
        s->keys = 1;
        s->rx_seen = s->rx;
        start();
    }
    if (s->keys && !s->on)
        s->keys = 0;                                    /* woken by a touch */
    if (s->keys == 1) {
        s->rx_seen = s->rx;                             /* MIDI while the keys are held: not a wake */
        rx = 0;
        if (keys == 0xcu)
            s->keys = 2;                                /* both released: the next key / touch / MIDI wakes */
    }
    if (s->keys == 2 && (keys != 0xcu || (rx && midi))) {
        s->rx_seen = s->rx;
        s->keys = 0;
        wake();
        return;
    }
    if (!s->keys) {
        if (keys != 0xcu || (rx && midi) || t <= 0 || t >= SAVERS) {
            if (rx && midi)
                s->rx_seen = s->rx;
            if (s->on && keys != 0xcu)
                s->swallow = 0;
            wake();
            if (t <= 0 || t >= SAVERS)
                return;
        }
        if (!s->on) {
            if (rx)
                s->rx_seen = s->rx;
            if (++s->idle >= saver_min[t] * BLOCKS_PER_MIN)
                start();
            return;
        }
    }
    keep();
    /* the monitor */
    float lo = 0.0f, hi = 0.0f, lo2 = 0.0f, hi2 = 0.0f, pl = 0.0f, pr = 0.0f;
    if (!*((const uint8_t *)bus0 + 0x10)) {
        int n = fw_frames(bus0);
        float *l = 0, *r = 0;
        fw_planes(bus0, &l, &r);
        if (l && n > 0 && n <= 512) {
            if (!r)
                r = l;
            lo = hi = l[0];
            lo2 = hi2 = r[0];
            for (int k = 0; k < n; k++) {
                float a = l[k], b = r[k];
                lo = a < lo ? a : lo;
                hi = a > hi ? a : hi;
                lo2 = b < lo2 ? b : lo2;
                hi2 = b > hi2 ? b : hi2;
                a = a < 0.0f ? -a : a;
                b = b < 0.0f ? -b : b;
                pl = a > pl ? a : pl;
                pr = b > pr ? b : pr;
            }
        }
    }
    uint16_t *fb = s->fb;
    if (s->view >= V_BARCODE) {
        ds_draw(fb, ++s->blk);
        return;
    }
    s->peak_l = pl > s->peak_l ? pl : s->peak_l * 0.97f;
    s->peak_r = pr > s->peak_r ? pr : s->peak_r * 0.97f;
    if (s->view == V_SCOPE) {
        int x = (int)s->col;
        for (int y = 2; y < H - 2; y++)                 /* erase this column (grid lines kept) */
            fb[y * W + x] = y == H / 2 ? GRID : (y == H / 4 || y == 3 * H / 4) ? DIM : BLACK;
        column(fb, x, lo2, hi2, TRACE2);
        column(fb, x, lo, hi, TRACE);
        int nx = (x + 1) % SCOPE_W;                     /* a gap ahead of the sweep */
        for (int y = 2; y < H - 2; y++)
            fb[y * W + nx] = BLACK;
        s->col = (uint32_t)nx;
    }
    if (s->view != V_DARK && (++s->blk & 7u) == 0)
        meters(fb, s->peak_l, s->peak_r);
    if (s->rx != s->rx_seen) {
        s->rx_seen = s->rx;
        s->flash = 40;
    }
    if (s->flash) {                                     /* MIDI dot, top left (only while the saver runs) */
        s->flash--;
        rect(fb, 4, 4, 10, 10, s->flash ? DOT : BLACK);
    }
}

/* --- the keys as the UI sees them (hook at the key poll's HAL_GPIO_ReadPin, 0x080419da: port, pin -> 0 pressed) -- */
typedef int (*readpin_fn)(void *port, unsigned pin);
#define fw_read_pin ((readpin_fn)FN(0x08052a78))      /* [mk2] */
struct keyst {
    uint32_t magic;
    uint32_t down[2];          /* block count when the key went down (0 = up) */
    uint32_t until[2];         /* a short tap: reported pressed until then */
    uint8_t shown[2], hide, pad;
    uint32_t clock;            /* audio blocks (ss_audio): the keys' clock */
};
#define KS ((volatile struct keyst *)0x2001c100u)      /* [mk2] patch RAM, 0x20 (tests/test_ram.py) */
_Static_assert(sizeof(struct keyst) <= 0x20 && __builtin_offsetof(struct keyst, clock) == 0x18, "key state fits its slot");
#define KMAGIC 0x4b455953u
#define KEY_WAIT 19u                                   /* blocks (2.67 ms): ~50 ms */
#define KEY_TAP  15u

int ss_key(void *port, unsigned pin)
{
    int r = fw_read_pin(port, pin);
    volatile struct keyst *k = KS;
    volatile struct ss *s = SS;
    if ((uint32_t)port != 0x58020800u || (pin != 4u && pin != 8u) || s->magic != SSMAGIC || !s->fb)
        return r;
    if (k->magic != KMAGIC) {
        k->down[0] = k->down[1] = k->until[0] = k->until[1] = 0;
        k->shown[0] = k->shown[1] = 0;
        k->hide = 0;
        k->magic = KMAGIC;
    }
    int i = pin == 8u, pressed = r == 0;
    uint32_t now = k->clock | 1u;
    if (s->on || s->keys) {                            /* the saver's keys: never the UI's */
        k->hide = 1;
        k->down[i] = 0;
        k->shown[i] = 0;
        k->until[i] = 0;
        return 1;
    }
    if (k->hide) {                                     /* a key that woke it: till both are let go */
        if ((GPIOC_IDR & 0xcu) == 0xcu)
            k->hide = 0;
        return 1;
    }
    if (pressed) {
        if (k->shown[i])
            return 0;
        if (!k->down[i])
            k->down[i] = now;
        if (now - k->down[i] < KEY_WAIT)
            return 1;                                  /* held back: the other key may follow */
        k->shown[i] = 1;
        return 0;
    }
    if (k->down[i] && !k->shown[i]) {                  /* a tap shorter than the wait: deliver it now */
        k->down[i] = 0;
        k->until[i] = now + KEY_TAP;
    }
    if (k->until[i]) {
        if ((int32_t)(now - k->until[i]) < 0)
            return 0;
        k->until[i] = 0;
    }
    k->down[i] = 0;
    k->shown[i] = 0;
    return r;
}

/* UART receive ISR (both MIDI ports): the stock handler, then count the byte unless it is a real-time byte */
void ss_rx_isr(void *huart)
{
    fw_rx_isr(huart);
    const uint8_t *p = *(const uint8_t *const *)((const uint8_t *)huart + 0x58);   /* pRxBuffPtr, past the byte */
    if (p && p[-1] < 0xf8)                              /* not MIDI clock / real time: a clock alone keeps it asleep */
        SS->rx++;
}

/* HAL_LTDC_SetAddress(hltdc, address, layer 0 / 1) (0x0804c03a, its two callers: the UI flips layer 2's buffers
   every frame and the HAL rewrites the whole layer, enable bit too): while the saver runs, our screen stays */
typedef int (*setaddr_fn)(void *h, uint32_t addr, unsigned layer);
#define fw_set_address ((setaddr_fn)FN(0x0804c03a))    /* [mk2] */

/* --- live meters in the status bar, drawn into every new text-layer frame (layer 2, ARGB1555, transparent around):
   GEN (x 204..283): the selected pad's cycle on top (its steps, hits, the playhead), below a dot per pad whose
   generator runs (white on a hit; the selected pad underlined), and the selected pad's modulation sources
   ENV / CHAOS / RAND / NET as bipolar bars (x 290..317). The stock bar leaves x 200..319 empty. */
int modsrc_values(unsigned row, unsigned col, float out[4]);   /* modsrc.c */
#define OV_X 204
#define OV_W 80
static void ov_rect(uint16_t *fb, int x0, int y0, int x1, int y1, uint16_t c)
{
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++)
            fb[y * W + x] = c;
}

/* --- a 3 x 5 pixel font (own) for the pads' generator panels --------------------------------------------------- */
static const char font_chars[] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ/:!>-.=";
static const uint16_t font_bits[] = {
    0x7b6f, 0x2c97, 0x73e7, 0x73cf, 0x5bc9, 0x79cf, 0x79ef, 0x7252, 0x7bef, 0x7bcf, 0x2bed, 0x6bae,
    0x3923, 0x6b6e, 0x79a7, 0x79a4, 0x396b, 0x5bed, 0x7497, 0x126a, 0x5bad, 0x4927, 0x5fed, 0x6b6d,
    0x2b6a, 0x6ba4, 0x2b73, 0x6bad, 0x388e, 0x7492, 0x5b6f, 0x5b6a, 0x5bfd, 0x5aad, 0x5a92, 0x72a7,
    0x12a4, 0x0410, 0x2482, 0x4454, 0x01c0, 0x0002, 0x0e38,
};

static void ov_text(uint16_t *fb, int x, int y, const char *t, uint16_t c)
{
    for (; *t && x + 3 <= W; t++, x += 4) {
        int g = -1;
        for (int k = 0; font_chars[k]; k++)
            if (font_chars[k] == *t) {
                g = k;
                break;
            }
        if (g < 0)
            continue;                                   /* a space, or a character the font lacks */
        unsigned b = font_bits[g];
        for (int r = 0; r < 5; r++)
            for (int col = 0; col < 3; col++)
                if (b >> (14 - r * 3 - col) & 1u)
                    fb[(y + r) * W + x + col] = c;
    }
}

static char *put_s(char *o, const char *s)
{
    while (*s)
        *o++ = *s++;
    return o;
}

static char *put_n(char *o, int v)
{
    char t[8];
    int n = 0;
    if (v < 0) {
        *o++ = '-';
        v = -v;
    }
    do
        t[n++] = (char)('0' + v % 10);
    while ((v /= 10) && n < 7);
    while (n)
        *o++ = t[--n];
    return o;
}

/* the grid (screen id 2 at app +0x7ee4: 2 grid, 6 waveform, 24 pad pages; sim): every pad whose generator is on
   shows it on the pad, around the pad's name (tiles 63 x 54 from x 2 + 64 col, y 21 + 55 (3 - row); the name uses
   y +5..+36): on top the algorithm, Steps / Hits, Rotate; below Rate, Var, Prob, then Cond, Vel and Proc (Breakcut)
   or the Resp Pad (Call+Resp), and the cycle (steps, hits, the playhead while it runs) */
int gen_pad_info(int l, int *out, uint32_t *shown);
const char *gen_algo_name(int a);
const char *gen_cond_name(int c);
const char *gen_proc_name(int p);
const char *gen_rate_name(int r);
#define SCREEN_ID (*(volatile uint8_t *)(0x24015170u + 0x7ee4u))    /* [mk2] 2 = the pad grid */
#define GRID_SCREEN 2u

static void pad_panels(uint16_t *fb)
{
    const uint16_t box = 0x8000u | (2u << 10) | (2u << 5) | 3u, white = 0xffffu,
                   acc = 0x8000u | (2u << 10) | (26u << 5) | 30u, mid = 0x8000u | (14u << 10) | (14u << 5) | 15u,
                   dim = 0x8000u | (6u << 10) | (6u << 5) | 7u;
    for (int l = 0; l < 16; l++) {
        int v[12];
        uint32_t m;
        if (!gen_pad_info(l, v, &m))
            continue;
        int x0 = 2 + 64 * (l & 3), y0 = 21 + 55 * (3 - (l >> 2));
        char t[20], *o;
        o = put_s(t, gen_algo_name(v[0]));             /* EUCL 16/4 R0 */
        *o++ = ' ';
        o = put_n(o, v[1]);
        *o++ = '/';
        o = put_n(o, v[2]);
        *o++ = ' ';
        *o++ = 'R';
        o = put_n(o, v[3]);
        *o = 0;
        ov_rect(fb, x0, y0, x0 + (int)(o - t) * 4 + 1, y0 + 5, box);
        ov_text(fb, x0 + 1, y0, t, acc);
        ov_rect(fb, x0, y0 + 37, x0 + 63, y0 + 54, box);
        o = put_s(t, gen_rate_name(v[4]));             /* 1/16 V50 P100 */
        o = put_s(o, " V");
        o = put_n(o, v[5]);
        o = put_s(o, " P");
        o = put_n(o, v[6]);
        *o = 0;
        ov_text(fb, x0 + 1, y0 + 38, t, white);
        o = put_s(t, gen_cond_name(v[8]));             /* ALW VL100 CLASS / R>6 */
        o = put_s(o, " VL");
        o = put_n(o, v[7]);
        if (v[0] == 2) {
            *o++ = ' ';
            o = put_s(o, gen_proc_name(v[9]));
        } else if (v[0] == 3 && v[10]) {
            o = put_s(o, " R>");
            o = put_n(o, v[10]);
        }
        *o = 0;
        ov_text(fb, x0 + 1, y0 + 44, t, white);
        int n = v[1], cw = 61 / n;                      /* the cycle */
        cw = cw < 1 ? 1 : cw;
        for (int i = 0; i < n && i * cw < 61; i++) {
            uint16_t c = i == v[11] ? white : (m >> i & 1) ? acc : dim;
            ov_rect(fb, x0 + 1 + i * cw, y0 + 50, x0 + 1 + i * cw + (cw > 2 ? cw - 1 : cw), y0 + 53, c);
        }
        (void)mid;
    }
}

static void overlay(uint16_t *fb)
{
    static const uint16_t bar_c[4] = {
        0x8000u | (2u << 10) | (26u << 5) | 30u,           /* ENV cyan */
        0x8000u | (31u << 10) | (16u << 5) | 2u,           /* CHAOS orange */
        0x8000u | (31u << 10) | (28u << 5) | 2u,           /* RAND yellow */
        0x8000u | (8u << 10) | (31u << 5) | 8u};           /* NET green */
    const uint16_t dim = 0x8000u | (6u << 10) | (6u << 5) | 7u, mid = 0x8000u | (14u << 10) | (14u << 5) | 15u;
    ov_rect(fb, OV_X - 2, 1, W, 18, 0);
    unsigned sel = *(volatile uint8_t *)((volatile uint8_t *)0x24015170u + 0x14);   /* the selected pad: row << 4 | col */
    int pad = ((sel >> 4) & 0xf) < 4 && (sel & 0xf) < 4 ? (int)((sel >> 4) & 0xf) * 4 + (int)(sel & 0xf) : -1;
    const uint16_t sel_c = 0x8000u | (2u << 10) | (26u << 5) | 30u;
    for (int l = 0; l < 16; l++) {                      /* the 16 pads' generators: a dot each, lit on a hit */
        int n, pos, x = OV_X + l * 5;
        uint32_t m;
        if (l == pad)
            ov_rect(fb, x, 16, x + 4, 17, sel_c);
        if (!gen_lane_view(l, &n, &pos, &m))
            continue;
        ov_rect(fb, x, 11, x + 4, 15, m >> pos & 1 ? 0xffffu : mid);
        if (l != pad)
            continue;
        int cw = OV_W / n;                              /* the selected pad's cycle: its steps, hits, the playhead */
        cw = cw < 1 ? 1 : cw;
        for (int i = 0; i < n && i * cw < OV_W; i++) {
            uint16_t c = i == pos ? 0xffffu : (m >> i & 1) ? mid : dim;
            ov_rect(fb, OV_X + i * cw, 2, OV_X + i * cw + (cw > 2 ? cw - 1 : cw), 9, c);
        }
    }
    float v[4];
    int mask = pad >= 0 ? modsrc_values((unsigned)pad >> 2, (unsigned)pad & 3, v) : 0;
    for (int k = 0; k < 4; k++) {
        int x = 290 + k * 7;
        ov_rect(fb, x, 9, x + 5, 10, dim);              /* the zero line */
        if (!(mask >> k & 1))
            continue;
        float a = v[k] < -1.0f ? -1.0f : v[k] > 1.0f ? 1.0f : v[k];
        int h = (int)(a * 7.0f);
        if (h > 0)
            ov_rect(fb, x, 9 - h, x + 5, 9, bar_c[k]);
        else if (h < 0)
            ov_rect(fb, x, 10, x + 5, 10 - h, bar_c[k]);
        else
            ov_rect(fb, x, 9, x + 5, 10, bar_c[k]);
    }
    if (SCREEN_ID == GRID_SCREEN)
        pad_panels(fb);
}

int ss_set_address(void *h, uint32_t addr, unsigned layer)
{
    if (layer == 1 && addr && !SS->on)
        overlay((uint16_t *)addr);
    int r = fw_set_address(h, addr, layer);
    volatile struct ss *s = SS;
    if (s->magic == SSMAGIC && s->on) {
        if (layer == 0) {
            s->saved_cfbar = addr;
            L1_CFBAR = (uint32_t)s->fb;
        }
        L2_CR &= ~1u;
        SRCR = 1;
    }
    return r;
}

/* the dispatcher calls (bl 0x0808073c at its three callers): a touch wakes the saver and is swallowed */
/* commands a touch produces: 3 / 4 (press / release on the pad grid), 0x14d (a dial page's touch), 0x6e (knob),
   0x111 (cell select), 0x16a (step edit). Other messages (the sequencer, timers) neither wake nor reset the timer. */
static int touch_cmd(unsigned cmd)
{
    return cmd == 3 || cmd == 4 || cmd == 0x14d || cmd == 0x6e || cmd == 0x111 || cmd == 0x16a;
}

int ss_dispatch(void *app, const uint16_t *msg)
{
    volatile struct ss *s = SS;
    unsigned cmd = msg[0];
    if (s->magic == SSMAGIC && touch_cmd(cmd)) {
        if (s->on) {                                    /* the waking touch does nothing else */
            wake();
            s->swallow = cmd != 4;
            return 0;
        }
        if (s->swallow && cmd == 4) {
            s->swallow = 0;
            return 0;
        }
        s->swallow = 0;
        s->idle = 0;
    }
    return fw_dispatch(app, msg);
}
