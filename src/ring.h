// Búfer continuo: guarda los últimos N segundos ya comprimidos.
//
// Los paquetes (vídeo y audio) se añaden a un único flujo de bytes dividido en
// bloques de 1 MB. Ese flujo ya tiene el formato que necesita un MP4, así que
// guardar un clip es copiar un rango contiguo: no se vuelve a codificar nada.
//
// Con duraciones cortas los bloques viven en RAM. Con las largas (spill) cada
// bloque completo pasa a disco y la RAM usada es la misma para 2 o 5 minutos.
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

constexpr uint32_t kChunk = 1u << 20;
constexpr uint32_t kMaxMemChunks = 192;  // tope de RAM si el disco falla o se atasca

uint8_t* chunk_alloc();  // memoria alineada a página
void chunk_free(uint8_t* p);

// Archivo temporal dividido en huecos de 1 MB.
struct Store {
    virtual bool write(uint32_t slot, const void* data) = 0;
    virtual bool read(uint32_t slot, void* data) = 0;
};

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
    uint8_t* mem = nullptr;
    uint32_t slot = 0;
    uint32_t pins = 0;
    bool on_disk = false;
    bool evicted = false;
};

// Foto fija del búfer. Mientras existe, sus bloques no se liberan ni se
// reutilizan, así que se puede leer sin bloquear la grabación.
struct Clip {
    struct Part {
        Chunk* chunk;
        const uint8_t* mem;  // nullptr: está en disco
        uint32_t slot;
    };
    std::vector<Packet> video, audio;
    std::vector<Part> parts;
    std::vector<uint8_t> sps, pps;
    uint32_t width = 0, height = 0;
    uint64_t lo = 0, hi = 0;  // rango de bytes del flujo
    int64_t start = 0, end = 0;
};

class Ring {
public:
    explicit Ring(Store* store) : store_(store) {}
    ~Ring() { clear(); }

    void set_limit(int64_t max_age, bool spill);
    // Si cambian los parámetros del códec, lo anterior ya no es compatible y se descarta.
    void set_params(const uint8_t* sps, uint32_t nsps, const uint8_t* pps, uint32_t npps,
                    uint32_t width, uint32_t height);
    void push(int64_t pts, uint32_t flags, const Span* parts, int n);
    void clear();

    // Pasa a disco un bloque pendiente. Devuelve false si no hay nada que hacer.
    bool spill_one();
    bool spill_pending();

    bool snapshot(int64_t start, int64_t end, Clip& out);
    // Copia el bloque i del clip; tmp debe medir kChunk y estar alineado.
    const uint8_t* read(const Clip& clip, size_t i, uint8_t* tmp);
    void release(Clip& clip);

    uint32_t mem_chunks() { Guard g(m_); return mem_; }
    uint32_t disk_slots() { Guard g(m_); return next_slot_; }

private:
    void evict_before(int64_t pts);
    void drop_front_chunks();
    void settle(Chunk* c);
    Chunk* find_spill();

    Mutex m_;
    Store* store_;
    std::vector<Packet> pk_;  // circular, tamaño potencia de 2
    size_t head_ = 0, count_ = 0;
    std::vector<Chunk*> ch_;  // ch_[ch0_] contiene el byte base_ * kChunk
    size_t ch0_ = 0;
    uint64_t base_ = 0;
    uint64_t end_ = 0;
    std::vector<uint32_t> free_slots_;
    uint32_t next_slot_ = 0;
    uint32_t mem_ = 0;
    int64_t max_age_ = 300000000;
    bool spill_ = false;
    bool disk_ok_ = true;
    std::vector<uint8_t> sps_, pps_;
    uint32_t width_ = 0, height_ = 0;
};
