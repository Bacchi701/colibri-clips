// Suma en una sola pista el sonido del equipo y el del micrófono.
//
// Cada fuente llega a ráfagas y con su propio reloj. Aquí se colocan en una línea
// de tiempo común, y donde no hay datos queda silencio.
//
// Este archivo no depende de Windows para poder probarlo en cualquier sistema.
#pragma once
#include <stdint.h>
#include <string.h>
#include <algorithm>

constexpr int kRate = 48000;

struct Ramp {  // volumen al empezar y al terminar un trozo de sonido
    float from = 1, to = 1;
};

class Mixer {
public:
    enum Source { kSystem, kMic };
    // 1,4 s: lo que guarda Windows (1 s) y lo que se espera a una fuente que calla.
    static constexpr int64_t kSize = 65536;
    static constexpr int64_t kLag = kRate * 3 / 10;

    // Dónde sigue una fuente si no se corta. Las posiciones van en fotogramas.
    int64_t next(Source s) const { return std::max(pos_[s], read_); }

    // n fotogramas en estéreo que empezaron a sonar en `at`. Con data == nullptr, silencio.
    // La voz va por el centro, porque hay micrófonos que solo usan uno de los dos
    // canales, y con el volumen que se pida.
    void add(Source s, int64_t at, const int16_t* data, int64_t n, Ramp volume = {}) {
        // Los relojes no son iguales: solo se corta cuando el desfase es grande. El
        // micrófono se coloca según cuándo llega, que es menos exacto.
        const int64_t drift = kRate * (s == kSystem ? 3 : 6) / 100, follow = next(s);
        if (at - follow <= drift && follow - at <= drift) at = follow;
        int64_t skip = std::clamp<int64_t>(follow - at, 0, n);
        at += skip;
        n = std::min(n - skip, read_ + kSize - at);
        if (n <= 0) return;
        pos_[s] = at + n;
        if (!data) return;
        data += skip * 2;
        int16_t* out = mix_ + (at - read_) * 2;
        const float step = (volume.to - volume.from) / (float)n;
        float gain = volume.from;
        for (int64_t i = 0; i < n * 2; i += 2) {
            int left = data[i], right = data[i + 1];
            if (s == kMic) left = right = (int)((float)((left + right) / 2) * (gain += step));
            out[i] = (int16_t)std::clamp(out[i] + left, -32768, 32767);
            out[i + 1] = (int16_t)std::clamp(out[i + 1] + right, -32768, 32767);
        }
    }

    // Hasta dónde se puede entregar ya: lo que tienen todas las fuentes. A la que
    // calla se la espera kLag, porque Windows no manda nada si no suena nada.
    int64_t ready(int64_t now, bool mic) const {
        return std::max(mic ? std::min(pos_[kSystem], pos_[kMic]) : pos_[kSystem], now - kLag);
    }

    // Entrega a sink(muestras, fotogramas) lo que hay hasta `until`.
    template <class Sink>
    void take(int64_t until, Sink sink) {
        while (read_ < until) {
            int64_t n = std::min(until - read_, kSize), had = used(), left = std::max<int64_t>(had - n, 0);
            sink((const int16_t*)mix_, n);
            memmove(mix_, mix_ + n * 2, (size_t)left * 4);
            memset(mix_ + left * 2, 0, (size_t)(had - left) * 4);
            read_ += n;
        }
    }

    void reset() {
        memset(mix_, 0, (size_t)used() * 4);
        read_ = pos_[kSystem] = pos_[kMic] = 0;
    }

private:
    int64_t used() const { return std::max(next(kSystem), next(kMic)) - read_; }  // el resto está a cero

    int16_t mix_[kSize * 2] = {};
    int64_t read_ = 0;     // hasta aquí ya se ha entregado
    int64_t pos_[2] = {};  // hasta dónde ha llegado cada fuente
};
