#ifndef SERIAL_H
#define SERIAL_H

#include "common.h"

// minimal 16550 driver on raw port I/O, so it keeps working after ExitBootServices takes ConOut away
// log_info/log_error mirror here so a serial cable captures the whole boot

// program the UART: 115200 baud, 8 data bits, no parity, 1 stop bit, FIFOs on
VOID serial_init(VOID);

// re-apply that programming without the banner, ExitBootServices can leave the port silent
VOID serial_reinit(VOID);

// emit a NUL-terminated narrow string (used for raw byte output)
VOID serial_puts8(CONST CHAR8 *s);

// emit a NUL-terminated wide string, narrowing each unit to a byte
VOID serial_put16(CONST CHAR16 *s);

// emit an unpadded uppercase hex value (no "0x" prefix)
VOID serial_puthex(UINT64 v);

// trace points for the post-ExitBootServices handoff where log_info() is silent, straight to the UART
VOID serial_trace(CONST CHAR8 *tag, UINT64 v);
VOID serial_mark(CONST CHAR8 *tag);

#endif
