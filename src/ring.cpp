#include "ring.h"
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
uint8_t* chunk_alloc() {
    return (uint8_t*)VirtualAlloc(nullptr, kChunk, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
}
void chunk_free(uint8_t* p) { VirtualFree(p, 0, MEM_RELEASE); }
#else
uint8_t* chunk_alloc() { return (uint8_t*)aligned_alloc(4096, kChunk); }
void chunk_free(uint8_t* p) { free(p); }
#endif

void Ring::set_limit(int64_t max_age, bool spill) {
    Guard g(m_);
    max_age_ = max_age;
    spill_ = spill;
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

// Libera lo que un bloque ya no necesita. Con pins > 0 alguien lo está leyendo.
void Ring::settle(Chunk* c) {
    if (c->pins) return;
    if (c->mem && (c->evicted || c->on_disk)) {
        chunk_free(c->mem);
        c->mem = nullptr;
        mem_--;
    }
    if (c->evicted) {
        if (c->on_disk) free_slots_.push_back(c->slot);
        delete c;
    }
}

void Ring::drop_front_chunks() {
    uint64_t keep = (count_ ? pk_[head_].off : end_) / kChunk;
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
}

void Ring::evict_before(int64_t pts) {
    while (count_ && pk_[head_].pts < pts) {
        head_ = (head_ + 1) & (pk_.size() - 1);
        count_--;
    }
    drop_front_chunks();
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
    evict_before(pts - max_age_);
    while (mem_ > kMaxMemChunks && count_) {
        head_ = (head_ + 1) & (pk_.size() - 1);
        count_--;
        drop_front_chunks();
    }

    Packet p{end_, pts, 0, flags};
    for (int i = 0; i < n; i++) {
        const uint8_t* src = (const uint8_t*)parts[i].data;
        uint32_t left = parts[i].size;
        while (left) {
            uint32_t at = (uint32_t)(end_ % kChunk);
            if (end_ / kChunk - base_ == ch_.size() - ch0_) {
                uint8_t* mem = chunk_alloc();
                if (!mem) {  // sin memoria: se descarta el paquete
                    end_ = p.off;
                    return;
                }
                Chunk* c = new Chunk;
                c->mem = mem;
                ch_.push_back(c);
                mem_++;
            }
            uint32_t k = kChunk - at < left ? kChunk - at : left;
            memcpy(ch_.back()->mem + at, src, k);
            src += k;
            left -= k;
            end_ += k;
            p.size += k;
        }
    }

    if (count_ == pk_.size()) {
        std::vector<Packet> bigger(count_ ? count_ * 2 : 1024);
        for (size_t i = 0; i < count_; i++) bigger[i] = pk_[(head_ + i) & (count_ - 1)];
        pk_.swap(bigger);
        head_ = 0;
    }
    pk_[(head_ + count_++) & (pk_.size() - 1)] = p;
}

Chunk* Ring::find_spill() {
    if (!spill_ || !disk_ok_) return nullptr;
    // Solo bloques completos: el que contiene end_ todavía se está escribiendo.
    size_t sealed = (size_t)(end_ / kChunk - base_);
    for (size_t i = 0; i < sealed && ch0_ + i < ch_.size(); i++) {
        Chunk* c = ch_[ch0_ + i];
        if (c->mem && !c->on_disk) return c;
    }
    return nullptr;
}

bool Ring::spill_pending() {
    Guard g(m_);
    return find_spill() != nullptr;
}

bool Ring::spill_one() {
    Chunk* c;
    uint32_t slot;
    {
        Guard g(m_);
        c = find_spill();
        if (!c) return false;
        if (free_slots_.empty()) {
            slot = next_slot_++;
        } else {
            slot = free_slots_.back();
            free_slots_.pop_back();
        }
        c->pins++;
    }
    bool ok = store_->write(slot, c->mem);
    Guard g(m_);
    c->pins--;
    if (ok) {
        c->slot = slot;
        c->on_disk = true;
    } else {
        free_slots_.push_back(slot);
        disk_ok_ = false;  // se sigue en RAM, limitado por kMaxMemChunks
    }
    settle(c);
    return ok;
}

bool Ring::snapshot(int64_t start, int64_t end, Clip& out) {
    Guard g(m_);
    if (sps_.empty()) return false;
    size_t mask = pk_.size() - 1, key = count_;
    for (size_t i = 0; i < count_; i++) {
        const Packet& p = pk_[(head_ + i) & mask];
        if (p.flags != kKey) continue;
        if (p.pts > start && key != count_) break;
        if (p.pts <= end) key = i;
    }
    if (key == count_) return false;

    out.start = pk_[(head_ + key) & mask].pts;
    out.end = end;
    out.lo = UINT64_MAX;
    out.hi = 0;
    for (size_t i = 0; i < count_; i++) {
        const Packet& p = pk_[(head_ + i) & mask];
        if (p.pts < out.start || p.pts > end) continue;
        if (!(p.flags & kAudio) && i < key) continue;
        (p.flags & kAudio ? out.audio : out.video).push_back(p);
        if (p.off < out.lo) out.lo = p.off;
        if (p.off + p.size > out.hi) out.hi = p.off + p.size;
    }
    for (uint64_t k = out.lo / kChunk; k * kChunk < out.hi; k++) {
        Chunk* c = ch_[ch0_ + (size_t)(k - base_)];
        c->pins++;
        out.parts.push_back({c, c->mem, c->slot});
    }
    out.sps = sps_;
    out.pps = pps_;
    out.width = width_;
    out.height = height_;
    return true;
}

const uint8_t* Ring::read(const Clip& clip, size_t i, uint8_t* tmp) {
    const Clip::Part& p = clip.parts[i];
    if (p.mem) return p.mem;
    return store_->read(p.slot, tmp) ? tmp : nullptr;
}

void Ring::release(Clip& clip) {
    Guard g(m_);
    for (Clip::Part& p : clip.parts) {
        p.chunk->pins--;
        settle(p.chunk);
    }
    clip.parts.clear();
}
