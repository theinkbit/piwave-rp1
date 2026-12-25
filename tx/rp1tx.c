#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <glob.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "../kernel/rp1fm.h"

#define RP1_REGISTERS       "/sys/bus/pci/drivers/rp1/*/resource1"
#define CLOCKS_OFFSET       0x18000
#define GPCLK_OE_CTRL       (0x000 / 4)
#define CLK_GP0_CTRL        (0x174 / 4)
#define CLK_GP0_DIV_INT     (0x178 / 4)
#define CLK_GP0_DIV_FRAC    (0x17c / 4)
#define CLK_CTRL_ENABLE     (1u << 11)
#define AUXSRC_MASK         0x3E0u
#define AUXSRC_PLL_SYS      (6u << 5)
#define GP0_OE              1u
#define PLL_SYS_HZ          200000000.0

#define FREQ_MIN_HZ         4e6
#define FREQ_MAX_HZ         199e6
#define RT_THROTTLE         "/proc/sys/kernel/sched_rt_runtime_us"

#define SINC_HALF           32
#define SINC_TAPS           (2 * SINC_HALF)
#define SINC_PHASES         128
#define KAISER_BETA         8.0

#define PILOT_HZ            19000
#define MPX_LOWPASS_HZ      16500.0
#define MPX_RATE            456000
#define DMA_RATE            500000
#define DMA_BLOCK           4096
#define PILOT_STEPS_MAX     4096

#define RING_BITS           18
#define RING_SIZE           ((size_t)1 << RING_BITS)
#define RING_MASK           (RING_SIZE - 1)
#define READ_CHUNK          4096

#define LIVE_BUFFER_S       2.0
#define LIVE_LIMIT_S        2.5
#define LIVE_TRIM           0.001
#define FADE_S              0.005
#define METERS_PER_S        20

enum { SCROLL_OFF, SCROLL_WORDS, SCROLL_SMOOTH };

#define AF_MAX              25

struct rds_info {
    unsigned pi, ecc;
    int pty, tp, ta, speech, ct, scroll, hold;
    unsigned char name[8], type_name[8];
    int type_named, af_count;
    uint8_t af[AF_MAX];
};

struct opts {
    const char *path;
    double freq_mhz, dev_khz, gain_db, preemph_us, pilot_pct, live_gain_db;
    int rate, order, core, linear, no_carrier, stereo, mute;
    const char *dump;
    const char *rt, *rt_file, *control, *meters;
    int rds, dma, live;
    long long dump_time;
    struct rds_info info;
    double rds_khz;
};

static volatile sig_atomic_t g_stop;
static volatile uint32_t *g_clk;
static char g_throttle_orig[32];
static int g_throttle_saved;

static void carrier_off(void)
{
    volatile uint32_t *c = g_clk;
    if (!c)
        return;
    c[GPCLK_OE_CTRL] &= ~GP0_OE;
    c[CLK_GP0_CTRL] &= ~CLK_CTRL_ENABLE;
}

static void restore_throttle(void)
{
    if (!g_throttle_saved)
        return;
    int fd = open(RT_THROTTLE, O_WRONLY);
    if (fd >= 0) {
        ssize_t n = write(fd, g_throttle_orig, strlen(g_throttle_orig));
        (void)n;
        close(fd);
    }
    g_throttle_saved = 0;
}

static void on_stop(int sig)
{
    (void)sig;
    g_stop = 1;
}

static void on_crash(int sig)
{
    carrier_off();
    restore_throttle();
    signal(sig, SIG_DFL);
    raise(sig);
}

