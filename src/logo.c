#include "boot.h"
#include "pd_logo.h"

// the graphical boot screen: black with the PureDarwin mark, xnu then draws its bar below
// the mark is a fifth of the screen height, centred a little above the middle
static void draw_logo(UINT64 base, UINT64 display, UINT64 depth, UINT64 width, UINT64 height,
                      UINT64 row_bytes) {
  UINT32 *fb;
  UINT32 pitch, size, ox, oy, x, y;

  if (display != GRAPHICS_MODE || depth != 32)
    return;

  fb = (UINT32 *)(UINTN)(base & ~3ULL);
  pitch = (UINT32)(row_bytes / 4);
  if (!fb || !width || !height)
    return;

  for (y = 0; y < height; y++) {
    for (x = 0; x < width; x++) {
      fb[y * pitch + x] = 0;
    }
  }

  size = (UINT32)height / 5;
  ox = ((UINT32)width - size) / 2, oy = ((UINT32)height * 45) / 100 - size / 2;
  for (y = 0; y < size; y++) {
    for (x = 0; x < size; x++) {
      UINT32 a = pd_logo_alpha[(y * PD_LOGO_SIZE / size) * PD_LOGO_SIZE + x * PD_LOGO_SIZE / size];

      fb[(oy + y) * pitch + ox + x] = (a << 16) | (a << 8) | a;
    }
  }
}

void boot_draw_logo(boot_args *args) {
  if (!args)
    return;
  draw_logo(args->Video.v_baseAddr, args->Video.v_display, args->Video.v_depth,
            args->Video.v_width, args->Video.v_height, args->Video.v_rowBytes);
}

#if defined(__aarch64__) || defined(__riscv)
// arm64's Boot_Video has its own field order and widths
void arm64_boot_draw_logo(arm64_boot_args *args) {
  if (!args)
    return;
  draw_logo(args->Video.v_baseAddr, args->Video.v_display, args->Video.v_depth,
            args->Video.v_width, args->Video.v_height, args->Video.v_rowBytes);
}
#endif
