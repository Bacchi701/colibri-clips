// Prueba del búfer y del MP4 fuera de Windows, con vídeo y audio reales.
// uso: core_test entrada.h264 entrada.aac salida.mp4 segundos ram|disco
#include "../src/h264.h"
#include "../src/mp4.h"
#include <assert.h>
#include <atomic>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <thread>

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

struct TestStore : Store {
    FILE* f = tmpfile();
    Mutex m;
    bool fail = false;
    bool write(uint32_t s, const void* d) override {
        Guard g(m);
        return !fail && !fseek(f, (long)s * kChunk, SEEK_SET) && fwrite(d, kChunk, 1, f) == 1;
    }
    bool read(uint32_t s, void* d) override {
        Guard g(m);
        return !fseek(f, (long)s * kChunk, SEEK_SET) && fread(d, kChunk, 1, f) == 1;
    }
};
struct FileOut : Output {
    FILE* f;
    bool write(const void* d, uint32_t n) override { return fwrite(d, 1, n, f) == n; }
};

int main(int argc, char** argv) {
    assert(argc == 6);
    std::vector<uint8_t> h = load(argv[1]), a = load(argv[2]);
    int secs = atoi(argv[4]);
    bool disk = !strcmp(argv[5], "disco");

    struct Au { std::vector<uint8_t> data; bool key; };
    std::vector<Au> frames(1);
    std::vector<uint8_t> sps, pps;
    bool vcl = false;
    for_each_nal(h.data(), (uint32_t)h.size(), [&](const uint8_t* p, uint32_t n) {
        int t = p[0] & 31;
        if (t == 7) sps.assign(p, p + n);
        if (t == 8) pps.assign(p, p + n);
        if (t != 1 && t != 5) return;
        if (vcl && (p[1] & 0x80)) frames.emplace_back();  // first_mb_in_slice == 0
        vcl = true;
        uint8_t len[4] = {(uint8_t)(n >> 24), (uint8_t)(n >> 16), (uint8_t)(n >> 8), (uint8_t)n};
        std::vector<uint8_t>& d = frames.back().data;
        d.insert(d.end(), len, len + 4);
        d.insert(d.end(), p, p + n);
        frames.back().key = t == 5;
    });
    std::vector<Span> aac;
    for (size_t i = 0; i + 7 <= a.size();) {
        uint32_t n = (a[i + 3] & 3) << 11 | a[i + 4] << 3 | a[i + 5] >> 5;
        aac.push_back({&a[i + 7], n - 7});
        i += n;
    }

    TestStore store;
    Ring ring(&store);
    ring.set_limit((int64_t)(secs + 5) * 10000000, disk);
    ring.set_params(sps.data(), (uint32_t)sps.size(), pps.data(), (uint32_t)pps.size(), 1280, 720);
    std::atomic<bool> stop{false};
    std::thread writer([&] { while (!stop) if (!ring.spill_one()) std::this_thread::yield(); });

    // Se guarda un clip en paralelo con la grabación, como en la aplicación real.
    std::thread saver;
    int64_t pts = 0;
    size_t ai = 0;
    for (size_t i = 0; i < frames.size(); i++) {
        pts = (int64_t)i * 10000000 / 60;
        if (i % 7 == 3) continue;  // cadencia variable, como un escritorio quieto
        Span s{frames[i].data.data(), (uint32_t)frames[i].data.size()};
        ring.push(pts, frames[i].key ? (uint32_t)kKey : 0u, &s, 1);
        while (ai < aac.size() && (int64_t)ai * 10240000 / 48 + 2000000 < pts) {
            ring.push((int64_t)ai * 10240000 / 48, kAudio, &aac[ai], 1);
            ai++;
        }
        if (i == frames.size() / 2) {
            Clip* c = new Clip;
            assert(ring.snapshot(pts - (int64_t)secs * 10000000, pts, *c));
            saver = std::thread([&, c] {
                FileOut o;
                o.f = fopen((std::string(argv[3]) + ".mitad.mp4").c_str(), "wb");
                assert(write_mp4(ring, *c, o));
                fclose(o.f);
                ring.release(*c);
                delete c;
            });
        }
    }
    saver.join();
    while (ring.spill_pending()) std::this_thread::yield();
    printf("bloques en RAM=%u huecos en disco=%u\n", ring.mem_chunks(), ring.disk_slots());
    if (disk) assert(ring.mem_chunks() <= 2);

    Clip c;
    assert(ring.snapshot(pts - (int64_t)secs * 10000000, pts, c));
    double got = (double)(c.end - c.start) / 1e7;
    printf("pedido=%d s, clip=%.2f s, video=%zu audio=%zu\n", secs, got, c.video.size(), c.audio.size());
    assert(got >= secs && got <= secs + 2.1);
    FileOut o;
    o.f = fopen(argv[3], "wb");
    assert(write_mp4(ring, c, o));
    fclose(o.f);

    // Vaciar con un clip abierto no debe invalidarlo.
    ring.clear();
    std::vector<uint8_t> tmp(kChunk);
    for (size_t i = 0; i < c.parts.size(); i++) assert(ring.read(c, i, tmp.data()));
    ring.release(c);
    assert(ring.mem_chunks() == 0);

    // Un disco que falla no puede hacer crecer la RAM sin límite.
    store.fail = true;
    ring.set_limit((int64_t)3600 * 10000000, true);
    std::vector<uint8_t> big(300000);
    Span s{big.data(), (uint32_t)big.size()};
    for (int i = 0; i < 2000; i++) ring.push(pts + i, kKey, &s, 1);
    assert(ring.mem_chunks() <= kMaxMemChunks + 1);
    stop = true;
    writer.join();
    puts("OK");
}
