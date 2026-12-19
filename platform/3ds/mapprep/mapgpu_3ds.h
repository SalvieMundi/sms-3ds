// The maps' drawing on the console's GPU (#89, mapgpu_3ds.cpp): mapprep's MapprepGpuDraw, and the end of
// its citro3d session (call before pica_init starts the renderer's).
#pragma once
#include "mapprep.h"

bool mapGpuDraw(const MapGpuJob* job, MapGpuTimes* times);
void mapGpuEnd();
// Whether the texture pack holds the texture with GX level 0 gx (bytes long, GX format fmt) ready-made
bool mapGpuHas(const uint8_t* gx, size_t bytes, uint32_t fmt);
