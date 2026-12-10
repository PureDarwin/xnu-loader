#ifndef XNU_LOADER_RAMLOG_H
#define XNU_LOADER_RAMLOG_H

#include "common.h"

// a console for boards with no reachable UART: every byte the loader prints also goes into a DRAM
// ring that survives a warm reset (PSCI SYSTEM_RESET or a watchdog bite), read back on the next boot
// DRAM loses a few bits across the reset, so there are RAMLOG_COPIES copies and a reader takes the
// bitwise majority, built in with -DXNU_LOADER_RAMLOG=<phys base>
// each copy is RAMLOG_COPY_SIZE bytes: u32 magic, u32 head (bytes ever written), u32 data size,
// u32 boot count, then the ring, byte n at data[n % data size]
#define RAMLOG_MAGIC     0x4c524450U // "PDRL"
#define RAMLOG_COPIES    8
#define RAMLOG_COPY_SIZE 0x10000
#define RAMLOG_HEADER    16
#define RAMLOG_SIZE      (RAMLOG_COPIES * RAMLOG_COPY_SIZE)

// progress marks after the rings: RAMLOG_COPIES u32 slots, RAMLOG_MARK_STRIDE apart
// the entry stub writes 'P' '1' 'B' 'R', kernel_arm64_main the later ones
#define RAMLOG_MARKS_OFFSET RAMLOG_SIZE
#define RAMLOG_MARK_STRIDE  0x1000
#define RAMLOG_TOTAL        (RAMLOG_SIZE + RAMLOG_COPIES * RAMLOG_MARK_STRIDE)

#if defined(XNU_LOADER_RAMLOG)
VOID ramlog_init(VOID);
VOID ramlog_putc(CHAR8 c);
VOID ramlog_mark(CHAR8 c);
#endif

#endif
