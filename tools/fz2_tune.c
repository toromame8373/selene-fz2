/* fz2-tune -- tune the GV-MVP/FZ2 (CFW resident in RAM) to a UHF channel.
 *
 * usage: fz2-tune <channel 13..62>
 * exit:  0 locked, 1 tune/transport failure, 2 usage,
 *        3 CFW not resident (caller may install it into RAM and retry)
 *
 * The tuning sequence itself is the measured one (FE power poke, Sony
 * SMT-MJ111 init, frequency word, lock poll); what is hardened here is
 * everything around it: the hook is checked read-only before any frame
 * is sent, transient transport failures retry with backoff, the whole
 * sequence retries once on no-lock, lock must hold for two consecutive
 * polls, SIGINT/SIGTERM abort promptly, and STOP + close run on every
 * exit path after START.  Nothing is written to non-volatile storage.
 */
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <time.h>
#include <errno.h>
#include "chipio.h"
#include "frq1.h"

#define HOOK_ADDR   0x000EA6FCu
#define STAGING     0x000C4620u
#define TUNE_TRIES  2        /* whole-sequence attempts */
#define CALL_TRIES  3        /* per-frame transport retries */
#define LOCK_POLLS  25       /* 25 x 200 ms = 5 s per attempt */
#define LOCK_HOLD   2        /* consecutive locked polls required */

static struct chipio io;
static uint32_t seq;
static volatile sig_atomic_t quit;

static void on_quit(int sig) { (void)sig; quit = 1; }

static void nap_ms(unsigned ms)
{
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR && !quit)
        ;
}

/* One FRQ1 frame.  Returns 0 on status OK, 1 on a firmware FAIL status,
 * -1 on transport failure/silence after retries.  Every command used
 * here (START/STOP/PEEK/POKE/I2CXFER register writes) is idempotent,
 * so resending after a transport error is safe. */
static int call(uint32_t cmd, uint32_t a0, uint32_t a1,
                const uint8_t *d, size_t n, uint8_t r[64])
{
    int t;
    for (t = 0; t < CALL_TRIES; t++) {
        uint8_t q[64];
        int32_t st;
        if (quit)
            return -1;
        seq++;
        frq1_build(q, seq, cmd, a0, a1, d, n);
        if (chipio_dispatch(&io, STAGING, q, r) != 0) {
            fprintf(stderr, "%s: %s (try %d)\n",
                    frq1_command_name(cmd), io.err, t + 1);
            nap_ms(100u * (unsigned)(t + 1));
            continue;
        }
        if (frq1_reply_check(r, seq, cmd)) {
            fprintf(stderr, "%s silent (try %d)\n",
                    frq1_command_name(cmd), t + 1);
            nap_ms(100u * (unsigned)(t + 1));
            continue;
        }
        st = frq1_get32s(r, FRQ1_FR_STATUS);
        if (st != 1) {
            fprintf(stderr, "%s status %s\n",
                    frq1_command_name(cmd), frq1_status_name(st));
            return 1;
        }
        return 0;
    }
    return -1;
}

static int i2c(const uint8_t *w, unsigned wn, uint8_t *r, unsigned rn)
{
    uint8_t rep[64];
    int rc = call(FRQ1_CMD_I2CXFER, FRQ1_I2CX_ARG(0x18, wn, rn), 0, w, wn, rep);
    if (rc == 0 && rn)
        memcpy(r, rep + FRQ1_FR_DATA, rn);
    return rc;
}
static int dw(uint8_t reg, uint8_t v) { uint8_t w[2] = {reg, v}; return i2c(w, 2, NULL, 0); }
static int dr(uint8_t reg, uint8_t *v) { return i2c(&reg, 1, v, 1); }
static int dmod(uint8_t reg, uint8_t clear, uint8_t set)
{
    uint8_t v;
    int rc = dr(reg, &v);
    if (rc) return rc;
    return dw(reg, (uint8_t)((v & ~clear) | set));
}
static int tw(uint8_t reg, uint8_t v) { uint8_t w[4] = {0xfe, 0xc0, reg, v}; return i2c(w, 4, NULL, 0); }

static int peek(uint32_t a, uint32_t *out)
{
    uint8_t r[64];
    int rc = call(FRQ1_CMD_PEEK, a, 1, NULL, 0, r);
    if (rc == 0)
        *out = frq1_get32(r, FRQ1_FR_DATA + 8);
    return rc;
}

/* Read-only CFW presence check: the hook must hold our jump stub.
 * 1 = resident, 0 = not resident, -1 = could not read. */
static int cfw_resident(void)
{
    uint8_t b[8];
    int t;
    for (t = 0; t < CALL_TRIES; t++) {
        if (chipio_read(&io, HOOK_ADDR, b, 8u) == 0)
            return (b[0] == 0x9b && (b[1] & 0x0f) == 12u &&
                    b[4] == 0x97 && b[5] == 0x0c &&
                    b[6] == 0x9f && b[7] == 0xa0) ? 1 : 0;
        nap_ms(100u * (unsigned)(t + 1));
    }
    fprintf(stderr, "hook read: %s\n", io.err);
    return -1;
}

static void best_effort_stop(void)
{
    uint8_t r[64];
    int t;
    for (t = 0; t < CALL_TRIES; t++) {
        seq++;
        uint8_t q[64];
        frq1_build(q, seq, FRQ1_CMD_STOP, 0, 0, NULL, 0);
        if (chipio_dispatch(&io, STAGING, q, r) == 0 &&
            !frq1_reply_check(r, seq, FRQ1_CMD_STOP) &&
            frq1_get32s(r, FRQ1_FR_STATUS) == 1)
            return;
        nap_ms(100u * (unsigned)(t + 1));
    }
    fprintf(stderr, "STOP not confirmed\n");
}

