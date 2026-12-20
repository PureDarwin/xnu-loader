/* fbcon.c - the loader's log drawn on the framebuffer, for firmware whose ConOut never reaches the
 * screen (pre-2015 Apple EFI) and for boards with no reachable uart.
 * UW ttyp0 8x16 glyphs, doubled into 16x32 cells on framebuffers 2000 pixels wide or more.
 * The screen scrolls one text row at a time, redrawing only the cells whose glyph changes. */
#include <efi.h>
#include <efilib.h>
#include "fbcon.h"
#include "font_ttyp0.h"

#define MAX_COLS 320
#define MAX_ROWS 128
#define FG_LEVEL 0xd0
#define GLYPH_QMARK ('?' - 0x20)

static EFI_GRAPHICS_OUTPUT_PROTOCOL *gop;
static UINT32 gop_mode;
static UINT64 fb_base;
static UINT32 fb_pitch, fb_w, fb_h, scale, cols, rows, col, row;
static UINT32 fg, bg;
static BOOLEAN active;
// a raw framebuffer from board code: no firmware console, so the serial log is drawn here
static BOOLEAN mirror;
// Glyph index of every cell, 0 is a space. Lets a scroll skip unchanged cells.
static UINT8 text[MAX_ROWS][MAX_COLS];

// the cpu writes may sit in the cache with the mmu on, the display reads memory
static VOID clean_range(volatile UINT32 *start, volatile UINT32 *end) {
#if defined(__aarch64__)
  for (UINT64 a = (UINT64)(UINTN)start & ~63ULL; a < (UINT64)(UINTN)end; a += 64)
    __asm__ volatile("dc cvac, %0" : : "r"(a) : "memory");
  __asm__ volatile("dsb sy" : : : "memory");
#else
  (VOID)start;
  (VOID)end;
#endif
}

static volatile UINT32 *fb_row(UINT32 y) {
  return (volatile UINT32 *)(UINTN)(fb_base + (UINT64)y * fb_pitch);
}

static VOID setup(UINT64 base, UINT32 pitch, UINT32 width, UINT32 height) {
  fb_base = base;
  fb_pitch = pitch;
  fb_w = width;
  fb_h = height;
  // a phone panel is 1080 wide and over 2000 tall, single size glyphs are about 1 mm there
  scale = width >= 2000 || height >= 2000 ? 2 : 1;
  cols = width / (8 * scale);
  rows = height / (16 * scale);
  if (cols > MAX_COLS)
    cols = MAX_COLS;
  if (rows > MAX_ROWS)
    rows = MAX_ROWS;
  col = row = 0;
  for (UINT32 r = 0; r < MAX_ROWS; r++)
    for (UINT32 c = 0; c < MAX_COLS; c++)
      text[r][c] = 0;
  // Start from a clean screen, firmware logos and old text would mix with ours.
  for (UINT32 y = 0; y < fb_h; y++) {
    volatile UINT32 *p = fb_row(y);
    for (UINT32 x = 0; x < fb_w; x++)
      p[x] = bg;
    clean_range(p, p + fb_w);
  }
  active = cols != 0 && rows != 0;
}

static UINT32 mask_level(UINT32 mask, UINT32 level) {
  return (UINT32)(((UINT64)mask * level / 0xff) & mask);
}

// Takes the current mode of g, FALSE if it has no 32 bit linear framebuffer.
static BOOLEAN attach(EFI_GRAPHICS_OUTPUT_PROTOCOL *g) {
  gop = NULL;
  active = FALSE;
  mirror = FALSE;
  if (!g->Mode || !g->Mode->Info || !g->Mode->FrameBufferBase)
    return FALSE;

  EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *info = g->Mode->Info;
  switch (info->PixelFormat) {
  case PixelBlueGreenRedReserved8BitPerColor:
  case PixelRedGreenBlueReserved8BitPerColor:
    // Gray is the same in both byte orders.
    fg = 0xff000000U | (FG_LEVEL << 16) | (FG_LEVEL << 8) | FG_LEVEL;
    bg = 0xff000000U;
    break;
  case PixelBitMask: {
    EFI_PIXEL_BITMASK *m = &info->PixelInformation;
    // Only 32 bit pixels, a 16 bit mode would need other stores.
    if (((m->RedMask | m->GreenMask | m->BlueMask | m->ReservedMask) >> 24) == 0)
      return FALSE;
    fg = mask_level(m->RedMask, FG_LEVEL) | mask_level(m->GreenMask, FG_LEVEL) |
         mask_level(m->BlueMask, FG_LEVEL);
    bg = 0;
    break;
  }
  default:
    // PixelBltOnly has no framebuffer to draw into.
    return FALSE;
  }

  gop = g;
  gop_mode = g->Mode->Mode;
  setup(g->Mode->FrameBufferBase, info->PixelsPerScanLine * 4,
        info->HorizontalResolution, info->VerticalResolution);
  return active;
}

