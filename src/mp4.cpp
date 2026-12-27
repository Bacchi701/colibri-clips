#include "mp4.h"
#include <string.h>

namespace {

constexpr uint32_t kScale = 90000;       // vídeo y película
constexpr uint32_t kAudioRate = 48000;
constexpr uint32_t kAacFrame = 1024;

struct Buf {
    std::vector<uint8_t> v;
    void u8(uint32_t x) { v.push_back((uint8_t)x); }
    void u16(uint32_t x) { u8(x >> 8); u8(x); }
    void u32(uint32_t x) { u16(x >> 16); u16(x); }
    void tag(const char* t) { v.insert(v.end(), t, t + 4); }
    void bytes(const uint8_t* p, size_t n) { v.insert(v.end(), p, p + n); }
    void zero(size_t n) { v.insert(v.end(), n, 0); }
    void set32(size_t at, uint32_t x) {
        for (int i = 0; i < 4; i++) v[at + i] = (uint8_t)(x >> (24 - 8 * i));
    }
};

// Caja MP4: el tamaño se rellena al cerrarse.
struct Box {
    Buf& b;
    size_t at;
    Box(Buf& buf, const char* type) : b(buf), at(buf.v.size()) { b.u32(0); b.tag(type); }
    Box(Buf& buf, const char* type, uint32_t version_flags) : Box(buf, type) { b.u32(version_flags); }
    ~Box() { b.set32(at, (uint32_t)(b.v.size() - at)); }
};

uint32_t ticks(int64_t t100ns) { return (uint32_t)(t100ns * 9 / 1000); }

void matrix(Buf& b) {
    static const uint32_t m[9] = {0x10000, 0, 0, 0, 0x10000, 0, 0, 0, 0x40000000};
    for (uint32_t x : m) b.u32(x);
}

void video_entry(Buf& b, const Clip& c, uint32_t w, uint32_t h) {
    Box e(b, "avc1");
    b.zero(6); b.u16(1); b.zero(16);
    b.u16(w); b.u16(h);
    b.u32(0x480000); b.u32(0x480000);
    b.u32(0); b.u16(1); b.zero(32); b.u16(24); b.u16(0xFFFF);
    {
        Box a(b, "avcC");
        b.u8(1); b.u8(c.sps[1]); b.u8(c.sps[2]); b.u8(c.sps[3]);
        b.u8(0xFF); b.u8(0xE1);
        b.u16((uint32_t)c.sps.size()); b.bytes(c.sps.data(), c.sps.size());
        b.u8(1);
        b.u16((uint32_t)c.pps.size()); b.bytes(c.pps.data(), c.pps.size());
        if (c.sps[1] >= 100) { b.u8(0xFD); b.u8(0xF8); b.u8(0xF8); b.u8(0); }  // 4:2:0, 8 bits
    }
    Box col(b, "colr");
    b.tag("nclx"); b.u16(1); b.u16(1); b.u16(1); b.u8(0);  // BT.709, rango limitado
}

void audio_entry(Buf& b) {
    Box e(b, "mp4a");
    b.zero(6); b.u16(1); b.zero(8);
    b.u16(2); b.u16(16); b.u32(0); b.u32(kAudioRate << 16);
    Box s(b, "esds", 0);
    static const uint8_t esds[] = {
        0x03, 25, 0, 0, 0,                                   // ES_Descriptor
        0x04, 17, 0x40, 0x15, 0, 0, 0, 0, 2, 0x71, 0, 0, 2, 0x71, 0,  // AAC, 160 kb/s
        0x05, 2, 0x11, 0x90,                                 // AAC-LC, 48 kHz, estéreo
        0x06, 1, 2};
    b.bytes(esds, sizeof esds);
}

void track(Buf& b, const Clip& c, bool audio, uint32_t w, uint32_t h, uint32_t base) {
    const std::vector<Packet>& pk = audio ? c.audio : c.video;
    uint32_t n = (uint32_t)pk.size();
    uint32_t total = audio ? n * kAacFrame : ticks(c.end - c.start);
    uint32_t play = audio ? (uint32_t)((uint64_t)total * kScale / kAudioRate) : total;
    uint32_t delay = ticks(pk[0].pts - c.start);

    Box trak(b, "trak");
    {
        Box x(b, "tkhd", 3);
        b.u32(0); b.u32(0); b.u32(audio ? 2 : 1); b.u32(0); b.u32(delay + play);
        b.zero(8); b.u16(0); b.u16(0); b.u16(audio ? 0x100 : 0); b.u16(0);
        matrix(b);
        b.u32(audio ? 0 : w << 16); b.u32(audio ? 0 : h << 16);
    }
    if (delay) {  // el audio empieza un poco después que el vídeo
        Box edts(b, "edts");
        Box x(b, "elst", 0);
        b.u32(2);
        b.u32(delay); b.u32(0xFFFFFFFF); b.u32(0x10000);
        b.u32(play); b.u32(0); b.u32(0x10000);
    }
    Box mdia(b, "mdia");
    {
        Box x(b, "mdhd", 0);
        b.u32(0); b.u32(0); b.u32(audio ? kAudioRate : kScale); b.u32(total);
        b.u16(0x55C4); b.u16(0);
    }
    {
        Box x(b, "hdlr", 0);
        b.u32(0); b.tag(audio ? "soun" : "vide"); b.zero(13);
    }
    Box minf(b, "minf");
    if (audio) { Box x(b, "smhd", 0); b.u32(0); }
    else { Box x(b, "vmhd", 1); b.zero(8); }
    {
        Box dinf(b, "dinf");
        Box dref(b, "dref", 0);
        b.u32(1);
        Box url(b, "url ", 1);
    }
    Box stbl(b, "stbl");
    {
        Box x(b, "stsd", 0);
        b.u32(1);
        if (audio) audio_entry(b); else video_entry(b, c, w, h);
    }
    {
        Box x(b, "stts", 0);
        size_t at = b.v.size();
        b.u32(0);
        uint32_t runs = 0, len = 0, prev = 0;
        for (uint32_t i = 0; i < n; i++) {
            uint32_t d = kAacFrame;
            if (!audio) {
                uint32_t t0 = ticks(pk[i].pts - c.start);
                d = (i + 1 < n ? ticks(pk[i + 1].pts - c.start) : total) - t0;
            }
            if (len && d != prev) { b.u32(len); b.u32(prev); runs++; len = 0; }
            prev = d;
            len++;
        }
        b.u32(len); b.u32(prev); runs++;
        b.set32(at, runs);
    }
    if (!audio) {
        Box x(b, "stss", 0);
        size_t at = b.v.size();
        b.u32(0);
        uint32_t keys = 0;
        for (uint32_t i = 0; i < n; i++)
            if (pk[i].flags & kKey) { b.u32(i + 1); keys++; }
        b.set32(at, keys);
    }
    { Box x(b, "stsc", 0); b.u32(1); b.u32(1); b.u32(1); b.u32(1); }
    {
        Box x(b, "stsz", 0);
        b.u32(0); b.u32(n);
        for (const Packet& p : pk) b.u32(p.size);
    }
    Box x(b, "stco", 0);
    b.u32(n);
    for (const Packet& p : pk) b.u32(base + (uint32_t)(p.off - c.lo));
}

void moov(Buf& b, const Clip& c, uint32_t w, uint32_t h, uint32_t base) {
    Box m(b, "moov");
    {
        Box x(b, "mvhd", 0);
        b.u32(0); b.u32(0); b.u32(kScale); b.u32(ticks(c.end - c.start));
        b.u32(0x10000); b.u16(0x100); b.zero(10);
        matrix(b);
        b.zero(24); b.u32(3);
    }
    track(b, c, false, w, h, base);
    if (!c.audio.empty()) track(b, c, true, w, h, base);
}

}  // namespace

