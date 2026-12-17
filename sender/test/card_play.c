/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* card-play: a stereo file to a sound card, as a player of DSD does it; aplay
 * stops at 768 kHz.
 *
 *   card-play PCM FORMAT RATE FILE      a .wav's 44 bytes of header are left out */

#include <alsa/asoundlib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv)
{
    static char buf[1 << 18];
    snd_pcm_t *pcm;
    if (argc != 5) return 2;
    const snd_pcm_format_t format = snd_pcm_format_value(argv[2]);
    FILE *f = fopen(argv[4], "rb");
    if (!f) { perror(argv[4]); return 2; }
    if (strstr(argv[4], ".wav")) fseek(f, 44, SEEK_SET);
    int err = snd_pcm_open(&pcm, argv[1], SND_PCM_STREAM_PLAYBACK, 0);
    if (err >= 0)
        err = snd_pcm_set_params(pcm, format, SND_PCM_ACCESS_RW_INTERLEAVED, 2,
                                 (unsigned)atoi(argv[3]), 0, 200000);
    if (err < 0) {
        fprintf(stderr, "card-play: %s, %s at %s Hz: %s\n", argv[1], argv[2], argv[3], snd_strerror(err));
        return 1;
    }
    const size_t row = (size_t)snd_pcm_format_physical_width(format) / 4;
    int cuts = 0;
    for (size_t n; (n = fread(buf, row, sizeof(buf) / row, f)) > 0;)
        for (size_t at = 0; at < n;) {
            const snd_pcm_sframes_t w = snd_pcm_writei(pcm, buf + at * row, n - at);
            if (w > 0) at += (size_t)w;
            else if (snd_pcm_recover(pcm, (int)w, 1) < 0) return 1;
            else cuts++;
        }
    snd_pcm_drain(pcm);
    snd_pcm_close(pcm);
    if (cuts) fprintf(stderr, "card-play: %d underruns\n", cuts);
    return cuts != 0;
}
