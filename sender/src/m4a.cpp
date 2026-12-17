/*
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
*/
#include "m4a.h"

#include "ALACBitUtilities.h"
#include "ALACDecoder.h"

#include <cerrno>
#include <cstring>
#include <new>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

constexpr uint64_t MAX_INDEX = 256u << 20;      /* bytes; it holds the cover art too */
constexpr uint32_t MIN_FRAME = 64, MAX_FRAME = 16384;    /* samples; 4096 is usual */

[[noreturn]] void bad(const std::string &why) { throw std::runtime_error(why); }

/* Part of the file's index. Reading outside it throws. */
struct span {
    const uint8_t *p = nullptr;
    size_t n = 0;

    uint64_t be(size_t at, size_t bytes) const
    {
        if (at > n || bytes > n - at) bad("damaged index");
        uint64_t v = 0;
        for (size_t i = 0; i < bytes; i++) v = v << 8 | p[at + i];
        return v;
    }
    span from(size_t at) const
    {
        if (at > n) bad("damaged index");
        return {p + at, n - at};
    }
    bool is(size_t at, const char *name) const { return n >= at + 4 && memcmp(p + at, name, 4) == 0; }
};

/* Takes the first box off `rest`. False when nothing is left. */
bool next_box(span &rest, std::string &name, span &body)
{
    if (rest.n < 8) return false;
    uint64_t len = rest.be(0, 4);
    size_t head = 8;
    if (len == 1) {
        len = rest.be(8, 8);
        head = 16;
    } else if (len == 0) {
        len = rest.n;
    }
    if (len < head || len > rest.n) bad("damaged index");
    name.assign((const char *)rest.p + 4, 4);
    body = {rest.p + head, (size_t)len - head};
    rest = rest.from((size_t)len);
    return true;
}

bool find_box(span in, const char *name, span &body)
{
    std::string n;
    while (next_box(in, n, body))
        if (n == name) return true;
    return false;
}

span need_box(span in, const char *name)
{
    span b;
    if (!find_box(in, name, b)) bad(std::string("no '") + name + "' in the index");
    return b;
}

/* Apple Lossless stores the centre first. For each channel count: which of
 * its channels comes at each place in speaker mask order, and the mask. */
struct order {
    uint32_t mask;
    uint8_t  from[8];
};
const order ORDERS[9] = {
    {0, {}},
    {0x4, {0}},
    {0x3, {0, 1}},
    {0x7, {1, 2, 0}},
    {0x107, {1, 2, 0, 3}},
    {0x37, {1, 2, 0, 3, 4}},
    {0x3F, {1, 2, 0, 5, 3, 4}},
    {0x13F, {1, 2, 0, 6, 3, 4, 5}},
    {0xFF, {3, 4, 0, 7, 5, 6, 1, 2}},
};

struct packet {
    uint64_t pos;
    uint32_t len;
};

/* Where each packet is: runs of chunks with the same number of packets
 * (stsc), where the chunks start (stco, co64), and packet sizes (stsz). */
std::vector<packet> packets(span stbl)
{
    const span stsz = need_box(stbl, "stsz"), stsc = need_box(stbl, "stsc");
    span off;
    size_t wide = 4;
    if (!find_box(stbl, "stco", off)) {
        off = need_box(stbl, "co64");
        wide = 8;
    }
    const uint64_t same = stsz.be(4, 4), count = stsz.be(8, 4);
    const uint64_t chunks = off.be(4, 4), runs = stsc.be(4, 4);
    if (count == 0) bad("no audio data");
    /* A fixed size needs no table, so nothing else bounds the count. */
    if (same != 0 && count > MAX_INDEX / sizeof(packet)) bad("damaged index");
    if (same == 0) stsz.be(12 + (size_t)(count - 1) * 4, 4);

    std::vector<packet> v;
    v.reserve((size_t)count);
    for (uint64_t r = 0; r < runs; r++) {
        const size_t at = 8 + (size_t)r * 12;
        const uint64_t first = stsc.be(at, 4), each = stsc.be(at + 4, 4);
        const uint64_t last = r + 1 < runs ? stsc.be(at + 12, 4) : chunks + 1;
        if (first < 1 || last < first || last > chunks + 1) bad("damaged index");
        for (uint64_t c = first; c < last; c++) {
            uint64_t pos = off.be(8 + (size_t)(c - 1) * wide, wide);
            for (uint64_t i = 0; i < each; i++) {
                if (v.size() == count) return v;
                const auto len = (uint32_t)(same ? same : stsz.be(12 + v.size() * 4, 4));
                v.push_back({pos, len});
                pos += len;
            }
        }
    }
    if (v.size() != count) bad("damaged index");
    return v;
}