BOOLEAN fbcon_attach_gop(EFI_BOOT_SERVICES *bs) {
  EFI_GRAPHICS_OUTPUT_PROTOCOL *g = NULL;

  if (!bs || EFI_ERROR(uefi_call_wrapper(bs->LocateProtocol, 3,
          &gEfiGraphicsOutputProtocolGuid, NULL, (VOID **)&g)) || !g)
    return FALSE;
  return attach(g);
}

VOID fbcon_set(UINT64 base, UINT32 pitch, UINT32 width, UINT32 height) {
  gop = NULL;
  fg = 0xffffffffU;
  bg = 0xff000000U;
  setup(base, pitch, width, height);
  mirror = active;
}

static VOID draw_cell(UINT32 cx, UINT32 cy, UINT8 glyph) {
  CONST UINT8 *bits = font_ttyp0_8x16[glyph];
  UINT32 cw = 8 * scale, ch = 16 * scale;

  for (UINT32 gy = 0; gy < ch; gy++) {
    UINT32 b = bits[gy / scale];
    volatile UINT32 *p = fb_row(cy * ch + gy) + cx * cw;
    for (UINT32 gx = 0; gx < cw; gx++)
      p[gx] = (b << (gx / scale)) & 0x80 ? fg : bg;
    clean_range(p, p + cw);
  }
}

static VOID put_cell(UINT32 cx, UINT32 cy, UINT8 glyph) {
  if (text[cy][cx] == glyph)
    return;
  text[cy][cx] = glyph;
  draw_cell(cx, cy, glyph);
}

// Moves every row up by one. Reading the framebuffer back is slow on real
// hardware, so the rows are redrawn from the text copy instead.
static VOID scroll(VOID) {
  for (UINT32 r = 0; r + 1 < rows; r++)
    for (UINT32 c = 0; c < cols; c++)
      put_cell(c, r, text[r + 1][c]);
  for (UINT32 c = 0; c < cols; c++)
    put_cell(c, rows - 1, 0);
}

static VOID newline(VOID) {
  col = 0;
  if (row + 1 < rows)
    row++;
  else
    scroll();
}

static UINT8 glyph_index(UINT32 ch) {
  if (ch >= 0x20 && ch <= 0x7e)
    return (UINT8)(ch - 0x20);
  if (ch >= 0xa0 && ch <= 0xff)
    return (UINT8)(ch - 0xa0 + 95);
  return GLYPH_QMARK;
}

static VOID put_char(UINT32 ch) {
  if (ch == '\r') {
    col = 0;
    return;
  }
  if (ch == '\n') {
    newline();
    return;
  }
  if (ch == '\t') {
    do
      put_char(' ');
    while (col % 8 && col < cols);
    return;
  }
  if (col >= cols)
    newline();
  put_cell(col++, row, glyph_index(ch));
}

static BOOLEAN ready(VOID) {
  if (!active)
    return FALSE;
  // The loader may switch GOP modes later (boot_probe_video), follow it.
  if (gop && gop->Mode && gop->Mode->Mode != gop_mode)
    attach(gop);
  return active;
}

VOID fbcon_putc(CHAR8 c) {
  if (ready())
    put_char((UINT8)c);
}

VOID fbcon_puts16(CONST CHAR16 *s) {
  if (!s || !ready())
    return;
  while (*s)
    put_char(*s++);
}

BOOLEAN fbcon_active(VOID) {
  return active;
}

BOOLEAN fbcon_mirrors_serial(VOID) {
  return active && mirror;
}

VOID fbcon_stop(VOID) {
  active = FALSE;
}

VOID fbcon_info(UINT32 *width, UINT32 *height, UINT32 *scale_out) {
  if (width)
    *width = fb_w;
  if (height)
    *height = fb_h;
  if (scale_out)
    *scale_out = scale;
}
