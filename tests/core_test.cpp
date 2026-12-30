// Prueba del búfer y del MP4 fuera de Windows, con vídeo y audio reales.
// uso: core_test entrada.h264 entrada.aac salida.mp4 segundos
#include "../src/h264.h"
#include "../src/gate.h"
#include "../src/mixer.h"
#include "../src/mp4.h"
#include <assert.h>
#include <math.h>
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

// ------------------------------------------------- Mezcla de sonido y micrófono

using Pcm = std::vector<int16_t>;

static Pcm stereo(int64_t n, int l, int r) {
    Pcm v;
    for (int64_t i = 0; i < n; i++) v.push_back((int16_t)l), v.push_back((int16_t)r);
    return v;
}
static Pcm take(Mixer& m, int64_t until) {
    Pcm out;
    m.take(until, [&](const int16_t* p, int64_t n) { out.insert(out.end(), p, p + n * 2); });
    return out;
}
static bool is(const Pcm& v, int64_t from, int64_t to, int l, int r) {
    if ((int64_t)v.size() < to * 2) return false;
    for (int64_t i = from; i < to; i++)
        if (v[(size_t)i * 2] != l || v[(size_t)i * 2 + 1] != r) return false;
    return true;
}

// La voz se oye igual en los dos lados y no tapa lo que suena.
static void mezcla_la_voz() {
    Mixer m;
    m.add(Mixer::kSystem, 0, stereo(1000, 1000, -1000).data(), 1000);
    m.add(Mixer::kMic, 0, stereo(1000, 500, 500).data(), 1000);
    assert(is(take(m, 1000), 0, 1000, 1500, -500));

    // Aunque el micrófono solo use uno de los dos canales, da igual cuál.
    m.add(Mixer::kMic, 1000, stereo(10, 800, 0).data(), 10);
    m.add(Mixer::kMic, 1010, stereo(10, 0, -800).data(), 10);
    Pcm one = take(m, 1020);
    assert(is(one, 0, 10, 400, 400) && is(one, 10, 20, -400, -400));

    // Si las dos suenan fuerte, se queda en el máximo en vez de dar la vuelta.
    m.add(Mixer::kSystem, 1020, stereo(10, 30000, -30000).data(), 10);
    m.add(Mixer::kMic, 1020, stereo(5, 9000, 9000).data(), 5);
    m.add(Mixer::kMic, 1025, stereo(5, -9000, -9000).data(), 5);
    Pcm v = take(m, 1030);
    assert(is(v, 0, 5, 32767, -21000) && is(v, 5, 10, 21000, -32768));

    m.add(Mixer::kMic, 1030, stereo(10, 1000, 1000).data(), 10, {1.5f, 1.5f});
    m.add(Mixer::kMic, 1040, stereo(10, 32767, 32767).data(), 10, {10, 10});
    m.add(Mixer::kMic, 1050, stereo(4, 1000, 1000).data(), 4, {0, 1});  // sube poco a poco
    v = take(m, 1054);
    assert(is(v, 0, 10, 1500, 1500) && is(v, 10, 20, 32767, 32767));
    assert(is(v, 20, 21, 250, 250) && is(v, 21, 22, 500, 500) && is(v, 23, 24, 1000, 1000));
}

// Donde una fuente calla, sigue la otra; si callan las dos, silencio.
static void rellena_con_silencio() {
    Mixer m;
    m.add(Mixer::kMic, 0, stereo(20000, 7, 7).data(), 20000);
    m.add(Mixer::kSystem, 5000, stereo(1000, 100, 200).data(), 1000);
    m.add(Mixer::kSystem, 6000, nullptr, 1000);  // Windows avisa así de un tramo en silencio
    Pcm v = take(m, 30000);
    assert(is(v, 0, 5000, 7, 7) && is(v, 5000, 6000, 107, 207) && is(v, 6000, 20000, 7, 7));
    assert(is(v, 20000, 30000, 0, 0) && v.size() == 60000);
    // Un silencio más largo que el búfer, y nada de lo anterior vuelve a sonar.
    assert(is(take(m, 30000 + 3 * Mixer::kSize), 0, 3 * Mixer::kSize, 0, 0));
}

