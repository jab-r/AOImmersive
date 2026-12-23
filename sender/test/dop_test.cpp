/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
/* dop-test: what dop_look() takes for DSD, for PCM, and for neither. DoP must
 * stay DoP where its markers start again or zeros stand before it, as at
 * every change of track that a sound card hands on. */

#include "dop.hpp"

#include <cstdio>
#include <cstring>
#include <vector>

static int fails;

static void check(const char *what, bool ok)
{
    printf("  %s: %s\n", what, ok ? "ok" : "FAIL");
    if (!ok) fails++;
}

constexpr int CH = 2;

/* `frames` of DoP in both channels from frame `at`, the first marker `first`. */
static void dop(std::vector<uint8_t> &b, long at, long frames, uint8_t first)
{
    for (long i = 0; i < frames; i++)
        for (int c = 0; c < CH; c++) {
            uint8_t *s = b.data() + ((at + i) * CH + c) * 3;
            s[0] = i & 1 ? (uint8_t)~first : first;
            s[1] = (uint8_t)(i * 7 + c);
            s[2] = (uint8_t)(i * 13 + 1);
        }
}

static content look(const std::vector<uint8_t> &b) { return dop_look(b.data(), (long)(b.size() / (CH * 3)), CH); }

int main()
{
    std::vector<uint8_t> b(1024 * CH * 3);

    dop(b, 0, 1024, 0x05);
    check("DoP is DSD", look(b) == content::DSD);
    check("  but not from fewer frames than it takes", dop_look(b.data(), DOP_LOOK - 1, CH) == content::UNKNOWN);
    dop(b, 0, 1024, 0xFA);
    check("  whichever marker comes first", look(b) == content::DSD);

    std::fill(b.begin(), b.end(), 0);
    check("zeros do not tell", look(b) == content::UNKNOWN);

    dop(b, 700, 324, 0x05);
    check("DoP after zeros in one piece is DSD", look(b) == content::DSD);
    std::fill(b.begin(), b.end(), 0);
    dop(b, 0, 300, 0x05);
    check("  and before them", look(b) == content::DSD);
    std::fill(b.begin(), b.end(), 0);
    dop(b, 1020, 4, 0x05);
    check("  a few samples of it after zeros do not tell yet", look(b) == content::UNKNOWN);

    /* One track ends on 0x05 and the next begins with 0x05. */
    dop(b, 0, 501, 0x05);
    dop(b, 501, 523, 0x05);
    check("markers that start again at a change of track: still DSD", look(b) == content::DSD);
    dop(b, 0, 501, 0x05);
    std::fill(b.begin() + 501 * CH * 3, b.begin() + 508 * CH * 3, 0);
    dop(b, 508, 516, 0xFA);
    check("  also with a few zeros between", look(b) == content::DSD);

    /* One channel silent beside one with DSD. */
    dop(b, 0, 1024, 0x05);
    for (long i = 0; i < 1024; i++) memset(b.data() + (i * CH + 1) * 3, 0, 3);
    check("DSD beside a silent channel is DSD", look(b) == content::DSD);

    dop(b, 0, 1024, 0x05);
    b[(400 * CH) * 3] = 0x12;
    check("a sample with another byte on top: PCM", look(b) == content::PCM);

    /* A steady level has the same top byte in every sample. */
    for (long i = 0; i < 1024; i++)
        for (int c = 0; c < CH; c++) {
            uint8_t *s = b.data() + (i * CH + c) * 3;
            s[0] = 0x05;
            s[1] = (uint8_t)i;
            s[2] = 0x40;
        }
    check("0x05 on top of every sample, not in turn: PCM", look(b) == content::PCM);

    /* Quiet PCM: sign-extended small samples. */
    for (long i = 0; i < 1024; i++)
        for (int c = 0; c < CH; c++) {
            uint8_t *s = b.data() + (i * CH + c) * 3;
            const int v = (int)(i % 37) - 18;
            s[0] = v < 0 ? 0xFF : 0x00;
            s[1] = v < 0 ? 0xFF : 0x00;
            s[2] = (uint8_t)v;
        }
    check("quiet PCM is PCM", look(b) == content::PCM);

    printf(fails ? "dop-test: %d FAILED\n" : "dop-test: ALL PASS\n", fails);
    return fails != 0;
}
