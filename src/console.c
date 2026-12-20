#include "console.h"
#include "fbcon.h"
#include "fileio.h"
#include "serial.h"
#include <stdarg.h>

// ConOut draws into the same framebuffer as fbcon on most firmware, so it is
// skipped while fbcon is on. Apple's pre-2015 ConOut never shows, keep it there.
static BOOLEAN g_conout = TRUE;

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

  if (!log_screen_off && g_conout && ST != NULL && ST->ConOut != NULL)
    uefi_call_wrapper(ST->ConOut->OutputString, 2, ST->ConOut, buf);

  // with a mirrored board framebuffer the line reaches the screen through the serial path
  if (!fbcon_mirrors_serial())
    fbcon_puts16(buf);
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

#if defined(__x86_64__)
static BOOLEAN wcs_contains(CONST CHAR16 *s, CONST CHAR16 *needle) {
  if (!s)
    return FALSE;
  for (; *s; s++) {
    UINTN i = 0;
    while (needle[i] && s[i] == needle[i])
      i++;
    if (!needle[i])
      return TRUE;
  }
  return FALSE;
}
#endif

// Value of an fbcon=0 or fbcon=1 word in boot-args.txt, -1 if there is none.
static INTN boot_args_fbcon(CONST CHAR8 *s, UINTN len) {
  static CONST CHAR8 key[] = "fbcon=";
  INTN want = -1;

  for (UINTN i = 0; i + sizeof(key) - 1 < len; i++) {
    if (i != 0 && s[i - 1] != ' ' && s[i - 1] != '\t' && s[i - 1] != '\n')
      continue;
    UINTN j = 0;
    while (key[j] && s[i + j] == key[j])
      j++;
    if (key[j])
      continue;
    if (s[i + j] == '0')
      want = 0;
    else if (s[i + j] == '1')
      want = 1;
  }
  return want;
}

VOID console_fb_init(AppContext *ctx) {
  BOOLEAN apple = FALSE;
  INTN want = -1;
  FileBuffer args = {0};
  UINT32 w = 0, h = 0, scale = 0;

  // a graphical boot keeps the screen for the logo
  if (log_screen_off)
    return;
#if defined(__x86_64__)
  apple = wcs_contains(ctx->st->FirmwareVendor, L"Apple");
#endif

  // boot-args.txt is parsed again later for the kernel, this only peeks at fbcon=.
  if (!EFI_ERROR(file_read_all_from_any_volume(
          ctx, L"\\EFI\\BOOT\\boot-args.txt", &args, NULL))) {
    want = boot_args_fbcon((CONST CHAR8 *)args.data, args.size);
    file_free(ctx, &args);
  }

  if (want == 0 || (want == -1 && !apple))
    return;
  if (!fbcon_attach_gop(ctx->bs)) {
    log_info(L"fbcon: no linear GOP framebuffer, staying off\r\n");
    return;
  }
  g_conout = apple;
  fbcon_info(&w, &h, &scale);
  log_info(L"fbcon: %ux%u scale %u, %s, firmware \"%s\"\r\n", w, h, scale,
           want == 1 ? L"fbcon=1" : L"Apple firmware",
           ctx->st->FirmwareVendor ? ctx->st->FirmwareVendor : L"?");
}

VOID console_fb_stop(VOID) {
  fbcon_stop();
  g_conout = TRUE;
}