static void install_handlers(void)
{
    static const int stop[] = { SIGINT, SIGTERM, SIGHUP, SIGQUIT };
    static const int crash[] = { SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT };
    struct sigaction sa = { .sa_handler = on_stop };
    for (size_t i = 0; i < sizeof stop / sizeof *stop; i++)
        sigaction(stop[i], &sa, NULL);
    sa.sa_handler = on_crash;
    for (size_t i = 0; i < sizeof crash / sizeof *crash; i++)
        sigaction(crash[i], &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
}

static void die(const char *fmt, ...) __attribute__((format(printf, 1, 2), noreturn));
static void die(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    carrier_off();
    restore_throttle();
    exit(1);
}

struct input {
    FILE *f;
    int rate, channels;
    int nch;
    uint64_t data_left;
    long data_start;

    int pe_on;
    double pe_b0, pe_b1, pe_a1, pe_x1[2], pe_y1[2];

    float *ring;
    size_t limit;
    _Atomic size_t widx;
    _Atomic size_t ridx;
    _Atomic int eof;
};

static int read_exact(FILE *f, void *buf, size_t n)
{
    return fread(buf, 1, n, f) == n;
}

static void skip_bytes(FILE *f, uint64_t n)
{
    char tmp[4096];
    while (n) {
        size_t want = n < sizeof tmp ? (size_t)n : sizeof tmp;
        if (!read_exact(f, tmp, want))
            die("WAV ended inside a header chunk");
        n -= want;
    }
}

static uint32_t le32(const unsigned char *p)
{
    return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

static void wav_open(struct input *in, const char *path)
{
    unsigned char h[16];
    int have_fmt = 0;

    in->f = strcmp(path, "-") ? fopen(path, "rb") : stdin;
    if (!in->f)
        die("can't open %s: %s", path, strerror(errno));
    if (!read_exact(in->f, h, 12) || memcmp(h, "RIFF", 4) || memcmp(h + 8, "WAVE", 4))
        die("%s is not a WAV file. Convert with:\n"
            "  ffmpeg -i in.flac -ac 1 -c:a pcm_s16le out.wav", path);
    for (;;) {
        if (!read_exact(in->f, h, 8))
            die("%s has no audio data chunk", path);
        uint32_t size = le32(h + 4);
        if (!memcmp(h, "fmt ", 4)) {
            if (size < 16 || !read_exact(in->f, h, 16))
                die("%s has a truncated format chunk", path);
            int tag = h[0] | h[1] << 8, bits = h[14] | h[15] << 8;
            in->channels = h[2] | h[3] << 8;
            in->rate = (int)le32(h + 4);
            if ((tag != 1 && tag != 0xFFFE) || bits != 16)
                die("Need 16-bit PCM WAV. Convert with:\n"
                    "  ffmpeg -i in.flac -ac 1 -c:a pcm_s16le out.wav");
            if (in->channels < 1 || in->channels > 8 || in->rate < 8000 || in->rate > 384000)
                die("unsupported WAV: %d channels at %d Hz", in->channels, in->rate);
            skip_bytes(in->f, (uint64_t)size - 16 + (size & 1));
            have_fmt = 1;
        } else if (!memcmp(h, "data", 4)) {
            if (!have_fmt)
                die("%s has audio data before its format chunk", path);
            in->data_left = (size == 0 || size == 0xFFFFFFFFu) ? UINT64_MAX : size;
            struct stat st;
            in->data_start = (fstat(fileno(in->f), &st) == 0 && S_ISREG(st.st_mode))
                             ? ftell(in->f) : -1;
            return;
        } else {
            skip_bytes(in->f, (uint64_t)size + (size & 1));
        }
    }
}

static void preemph_init(struct input *in, double tau_us)
{
    in->pe_on = tau_us > 0;
    if (!in->pe_on)
        return;
    double fs = in->rate, tau = tau_us * 1e-6;
    double fm = fmin(15000.0, 0.34 * fs);
    double wa = 2 * fs * tan(M_PI * fm / fs);
    double want = 1 + pow(2 * M_PI * fm * tau, 2);
    double got = 1 + pow(wa * tau, 2);
    double tau_p = sqrt(got / want - 1) / wa;
    double a = 2 * fs * tau, b = 2 * fs * tau_p;
    in->pe_b0 = (1 + a) / (1 + b);
    in->pe_b1 = (1 - a) / (1 + b);
    in->pe_a1 = (1 - b) / (1 + b);
}

static size_t read_frames(struct input *in, float *dst, size_t max)
{
    static int16_t raw[READ_CHUNK * 8];
    size_t bpf = 2 * (size_t)in->channels;
    if (max > READ_CHUNK)
        max = READ_CHUNK;
    if (in->data_left != UINT64_MAX && max > in->data_left / bpf)
        max = (size_t)(in->data_left / bpf);
    size_t n = max ? fread(raw, bpf, max, in->f) : 0;
    if (in->data_left != UINT64_MAX)
        in->data_left -= n * bpf;

    double norm = 32768.0 * in->channels;
    for (size_t i = 0; i < n; i++) {
        const int16_t *fr = &raw[i * in->channels];
        double x[2];
        if (in->nch == 2) {
            x[0] = fr[0] / 32768.0;
            x[1] = in->channels > 1 ? fr[1] / 32768.0 : x[0];
        } else {
            int sum = 0;
            for (int c = 0; c < in->channels; c++)
                sum += fr[c];
            x[0] = sum / norm;
        }
        for (int c = 0; c < in->nch; c++) {
            if (in->pe_on) {
                double y = in->pe_b0 * x[c] + in->pe_b1 * in->pe_x1[c] - in->pe_a1 * in->pe_y1[c];
                in->pe_x1[c] = x[c];
                in->pe_y1[c] = y;
                x[c] = y;
            }
            dst[i * in->nch + c] = (float)x[c];
        }
    }
    return n;
}

static void prescan(struct input *in, double *peak, uint64_t *frames)
{
    static float tmp[READ_CHUNK * 2];
    uint64_t left = in->data_left;
    size_t n;
    *peak = 0;
    *frames = 0;
    while ((n = read_frames(in, tmp, READ_CHUNK)) > 0) {
        for (size_t i = 0; i < n * in->nch; i++)
            if (fabsf(tmp[i]) > *peak)
                *peak = fabsf(tmp[i]);
        *frames += n;
    }
    if (fseek(in->f, in->data_start, SEEK_SET))
        die("can't rewind input: %s", strerror(errno));
    in->data_left = left;
    memset(in->pe_x1, 0, sizeof in->pe_x1);
    memset(in->pe_y1, 0, sizeof in->pe_y1);
}

static void *reader_thread(void *arg)
{
    struct input *in = arg;
    static float tmp[READ_CHUNK * 2];
    size_t w = 0;
    for (;;) {
        while (w - atomic_load(&in->ridx) + READ_CHUNK > in->limit) {
            if (g_stop)
                return NULL;
            usleep(2000);
        }
        size_t n = read_frames(in, tmp, READ_CHUNK);
        if (n == 0)
            break;
        for (size_t i = 0; i < n; i++)
            for (int c = 0; c < in->nch; c++)
                in->ring[((w + i) & RING_MASK) * in->nch + c] = tmp[i * in->nch + c];
        w += n;
        atomic_store(&in->widx, w);
    }
    atomic_store(&in->eof, 1);
    return NULL;
}

static float g_sinc[SINC_PHASES + 1][SINC_TAPS];

static double bessel_i0(double x)
{
    double sum = 1, term = 1;
    for (int k = 1; k < 64; k++) {
        term *= (x / (2 * k)) * (x / (2 * k));
        sum += term;
        if (term < 1e-17 * sum)
            break;
    }
    return sum;
}

static void sinc_init(double cutoff)
{
    double i0b = bessel_i0(KAISER_BETA);
    for (int r = 0; r <= SINC_PHASES; r++) {
        double row[SINC_TAPS], sum = 0;
        for (int m = 0; m < SINC_TAPS; m++) {
            double x = (m - (SINC_HALF - 1)) - (double)r / SINC_PHASES;
            double u = x / SINC_HALF;
            double win = fabs(u) < 1 ? bessel_i0(KAISER_BETA * sqrt(1 - u * u)) / i0b : 0;
            double a = M_PI * cutoff * x;
            row[m] = (x == 0 ? 1 : sin(a) / a) * win;
            sum += row[m];
        }
        for (int m = 0; m < SINC_TAPS; m++)
            g_sinc[r][m] = (float)(row[m] / sum);
    }
}

#define RDS_SPB             192
#define RDS_GROUP_BITS      104
#define WORDS_HOLD          4
#define SMOOTH_HOLD         3
#define SMOOTH_STEP         2
#define NAME_SENDS          8

static float g_rds_wave[3 * RDS_SPB + 1];

struct rt_tag {
    int type, start, len;
};

struct rds {
    int on, stereo;
    struct rds_info info, next_info;
    _Atomic int next_info_ready;
    unsigned char ps[8], rt[64];
    int scroll_pos, hold;
    int af_pos, extra, type_ab;
    int rt_segs;
    int rt_ab;
    struct rt_tag tag[2];
    struct {
        unsigned char rt[64];
        int segs;
        struct rt_tag tag[2];
    } next;
    _Atomic int next_ready;
    long long clock0;
    long long minute;
    _Atomic int utc_offset;
    uint64_t groups;
    int others;
    int group, ps_seg, rt_seg;
    uint8_t bits[RDS_GROUP_BITS];
    int bit;
    int diff;
    float sign[3];
    uint32_t acc;
};

static double rrc(double tau)
{
    double den = 1 - 16 * tau * tau;
    return fabs(den) < 1e-9 ? 1 : 4 * cos(2 * M_PI * tau) / (M_PI * den);
}

static void rds_wave_init(void)
{
    double w[3 * RDS_SPB + 1], peak = 0;
    for (int i = 0; i <= 3 * RDS_SPB; i++)
        w[i] = rrc((i - 1.25 * RDS_SPB) / (RDS_SPB / 2)) - rrc((i - 1.75 * RDS_SPB) / (RDS_SPB / 2));
    for (int i = 0; i <= RDS_SPB; i++)
        peak = fmax(peak, fabs(w[i]) + fabs(w[i + RDS_SPB]) + fabs(w[i + 2 * RDS_SPB]));
    for (int i = 0; i <= 3 * RDS_SPB; i++)
        g_rds_wave[i] = (float)(w[i] / peak);
}

static void rds_text(unsigned char *dst, size_t n, const char *src)
{
    size_t len = strlen(src);
    for (size_t i = 0; i < n; i++)
        dst[i] = (i < len && src[i] >= 32 && src[i] < 127) ? (unsigned char)src[i] : ' ';
}

static int rds_radiotext(unsigned char rt[64], const char *src)
{
    size_t len = strlen(src);
    if (!len)
        src = " ", len = 1;
    rds_text(rt, 64, src);
    if (len < 64)
        rt[len++] = '\r';
    return len >= 64 ? 16 : (int)(len + 3) / 4;
}

static int read_text_file(const char *path, char line[3][256])
{
    memset(line, 0, 3 * sizeof line[0]);
    FILE *f = fopen(path, "r");
    if (!f)
        return 0;
    for (int i = 0; i < 3 && fgets(line[i], sizeof line[i], f); i++)
        line[i][strcspn(line[i], "\r\n")] = 0;
    fclose(f);
    return line[0][0] != 0;
}

static void rds_tags(struct rt_tag tag[2], const char *text, const char *artist, const char *title)
{
    const char *name[2] = { title, artist };
    static const int type[2] = { 1, 4 };
    memset(tag, 0, 2 * sizeof tag[0]);
    for (int i = 0; i < 2; i++) {
        const char *at = NULL;
        size_t len = strlen(name[i]);
        for (const char *q = text; len && (q = strstr(q, name[i])); q++) {
            at = q;
            if (i == 1)
                break;
        }
        if (at && at - text + len <= 64)
            tag[i] = (struct rt_tag){ type[i], (int)(at - text), (int)len };
    }
    if (tag[1].len > tag[0].len) {
        struct rt_tag t = tag[0];
        tag[0] = tag[1];
        tag[1] = t;
    }
    if (tag[1].len > 32)
        tag[1].len = 0;
}

static void rds_set_offset(struct rds *r)
{
    time_t now = r->clock0 ? (time_t)r->clock0 : time(NULL);
    struct tm tm;
    if (localtime_r(&now, &tm))
        atomic_store(&r->utc_offset, (int)(tm.tm_gmtoff / 1800));
}

static void rds_init(struct rds *r, const struct opts *o)
{
    char line[3][256] = { "" };
    const char *rt = o->rt;
    if (o->rt_file && read_text_file(o->rt_file, line))
        rt = line[0];
    r->on = 1;
    r->stereo = o->stereo;
    r->info = o->info;
    r->clock0 = o->dump_time;
    r->minute = (r->clock0 ? r->clock0 : (long long)time(NULL)) / 60;
    rds_set_offset(r);
    memcpy(r->ps, r->info.name, sizeof r->ps);
    r->hold = NAME_SENDS;
    if (rt) {
        r->rt_segs = rds_radiotext(r->rt, rt);
        rds_tags(r->tag, rt, line[1], line[2]);
    }
    r->bit = RDS_GROUP_BITS;
    rds_wave_init();
}

static int hold_sends(const struct rds_info *info)
{
    return info->hold ? info->hold : info->scroll == SCROLL_SMOOTH ? SMOOTH_HOLD : WORDS_HOLD;
}

static void rds_scroll(struct rds *r)
{
    if (--r->hold > 0)
        return;
    int p = r->scroll_pos, end = 0;
    while (end < 64 && r->rt[end] != '\r')
        end++;
    if (!r->rt_segs)
        end = 0;
    if (r->info.scroll == SCROLL_SMOOTH && end) {
        unsigned char strip[8 + 1 + 64 + 2 + 8];
        int back = 8 + 1 + end + 2;
        memset(strip, ' ', sizeof strip);
        memcpy(strip, r->info.name, 8);
        memcpy(strip + 9, r->rt, (size_t)end);
        memcpy(strip + back, r->info.name, 8);
        p = p + SMOOTH_STEP < back ? p + SMOOTH_STEP : back;
        memcpy(r->ps, strip + p, sizeof r->ps);
        r->hold = p == back ? NAME_SENDS : hold_sends(&r->info);
        r->scroll_pos = p == back ? 0 : p;
        return;
    }
    while (p < end && r->rt[p] == ' ')
        p++;
    if (p >= end) {
        memcpy(r->ps, r->info.name, sizeof r->ps);
        r->scroll_pos = 0;
        r->hold = NAME_SENDS;
        return;
    }
    int n = end - p < 8 ? end - p : 8;
    if (p + n < end && r->rt[p + n] != ' ') {
        int k = n;
        while (k > 0 && r->rt[p + k - 1] != ' ')
            k--;
        if (k > 0)
            n = k;
    }
    memset(r->ps, ' ', sizeof r->ps);
    memcpy(r->ps, &r->rt[p], (size_t)n);
    r->scroll_pos = p + n;
    r->hold = hold_sends(&r->info);
}

static void rds_clock(struct rds *r, uint16_t b[4], long long minute)
{
    uint32_t mjd = (uint32_t)(40587 + minute / 1440);
    int hour = (int)(minute / 60 % 24), off = atomic_load(&r->utc_offset);
    b[1] = (uint16_t)(0x4000 | mjd >> 15);
    b[2] = (uint16_t)((mjd & 0x7FFF) << 1 | hour >> 4);
    b[3] = (uint16_t)((hour & 15) << 12 | (int)(minute % 60) << 6 | (off < 0) << 5 | abs(off));
}

static void rds_plus(struct rds *r, uint16_t b[4])
{
    if (r->others == 3) {
        b[1] = 0x3000 | 22;
        b[2] = 0;
        b[3] = 0x4BD7;
        return;
    }
    const struct rt_tag *t = r->tag;
    b[1] = (uint16_t)(0xB000 | (r->rt_ab ? 0x10 : 0) | 0x08 | t[0].type >> 3);
    b[2] = (uint16_t)((t[0].type & 7) << 13 | t[0].start << 7 | (t[0].len - 1) << 1);
    b[3] = 0;
    if (t[1].len) {
        b[2] |= (uint16_t)(t[1].type >> 5);
        b[3] = (uint16_t)((t[1].type & 31) << 11 | t[1].start << 5 | (t[1].len - 1));
    }
}

static void rds_extra(struct rds *r, uint16_t b[4])
{
    const struct rds_info *info = &r->info;
    int at = r->extra++ % 3;
    if (info->ecc && (at == 0 || !info->type_named)) {
        b[1] = 0x1000;
        b[2] = (uint16_t)info->ecc;
        b[3] = 0;
        return;
    }
    const unsigned char *t = &info->type_name[at == 2 ? 4 : 0];
    b[1] = (uint16_t)(0xA000 | r->type_ab | (at == 2));
    b[2] = (uint16_t)(t[0] << 8 | t[1]);
    b[3] = (uint16_t)(t[2] << 8 | t[3]);
}

static unsigned rds_af(struct rds *r)
{
    const struct rds_info *info = &r->info;
    unsigned pair[2];
    for (int i = 0; i < 2; i++) {
        int at = r->af_pos + i;
        pair[i] = at == 0 ? 224u + (unsigned)info->af_count : at <= info->af_count ? info->af[at - 1] : 205;
    }
    r->af_pos = r->af_pos + 2 > info->af_count ? 0 : r->af_pos + 2;
    return pair[0] << 8 | pair[1];
}

static void rds_new_info(struct rds *r)
{
    const struct rds_info old = r->info;
    r->info = r->next_info;
    if (memcmp(old.name, r->info.name, sizeof old.name) || old.scroll != r->info.scroll) {
        memcpy(r->ps, r->info.name, sizeof r->ps);
        r->ps_seg = r->scroll_pos = r->group = 0;
        r->hold = NAME_SENDS;
    }
    if (memcmp(old.type_name, r->info.type_name, sizeof old.type_name))
        r->type_ab ^= 0x10;
    r->af_pos = 0;
}

static void rds_next_group(struct rds *r)
{
    static const uint16_t offset[4] = { 0x0FC, 0x198, 0x168, 0x1B4 };
    if (atomic_load_explicit(&r->next_info_ready, memory_order_acquire)) {
        rds_new_info(r);
        atomic_store_explicit(&r->next_info_ready, 0, memory_order_release);
    }
    const struct rds_info *info = &r->info;
    uint16_t b[4] = { (uint16_t)info->pi };
    if (atomic_load_explicit(&r->next_ready, memory_order_acquire)) {
        memcpy(r->rt, r->next.rt, sizeof r->rt);
        memcpy(r->tag, r->next.tag, sizeof r->tag);
        r->rt_segs = r->next.segs;
        r->rt_seg = 0;
        r->rt_ab ^= 0x10;
        r->scroll_pos = 0;
        atomic_store_explicit(&r->next_ready, 0, memory_order_release);
    }
    long long minute = r->minute;
    if (info->ct) {
        minute = r->clock0 ? (long long)(r->clock0 + r->groups * (RDS_GROUP_BITS / 1187.5)) / 60
                           : (long long)time(NULL) / 60;
    }
    r->groups++;
    int cycle = info->scroll == SCROLL_SMOOTH ? 5 : 2;
    int extras = info->ecc || info->type_named;
    if (minute != r->minute) {
        r->minute = minute;
        rds_clock(r, b, minute);
    } else if (r->group == cycle - 1 && (r->rt_segs || extras)) {
        r->group = 0;
        r->others = (r->others + 1) % 8;
        if (extras && (r->others % 8 == 5 || !r->rt_segs)) {
            rds_extra(r, b);
        } else if (r->others % 4 == 3 && r->tag[0].len) {
            rds_plus(r, b);
        } else {
            const unsigned char *t = &r->rt[r->rt_seg * 4];
            b[1] = (uint16_t)(0x2000 | r->rt_ab | r->rt_seg);
            b[2] = (uint16_t)(t[0] << 8 | t[1]);
            b[3] = (uint16_t)(t[2] << 8 | t[3]);
            r->rt_seg = (r->rt_seg + 1) % r->rt_segs;
        }
    } else {
        const unsigned char *t = &r->ps[r->ps_seg * 2];
        r->group = (r->group + 1) % cycle;
        b[1] = (uint16_t)(!!info->ta << 4 | !info->speech << 3 | r->ps_seg);
        if (r->ps_seg == 3 && r->stereo)
            b[1] |= 0x0004;
        b[2] = (uint16_t)rds_af(r);
        b[3] = (uint16_t)(t[0] << 8 | t[1]);
        r->ps_seg = (r->ps_seg + 1) % 4;
        if (info->scroll && r->ps_seg == 0)
            rds_scroll(r);
    }
    b[1] |= (uint16_t)(!!info->tp << 10 | info->pty << 5);

    int n = 0;
    for (int k = 0; k < 4; k++) {
        unsigned crc = 0;
        for (int i = 15; i >= 0; i--) {
            unsigned fb = ((crc >> 9) ^ (b[k] >> i)) & 1;
            crc = ((crc << 1) & 0x3FF) ^ (fb ? 0x1B9 : 0);
        }
        uint32_t v = (uint32_t)b[k] << 10 | (crc ^ offset[k]);
        for (int i = 25; i >= 0; i--)
            r->bits[n++] = (v >> i) & 1;
    }
    r->bit = 0;
}

static inline double rds_next(struct rds *r, uint32_t rate)
{
    r->acc += 2375;
    if (r->acc >= 2 * rate) {
        r->acc -= 2 * rate;
        if (r->bit >= RDS_GROUP_BITS)
            rds_next_group(r);
        r->diff ^= r->bits[r->bit++];
        r->sign[2] = r->sign[1];
        r->sign[1] = r->sign[0];
        r->sign[0] = r->diff ? -1 : 1;
    }
    float pos = (float)r->acc * RDS_SPB / (2 * rate);
    int i = (int)pos;
    float t = pos - i, v = 0;
    for (int k = 0; k < 3; k++) {
        const float *w = &g_rds_wave[i + k * RDS_SPB];
        v += r->sign[k] * (w[0] + t * (w[1] - w[0]));
    }
    return v;
}

enum { GEN_OK, GEN_UNDERRUN, GEN_DONE };

struct levels {
    double dev, audio, scale, pilot_dev, rds_dev, fade;
};

struct meters {
    _Atomic float left, right, dev, buffer;
    _Atomic int starved;
};

struct gen {
    struct input *in;
    double rate, in_rate, base;
    struct levels lv, next_lv;
    _Atomic int next_lv_ready;
    double fade, scale;
    struct meters meters;
    float peak[3];
    uint32_t tick;
    struct rds rds;
    int order, linear, stereo;
    uint32_t rate_hz, pilot_step, pilot_steps;
    struct { double pilot, stereo, rds; } wave[PILOT_STEPS_MAX];
    uint64_t k, n_out;
    int live, starved;
    double pos, trim, buffer;
    double last[2];
    uint64_t gaps;
    uint64_t s, e1, e2;
    int64_t c2, c3a, c3b;
    uint64_t clipped;
};

static void wave_init(struct gen *g)
{
    uint32_t a = g->rate_hz, b = PILOT_HZ;
    while (b) {
        uint32_t t = a % b;
        a = b;
        b = t;
    }
    g->pilot_steps = g->rate_hz / a;
    if (g->pilot_steps > PILOT_STEPS_MAX)
        die("--rate %u has no short common cycle with the 19 kHz pilot", g->rate_hz);
    for (uint32_t i = 0; i < g->pilot_steps; i++) {
        double th = 2 * M_PI * (uint32_t)((uint64_t)i * PILOT_HZ % g->rate_hz) / g->rate_hz;
        g->wave[i].pilot = sin(th);
        g->wave[i].stereo = sin(2 * th);
        g->wave[i].rds = sin(3 * th);
    }
}

static inline float frame_at(const struct input *in, int64_t j, int c)
{
    return in->ring[((size_t)j & RING_MASK) * in->nch + c];
}

static struct levels levels_from(const struct gen *g, const struct opts *o)
{
    double dev = o->dev_khz * 1e3, pilot = o->pilot_pct / 100;
    double rds = fmin(o->rds_khz, 0.1 * o->dev_khz);
    return (struct levels){
        .dev = dev,
        .audio = 1.0 - (o->stereo ? pilot : 0) - (o->rds ? rds / o->dev_khz : 0),
        .scale = dev * (g->scale * pow(10, o->gain_db / 20)),
        .pilot_dev = pilot * dev,
        .rds_dev = rds * 1e3,
        .fade = o->mute ? 0 : pow(10, o->live_gain_db / 20),
    };
}

static void raise_peak(_Atomic float *shown, float *peak)
{
    if (*peak > atomic_load_explicit(shown, memory_order_relaxed))
        atomic_store_explicit(shown, *peak, memory_order_relaxed);
    *peak = 0;
}

static void gen_housekeeping(struct gen *g, double buffered)
{
    g->tick = g->rate_hz / METERS_PER_S;
    raise_peak(&g->meters.left, &g->peak[0]);
    raise_peak(&g->meters.right, &g->peak[1]);
    raise_peak(&g->meters.dev, &g->peak[2]);
    atomic_store_explicit(&g->meters.buffer, (float)(buffered / g->in_rate), memory_order_relaxed);
    atomic_store_explicit(&g->meters.starved, g->starved, memory_order_relaxed);
    if (atomic_load_explicit(&g->next_lv_ready, memory_order_acquire)) {
        g->lv = g->next_lv;
        atomic_store_explicit(&g->next_lv_ready, 0, memory_order_release);
    }
}

static inline int gen_next(struct gen *g, uint32_t *word)
{
    struct input *in = g->in;
    if (g->k >= g->n_out)
        return GEN_DONE;

    double p = g->live ? g->pos : (double)g->k / g->rate * g->in_rate;
    int64_t j = (int64_t)p;
    int eof = atomic_load_explicit(&in->eof, memory_order_acquire);
    int64_t end = (int64_t)atomic_load_explicit(&in->widx, memory_order_acquire);
    if (!eof) {
        int dry = j + (g->linear ? 1 : SINC_HALF) >= end;
        if (!g->live) {
            if (dry)
                return GEN_UNDERRUN;
        } else if (dry) {
            g->gaps += !g->starved;
            g->starved = 1;
        } else if (g->starved && (double)(end - j) > g->buffer / 2) {
            g->starved = 0;
        }
    } else if (j > end - 1) {
        return GEN_DONE;
    } else {
        g->starved = 0;
    }

    double aud[2] = { 0, 0 };
    if (g->starved) {
        aud[0] = g->last[0] *= 0.999;
        aud[1] = g->last[1] *= 0.999;
    } else if (g->linear) {
        for (int c = 0; c < in->nch; c++) {
            if (j >= end - 1) {
                aud[c] = frame_at(in, end - 1, c);
            } else {
                double a = frame_at(in, j, c), b = frame_at(in, j + 1, c);
                aud[c] = (b - a) * (p - (double)j) + a;
            }
        }
    } else {
        double ph = (p - (double)j) * SINC_PHASES;
        int r = (int)ph;
        float t = (float)(ph - r);
        const float *c0 = g_sinc[r], *c1 = g_sinc[r + 1];
        int64_t first = j - (SINC_HALF - 1);
        float frames[SINC_TAPS * 2], left = 0, right = 0;
        const float *f = frames;
        size_t at = (size_t)first & RING_MASK;
        if (first >= 0 && first + SINC_TAPS <= end && at + SINC_TAPS <= RING_SIZE) {
            f = &in->ring[at * in->nch];
        } else {
            for (int m = 0; m < SINC_TAPS; m++)
                for (int c = 0; c < in->nch; c++)
                    frames[m * in->nch + c] =
                        first + m < 0 || first + m >= end ? 0 : frame_at(in, first + m, c);
        }
        if (in->nch == 2) {
            #pragma omp simd reduction(+:left, right)
            for (int m = 0; m < SINC_TAPS; m++) {
                float w = c0[m] + t * (c1[m] - c0[m]);
                left += f[2 * m] * w;
                right += f[2 * m + 1] * w;
            }
        } else {
            #pragma omp simd reduction(+:left)
            for (int m = 0; m < SINC_TAPS; m++)
                left += f[m] * (c0[m] + t * (c1[m] - c0[m]));
        }
        aud[0] = left;
        aud[1] = right;
    }
    if (g->live && !g->starved) {
        double err = ((double)(end - j) - g->buffer) / g->buffer;
        err = eof ? 0 : fmax(-1, fmin(1, err));
        g->trim += (err * LIVE_TRIM - g->trim) * 1e-6;
        g->pos += g->in_rate / g->rate * (1 + g->trim);
        g->last[0] = aud[0];
        g->last[1] = aud[1];
    }
    int64_t keep = j - SINC_HALF;
    atomic_store_explicit(&in->ridx, keep > 0 ? (size_t)keep : 0, memory_order_release);

    if (g->tick-- == 0)
        gen_housekeeping(g, (double)(end - j));
    g->peak[0] = fmaxf(g->peak[0], fabsf((float)aud[0]));
    g->peak[1] = fmaxf(g->peak[1], fabsf((float)aud[in->nch - 1]));
    const struct levels *lv = &g->lv;
    double limit = lv->dev * lv->audio, sub = 0, x = aud[0];
    if (g->stereo || g->rds.on) {
        if (++g->pilot_step == g->pilot_steps)
            g->pilot_step = 0;
        const double pilot = g->wave[g->pilot_step].pilot;
        if (g->stereo) {
            x = 0.5 * (aud[0] + aud[1]) + 0.5 * (aud[0] - aud[1]) * g->wave[g->pilot_step].stereo;
            sub = lv->pilot_dev * pilot;
        }
        if (g->rds.on)
            sub += lv->rds_dev * rds_next(&g->rds, g->rate_hz) * g->wave[g->pilot_step].rds;
    }
    double d = lv->scale * lv->audio * x;
    if (g->fade != lv->fade) {
        g->fade += (lv->fade - g->fade) / (FADE_S * g->rate);
        if (fabs(lv->fade - g->fade) < 1e-4)
            g->fade = lv->fade;
    }
    d *= g->fade;
    if (d > limit) {
        d = limit;
        g->clipped++;
    } else if (d < -limit) {
        d = -limit;
        g->clipped++;
    }
    d += sub;
    g->peak[2] = fmaxf(g->peak[2], fabsf((float)d));
    double dw = (PLL_SYS_HZ * 65536.0) / (g->base + d);

    int64_t w;
    if (g->order == 0) {
        w = llrint(dw);
    } else {
        double di = floor(dw);
        int64_t x = llrint((dw - di) * 4294967296.0);
        if (x > 0xFFFFFFFFLL)
            x = 0xFFFFFFFFLL;
        g->s += (uint64_t)x;
        int64_t out = (int64_t)(g->s >> 32);
        g->s &= 0xFFFFFFFFu;
        if (g->order >= 2) {
            g->e1 += g->s;
            int64_t c2 = (int64_t)(g->e1 >> 32);
            g->e1 &= 0xFFFFFFFFu;
            out += c2 - g->c2;
            g->c2 = c2;
        }
        if (g->order >= 3) {
            g->e2 += g->e1;
            int64_t c3 = (int64_t)(g->e2 >> 32);
            g->e2 &= 0xFFFFFFFFu;
            out += c3 - 2 * g->c3a + g->c3b;
            g->c3b = g->c3a;
            g->c3a = c3;
        }
        w = (int64_t)di + out;
    }
    *word = (uint32_t)w;
    g->k++;
    return g->starved ? GEN_UNDERRUN : GEN_OK;
}

static void clk_open(void)
{
    glob_t found;
    if (glob(RP1_REGISTERS, 0, NULL, &found))
        die("no RP1 chip found. Is this a Raspberry Pi 5?");
    int fd = open(found.gl_pathv[0], O_RDWR | O_SYNC);
    if (fd < 0)
        die("can't open %s: %s", found.gl_pathv[0], strerror(errno));
    globfree(&found);
    void *m = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, CLOCKS_OFFSET);
    if (m == MAP_FAILED)
        die("can't map RP1 clock registers: %s", strerror(errno));
    close(fd);
    g_clk = m;
}

static void go_realtime(int core)
{
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(core, &set);
    if (sched_setaffinity(0, sizeof set, &set))
        printf("[warn] couldn't pin to core %d: %s\n", core, strerror(errno));

    int fd = open(RT_THROTTLE, O_RDWR);
    if (fd >= 0) {
        ssize_t n = read(fd, g_throttle_orig, sizeof g_throttle_orig - 1);
        if (n > 0 && pwrite(fd, "-1", 2, 0) == 2) {
            g_throttle_orig[n] = 0;
            g_throttle_saved = 1;
        }
        close(fd);
    }
    if (!g_throttle_saved)
        printf("[warn] couldn't disable realtime throttling (expect dropouts)\n");

    struct sched_param sp = { .sched_priority = 80 };
    if (sched_setscheduler(0, SCHED_FIFO, &sp))
        printf("[warn] couldn't set realtime priority: %s\n", strerror(errno));
    if (mlockall(MCL_CURRENT | MCL_FUTURE))
        printf("[warn] couldn't lock memory: %s\n", strerror(errno));
}

static inline uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void transmit(struct gen *g, const struct opts *o)
{
    volatile uint32_t *clk = g_clk;
    uint32_t rate = (uint32_t)o->rate;
    uint64_t step = 1000000000ull / rate, step_rem = 1000000000ull % rate, rem = 0;
    uint64_t missed = 0, worst = 0, worst_at = 0, underruns = 0, ticks = 0;

    uint32_t word = (uint32_t)llrint((PLL_SYS_HZ * 65536.0) / g->base);
    uint32_t cur_int = word >> 16;
    clk[CLK_GP0_DIV_INT] = cur_int;
    clk[CLK_GP0_DIV_FRAC] = word << 16;
    if (!o->no_carrier) {
        clk[CLK_GP0_CTRL] = (clk[CLK_GP0_CTRL] & ~AUXSRC_MASK) | AUXSRC_PLL_SYS | CLK_CTRL_ENABLE;
        clk[GPCLK_OE_CTRL] |= GP0_OE;
    }
    usleep(50000);

    uint64_t deadline = now_ns() + 100000000ull;
    while (!g_stop) {
        int st = gen_next(g, &word);
        if (st == GEN_DONE)
            break;
        if (st == GEN_UNDERRUN)
            underruns++;

        uint64_t now;
        do
            now = now_ns();
        while (now < deadline);
        uint64_t late = now - deadline;
        if (late > worst) {
            worst = late;
            worst_at = ticks;
        }
        if (late > step)
            missed++;

        if ((word >> 16) != cur_int) {
            cur_int = word >> 16;
            clk[CLK_GP0_DIV_INT] = cur_int;
        }
        clk[CLK_GP0_DIV_FRAC] = word << 16;

        ticks++;
        deadline += step;
        rem += step_rem;
        if (rem >= rate) {
            rem -= rate;
            deadline++;
        }
    }
    carrier_off();
    restore_throttle();

    if (g_stop)
        printf("Interrupted.\n");
    printf("Done. %.1f s sent. missed deadlines: %llu/%llu (%.3f%%), worst lateness: %.1f us "
           "at %.1f s (budget %.1f us/sample)\n", ticks / (double)rate,
           (unsigned long long)missed, (unsigned long long)ticks,
           100.0 * missed / (ticks ? ticks : 1), worst / 1000.0,
           worst_at / (double)rate, step / 1000.0);
    if (underruns)
        printf("[warn] input ran dry %llu times, %.2f s of silence in total\n",
               (unsigned long long)g->gaps, underruns / (double)rate);
}

static void transmit_dma(struct gen *g, const struct opts *o)
{
    static uint32_t block[DMA_BLOCK];
    double scaled = PLL_SYS_HZ * 65536.0;
    uint32_t idle = (uint32_t)llrint(scaled / g->base), underruns = 0;
    struct rp1fm_config cfg = {
        .cycles = RP1FM_CLOCK_HZ / g->rate_hz,
        .div_int = idle >> 16,
        .idle_frac = idle << 16,
        .carrier = !o->no_carrier,
    };
    uint64_t sent = 0, silent = 0;

    int fd = open("/dev/rp1fm", O_WRONLY);
    if (fd < 0)
        die("can't open /dev/rp1fm: %s. Is the rp1fm module loaded?", strerror(errno));
    if (ioctl(fd, RP1FM_CONFIGURE, &cfg))
        die("rp1fm refused the settings: %s", strerror(errno));

    int state = GEN_OK;
    while (!g_stop && state != GEN_DONE) {
        size_t n = 0;
        while (!g_stop && n < DMA_BLOCK && (state = gen_next(g, &block[n])) != GEN_DONE) {
            if (state == GEN_UNDERRUN) {
                if (!g->live) {
                    usleep(1000);
                    continue;
                }
                silent++;
            }
            block[n++] <<= 16;
        }
        while (n < DMA_BLOCK)
            block[n++] = cfg.idle_frac;
        for (size_t done = 0; done < sizeof block && !g_stop;) {
            ssize_t w = write(fd, (char *)block + done, sizeof block - done);
            if (w < 0 && errno != EINTR)
                die("write to /dev/rp1fm failed: %s", strerror(errno));
            done += w > 0 ? (size_t)w : 0;
        }
        sent += DMA_BLOCK;
    }
    ioctl(fd, RP1FM_UNDERRUNS, &underruns);
    if (!g_stop)
        usleep(200000);
    close(fd);

    if (g_stop)
        printf("Interrupted.\n");
    printf("Done. %.1f s sent by DMA, %u late blocks\n", sent / g->rate, underruns);
    if (silent)
        printf("[warn] input ran dry %llu times, %.2f s of silence in total\n",
               (unsigned long long)g->gaps, silent / g->rate);
}

static void dump_words(struct gen *g, const char *path)
{
    FILE *f = fopen(path, "wb");
    if (!f)
        die("can't write %s: %s", path, strerror(errno));
    uint32_t word, n = 0;
    uint64_t t0 = now_ns();
    while (!g_stop) {
        int st = gen_next(g, &word);
        if (st == GEN_DONE)
            break;
        if (st == GEN_UNDERRUN && !g->live) {
            usleep(200);
            continue;
        }
        if (g->live)
            while (!g_stop && (double)(now_ns() - t0) * 1e-9 < n / g->rate)
                usleep(1000);
        fwrite(&word, 4, 1, f);
        n++;
    }
    if (fclose(f))
        die("write to %s failed: %s", path, strerror(errno));
    printf("Wrote %u divider words to %s\n", n, path);
}

static int number_in(const char *text, double low, double high, double *out)
{
    char *end;
    double v = strtod(text ? text : "", &end);
    if (!text || end == text || *end || !(v >= low && v <= high))
        return 0;
    *out = v;
    return 1;
}

static int whole_in(const char *text, int low, int high, int *out)
{
    double v;
    if (!number_in(text, low, high, &v) || v != floor(v))
        return 0;
    *out = (int)v;
    return 1;
}

static int hex_in(const char *text, unsigned low, unsigned high, unsigned *out)
{
    char *end;
    unsigned long v = strtoul(text ? text : "", &end, 16);
    if (!text || end == text || *end || v < low || v > high)
        return 0;
    *out = (unsigned)v;
    return 1;
}

static int set_frequencies(struct rds_info *info, const char *text)
{
    int n = 0;
    uint8_t af[AF_MAX];
    while (*text) {
        char *end;
        long code = lrint((strtod(text, &end) - 87.5) * 10);
        if (end == text || code < 1 || code > 204 || n == AF_MAX || (*end && *end != ','))
            return 0;
        af[n++] = (uint8_t)code;
        text = *end ? end + 1 : end;
    }
    memcpy(info->af, af, (size_t)n);
    info->af_count = n;
    return 1;
}

static int set_live(struct opts *o, const char *name, const char *value)
{
    struct rds_info *info = &o->info;
    const struct { const char *name; int *flag; } flags[] = {
        { "tp", &info->tp }, { "ta", &info->ta }, { "speech", &info->speech },
        { "ct", &info->ct }, { "mute", &o->mute },
    };
    for (size_t i = 0; i < sizeof flags / sizeof *flags; i++)
        if (!strcmp(name, flags[i].name))
            return whole_in(value ? value : "1", 0, 1, flags[i].flag);
    if (!strcmp(name, "ps")) {
        rds_text(info->name, sizeof info->name, value);
        return 1;
    }
    if (!strcmp(name, "ptyn")) {
        rds_text(info->type_name, sizeof info->type_name, value);
        info->type_named = *value != 0;
        return 1;
    }
    if (!strcmp(name, "ps-scroll")) {
        info->scroll = !strcmp(value, "smooth") ? SCROLL_SMOOTH : !strcmp(value, "words") ? SCROLL_WORDS : SCROLL_OFF;
        return info->scroll || !strcmp(value, "off");
    }
    if (!strcmp(name, "af"))
        return set_frequencies(info, value);
    if (!strcmp(name, "ps-hold"))
        return whole_in(value, 1, 100, &info->hold);
    if (!strcmp(name, "pty"))
        return whole_in(value, 0, 31, &info->pty);
    if (!strcmp(name, "pi"))
        return hex_in(value, 1, 0xFFFF, &info->pi);
    if (!strcmp(name, "ecc"))
        return hex_in(value, 0, 0xFF, &info->ecc);
    if (!strcmp(name, "dev"))
        return number_in(value, 0.1, 200, &o->dev_khz);
    if (!strcmp(name, "pilot"))
        return number_in(value, 5, 12, &o->pilot_pct);
    if (!strcmp(name, "rds-dev"))
        return number_in(value, 0.1, 20, &o->rds_khz);
    if (!strcmp(name, "live-gain"))
        return number_in(value, -60, 12, &o->live_gain_db);
    return 0;
}

static void read_control(struct opts *o)
{
    char line[256];
    FILE *f = fopen(o->control, "r");
    if (!f)
        return;
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *value = strchr(line, ' ');
        if (value)
            *value++ = 0;
        if (*line && !set_live(o, line, value ? value : ""))
            printf("[warn] ignored \"%s\" in %s\n", line, o->control);
    }
    fclose(f);
}

