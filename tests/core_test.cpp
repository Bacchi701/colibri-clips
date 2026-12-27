// Prueba del búfer y del MP4 fuera de Windows, con vídeo y audio reales.
// uso: core_test entrada.h264 entrada.aac salida.mp4 segundos
#include "../src/h264.h"
#include "../src/mp4.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string>
#include <thread>

constexpr int64_t kSecond = 10000000;
constexpr uint32_t kNoCap = 1u << 20;

static std::vector<uint8_t> load(const char* path) {
    FILE* f = fopen(path, "rb");
    assert(f);
    std::vector<uint8_t> v;
    uint8_t b[65536];
    size_t n;
    while ((n = fread(b, 1, sizeof b, f))) v.insert(v.end(), b, b + n);
    fclose(f);
    return v;
}

struct MemoryOut : Output {
    std::string data;
    bool write(const void* d, uint32_t n) override {
        data.append((const char*)d, n);
        return true;
    }
};
static std::string mp4(const Clip& c) {
    MemoryOut o;
    assert(write_mp4(c, o));
    return o.data;
}
static void store(const std::string& data, const std::string& path) {
    FILE* f = fopen(path.c_str(), "wb");
    assert(f && fwrite(data.data(), 1, data.size(), f) == data.size());
    fclose(f);
}

struct Frame {
    std::vector<uint8_t> data;
    bool key;
};
struct Media {
    std::vector<Frame> video;
    std::vector<std::vector<uint8_t>> audio;
    std::vector<uint8_t> sps, pps;
};

static Media parse(const char* h264, const char* aac) {
    Media m;
    std::vector<uint8_t> h = load(h264), a = load(aac);
    m.video.resize(1);
    bool vcl = false;
    for_each_nal(h.data(), (uint32_t)h.size(), [&](const uint8_t* p, uint32_t n) {
        int t = p[0] & 31;
        if (t == 7) m.sps.assign(p, p + n);
        if (t == 8) m.pps.assign(p, p + n);
        if (t != 1 && t != 5) return;
        if (vcl && (p[1] & 0x80)) m.video.emplace_back();  // first_mb_in_slice == 0
        vcl = true;
        uint8_t len[4] = {(uint8_t)(n >> 24), (uint8_t)(n >> 16), (uint8_t)(n >> 8), (uint8_t)n};
        std::vector<uint8_t>& d = m.video.back().data;
        d.insert(d.end(), len, len + 4);
        d.insert(d.end(), p, p + n);
        m.video.back().key = t == 5;
    });
    for (size_t i = 0; i + 7 <= a.size();) {
        uint32_t n = (a[i + 3] & 3) << 11 | a[i + 4] << 3 | a[i + 5] >> 5;
        m.audio.emplace_back(a.begin() + (ptrdiff_t)i + 7, a.begin() + (ptrdiff_t)(i + n));
        i += n;
    }
    return m;
}

static void params(Ring& r, const Media& m) {
    r.set_params(m.sps.data(), (uint32_t)m.sps.size(), m.pps.data(), (uint32_t)m.pps.size(), 1280, 720);
}
static void push(Ring& r, int64_t pts, uint32_t flags, const std::vector<uint8_t>& d) {
    Span s{d.data(), (uint32_t)d.size()};
    r.push(pts, flags, &s, 1);
}
static double seconds(const Clip& c) { return (double)(c.end - c.start) / kSecond; }

