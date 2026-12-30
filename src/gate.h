// Calla el ruido de fondo del micrófono: le baja el volumen mientras nadie habla.
//
// Windows también lo quita, pero para eso analiza el sonido sin parar y gasta CPU todo
// el día. Aquí solo se mira lo fuerte que suena cada centésima de segundo.
//
// Este archivo no depende de Windows para poder probarlo en cualquier sistema.
#pragma once
#include "mixer.h"

class Gate {
public:
    static constexpr int64_t kBlock = kRate / 100;  // 10 ms

    // Volumen que le toca a un trozo de n fotogramas en estéreo, de hasta kBlock.
    Ramp next(const int16_t* pcm, int64_t n) {
        int64_t sum = 0, square = 0;
        for (int64_t i = 0; i < n * 2; i += 2) {
            const int v = (pcm[i] + pcm[i + 1]) / 2;
            sum += v;
            square += v * v;
        }
        const double mean = (double)sum / (double)n;
        zero_ += (mean - zero_) / 10;  // hay aparatos que en silencio no dan cero
        const double energy = (double)square / (double)n - 2 * zero_ * mean + zero_ * zero_;

        // El fondo es lo más bajo que se oye, y sube poco a poco (6 dB por segundo) por si cambia.
        noise_ = std::clamp(std::min(energy, noise_ * (1 + 3e-5 * (double)n)), kMinNoise, kMaxNoise);
        open_ = energy > noise_ * kVoice ? kHold : std::max<int64_t>(open_ - n, 0);
        const float from = gain_;
        gain_ = open_ ? 1 : std::max(kClosed, from - (float)n / kFade);
        return {from, gain_};
    }

private:
    static constexpr double kMinNoise = 10, kMaxNoise = 34000;  // -80 y -45 dB: más fuerte ya no es fondo
    static constexpr double kVoice = 16;                        // la voz va 12 dB por encima del fondo
    static constexpr int64_t kHold = kRate * 4 / 10;            // lo que espera tras la última palabra
    static constexpr float kFade = kRate / 5.f;                 // y lo que tarda en bajar
    static constexpr float kClosed = .05f;                      // -26 dB

    double zero_ = 0, noise_ = kMinNoise;
    int64_t open_ = kHold;
    float gain_ = 1;
};
