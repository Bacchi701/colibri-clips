#pragma once
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <algorithm>
#include "ring.h"

constexpr int64_t kSecond = 10000000;  // unidades de 100 ns

// Reloj común de vídeo y audio (QPC en unidades de 100 ns).
int64_t qpc_to_100ns(int64_t ticks);
int64_t now100();

constexpr UINT WM_APP_STATUS = WM_APP + 1;
constexpr UINT WM_APP_MIC = WM_APP + 5;  // resultado de abrir el micrófono
enum Status : WPARAM {
    kRecording,    // comprime la GPU
    kSoftware,     // no hay codificador por hardware
    kWrongGpu,     // portátil con dos GPU: hay que abrir la app en la integrada
    kVideoFailed,
};

enum : LONG { kSystemSound = 1, kMicSound = 2 };

struct Context {
    Ring* ring;
    HWND window;
    HANDLE stop;
    wchar_t monitor[32];  // vacío: monitor principal
    int max_height;
    int fps;
    int mbps;  // 0: automático
    HANDLE audio;         // despierta al hilo de sonido
    volatile LONG sound;  // qué sonido se graba
    int mic_volume;       // en tanto por ciento
};

DWORD WINAPI video_thread(void* context);
DWORD WINAPI audio_thread(void* context);  // no termina: acaba con el programa