// Graba sin parar mientras se guarda un clip a la mitad, como en la aplicación real.
static void graba_y_guarda(const Media& m, int secs, const std::string& path) {
    Ring ring;
    ring.set_limit(secs * kSecond, kNoCap);
    params(ring, m);
    std::thread saver;
    int64_t pts = 0;
    size_t ai = 0, recent = 0;
    for (size_t i = 0; i < m.video.size(); i++) {
        pts = (int64_t)i * kSecond / 60;
        if (i % 7 == 3) continue;  // cadencia variable, como un escritorio quieto
        push(ring, pts, m.video[i].key ? (uint32_t)kKey : 0u, m.video[i].data);
        if (i + (size_t)(secs + 2) * 60 >= m.video.size()) recent += m.video[i].data.size();
        for (; ai < m.audio.size() && (int64_t)ai * 10240000 / 48 + kSecond / 5 < pts; ai++) {
            push(ring, (int64_t)ai * 10240000 / 48, kAudio, m.audio[ai]);
            if (pts > (int64_t)m.video.size() * kSecond / 60 - (secs + 2) * kSecond) recent += m.audio[ai].size();
        }
        if (i == m.video.size() / 2) {
            Clip* c = new Clip;
            assert(ring.snapshot(pts - secs * kSecond, pts, *c));
            saver = std::thread([&ring, c, path] {
                store(mp4(*c), path + ".mitad.mp4");
                ring.release(*c);
                delete c;
            });
        }
    }
    saver.join();

    // Sin reserva extra, el clip dura lo pedido más lo que falte hasta un fotograma clave.
    Clip c;
    assert(ring.snapshot(pts - secs * kSecond, pts, c));
    printf("pedido=%d s, clip=%.2f s, video=%zu audio=%zu, RAM=%zu KB para %zu KB\n", secs, seconds(c), c.video.size(),
           c.audio.size(), ring.memory() / 1024, recent / 1024);
    assert(seconds(c) >= secs && seconds(c) <= secs + 2.1);
    // Y en RAM solo está eso: nada que un clip no pueda necesitar.
    assert(ring.memory() <= recent + 2 * kChunk + 200000);

    // Un clip abierto no cambia aunque se vacíe el búfer y se siga grabando encima.
    std::string before = mp4(c);
    ring.clear();
    for (int i = 0; i < 600; i++) push(ring, pts + i, kKey, m.video[0].data);
    assert(mp4(c) == before);
    store(before, path);
    ring.release(c);
}

// Al bajar la duración se devuelve la RAM que ya no hace falta.
static void devuelve_la_memoria(const Media& m) {
    Ring ring;
    params(ring, m);
    ring.set_limit(300 * kSecond, kNoCap);
    std::vector<uint8_t> d(4000);
    int64_t pts = 0;
    auto record = [&](int secs) {
        for (int i = 0; i < secs * 60; i++, pts += kSecond / 60) push(ring, pts, i % 120 ? 0u : (uint32_t)kKey, d);
    };
    record(310);
    size_t many = ring.memory();
    ring.set_limit(10 * kSecond, kNoCap);
    record(10);
    printf("5 minutos=%zu KB, al bajar a 10 segundos=%zu KB\n", many / 1024, ring.memory() / 1024);
    assert(ring.memory() < many / 15);
}

// Con más datos de los previstos se acorta el clip, pero la RAM no pasa del tope.
static void respeta_el_tope(const Media& m) {
    Ring ring;
    params(ring, m);
    ring.set_limit(3600 * kSecond, 40);
    std::vector<uint8_t> d(30000);
    int64_t pts = 0;
    for (int i = 0; i < 3000; i++, pts += kSecond / 60) {
        push(ring, pts, i % 120 ? 0u : (uint32_t)kKey, d);
        assert(ring.memory() <= 42 * kChunk + 200000);
    }
    Clip c;
    assert(ring.snapshot(0, pts, c));
    assert(c.video[0].flags == kKey && c.video.back().pts == pts - kSecond / 60);
    assert(c.hi - c.lo >= 36 * kChunk - 120 * 30000);  // se aprovecha casi todo el tope
    ring.release(c);

    // Tampoco si el codificador no manda nunca un fotograma clave.
    for (int i = 0; i < 3000; i++, pts += kSecond / 60) push(ring, pts, 0, d);
    assert(ring.memory() <= 42 * kChunk + 200000);
}

int main(int argc, char** argv) {
    assert(argc == 5);
    Media m = parse(argv[1], argv[2]);
    graba_y_guarda(m, atoi(argv[4]), argv[3]);
    devuelve_la_memoria(m);
    respeta_el_tope(m);
    puts("OK");
}
