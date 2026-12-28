/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* The watch that the announcing thread keeps on the receiver's loop: nothing
 * while the loop turns, one call when it has not for the limit. */

#include "discover.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static atomic_int calls;
static _Atomic double said_s;

static void stuck(double s)
{
    atomic_store(&said_s, s);
    atomic_fetch_add(&calls, 1);
}

static void nap_ms(long ms)
{
    const struct timespec t = { ms / 1000, (ms % 1000) * 1000000L };
    nanosleep(&t, NULL);
}

static int failed;

static void check(const char *what, int ok)
{
    printf("  %-66s %s\n", what, ok ? "ok" : "FAIL");
    if (!ok) failed = 1;
}

int main(void)
{
    struct endpoint me = { .name = "watch-test" };
    if (announce_start(&me) != 0) {
        /* A machine without a network to say it on cannot run the thread. */
        printf("watch-test: no socket to announce with; SKIPPED\n");
        return 0;
    }
    announce_watch(1.0, stuck);

    for (int i = 0; i < 25; i++) {      /* 2.5 s of a loop that turns */
        announce_alive();
        nap_ms(100);
    }
    check("a loop that turns is left alone", atomic_load(&calls) == 0);

    nap_ms(1600);                       /* and now it does not */
    const double s = atomic_load(&said_s);
    check("a loop that has stopped is noticed after the limit", atomic_load(&calls) == 1);
    check("and the time said is the limit, not more than a nap over", s >= 1.0 && s < 1.3);

    announce_alive();
    nap_ms(500);
    check("once it turns again nothing more is said", atomic_load(&calls) == 1);

    announce_watch(0.0, NULL);
    nap_ms(1500);
    check("unwatched, a stopped loop is nobody's business", atomic_load(&calls) == 1);

    announce_stop();

    /* The messages that set the delay of a room's receivers, and the
     * speakers of one of them. */
    const struct endpoint desk = { .card = "desk", .id = "00aa11bb22cc33dd", .channels = 4 };
    const struct endpoint nowhere = { .id = "00aa11bb22cc33dd", .channels = 4 };
    struct set_msg m;
#define SET(text, me) set_get(SET_WORD text, strlen(SET_WORD text), me, &m)
    check("a delay set for the room is taken",
          SET("{\"card\":\"desk\",\"link_offset_ms\":500}", &desk) && m.link_offset_ms == 500.0 && !m.has_speakers);
    check("whichever comes first", SET("{\"link_offset_ms\":62.5,\"card\":\"desk\"}", &desk) && m.link_offset_ms == 62.5);
    check("with spaces as some write it",
          SET("{\"card\": \"desk\", \"link_offset_ms\": 300}", &desk) && m.link_offset_ms == 300.0);
    check("one for another room is not", !SET("{\"card\":\"desk2\",\"link_offset_ms\":500}", &desk)
                                         && !SET("{\"card\":\"des\",\"link_offset_ms\":500}", &desk));
    check("nor by a receiver that is in no room", !SET("{\"card\":\"\",\"link_offset_ms\":500}", &nowhere));
    check("nor one out of range", !SET("{\"card\":\"desk\",\"link_offset_ms\":5000}", &desk)
                                  && !SET("{\"card\":\"desk\",\"link_offset_ms\":0}", &desk)
                                  && !SET("{\"card\":\"desk\",\"link_offset_ms\":\"x\"}", &desk));
    check("nor a line of another kind",
          !set_get("aoimmersive-endpoint-1 {\"card\":\"desk\",\"link_offset_ms\":500}", 62, &desk, &m));
    check("speakers set for this receiver are taken",
          SET("{\"to\":\"00aa11bb22cc33dd\",\"speakers\":\"L,R,-,Ltf\"}", &desk) && m.has_speakers
              && strcmp(m.speakers, "L,R,-,Ltf") == 0 && m.link_offset_ms == 0.0);
    check("also by one that is in no room yet", SET("{\"to\":\"00aa11bb22cc33dd\",\"speakers\":\"L\"}", &nowhere));
    check("and a delay with them", SET("{\"to\":\"00aa11bb22cc33dd\",\"speakers\":\"-,-\",\"link_offset_ms\":40}", &desk)
                                   && m.has_speakers && m.link_offset_ms == 40.0);
    check("those for another receiver are not", !SET("{\"to\":\"00aa11bb22cc33de\",\"speakers\":\"L,R\"}", &desk)
                                                && !SET("{\"to\":\"00aa11bb22cc33de\",\"card\":\"desk\",\"link_offset_ms\":40}", &desk));
    check("nor speakers for a whole room", !SET("{\"card\":\"desk\",\"speakers\":\"L,R\"}", &desk));
    check("nor more of them than the DAC has channels", !SET("{\"to\":\"00aa11bb22cc33dd\",\"speakers\":\"L,R,C,LFE,Ls\"}", &desk));
    check("nor one twice, in capitals or not", !SET("{\"to\":\"00aa11bb22cc33dd\",\"speakers\":\"L,R,l\"}", &desk));
    check("nor names that are none", !SET("{\"to\":\"00aa11bb22cc33dd\",\"speakers\":\"L,,R\"}", &desk)
                                     && !SET("{\"to\":\"00aa11bb22cc33dd\",\"speakers\":\"L;rm\"}", &desk)
                                     && !SET("{\"to\":\"00aa11bb22cc33dd\",\"speakers\":\"Leftfront\"}", &desk)
                                     && !SET("{\"to\":\"00aa11bb22cc33dd\",\"speakers\":7}", &desk));
#define TO "{\"to\":\"00aa11bb22cc33dd\","
    check("a receiver in no room is given one, with its speakers and a name",
          SET(TO "\"room\":\"theatre\",\"speakers\":\"L,R\",\"label\":\"front left & right\"}", &nowhere) && m.has_room
              && strcmp(m.room, "theatre") == 0 && m.has_speakers && m.has_label && strcmp(m.label, "front left & right") == 0
              && m.one_dac == -1 && !m.identify);
    check("or taken out of its room, and its speakers with it",
          SET(TO "\"room\":\"\",\"speakers\":\"\"}", &desk) && m.has_room && !m.room[0] && m.has_speakers && !m.speakers[0]);
    check("a room's name must be one that a sender can have",
          !SET(TO "\"room\":\"my room\"}", &desk) && !SET(TO "\"room\":\"9lives\"}", &desk)
              && !SET(TO "\"room\":\"averyveryverylongname\"}", &desk) && !SET(TO "\"room\":3}", &desk));
    check("how it keeps step is said as true or false",
          SET(TO "\"one_dac\":true}", &desk) && m.one_dac == 1 && SET(TO "\"one_dac\": false}", &desk) && m.one_dac == 0
              && !SET(TO "\"one_dac\":1}", &desk));
    check("and whether its DAC takes DoP likewise",
          SET(TO "\"dop\":true}", &desk) && m.dop == 1 && m.one_dac == -1 && SET(TO "\"dop\":false}", &desk) && m.dop == 0
              && !SET(TO "\"dop\":\"yes\"}", &desk) && SET(TO "\"one_dac\":true}", &desk) && m.dop == -1
              && SET(TO "\"dop\":null}", &desk) && m.dop == -2);
    check("asked to sound", SET(TO "\"identify\":true}", &desk) && m.identify && !SET(TO "\"identify\":false}", &desk));
    check("none of that for a whole room",
          !SET("{\"card\":\"desk\",\"room\":\"x\"}", &desk) && !SET("{\"card\":\"desk\",\"identify\":true}", &desk)
              && SET("{\"card\":\"desk\",\"link_offset_ms\":40,\"label\":\"x\"}", &desk) && !m.has_label);
    check("nor a name with what a line of the file cannot hold", !SET(TO "\"label\":\"a\\nb\"}", &desk));
    char one[20], two[20], again[20];
    endpoint_id(one, "hw:CARD=A");
    endpoint_id(two, "hw:CARD=B");
    endpoint_id(again, "hw:CARD=A");
    check("a receiver's id is the same each time, and another's for another DAC",
          strlen(one) == 16 && strcmp(one, again) == 0 && strcmp(one, two) != 0);
    char line[DISCOVER_MAX + 1];
    struct endpoint e = { .name = "n", .card = "desk", .link_offset_ms = 500.0, .settable = 1, .id = "00aa11bb22cc33dd",
                          .channels = 8, .sync = "resample", .label = "front", .given = 1 };
    endpoint_put(line, &e);
    check("a receiver says which one it is, its DAC's channels and how it keeps step",
          strstr(line, "\"id\":\"00aa11bb22cc33dd\"") && strstr(line, "\"channels\":8") && strstr(line, "\"sync\":\"resample\"")
              && strstr(line, "\"label\":\"front\"") && strstr(line, "\"given\":true"));
    check("and nothing of native DSD unless it takes it", strstr(line, "native_dsd") == NULL);
    check("and nothing of DSD while it plays", strstr(line, "\"dsd\"") == NULL);
    snprintf(e.dsd, sizeof(e.dsd), "silent");
    endpoint_put(line, &e);
    check("a receiver says that it is silent for DSD", strstr(line, "\"dsd\":\"silent\"") != NULL);
    check("one that listens to nobody cannot know whether it is alone", announce_others() == -1);
    e.dsd[0] = 0;
    snprintf(e.dop_by, sizeof(e.dop_by), "kernel");
    e.dop = 1;
    endpoint_put(line, &e);
    check("and it says why it gives its DAC DoP", strstr(line, "\"dop\":true") && strstr(line, "\"dop_by\":\"kernel\""));
    e.dop = 0;
    e.dop_by[0] = 0;
    e.native_dsd = 1;
    endpoint_put(line, &e);
    check("a receiver says that it takes native DSD", strstr(line, "\"native_dsd\":true") != NULL);
    struct endpoint got;
    check("  which a sender reads, with its id and its room",
          endpoint_get(line, strlen(line), &got) && got.native_dsd && strcmp(got.id, e.id) == 0
              && strcmp(got.card, "desk") == 0 && got.sender[0] == 0);
    e.native_dsd = 0;
    snprintf(e.sender, sizeof(e.sender), "host:5104");
    endpoint_put(line, &e);
    check("  and that another does not, and whom it asks",
          endpoint_get(line, strlen(line), &got) && !got.native_dsd && strcmp(got.sender, "host:5104") == 0);
    check("  and nothing from what is no such line",
          !endpoint_get("aoimmersive-set-1 {\"id\":\"x\"}", 26, &got) && !endpoint_get(line, 10, &got)
              && !endpoint_get(ENDPOINT_WORD " {\"card\":\"desk\"}", strlen(ENDPOINT_WORD) + 16, &got));
    e.sender[0] = 0;
    check("a receiver says its delay and that it can be set", strstr(line, "\"link_offset_ms\":500,\"settable\":true") != NULL);
    e.link_offset_ms = 0.0;
    endpoint_put(line, &e);
    check("and says nothing of it while it is not known", strstr(line, "link_offset_ms") == NULL);
    check("nor of how it is doing", strstr(line, "underruns") == NULL && strstr(line, "late_ms") == NULL);
    e.has_health = 1;
    e.health = (struct endpoint_health){ .underruns = 3, .restarts = 1, .mended_ms = 40, .late_us = -1 };
    endpoint_put(line, &e);
    check("a receiver says how often its DAC ran out and what it bridged",
          strstr(line, "\"underruns\":3,\"restarts\":1,\"mended_ms\":40") && !strstr(line, "late_ms") && !strstr(line, "err_us"));
    e.health = (struct endpoint_health){ .late_us = 212345, .has_err = 1, .err_us = -42, .jitter_us = 7, .trim_ppb = -3210,
                                         .locked = 1 };
    endpoint_put(line, &e);
    check("and how late packets come, how far its DAC is off and by what it is corrected",
          strstr(line, "\"late_ms\":212.3") && strstr(line, "\"err_us\":-42,\"jitter_us\":7,\"trim_ppm\":-3.21,\"locked\":true")
              && line[strlen(line) - 1] == '}');
    memset(e.groups, '1', sizeof(e.groups) - 1);
    memset(e.speakers, 'L', sizeof(e.speakers) - 1);
    memset(e.name, 'n', sizeof(e.name) - 1);
    memset(e.dac, 'd', sizeof(e.dac) - 1);
    memset(e.sender, 's', sizeof(e.sender) - 1);
    {
        /* What a sender says of its streams. */
        struct format_msg f = { .card = "desk", .channels = 2, .serial = 7, .kind = KIND_DOP, .rate_hz = 176400,
                                .from_known = 1, .from_ts = 4000000000u }, g;
        f.group.s_addr = htonl(0xEF45040Au);
        char said[DISCOVER_MAX + 1];
        size_t n = format_put(said, &f);
        check("a sender's line on its format is read back", format_get(said, n, &g) && g.kind == KIND_DOP
              && g.serial == 7 && g.rate_hz == 176400 && g.channels == 2 && g.group.s_addr == f.group.s_addr
              && g.from_known && g.from_ts == 4000000000u && strcmp(g.card, "desk") == 0 && g.dsd_bytes == 0);
        check("  as a line of text", strstr(said, "aoimmersive-format-1 {") == said && strstr(said, "\"kind\":\"dop\"")
              && strstr(said, "\"group\":\"239.69.4.10\""));
        f.kind = KIND_DSD;
        f.rate_hz = 352800;
        f.dsd_bytes = 1;
        f.from_known = 0;
        f.card[0] = 0;
        n = format_put(said, &f);
        check("  native DSD with its bytes, and no card", format_get(said, n, &g) && g.kind == KIND_DSD
              && g.dsd_bytes == 1 && !g.from_known && g.card[0] == 0);
        f.kind = KIND_NONE;
        f.rate_hz = 176400;
        f.dsd_bytes = 0;
        n = format_put(said, &f);
        check("  what the sender does not know itself is a line too, which says so", strstr(said, "\"kind\":\"unknown\"")
              && format_get(said, n, &g) && g.kind == KIND_NONE && g.rate_hz == 176400 && g.dsd_bytes == 0);
        const char *bad[] = { "aoimmersive-format-1 {\"serial\":1,\"kind\":\"mp3\",\"rate\":48000,\"group\":\"239.1.1.1\"}",
                              "aoimmersive-format-1 {\"serial\":1,\"kind\":\"pcm\",\"rate\":0,\"group\":\"239.1.1.1\"}",
                              "aoimmersive-format-1 {\"serial\":1,\"kind\":\"pcm\",\"rate\":48000}",
                              "aoimmersive-format-1 {\"serial\":1,\"kind\":\"dsd\",\"rate\":352800,\"group\":\"239.1.1.1\"}",
                              "aoimmersive-format-1 {\"serial\":1,\"kind\":\"pcm\",\"rate\":48000,\"group\":\"239.1.1.999\"}",
                              "aoimmersive-endpoint-1 {\"serial\":1,\"kind\":\"pcm\",\"rate\":48000,\"group\":\"239.1.1.1\"}" };
        int refused = 1;
        for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) refused &= !format_get(bad[i], strlen(bad[i]), &g);
        check("  and a line that cannot be is not taken", refused);
    }
    check("the longest line there can be is within what a message holds", endpoint_put(line, &e) <= DISCOVER_MAX
              && strstr(line, "\"locked\":true}"));

    printf("watch-test: %s\n", failed ? "FAIL" : "ALL PASS");
    return failed;
}