struct watcher {
    struct gen *g;
    struct opts o;
};

static double decibels(float peak)
{
    return fmax(-90, 20 * log10(fmax(1e-9, peak)));
}

static void write_meters(struct gen *g, const char *path)
{
    char temp[512];
    snprintf(temp, sizeof temp, "%s.new", path);
    FILE *f = fopen(temp, "w");
    if (!f)
        return;
    fprintf(f, "{\"left\": %.1f, \"right\": %.1f, \"deviation\": %.1f, \"buffer\": %.2f, \"starved\": %s}\n",
            decibels(atomic_exchange(&g->meters.left, 0)), decibels(atomic_exchange(&g->meters.right, 0)),
            atomic_exchange(&g->meters.dev, 0) / 1e3, atomic_load(&g->meters.buffer),
            atomic_load(&g->meters.starved) ? "true" : "false");
    if (!fclose(f))
        rename(temp, path);
}

static void check_text(struct rds *r, const char *path, unsigned char last[64])
{
    unsigned char now[64];
    char line[3][256];
    if (atomic_load(&r->next_ready) || !read_text_file(path, line))
        return;
    int segs = rds_radiotext(now, line[0]);
    if (!memcmp(now, last, sizeof now))
        return;
    memcpy(last, now, sizeof now);
    memcpy(r->next.rt, now, sizeof now);
    r->next.segs = segs;
    rds_tags(r->next.tag, line[0], line[1], line[2]);
    atomic_store(&r->next_ready, 1);
}

