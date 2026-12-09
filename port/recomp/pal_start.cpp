// Start-up progress for the log (World Racing: no game-state probes yet).
#include "guest_mem.h"
#include "pal.h"

PalBoot g_pal_boot;
void pal_boot_stage(uint32_t stage)
{
    if (stage > g_pal_boot.stage) g_pal_boot.stage = stage;
}
void pal_start_quick() { fnv_host_log("[start] no quick start for World Racing\n"); }
void pal_console_line(const char*) {}
void pal_start_tick(FnvCpu&) {}