bool write_mp4(Ring& ring, const Clip& c, Output& out) {
    const uint32_t w = c.width, h = c.height;
    if (c.video.empty() || c.sps.size() < 4) return false;
    uint64_t data = c.hi - c.lo;
    if (data > 0xF0000000u) return false;

    Buf b;
    { Box x(b, "ftyp"); b.tag("isom"); b.u32(0x200); b.tag("isom"); b.tag("avc1"); b.tag("mp42"); }
    size_t head = b.v.size();
    // El tamaño de moov no depende de las posiciones: primera pasada para medirlo.
    moov(b, c, w, h, 0);
    uint32_t base = (uint32_t)b.v.size() + 8;
    b.v.resize(head);
    moov(b, c, w, h, base);
    b.u32((uint32_t)data + 8);
    b.tag("mdat");
    if (!out.write(b.v.data(), (uint32_t)b.v.size())) return false;

    uint8_t* tmp = chunk_alloc();
    if (!tmp) return false;
    bool ok = true;
    uint64_t at = c.lo;
    for (size_t i = 0; ok && i < c.parts.size(); i++) {
        const uint8_t* p = ring.read(c, i, tmp);
        uint32_t from = (uint32_t)(at % kChunk);
        uint64_t left = c.hi - at;
        uint32_t k = left < kChunk - from ? (uint32_t)left : kChunk - from;
        ok = p && out.write(p + from, k);
        at += k;
    }
    chunk_free(tmp);
    return ok;
}
