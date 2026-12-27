#include "ring.h"
#include <stdlib.h>
#include <string.h>

constexpr size_t kMinPackets = 1024;

#ifdef _WIN32
uint8_t* chunk_alloc() {
    return (uint8_t*)VirtualAlloc(nullptr, kChunk, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
}
void chunk_free(uint8_t* p) { VirtualFree(p, 0, MEM_RELEASE); }
#else
uint8_t* chunk_alloc() { return (uint8_t*)aligned_alloc(4096, kChunk); }
void chunk_free(uint8_t* p) { free(p); }
#endif

void Ring::set_limit(int64_t max_age, uint32_t max_chunks) {
    Guard g(m_);
    max_age_ = max_age;
    max_chunks_ = max_chunks;
}

void Ring::set_params(const uint8_t* sps, uint32_t nsps, const uint8_t* pps, uint32_t npps,
                      uint32_t width, uint32_t height) {
    {
        Guard g(m_);
        if (width_ == width && height_ == height && sps_.size() == nsps && pps_.size() == npps &&
            !memcmp(sps_.data(), sps, nsps) && !memcmp(pps_.data(), pps, npps))
            return;
    }
    clear();
    Guard g(m_);
    sps_.assign(sps, sps + nsps);
    pps_.assign(pps, pps + npps);
    width_ = width;
    height_ = height;
}

size_t Ring::memory() {
    Guard g(m_);
    return alive_ * kChunk + pk_.size() * sizeof(Packet);
}

// Con pins > 0 alguien lo está leyendo: se libera cuando termine.
void Ring::settle(Chunk* c) {
    if (c->pins || !c->evicted) return;
    chunk_free(c->mem);
    delete c;
    alive_--;
}

void Ring::resize(size_t n) {
    std::vector<Packet> v(n);
    for (size_t i = 0; i < count_; i++) v[i] = at(i);
    pk_.swap(v);
    head_ = 0;
}

// Dónde empieza la segunda secuencia más antigua. Si no hay, devuelve count_ o más.
size_t Ring::next_key() {
    size_t i = 1;
    while (i < count_ && at(i).flags != kKey) i++;
    return i;
}

void Ring::drop(size_t n) {
    head_ = (head_ + n) & (pk_.size() - 1);
    count_ -= n;
    uint64_t keep = (count_ ? at(0).off : end_) / kChunk;
    while (base_ < keep && ch0_ < ch_.size()) {
        Chunk* c = ch_[ch0_++];
        base_++;
        c->evicted = true;
        settle(c);
    }
    if (ch0_ > 64 && ch0_ * 2 > ch_.size()) {
        ch_.erase(ch_.begin(), ch_.begin() + (ptrdiff_t)ch0_);
        ch0_ = 0;
    }
    if (pk_.size() > kMinPackets && count_ < pk_.size() / 8) resize(pk_.size() / 2);
}

void Ring::clear() {
    Guard g(m_);
    count_ = 0;
    for (; ch0_ < ch_.size(); ch0_++) {
        ch_[ch0_]->evicted = true;
        settle(ch_[ch0_]);
    }
    ch_.clear();
    ch0_ = 0;
    // El flujo sigue en el siguiente bloque para no reutilizar posiciones.
    end_ = (end_ + kChunk - 1) / kChunk * kChunk;
    base_ = end_ / kChunk;
}

void Ring::push(int64_t pts, uint32_t flags, const Span* parts, int n) {
    Guard g(m_);
    for (size_t i; (i = next_key()) < count_ && at(i).pts <= pts - max_age_;) drop(i);
    while (ch_.size() - ch0_ > max_chunks_ && count_) {
        size_t i = next_key();
        drop(i < count_ ? i : 1);
    }

    Packet p{end_, pts, 0, flags};
    for (int i = 0; i < n; i++) {
        const uint8_t* src = (const uint8_t*)parts[i].data;
        uint32_t left = parts[i].size;
        while (left) {
            uint32_t from = (uint32_t)(end_ % kChunk);
            if (end_ / kChunk - base_ == ch_.size() - ch0_) {
                uint8_t* mem = chunk_alloc();
                if (!mem) {  // sin memoria: se descarta el paquete
                    end_ = p.off;
                    return;
                }
                ch_.push_back(new Chunk{mem});
                alive_++;
            }
            uint32_t k = kChunk - from < left ? kChunk - from : left;
            memcpy(ch_.back()->mem + from, src, k);
            src += k;
            left -= k;
            end_ += k;
            p.size += k;
        }
    }

    if (count_ == pk_.size()) resize(count_ ? count_ * 2 : kMinPackets);
    at(count_++) = p;
}

bool Ring::snapshot(int64_t start, int64_t end, Clip& out) {
    Guard g(m_);
    if (sps_.empty()) return false;
    size_t key = count_;
    for (size_t i = 0; i < count_; i++) {
        const Packet& p = at(i);
        if (p.flags != kKey) continue;
        if (p.pts > start && key != count_) break;
        if (p.pts <= end) key = i;
    }
    if (key == count_) return false;

    out.start = at(key).pts;
    out.end = end;
    out.lo = UINT64_MAX;
    out.hi = 0;
    for (size_t i = 0; i < count_; i++) {
        const Packet& p = at(i);
        if (p.pts < out.start || p.pts > end) continue;
        if (!(p.flags & kAudio) && i < key) continue;
        (p.flags & kAudio ? out.audio : out.video).push_back(p);
        if (p.off < out.lo) out.lo = p.off;
        if (p.off + p.size > out.hi) out.hi = p.off + p.size;
    }
    for (uint64_t k = out.lo / kChunk; k * kChunk < out.hi; k++) {
        Chunk* c = ch_[ch0_ + (size_t)(k - base_)];
        c->pins++;
        out.chunks.push_back(c);
    }
    out.sps = sps_;
    out.pps = pps_;
    out.width = width_;
    out.height = height_;
    return true;
}

void Ring::release(Clip& clip) {
    Guard g(m_);
    for (Chunk* c : clip.chunks) {
        c->pins--;
        settle(c);
    }
    clip.chunks.clear();
}
