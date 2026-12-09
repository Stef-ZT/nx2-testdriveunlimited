// FNV_P(a): guest address -> host address for pointers the platform layer hands on, where guest 0 must stay a null
// pointer (FNV_G maps 0 to the guest block's first byte). Generated code never needs it.
#pragma once
#include "fnv_recomp.h"
#ifndef FNV_P
#define FNV_P(a) ((uint32_t)(a) ? FNV_G(a) : (uintptr_t)0)
#endif
