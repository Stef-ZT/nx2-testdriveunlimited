// PAL Direct3D 9: the game's device as guest COM objects that keep D3D state and lockable CPU copies of resources,
// and send everything that changes the picture to a renderer through a command ring in shared memory
// (port/vk/d3d_vk.cpp consumes it on its own thread). Without a renderer attached the packets are dropped.
#pragma once
#include "pal_com.h"

#include "d3d_ring_ops.h"

// The renderer's view of the ring (exported to JavaScript): base address, size, write and read offsets, frames.
struct D3dRing
{
    uint32_t data, size;
    volatile uint32_t write, read;     // byte offsets; the renderer advances read
    volatile uint32_t frames_sent, frames_done;
    uint32_t enabled;                  // set by the host when a renderer consumes the ring
};
D3dRing* pal_d3d_ring();
void pal_d3d_enable_ring(uint32_t bytes);

const PalEntry* pal_d3d9_entries();    // Direct3DCreate9
const char* pal_d3d9_adapter_name();
const PalEntry* pal_d3dx_entries();    // pal_d3dx.cpp: the D3DX functions the game imports

// for D3DX (pal_d3dx.cpp): create a texture on a device object and fill a level
uint32_t pal_d3d_create_texture(uint32_t device, uint32_t kind, uint32_t w, uint32_t h, uint32_t depth,
                                uint32_t levels, uint32_t usage, uint32_t fmt, uint32_t pool);
void pal_d3d_fill_level(uint32_t texture, uint32_t face, uint32_t level, const uint8_t* data, uint32_t bytes);
uint32_t pal_d3d_format_bytes(uint32_t fmt, uint32_t w, uint32_t h, uint32_t* row_pitch, uint32_t* rows);