static void *watch_thread(void *arg)
{
    struct watcher *w = arg;
    struct gen *g = w->g;
    struct opts *o = &w->o;
    const double max_dev = o->dev_khz;
    unsigned char last[64];
    struct timespec seen = { 0 };
    struct stat st;
    memcpy(last, g->rds.rt, sizeof last);
    while (!g_stop) {
        usleep(100000);
        if (o->rds)
            rds_set_offset(&g->rds);
        if (o->rds && o->rt_file)
            check_text(&g->rds, o->rt_file, last);
        if (o->meters)
            write_meters(g, o->meters);
        if (!o->control || stat(o->control, &st) ||
            (st.st_mtim.tv_sec == seen.tv_sec && st.st_mtim.tv_nsec == seen.tv_nsec) ||
            atomic_load(&g->next_lv_ready) || atomic_load(&g->rds.next_info_ready))
            continue;
        seen = st.st_mtim;
        read_control(o);
        o->dev_khz = fmin(o->dev_khz, max_dev);
        g->next_lv = levels_from(g, o);
        atomic_store(&g->next_lv_ready, 1);
        if (o->rds) {
            g->rds.next_info = o->info;
            atomic_store(&g->rds.next_info_ready, 1);
        }
    }
    return NULL;
}

static void usage(int) __attribute__((noreturn));
static void usage(int code)
{
    fputs(
"usage: rp1tx <file.wav | -> [options]\n"
"  FM transmit a 16-bit PCM WAV (or WAV on stdin) on GPIO4 of a Raspberry Pi 5.\n"
"  --freq MHZ        carrier, default 97.3\n"
"  --dev KHZ         peak deviation, default 75\n"
"  --stereo          stereo multiplex (19 kHz pilot, 38 kHz subcarrier, 15 kHz audio)\n"
"  --rate HZ         divider update rate, default 88200, or 456000 with --stereo or RDS\n"
"  --ps NAME         RDS station name, up to 8 characters\n"
"  --rt TEXT         RDS RadioText, up to 64 characters\n"
"  --rt-file FILE    RadioText from the first line of FILE, updated when it changes;\n"
"                    lines 2 and 3 can give artist and title for RadioText+\n"
"  --ps-scroll MODE  also scroll the RadioText through the station name, for radios\n"
"                    that only show the name: smooth (marquee) or words\n"
"  --ps-hold N       times to send each scroll step; raise it if the radio ignores\n"
"                    or garbles them (default 3 for smooth, 4 for words)\n"
"  --pty N           RDS programme type 0-31 (European list: 10 pop, 11 rock), default 0\n"
"  --ct              send the clock over RDS every minute (needs the Pi's clock right)\n"
"  --ptyn NAME       RDS name for the programme type, up to 8 characters\n"
"  --pi HEX          RDS programme code, default 1234\n"
"  --ecc HEX         RDS extended country code, such as E1\n"
"  --af LIST         other frequencies carrying the station, such as 98.4,101.2\n"
"  --tp              station carries traffic announcements\n"
"  --ta              traffic announcement on air now\n"
"  --speech          mark the programme as speech, not music\n"
"  --rds-dev KHZ     RDS peak deviation, default 3, at most 10% of --dev\n"
"  --pilot PERCENT   stereo pilot level, default 10\n"
"  --order 0-3       MASH noise shaping order; default 3 at >= 88200 Hz, else 1\n"
"  --preemph US      pre-emphasis time constant: 50 (default, Europe), 75 (US), 0 = off\n"
"  --gain DB         extra gain; peaks past full deviation are clipped. A file is\n"
"                    first normalised to its peak, a stream is taken as it comes\n"
"  --resample MODE   sinc (default) or linear (matches the Python reference)\n"
"  --control FILE    settings to change on air, one \"name value\" per line, read again\n"
"                    when the file changes: dev pilot rds-dev live-gain mute ps\n"
"                    ps-scroll ps-hold pty ptyn pi ecc af tp ta speech ct\n"
"  --meters FILE     write the audio level and deviation to FILE ten times a second\n"
"  --dma             let the rp1fm kernel module time the updates, see kernel/\n"
"  --core N          CPU core to spin on without --dma, default 3\n"
"  --no-carrier      run the full timing loop but leave the clock output off\n"
"\nfor testing, without hardware or root:\n"
"  --dump FILE       write the divider words to FILE\n"
"  --live            pace a dumped stream in real time, gaps included\n"
"  --dump-time SECS  start the RDS clock at this Unix time\n", code ? stderr : stdout);
    exit(code);
}

