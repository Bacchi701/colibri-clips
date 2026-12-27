// Escribe un clip del búfer como MP4 (H.264 + AAC) sin recodificar.
#pragma once
#include "ring.h"

struct Output {
    virtual bool write(const void* data, uint32_t size) = 0;
};

bool write_mp4(Ring& ring, const Clip& clip, Output& out);
