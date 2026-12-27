// Búfer continuo: guarda en RAM los últimos N segundos ya comprimidos.
//
// Los paquetes (vídeo y audio) se añaden a un único flujo de bytes dividido en
// bloques. Ese flujo ya tiene el formato que necesita un MP4, así que guardar un
// clip es copiar un rango contiguo: no se vuelve a codificar nada.
//
// Lo viejo se tira por secuencias completas, de un fotograma clave al siguiente:
// queda justo lo necesario para empezar un clip, sin reservar segundos de más.
//
// Este archivo no depende de Windows para poder probarlo en cualquier sistema.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <vector>

#ifdef _WIN32
#include <windows.h>
struct Mutex {
    SRWLOCK l = SRWLOCK_INIT;
    void lock() { AcquireSRWLockExclusive(&l); }
    void unlock() { ReleaseSRWLockExclusive(&l); }
};
#else
#include <pthread.h>
struct Mutex {
    pthread_mutex_t l = PTHREAD_MUTEX_INITIALIZER;
    void lock() { pthread_mutex_lock(&l); }
    void unlock() { pthread_mutex_unlock(&l); }
};
#endif
struct Guard {
    Mutex& m;
    explicit Guard(Mutex& x) : m(x) { m.lock(); }
    ~Guard() { m.unlock(); }
    Guard(const Guard&) = delete;
    Guard& operator=(const Guard&) = delete;
};

constexpr uint32_t kChunk = 256u << 10;

uint8_t* chunk_alloc();  // memoria alineada a página
void chunk_free(uint8_t* p);

enum : uint32_t { kAudio = 1, kKey = 2 };

struct Packet {
    uint64_t off;   // posición en el flujo
    int64_t pts;    // unidades de 100 ns
    uint32_t size;
    uint32_t flags;
};

struct Span {
    const void* data;
    uint32_t size;
};

struct Chunk {
    uint8_t* mem;
    uint32_t pins = 0;
    bool evicted = false;
};

// Foto fija del búfer. Mientras existe, sus bloques no se liberan ni se
// reutilizan, así que se puede leer sin bloquear la grabación.
struct Clip {
    std::vector<Packet> video, audio;
    std::vector<Chunk*> chunks;
    std::vector<uint8_t> sps, pps;
    uint32_t width = 0, height = 0;
    uint64_t lo = 0, hi = 0;  // rango de bytes del flujo
    int64_t start = 0, end = 0;
};

class Ring {
public:
    ~Ring() { clear(); }

    // max_age: duración del clip más largo que se puede pedir.
    // max_chunks: tope de RAM. Si se alcanza, los clips salen más cortos.
    void set_limit(int64_t max_age, uint32_t max_chunks);
    // Si cambian los parámetros del códec, lo anterior ya no es compatible y se descarta.
    void set_params(const uint8_t* sps, uint32_t nsps, const uint8_t* pps, uint32_t npps,
                    uint32_t width, uint32_t height);
    void push(int64_t pts, uint32_t flags, const Span* parts, int n);
    void clear();

    bool snapshot(int64_t start, int64_t end, Clip& out);
    void release(Clip& clip);

    size_t memory();  // bytes de RAM que ocupa ahora mismo

private:
    Packet& at(size_t i) { return pk_[(head_ + i) & (pk_.size() - 1)]; }
    size_t next_key();
    void drop(size_t n);
    void resize(size_t n);
    void settle(Chunk* c);

    Mutex m_;
    std::vector<Packet> pk_;  // circular, tamaño potencia de 2
    size_t head_ = 0, count_ = 0;
    std::vector<Chunk*> ch_;  // ch_[ch0_] contiene el byte base_ * kChunk
    size_t ch0_ = 0;
    uint64_t base_ = 0;
    uint64_t end_ = 0;
    size_t alive_ = 0;  // bloques en RAM, también los que solo retiene un clip
    int64_t max_age_ = 300000000;
    uint32_t max_chunks_ = 1024;
    std::vector<uint8_t> sps_, pps_;
    uint32_t width_ = 0, height_ = 0;
};
