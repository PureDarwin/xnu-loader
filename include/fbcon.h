/* fbcon.h - the loader's log drawn on the framebuffer, see fbcon.c */
#ifndef FBCON_H
#define FBCON_H

#include <efi.h>

// Use the firmware's GOP framebuffer, FALSE if there is no linear one.
BOOLEAN fbcon_attach_gop(EFI_BOOT_SERVICES *bs);
// Use a raw x8r8g8b8 framebuffer handed over by board code.
VOID fbcon_set(UINT64 base, UINT32 pitch, UINT32 width, UINT32 height);
VOID fbcon_putc(CHAR8 c);
VOID fbcon_puts16(CONST CHAR16 *s);
BOOLEAN fbcon_active(VOID);
// TRUE on a framebuffer from fbcon_set, serial output is drawn too and the log path skips fbcon
BOOLEAN fbcon_mirrors_serial(VOID);
// Stop drawing, the framebuffer belongs to the kernel from here on.
VOID fbcon_stop(VOID);
// Describe the current framebuffer for the log.
VOID fbcon_info(UINT32 *width, UINT32 *height, UINT32 *scale);

#endif