// Los relojes de las tarjetas de sonido no van exactamente igual que el del equipo.
static void tolera_relojes_distintos() {
    Mixer m;
    Pcm out, d = stereo(480, 9, 9);
    // Este va un 1 % lento: la hora se adelanta 5 fotogramas en cada paquete.
    for (int i = 0; i < 1000; i++) {
        m.add(Mixer::kSystem, i * 485, d.data(), 480);
        Pcm v = take(m, m.next(Mixer::kSystem));
        out.insert(out.end(), v.begin(), v.end());
    }
    int cuts = 0;
    int64_t silent = 0, frames = (int64_t)out.size() / 2;
    for (int64_t i = 1; i < frames; i++) {
        bool now = !out[(size_t)i * 2], before = !out[(size_t)i * 2 - 2];
        cuts += now && !before;
        silent += now;
    }
    // Pocos cortes de 30 ms en vez de uno en cada paquete, y sin acumular retraso.
    assert(cuts == 3 && silent > 3 * 1440 && silent < 3 * 1500);
    assert(frames > 999 * 485 - 1440);

    // Uno rápido: se recorta lo que sobra, sin sumar el sonido dos veces.
    Mixer f;
    out.clear();
    for (int i = 0; i < 1000; i++) {
        f.add(Mixer::kSystem, i * 475, d.data(), 480);
        Pcm v = take(f, f.next(Mixer::kSystem));
        out.insert(out.end(), v.begin(), v.end());
    }
    frames = (int64_t)out.size() / 2;
    assert(is(out, 0, frames, 9, 9) && frames < 1000 * 475 + 1500);

    // El micrófono se coloca según cuándo llega: 50 ms antes o después no cortan la voz.
    Mixer v;
    for (int i = 0; i < 100; i++) v.add(Mixer::kMic, i * 480 + (i % 3 - 1) * 2400, stereo(480, 4, 4).data(), 480);
    assert(v.next(Mixer::kMic) == 48000 && is(take(v, 48000), 0, 48000, 4, 4));
}

// Lo que ya se entregó no cambia, y un atasco no escribe fuera del búfer.
static void aguanta_los_atascos() {
    Mixer m;
    take(m, 10000);
    m.add(Mixer::kMic, 5000, stereo(4000, 50, 50).data(), 4000);  // entero tarde
    assert(m.next(Mixer::kMic) == 10000);
    m.add(Mixer::kMic, 7000, stereo(4000, 60, 60).data(), 4000);  // solo sirve el final
    Pcm v = take(m, 12000);
    assert(is(v, 0, 1000, 60, 60) && is(v, 1000, 2000, 0, 0));

    Pcm big = stereo(3 * Mixer::kSize, 5, 5);
    m.add(Mixer::kSystem, 12000, big.data(), 3 * Mixer::kSize);
    m.add(Mixer::kSystem, 12000 + 9 * Mixer::kSize, big.data(), 100);
    m.add(Mixer::kSystem, -9 * Mixer::kSize, big.data(), 100);
    v = take(m, 12000 + 2 * Mixer::kSize);
    assert(is(v, 0, Mixer::kSize, 5, 5) && is(v, Mixer::kSize, 2 * Mixer::kSize, 0, 0));

    m.add(Mixer::kSystem, 12000 + 2 * Mixer::kSize, big.data(), 100);  // queda sin entregar
    m.reset();
    m.add(Mixer::kMic, 0, stereo(10, 3, 3).data(), 10);
    assert(m.next(Mixer::kSystem) == 0 && is(take(m, 20), 0, 10, 3, 3));
}

// Se entrega en cuanto han llegado las dos fuentes, sin esperar siempre a una que calla.
static void entrega_a_tiempo() {
    const int64_t lag = kRate * 3 / 10;
    Mixer m;
    take(m, 100000);
    m.add(Mixer::kSystem, 100000, nullptr, 11000);
    assert(m.ready(111500, false) == 111000);
    assert(m.ready(111500, true) == 111500 - lag);  // el micrófono aún no ha dado nada
    m.add(Mixer::kMic, 100000, nullptr, 10500);
    assert(m.ready(111500, true) == 110500);
    assert(m.ready(200000, true) == 200000 - lag && m.ready(200000, false) == 200000 - lag);
}

// Con paquetes y entregas de cualquier tamaño sale lo mismo que sumando a mano.
static void coincide_con_la_suma() {
    srand(7);
    Mixer m;
    const int64_t total = 40 * Mixer::kSize;
    Pcm want((size_t)total * 2), got;
    int64_t pos[2] = {}, now = 0;
    while (now < total - Mixer::kSize) {
        now += rand() % 20000;
        for (int s = 0; s < 2; s++) {
            while (pos[s] < now) {
                int64_t n = 1 + rand() % 960;
                if (rand() % 50 == 0) pos[s] += 3000 + rand() % 9000;  // deja de sonar un rato
                Pcm d((size_t)(n * 2));
                for (int16_t& x : d) x = (int16_t)(rand() % 65536 - 32768);
                m.add((Mixer::Source)s, pos[s], d.data(), n);
                for (size_t i = 0; i < d.size(); i++) {
                    int16_t& w = want[(size_t)pos[s] * 2 + i];
                    int x = s == Mixer::kSystem ? d[i] : (d[i & ~(size_t)1] + d[i | 1]) / 2;
                    w = (int16_t)std::clamp(w + x, -32768, 32767);
                }
                pos[s] += n;
            }
        }
        Pcm v = take(m, std::min(pos[0], pos[1]) - rand() % 500);
        got.insert(got.end(), v.begin(), v.end());
    }
    assert((int64_t)got.size() > total);
    assert(!memcmp(got.data(), want.data(), got.size() * 2));
}

