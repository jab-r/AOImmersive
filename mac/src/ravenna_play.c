/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* ravenna-play for the Mac: hands sound files to the ravenna-tx of a room,
 * which sends them bit for bit in place of what programs play to the room
 * (sender/src/play_queue.hpp). It is called, and speaks, as the ravenna-play
 * of Linux does (sender/linux/ravenna_play.c), so the web player runs either:
 *
 *   ravenna-play --device SOCKET [--start SECONDS] FILE...
 *   ravenna-play --device SOCKET [--start SECONDS] --queue
 *   ravenna-play --info FILE...
 *
 * SOCKET is the --play-socket of the room's ravenna-tx. Ending this program
 * stops its files at once, and the room has what programs play again. */

#include "audio_file.h"

#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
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

static int tell(int fd, const char *line)
{
    char b[4200];
    const int n = snprintf(b, sizeof(b), "%s\n", line);
    return n > 0 && (size_t)n < sizeof(b) && write(fd, b, (size_t)n) == n ? 0 : -1;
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
        fprintf(stderr, "usage: ravenna-play --device SOCKET [--start SECONDS] FILE...\n"
                        "       ravenna-play --device SOCKET [--start SECONDS] --queue\n"
                        "       ravenna-play --info FILE...\n");
        return 2;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    setvbuf(stdout, NULL, _IOLBF, 0);

    struct sockaddr_un to;
    memset(&to, 0, sizeof(to));
    to.sun_family = AF_UNIX;
    const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (strlen(device) >= sizeof(to.sun_path) || fd < 0
        || (strcpy(to.sun_path, device), connect(fd, (const struct sockaddr *)&to, sizeof(to))) != 0) {
        fprintf(stderr, "ravenna-play: the room's sender does not take files at the moment: is it running?\n");
        return 1;
    }
    char line[4200];
    snprintf(line, sizeof(line), "start %.3f", start_s);
    if (tell(fd, line) != 0) return 1;

    char in[8192];
    size_t have = 0;
    int next = a;
    while (!g_stop) {
        struct pollfd p = { fd, POLLIN, 0 };
        if (poll(&p, 1, 200) <= 0) continue;
        const ssize_t n = read(fd, in + have, sizeof(in) - have - 1);
        if (n <= 0) {
            fprintf(stderr, "ravenna-play: the room's sender is gone, or another player has the room\n");
            return 1;
        }
        have += (size_t)n;
        in[have] = '\0';
        for (char *end; (end = strchr(in, '\n')) != NULL; ) {
            *end = '\0';
            if (strcmp(in, "next") == 0) {
                const char *name = "";
                if (queue) {
                    printf("next\n");
                    name = fgets(line, sizeof(line), stdin) ? line : "";
                    line[strcspn(line, "\n")] = '\0';
                } else if (next < argc) {
                    name = argv[next++];
                }
                /* The sender is another program, and may be somewhere else. */
                char *full = name[0] ? realpath(name, NULL) : NULL;
                const int r = tell(fd, full ? full : name);
                free(full);
                if (r != 0) return 1;
            } else if (strncmp(in, "error ", 6) == 0) {
                fprintf(stderr, "ravenna-play: %s\n", in + 6);
                return 1;
            } else if (strcmp(in, "end") == 0) {
                printf("end\n");
                return 0;
            } else {
                printf("%s\n", in);      /* file, at */
            }
            have -= (size_t)(end + 1 - in);
            memmove(in, end + 1, have + 1);
        }
        if (have >= sizeof(in) - 1) have = 0;
    }
    close(fd);
    return 0;
}
