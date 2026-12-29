/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* ravenna-play: plays sound files into a sound card, bit for bit and without
 * a gap between files of the same kind. It is what the web player
 * (docs/player.md) runs; ravenna-tx sends what arrives at the card.
 *
 *   ravenna-play --device PCM [--start SECONDS] FILE...
 *   ravenna-play --device PCM [--start SECONDS] --queue
 *   ravenna-play --info FILE...
 *
 * It says on stdout what it is doing, one line each:
 *
 *   next                                --queue: it waits for a line on stdin
 *   file N CHANNELS RATE BITS FRAMES    file N (from 0) begins
 *   at N SECONDS                        twice a second: what is heard now
 *   end                                 all of it has been played
 *
 * With --queue the files are not named beforehand: each time it has written
 * the last of a file to the card it says "next" and reads the name of the
 * following one from stdin, so that what follows can still change while a
 * file plays. An empty line, or the end of stdin, is the end.
 *
 * With --info it says of each file: CHANNELS RATE BITS FRAMES MASK, the last
 * being the speakers as in a WAV file, in hexadecimal and 0 if not known; or
 * "-" and why the file cannot be played.
 * SIGTERM and SIGINT stop it at once.
 *
 * The card sets the pace. RAVENNA_PLAY_PACE=1 has this program keep time
 * itself, for a test on a device that takes sound faster than it plays. */

#include "arriving.h"
#include "audio_file.h"

#include <alsa/asoundlib.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* What the card holds ahead: enough for a file server that hesitates, and
 * little enough that the next file can still be chosen late. */
#define BUFFER_US 500000u

static volatile sig_atomic_t g_stop;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
    arriving_give_up_all();     /* a file that still arrives is not waited for any more */
}

static uint64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static int info(int n, char **paths)
{
    int bad = 0;
    for (int i = 0; i < n; i++) {
        struct audio_info in;
        char err[160] = "";
        struct audio_file *f = audio_open(paths[i], &in, err, sizeof(err));
        if (f)
            printf("%d %d %d %llu %x %d\n", in.channels, in.rate_hz, in.bits, (unsigned long long)in.frames,
                   (unsigned)in.mask, in.dsd ? 1 : 0);
        else printf("- %s\n", err);
        bad |= !f;
        audio_close(f);
    }
    return bad;
}

/* The card, open for one kind of sound. */
struct card {
    snd_pcm_t *pcm;
    unsigned   gaps;          /* times the card ran out of sound */
    int        channels, rate_hz;
    int        wide;          /* 24 bits in 4 bytes, for a card that has no 3 */
};

static int card_open(struct card *c, const char *device, int channels, int rate_hz)
{
    int e = snd_pcm_open(&c->pcm, device, SND_PCM_STREAM_PLAYBACK, 0);
    if (e < 0) {
        fprintf(stderr, "ravenna-play: %s: %s\n", device, snd_strerror(e));
        c->pcm = NULL;
        return -1;
    }
    c->wide = 0;
    e = snd_pcm_set_params(c->pcm, SND_PCM_FORMAT_S24_3LE, SND_PCM_ACCESS_RW_INTERLEAVED, (unsigned)channels,
                           (unsigned)rate_hz, 0, BUFFER_US);
    if (e < 0) {
        c->wide = 1;
        e = snd_pcm_set_params(c->pcm, SND_PCM_FORMAT_S32_LE, SND_PCM_ACCESS_RW_INTERLEAVED, (unsigned)channels,
                               (unsigned)rate_hz, 0, BUFFER_US);
    }
    if (e < 0) {
        fprintf(stderr, "ravenna-play: %s does not take %d channels at %d Hz: %s\n", device, channels, rate_hz,
                snd_strerror(e));
        snd_pcm_close(c->pcm);
        c->pcm = NULL;
        return -1;
    }
    c->channels = channels;
    c->rate_hz = rate_hz;
    return 0;
}

static void card_close(struct card *c, int finish)
{
    if (!c->pcm) return;
    if (finish) snd_pcm_drain(c->pcm);
    else snd_pcm_drop(c->pcm);
    snd_pcm_close(c->pcm);
    c->pcm = NULL;
}

/* Frames that are written and not yet played. */
static long card_ahead(struct card *c)
{
    snd_pcm_sframes_t d = 0;
    return snd_pcm_delay(c->pcm, &d) == 0 && d > 0 ? (long)d : 0;
}

/* `frames` of big-endian L24. Returns 0, or -1 if the card is gone. */
static int card_write(struct card *c, const uint8_t *l24, long frames, uint8_t *work)
{
    const size_t n = (size_t)frames * (size_t)c->channels;
    const size_t row = (size_t)c->channels * (c->wide ? 4 : 3);
    uint8_t *o = work;
    for (size_t i = 0; i < n; i++, l24 += 3) {
        if (c->wide) *o++ = 0;
        *o++ = l24[2];
        *o++ = l24[1];
        *o++ = l24[0];
    }
    for (long at = 0; at < frames && !g_stop; ) {
        const snd_pcm_sframes_t w = snd_pcm_writei(c->pcm, work + (size_t)at * row, (snd_pcm_uframes_t)(frames - at));
        if (w > 0) {
            at += (long)w;
        } else if (w == -EINTR) {
            continue;
        } else if (snd_pcm_recover(c->pcm, (int)w, 1) < 0) {
            fprintf(stderr, "ravenna-play: the sound card stopped taking sound: %s\n", snd_strerror((int)w));
            return -1;
        } else if (w == -EPIPE) {
            c->gaps++;
        }
    }
    return 0;
}