// ------------------------------------------------ Filtro de ruido del micrófono

// Un micrófono con ruido de fondo y, a ratos, una voz (aquí, un tono). Niveles en dB.
struct Mic {
    double noise;
    int64_t packet = 480;
    int offset = 0;
    Pcm in{}, out{};
    std::vector<Ramp> ramps{};
    Gate gate{};
    Mixer mix{};

    void sound(double secs, double voice = -200) {
        for (int64_t left = llround(secs * kRate), n; left; left -= n) {
            n = std::min(left, packet);
            const size_t from = in.size();
            for (int64_t i = 0; i < n; i++) {
                double x = 0;
                for (int k = 0; k < 12; k++) x += rand() / (double)RAND_MAX - .5;  // ruido blanco
                x = x * pow(10, noise / 20) + sqrt(2) * sin((double)in.size() * .0144) * pow(10, voice / 20);
                in.insert(in.end(), 2, (int16_t)lrint(std::clamp(x * 32768 + offset, -32768., 32767.)));
            }
            const int64_t at = (int64_t)from / 2;
            ramps.push_back(gate.next(&in[from], n));
            mix.add(Mixer::kMic, at, &in[from], n, ramps.back());
            Pcm v = take(mix, at + n);
            out.insert(out.end(), v.begin(), v.end());
        }
    }
    static double level(const Pcm& v, double from, double to) {
        double e = 1e-9;
        const size_t a = (size_t)llround(from * kRate), b = (size_t)llround(to * kRate);
        for (size_t i = a; i < b; i++) e += (double)v[i * 2] * v[i * 2];
        return 10 * log10(e / (double)(b - a)) - 20 * log10(32768);
    }
    double change(double from, double to) const { return level(out, from, to) - level(in, from, to); }
    bool same(double from, double to) const {
        const size_t a = (size_t)llround(from * kRate) * 2, b = (size_t)llround(to * kRate) * 2;
        return !memcmp(&in[a], &out[a], (b - a) * 2);
    }
};

// Cuando nadie habla baja el fondo, sea como sea el micrófono, y la voz sale tal cual.
static void calla_el_fondo() {
    for (double noise : {-70., -60., -50., -40.}) {
        for (int64_t packet : {480, 441, 100}) {
            Mic m{noise, packet};
            m.sound(8);  // lo que tarda como mucho en saber cuál es el fondo
            m.sound(2);
            assert(m.change(8, 10) < -25);
            m.sound(1, noise + 25);  // habla a los 10 s
            assert(m.change(10, 10.01) > -8);  // el principio de la palabra se oye
            assert(m.same(10.02, 11));
            m.sound(3);
            assert(m.same(11, 11.35));  // y el final
            assert(m.change(11.7, 14) < -25);
        }
    }
}

// Las pausas entre palabras no la cortan, ni un sonido fuerte y seguido pasa por ruido.
static void respeta_la_voz() {
    Mic m{-50};
    m.sound(8);
    for (int i = 0; i < 20; i++) m.sound(.15, -25), m.sound(.3);
    assert(m.same(8.01, 17));

    Mic loud{-60};
    loud.sound(60, -30);
    assert(loud.same(0, 60));
}

// Sin saltos de volumen, que sonarían como un chasquido.
static void cambia_sin_saltos() {
    Mic m{-50};
    for (int i = 0; i < 4; i++) m.sound(6), m.sound(.5, -20);
    float before = 1, lowest = 1;
    for (const Ramp& r : m.ramps) {
        assert(r.from == before && r.to <= 1 && r.from - r.to < .06f);
        before = r.to;
        lowest = std::min(lowest, before);
    }
    assert(lowest > 0 && lowest < .06f);
}

// Hay aparatos que en silencio no dan cero, sino siempre el mismo valor.
static void no_se_fia_del_cero() {
    Mic m{-65, 480, 900};
    m.sound(10);
    assert(m.ramps.back().to < .06f);
    m.sound(.5, -35);
    assert(m.same(10.02, 10.5));
}

int main(int argc, char** argv) {
    assert(argc == 5);
    calla_el_fondo();
    respeta_la_voz();
    cambia_sin_saltos();
    no_se_fia_del_cero();
    mezcla_la_voz();
    rellena_con_silencio();
    tolera_relojes_distintos();
    aguanta_los_atascos();
    entrega_a_tiempo();
    coincide_con_la_suma();
    Media m = parse(argv[1], argv[2]);
    graba_y_guarda(m, atoi(argv[4]), argv[3]);
    devuelve_la_memoria(m);
    respeta_el_tope(m);
    puts("OK");
}