static void parse_opts(struct opts *o, int argc, char **argv)
{
    static const struct option longopts[] = {
        { "freq", 1, 0, 'f' }, { "rate", 1, 0, 'r' }, { "order", 1, 0, 'o' },
        { "preemph", 1, 0, 'p' }, { "gain", 1, 0, 'g' }, { "resample", 1, 0, 's' },
        { "core", 1, 0, 'c' }, { "no-carrier", 0, 0, 'n' }, { "dump", 1, 0, 'D' },
        { "stereo", 0, 0, 'S' }, { "rt", 1, 0, 'T' }, { "rt-file", 1, 0, 'F' },
        { "live", 0, 0, 'L' }, { "dma", 0, 0, 'M' }, { "dump-time", 1, 0, 'E' },
        { "control", 1, 0, 'C' }, { "meters", 1, 0, 'V' }, { "help", 0, 0, 'h' },
        { "dev", 1, 0, 1 }, { "pilot", 1, 0, 1 }, { "rds-dev", 1, 0, 1 },
        { "ps", 1, 0, 2 }, { "ps-scroll", 1, 0, 1 }, { "ps-hold", 1, 0, 1 },
        { "pty", 1, 0, 1 }, { "ptyn", 1, 0, 1 }, { "pi", 1, 0, 1 }, { "ecc", 1, 0, 1 },
        { "af", 1, 0, 1 }, { "tp", 0, 0, 1 }, { "ta", 0, 0, 1 }, { "speech", 0, 0, 1 },
        { "ct", 0, 0, 1 }, { 0 } };
    int c, at = 0;
    while ((c = getopt_long(argc, argv, "h", longopts, &at)) != -1) {
        switch (c) {
        case 'f': o->freq_mhz = atof(optarg); break;
        case 'r': o->rate = atoi(optarg); break;
        case 'o': o->order = atoi(optarg); break;
        case 'p': o->preemph_us = atof(optarg); break;
        case 'g': o->gain_db = atof(optarg); break;
        case 's':
            if (!strcmp(optarg, "linear")) o->linear = 1;
            else if (strcmp(optarg, "sinc")) usage(2);
            break;
        case 'c': o->core = atoi(optarg); break;
        case 'n': o->no_carrier = 1; break;
        case 'D': o->dump = optarg; break;
        case 'S': o->stereo = 1; break;
        case 'T': o->rt = optarg; break;
        case 'F': o->rt_file = optarg; break;
        case 'L': o->live = 1; break;
        case 'M': o->dma = 1; break;
        case 'E': o->dump_time = atoll(optarg); break;
        case 'C': o->control = optarg; break;
        case 'V': o->meters = optarg; break;
        case 1:
        case 2:
            o->rds |= c == 2;
            if (!set_live(o, longopts[at].name, optarg))
                die("--%s can't be \"%s\"", longopts[at].name, optarg ? optarg : "");
            break;
        case 'h': usage(0);
        default: usage(2);
        }
    }
    if (optind + 1 != argc)
        usage(2);
    o->path = argv[optind];
    o->rds |= o->rt || o->rt_file;
    int mpx = o->stereo || o->rds;
    if (!o->rate)
        o->rate = o->dma ? DMA_RATE : mpx ? MPX_RATE : 88200;
    if (o->order < 0)
        o->order = o->rate >= 88200 ? 3 : 1;
    if (mpx && o->rate < 152000)
        die("--stereo and RDS need --rate of at least 152000");
    if (o->rds && o->rds_khz > 0.1 * o->dev_khz)
        die("--rds-dev must be at most 10%% of --dev");
    if (o->order > 3 || o->rate < 8000 || o->rate > 1000000 || o->dev_khz <= 0 ||
        (o->freq_mhz * 1e3 - o->dev_khz) * 1e3 < FREQ_MIN_HZ ||
        (o->freq_mhz * 1e3 + o->dev_khz) * 1e3 > FREQ_MAX_HZ ||
        o->core < 0 || o->core >= CPU_SETSIZE)
        die("option out of range (freq is %g-%g MHz, order 0-3)", FREQ_MIN_HZ / 1e6, FREQ_MAX_HZ / 1e6);
    if (o->dma) {
        double scaled = PLL_SYS_HZ * 65536.0, base = o->freq_mhz * 1e6, dev = o->dev_khz * 1e3;
        if (RP1FM_CLOCK_HZ % o->rate || RP1FM_CLOCK_HZ / o->rate > 511)
            die("--dma needs a --rate that divides 50 MHz, such as 500000 or 400000");
        if ((int)(scaled / (base - dev) + 8) >> 16 != (int)(scaled / (base + dev) - 8) >> 16)
            die("--dma can't transmit this close to %g MHz", o->freq_mhz);
    }
    if (!o->dump && geteuid() != 0)
        die("Run with sudo.");
}