/* The name of file `n`, or NULL if there is none. */
static const char *name_of(int n, int queue, char **names, int count)
{
    static char line[4096];
    if (!queue) return n < count ? names[n] : NULL;
    printf("next\n");
    if (!fgets(line, sizeof(line), stdin)) return NULL;
    line[strcspn(line, "\n")] = '\0';
    return line[0] ? line : NULL;
}

int main(int argc, char **argv)
{
    const char *device = NULL;
    double start_s = 0.0;
    int a = 1, queue = 0;
    if (argc > 2 && strcmp(argv[1], "--info") == 0) return info(argc - 2, argv + 2);
    for (; a < argc && argv[a][0] == '-' && argv[a][1] == '-'; a++) {
        if (strcmp(argv[a], "--queue") == 0) queue = 1;
        else if (a + 1 < argc && strcmp(argv[a], "--device") == 0) device = argv[++a];
        else if (a + 1 < argc && strcmp(argv[a], "--start") == 0) start_s = atof(argv[++a]);
        else break;
    }
    if (!device || start_s < 0.0 || (queue ? a != argc : a >= argc || (argv[a][0] == '-' && argv[a][1] == '-'))) {
        fprintf(stderr, "usage: ravenna-play --device PCM [--start SECONDS] FILE...\n"
                        "       ravenna-play --device PCM [--start SECONDS] --queue\n"
                        "       ravenna-play --info FILE...\n");
        return 2;
    }
    const int pace = getenv("RAVENNA_PLAY_PACE") != NULL;

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    setvbuf(stdout, NULL, _IOLBF, 0);

    struct card card = { 0 };
    uint8_t *in = NULL, *work = NULL;
    size_t cap = 0;
    int rc = 0;
    uint64_t said_ns = 0;

    for (int n = 0; !g_stop && rc == 0; n++) {
        struct audio_info fi;
        char err[160] = "";
        const char *name = name_of(n, queue, argv + a, argc - a);
        if (!name) break;
        struct audio_file *f = audio_open(name, &fi, err, sizeof(err));
        if (!f) {
            fprintf(stderr, "ravenna-play: %s: %s\n", name, err);
            rc = 1;
            break;
        }
        const long chunk = fi.rate_hz / 20;
        const size_t need = (size_t)chunk * (size_t)fi.channels * 4;
        if (need > cap) {
            free(in);
            free(work);
            in = malloc(need);
            work = malloc(need);
            cap = need;
        }
        uint64_t done = 0;        /* frames of this file that were written or left out */
        if (n == 0 && start_s > 0.0) {
            done = (uint64_t)(start_s * fi.rate_hz + 0.5);
            if (fi.frames && done > fi.frames) done = fi.frames;
            if (audio_skip(f, done) != 0) {
                fprintf(stderr, "ravenna-play: %s: cannot be read from there\n", name);
                rc = 1;
            }
        }
        /* Files of one kind follow each other without the card noticing. */
        if (rc == 0 && card.pcm && (card.channels != fi.channels || card.rate_hz != fi.rate_hz)) card_close(&card, 1);
        if (!in || !work || (rc == 0 && !card.pcm && card_open(&card, device, fi.channels, fi.rate_hz) != 0)) rc = 1;
        if (rc == 0)
            printf("file %d %d %d %d %llu\n", n, fi.channels, fi.rate_hz, fi.bits, (unsigned long long)fi.frames);

        const uint64_t begun_ns = now_ns(), begun_at = done;
        long got = 0;
        while (rc == 0 && !g_stop && (got = audio_read(f, in, chunk)) > 0) {
            if (card_write(&card, in, got, work) != 0) rc = 1;
            done += (uint64_t)got;
            if (pace) {
                const uint64_t due = begun_ns + (done - begun_at) * 1000000000ull / (uint64_t)fi.rate_hz;
                const uint64_t t = now_ns();
                if (due > t) {
                    const struct timespec w = { (time_t)((due - t) / 1000000000ull), (long)((due - t) % 1000000000ull) };
                    nanosleep(&w, NULL);
                }
            }
            const uint64_t t = now_ns();
            if (t - said_ns >= 500000000ull) {
                const long ahead = pace ? 0 : card_ahead(&card);
                const double s = (double)(done > (uint64_t)ahead ? done - (uint64_t)ahead : 0) / fi.rate_hz;
                printf("at %d %.2f\n", n, s);
                said_ns = t;
            }
        }
        if (got < 0 && rc == 0 && !g_stop) {
            fprintf(stderr, "ravenna-play: %s: read error\n", name);
            rc = 1;
        }
        if (audio_damaged(f))
            fprintf(stderr, "ravenna-play: %s: %llu damaged pieces were played as silence\n", name,
                    (unsigned long long)audio_damaged(f));
        audio_close(f);
    }
    card_close(&card, rc == 0 && !g_stop);
    if (card.gaps)
        fprintf(stderr, "ravenna-play: the files came too slowly %u times, each a gap in the sound\n", card.gaps);
    free(in);
    free(work);
    if (rc == 0 && !g_stop) printf("end\n");
    return rc;
}