/* All samples, by the file's own count. */
uint64_t duration(span stts)
{
    uint64_t sum = 0;
    const uint64_t n = stts.be(4, 4);
    for (uint64_t i = 0; i < n; i++)
        sum += stts.be(8 + (size_t)i * 8, 4) * stts.be(12 + (size_t)i * 8, 4);
    return sum;
}

}  // namespace

struct m4a {
    FILE *fp = nullptr;
    uint64_t fp_pos = UINT64_MAX;       /* unknown */
    std::vector<packet> index;
    size_t at = 0;
    uint64_t left = 0;                  /* frames; UINT64_MAX if the file does not say */
    ALACDecoder dec;
    int channels = 0, bits = 0;
    uint32_t max_len = 0;               /* a longer packet cannot be right */
    size_t pad = 0;
    std::vector<uint8_t> in, raw, out;

    void open(audio_info &info);
    long next();
    uint64_t damaged = 0;

private:
    uint32_t decode(uint32_t len);
    void read_at(uint64_t pos, void *to, size_t n)
    {
        errno = 0;
        if (pos != fp_pos && fseeko(fp, (off_t)pos, SEEK_SET) != 0) bad("read error");
        fp_pos = UINT64_MAX;
        if (fread(to, 1, n, fp) != n)
            bad(std::string("read error: ") + (errno ? strerror(errno) : "cut off"));
        fp_pos = pos + n;
    }
    std::vector<uint8_t> read_index(uint64_t size);
    void use_track(span mdia, span entry, audio_info &info);
};

std::vector<uint8_t> m4a::read_index(uint64_t size)
{
    for (uint64_t pos = 0; pos + 8 <= size;) {
        uint8_t h[16] = {};
        read_at(pos, h, size - pos < 16 ? 8 : 16);
        const span s{h, sizeof(h)};
        uint64_t len = s.be(0, 4), head = 8;
        if (len == 1) {
            len = s.be(8, 8);
            head = 16;
        } else if (len == 0) {
            len = size - pos;
        }
        if (len < head || len > size - pos) break;
        if (s.is(4, "moov")) {
            if (len - head > MAX_INDEX) bad("the index is too large");
            std::vector<uint8_t> v((size_t)(len - head));
            read_at(pos + head, v.data(), v.size());
            return v;
        }
        pos += len;
    }
    bad("no index; the file may be cut off");
}

void m4a::use_track(span mdia, span entry, audio_info &info)
{
    /* 8 bytes common to all entries, then 20 more for version 0, which is
     * the one used for Apple Lossless. Its settings are in a box inside. */
    if (entry.be(8, 2) != 0) bad("unknown kind of sound description");
    const span conf = need_box(entry.from(28), "alac").from(4);
    if (conf.n < sizeof(ALACSpecificConfig)) bad("damaged Apple Lossless settings");
    const auto frame = (uint32_t)conf.be(0, 4);
    bits = (int)conf.be(5, 1);
    channels = (int)conf.be(9, 1);
    const uint64_t rate = conf.be(20, 4);
    if (bits == 32) bad("Apple Lossless files of more than 24 bits are not supported");
    if ((bits != 16 && bits != 20 && bits != 24) || channels < 1 || channels > 8
        || frame < MIN_FRAME || frame > MAX_FRAME || rate < 1 || rate > 1000000)
        bad("unusable Apple Lossless settings");

    std::vector<uint8_t> cookie(conf.p, conf.p + sizeof(ALACSpecificConfig));
    if (dec.Init(cookie.data(), (uint32_t)cookie.size()) != 0) bad("unusable Apple Lossless settings");

    const span stbl = need_box(need_box(mdia, "minf"), "stbl");
    index = packets(stbl);
    const span mdhd = need_box(mdia, "mdhd");
    const uint64_t scale = mdhd.be(mdhd.be(0, 1) == 1 ? 20 : 12, 4);
    const uint64_t frames = scale == rate ? duration(need_box(stbl, "stts")) : 0;
    left = frames ? frames : UINT64_MAX;

    /* Uncompressed packets are the longest. The decoder looks for the end of
     * a packet only now and then; the padding is more than it can use up in
     * between, at under 16 bytes per sample. */
    max_len = frame * (uint32_t)channels * 4 + 1024;
    pad = (size_t)frame * (size_t)channels * 16 + 4096;
    raw.resize((size_t)frame * (size_t)channels * 4);
    out.resize((size_t)frame * (size_t)channels * 3);

    info.rate_hz = (int)rate;
    info.channels = channels;
    info.bits = bits;
    info.mask = ORDERS[channels].mask;
    info.frames = frames;
}