int main(int argc, char **argv)
{
    struct opts o = { .freq_mhz = 97.3, .dev_khz = 75, .preemph_us = 50,
                      .order = -1, .core = 3, .rds_khz = 3, .pilot_pct = 10,
                      .info = { .pi = 0x1234, .name = "PIWAVE  " } };
    parse_opts(&o, argc, argv);
    const double max_dev = o.dev_khz;
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (o.control)
        read_control(&o);
    o.dev_khz = fmin(o.dev_khz, max_dev);
    install_handlers();

    static struct input in;
    wav_open(&in, o.path);
    in.nch = o.stereo ? 2 : 1;
    preemph_init(&in, o.preemph_us);

    static struct gen g;
    g = (struct gen){ .in = &in, .rate = o.rate, .in_rate = in.rate, .base = o.freq_mhz * 1e6,
                     .order = o.order, .linear = o.linear, .stereo = o.stereo,
                     .rate_hz = (uint32_t)o.rate, .n_out = UINT64_MAX, .scale = 0.95 };
    if (o.rds)
        rds_init(&g.rds, &o);
    if (o.stereo || o.rds)
        wave_init(&g);
    if (in.data_start >= 0) {
        double peak;
        uint64_t frames;
        prescan(&in, &peak, &frames);
        g.scale = 0.95 / fmax(1e-9, peak);
        g.n_out = (uint64_t)llrint((double)(frames * (uint64_t)o.rate) / (double)in.rate);
        if (g.n_out < 1)
            g.n_out = 1;
        printf("audio: %s, %.1f s, %d Hz, %d ch, peak %.1f dBFS%s\n", o.path,
               frames / (double)in.rate, in.rate, in.channels, 20 * log10(fmax(1e-9, peak)),
               in.pe_on ? " after pre-emphasis" : "");
    } else {
        printf("audio: stream, %d Hz, %d ch\n", in.rate, in.channels);
    }
    g.live = in.data_start < 0 && (o.live || !o.dump);
    g.buffer = fmin(LIVE_BUFFER_S * in.rate, RING_SIZE / 2);
    in.limit = g.live ? (size_t)fmin(LIVE_LIMIT_S * in.rate + READ_CHUNK, RING_SIZE) : RING_SIZE;
    g.lv = levels_from(&g, &o);
    g.fade = g.lv.fade;

    printf("carrier %g MHz, dev %g kHz, %s | MASH order %d @ %d Hz | pre-emphasis %g us\n",
           o.freq_mhz, o.dev_khz, o.stereo ? "stereo" : "mono", o.order, o.rate, o.preemph_us);

    if (o.rds)
        printf("RDS: PI %04X, station name \"%.8s\", dev %g kHz\n",
               o.info.pi, (const char *)g.rds.ps, o.rds_khz);

    in.ring = calloc(RING_SIZE * in.nch, sizeof *in.ring);
    if (!in.ring)
        die("out of memory");
    if (!o.linear)
        sinc_init(o.stereo || o.rds ? fmin(1.0, MPX_LOWPASS_HZ / (in.rate / 2.0)) : 1.0);

    if (!o.dump && !o.dma)
        clk_open();
    pthread_t th;
    if (pthread_create(&th, NULL, reader_thread, &in))
        die("can't start reader thread");
    static struct watcher watcher;
    if (o.rds || o.control || o.meters) {
        watcher = (struct watcher){ &g, o };
        watcher.o.dev_khz = max_dev;
        if (pthread_create(&th, NULL, watch_thread, &watcher))
            die("can't start watcher thread");
    }
    while (!g_stop && !atomic_load(&in.eof) &&
           atomic_load(&in.widx) < (size_t)(g.live ? g.buffer : in.rate))
        usleep(1000);

    if (o.dump) {
        dump_words(&g, o.dump);
    } else if (o.dma) {
        transmit_dma(&g, &o);
    } else {
        go_realtime(o.core);
        if (o.no_carrier)
            printf("--no-carrier: timing run only, clock output stays off\n");
        transmit(&g, &o);
        printf("Clock disabled.\n");
    }
    if (g.clipped)
        printf("[info] %llu samples clipped at full deviation\n", (unsigned long long)g.clipped);
    return g_stop ? 130 : 0;
}
