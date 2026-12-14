#include "console.h"
#include "serial.h"
#include <stdarg.h>

// format once, then write to the EFI console while boot services live and to the serial UART (COM1 on x86)
// the UART works across ExitBootServices, so a serial cable captures the whole boot
static BOOLEAN log_screen_off;

// a graphical boot keeps the log on serial so only the logo reaches the screen
VOID log_screen_quiet(VOID) {
// arm64-virt has its PL011 as ConOut, the Yoga has only the panel
#if (!defined(__aarch64__) && !defined(__riscv)) || defined(XNU_LOADER_PLATFORM_YOGA_SLIM7X)
  log_screen_off = TRUE;
  if (ST != NULL && ST->ConOut != NULL)
    uefi_call_wrapper(ST->ConOut->ClearScreen, 1, ST->ConOut);
#endif
}

static VOID log_emit(CONST CHAR16 *fmt, va_list args) {
  CHAR16 buf[512];

  VSPrint(buf, sizeof(buf), (CHAR16 *)fmt, args);

  if (!log_screen_off && ST != NULL && ST->ConOut != NULL)
    uefi_call_wrapper(ST->ConOut->OutputString, 2, ST->ConOut, buf);

#if !defined(__aarch64__) && !defined(__riscv)
  serial_put16(buf);
#endif
  // AAVMF's arm64-virt ConOut already is the PL011, so writing the UART here would duplicate lines
}

VOID log_info(CONST CHAR16 *fmt, ...) {
  va_list args;
  va_start(args, fmt);
  log_emit(fmt, args);
  va_end(args);
}

VOID log_error(CONST CHAR16 *fmt, ...) {
  va_list args;
  va_start(args, fmt);
  log_emit(fmt, args);
  va_end(args);
}