/* One full tuning attempt.  0 = locked. */
static int tune_once(int ch)
{
    uint8_t r[64], v;
    static const struct { uint32_t a, orv; } pw[] = {
        {0x00f10018, 0x03ff0000}, {0x00f10014, 0x02f40000}};
    static const uint8_t mods[][3] = {
        {0x11,7,6},{0x12,7,4},{0x13,7,3},{0x14,0,0x40},{0x16,3,0},
        {0x30,8,0},{0x31,2,0},{0x34,0x20,0},{0x1c,0x40,0}};
    static const uint8_t mods2[][3] = {{0x1e,0x14,0},{0x1f,0x50,0},{0x75,0,8}};
    static const uint8_t rst[3] = {0xfe, 0xc0, 0xff};
    unsigned khz, n;
    int i, held = 0, bad_polls = 0;

    best_effort_stop();          /* clear any previous stream state */
    if (call(FRQ1_CMD_START, 0, 0, NULL, 0, r))
        return 1;
    for (i = 0; i < 2; i++) {
        uint32_t old, now;
        uint8_t d[4];
        if (peek(pw[i].a, &old))
            return 1;
        frq1_put32(d, 0, old | pw[i].orv);
        if (call(FRQ1_CMD_POKE, pw[i].a, 0, d, 4, r))
            return 1;
        if (peek(pw[i].a, &now))
            return 1;
        fprintf(stderr, "fe_power %08x %08x -> %08x\n", pw[i].a, old, now);
        if ((now & pw[i].orv) != pw[i].orv) {
            fprintf(stderr, "fe_power bits did not stick at %08x\n", pw[i].a);
            return 1;
        }
    }
    nap_ms(500);
    if (dr(0x03, &v))
        return 1;
    fprintf(stderr, "reg03 %02x\n", v);
    if (i2c(rst, 3, NULL, 0))
        return 1;
    nap_ms(50);
    for (i = 0; i < (int)(sizeof(mods) / 3); i++)
        if (dmod(mods[i][0], mods[i][1], mods[i][2]))
            return 1;
    if (tw(0x02, 0x02) || tw(0x01, 0x01))
        return 1;
    for (i = 0; i < 3; i++)
        if (dmod(mods2[i][0], mods2[i][1], mods2[i][2]))
            return 1;
    khz = 473143u + 6000u * (unsigned)(ch - 13);
    n = ((khz * 64u + 500u) / 1000u) & 0xffffu;
    fprintf(stderr, "ch%d %ukHz freqword %04x\n", ch, khz, n);
    if (tw(0x0d, (uint8_t)n) || tw(0x0e, (uint8_t)(n >> 8)) ||
        tw(0x0f, 1) || dw(0x01, 0x40))
        return 1;

    for (i = 0; i < LOCK_POLLS && !quit; i++) {
        uint8_t s, q, t;
        int locked;
        nap_ms(200);
        if (dr(0x80, &s) || dr(0xb0, &q) || dr(0x96, &t)) {
            if (++bad_polls >= 3) {
                fprintf(stderr, "lock poll: bus failing\n");
                return 1;
            }
            held = 0;
            continue;
        }
        bad_polls = 0;
        locked = (s & 0x28) == 0 && (q & 0xf) >= 8 && (t & 0xe0) != 0;
        fprintf(stderr, "lock %d %02x %02x %02x%s\n", i, s, q, t,
                locked ? " LOCKED" : "");
        held = locked ? held + 1 : 0;
        if (held >= LOCK_HOLD)
            return 0;
    }
    fprintf(stderr, quit ? "interrupted\n" : "no lock\n");
    return 1;
}

int main(int argc, char **argv)
{
    char *end = NULL;
    long ch;
    int resident, attempt, rc = 1;
    struct sigaction sa;

    if (argc != 2) {
        fprintf(stderr, "usage: fz2-tune <channel 13..62>\n");
        return 2;
    }
    errno = 0;
    ch = strtol(argv[1], &end, 10);
    if (errno || end == argv[1] || *end != '\0' || ch < 13 || ch > 62) {
        fprintf(stderr, "bad channel: %s\n", argv[1]);
        return 2;
    }

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_quit;
    sigemptyset(&sa.sa_mask);
    (void)sigaction(SIGINT, &sa, NULL);
    (void)sigaction(SIGTERM, &sa, NULL);

    if (chipio_open(&io, 0x04bb, 0x0541) != 0) {
        fprintf(stderr, "open: %s\n", io.err);
        return 1;
    }

    resident = cfw_resident();
    if (resident == 0) {
        fprintf(stderr, "CFW not resident (hook has no jump stub)\n");
        chipio_close(&io);
        return 3;
    }
    if (resident < 0) {
        chipio_close(&io);
        return 1;
    }

    for (attempt = 1; attempt <= TUNE_TRIES && !quit; attempt++) {
        if (attempt > 1) {
            fprintf(stderr, "tune retry %d/%d\n", attempt, TUNE_TRIES);
            nap_ms(300);
        }
        rc = tune_once((int)ch);
        if (rc == 0)
            break;
    }

    if (rc != 0)
        best_effort_stop();      /* leave no half-started stream behind */
    chipio_close(&io);
    return quit ? 1 : rc;
}
