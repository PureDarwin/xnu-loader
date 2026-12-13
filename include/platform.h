#ifndef XNU_LOADER_PLATFORM_H
#define XNU_LOADER_PLATFORM_H

#if defined(__aarch64__)

// some boards never come back from WFI outside their vendor kernel (msm8916 under lk2nd loses
// the core, not even the watchdog resets it), so XNU_LOADER_NO_WFI waits with WFE instead
#if defined(XNU_LOADER_NO_WFI)
#define XNU_LOADER_WAIT "wfe"
#else
#define XNU_LOADER_WAIT "wfi"
#endif

// BCM2837 is described by its own code (mailbox, no usable DTB), every other board by the firmware DTB
// qemuvirt, sun50i and sg2002 only pick the no-DTB defaults and keep their old arm-io window
#if defined(XNU_LOADER_PLATFORM_QEMUVIRT) || defined(XNU_LOADER_PLATFORM_SUN50I) || \
    defined(XNU_LOADER_PLATFORM_SG2002) || defined(XNU_LOADER_PLATFORM_SC8280XP) || defined(XNU_LOADER_PLATFORM_YOGA_SLIM7X)
#undef XNU_LOADER_PLATFORM_GENERIC
#define XNU_LOADER_PLATFORM_GENERIC 1
#endif

#if (defined(XNU_LOADER_PLATFORM_BCM2837) + defined(XNU_LOADER_PLATFORM_GENERIC)) != 1
#error "aarch64 needs exactly one of XNU_LOADER_PLATFORM_BCM2837 or a generic platform"
#endif

// the cortex-a53 boards run a 4k-page kernel, everything else the 16k one
#if defined(XNU_LOADER_PLATFORM_SUN50I) || defined(XNU_LOADER_PLATFORM_SG2002)
#undef XNU_LOADER_KERNEL_4K
#define XNU_LOADER_KERNEL_4K 1
#endif

// DRAM base for placing the kernel and /chosen dram-base, 0 on BCM2837, from the DTB elsewhere
#if defined(XNU_LOADER_PLATFORM_BCM2837)
#define XNU_LOADER_RAM_BASE 0ULL
#else
#include "fdt_board.h"
#define XNU_LOADER_RAM_BASE (g_board.ram_base)
#endif

#endif // __aarch64__

#endif // XNU_LOADER_PLATFORM_H