void m4a::open(audio_info &info)
{
    if (fseeko(fp, 0, SEEK_END) != 0) bad("read error");
    const std::vector<uint8_t> moov = read_index((uint64_t)ftello(fp));
    span rest{moov.data(), moov.size()}, body;
    std::string name, other;
    while (next_box(rest, name, body)) {
        span mdia, hdlr;
        if (name != "trak" || !find_box(body, "mdia", mdia) || !find_box(mdia, "hdlr", hdlr)
            || !hdlr.is(8, "soun"))
            continue;       /* cover art, chapters */
        span list = need_box(need_box(need_box(mdia, "minf"), "stbl"), "stsd").from(8), entry;
        std::string codec;
        if (!next_box(list, codec, entry)) bad("damaged index");
        if (codec == "alac") {
            use_track(mdia, entry, info);
            return;
        }
        other = codec;
    }
    if (other == "mp4a") bad("AAC is not supported, only Apple Lossless");
    if (other == "drms" || other == "enca") bad("the file is copy-protected");
    bad(other.empty() ? "no sound in this file" : "only Apple Lossless is supported in M4A files");
}

/* Decode the packet in `in` to `raw`. Returns its frames, 0 if it is damaged:
 * then its samples may be loud noise, so it must end exactly where it should. */
uint32_t m4a::decode(uint32_t len)
{
    constexpr uint8_t TAG_END = 7;
    BitBuffer b;
    BitBufferInit(&b, in.data(), len);
    uint32_t n = 0;
    if (dec.Decode(&b, raw.data(), dec.mConfig.frameLength, (uint32_t)channels, &n) != 0
        || n > dec.mConfig.frameLength || b.cur >= b.end || BitBufferReadSmall(&b, 3) != TAG_END)
        return 0;
    BitBufferByteAlign(&b, 0);
    return b.cur == b.end ? n : 0;
}

long m4a::next()
{
    if (at == index.size() || left == 0) return 0;
    const packet p = index[at++];
    uint32_t n = 0;
    if (p.len > 0 && p.len <= max_len) {
        in.assign(p.len + pad, 0);
        read_at(p.pos, in.data(), p.len);
        n = decode(p.len);
    }
    if (n == 0) {           /* silence keeps the rest in its place */
        damaged++;
        n = dec.mConfig.frameLength;
        std::fill(raw.begin(), raw.end(), (uint8_t)0);
    }
    if (n > left) n = (uint32_t)left;
    if (left != UINT64_MAX) left -= n;

    const uint8_t *from = ORDERS[channels].from;
    const size_t wide = bits == 16 ? 2 : 3, row = (size_t)channels * wide;
    uint8_t *o = out.data();
    for (uint32_t i = 0; i < n; i++)
        for (int c = 0; c < channels; c++, o += 3) {
            const uint8_t *s = raw.data() + i * row + from[c] * wide;
            o[0] = s[wide - 1];
            o[1] = s[wide - 2];
            o[2] = wide == 3 ? s[0] : 0;
        }
    return (long)n;
}

/* Nothing may be thrown into audio_file.c, which is C. */

struct m4a *m4a_open(FILE *fp, struct audio_info *info, char *err, size_t err_len)
{
    m4a *m = nullptr;
    try {
        m = new m4a;
        m->fp = fp;
        m->open(*info);
        return m;
    } catch (const std::exception &e) {
        snprintf(err, err_len, "%s", e.what());
    }
    delete m;
    return nullptr;
}

long m4a_next(struct m4a *m, const uint8_t **l24)
{
    try {
        const long n = m->next();
        *l24 = m->out.data();
        return n;
    } catch (const std::exception &) {
        return -1;
    }
}

uint64_t m4a_damaged(const struct m4a *m) { return m->damaged; }

void m4a_close(struct m4a *m) { delete m; }
