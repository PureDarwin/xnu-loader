#include "common.h"
#include "app.h"
#include "boot.h"
#include "console.h"
#include "fileio.h"
#include "inflate.h"
#include "macho.h"
#include "jump.h"
#include "serial.h"
#include "platform.h"

// the loader's main flow for x86_64, ia32 and arm64, riscv64 has its own copy in riscv64.c
// efi_main runs the stages at the bottom of this file in order

// the command line when there is no boot-args.txt
#define DEFAULT_BOOT_ARGS "-v debug=0x219 -nogzalloc_mode keepsyms=1 serial=3 gopconsole=1"

// boot keys are polled 25 times 20ms apart, half a second in all
#define BOOT_KEY_POLLS        25
#define BOOT_KEY_POLL_US      20000

// largest single Read(), some firmware fails one read of a whole large file
#define FILE_READ_CHUNK       0x1000000

// arm64 placement gives up after this many L2 blocks
#define PLACEMENT_TRIES       64ULL

// x86 stages the kernel anywhere below 2GB, the copy after ExitBootServices moves it
#define X86_STAGING_MAX_ADDR  0x7FFFFFFF
// where x86 XNU wants its unslid image, the copy puts it here plus kslide
#define X86_KERNEL_PHYS       0x100000ULL

// the kernel's first stack, below 4GB, its top 16 bytes left free
#define KERNEL_STACK_MAX_ADDR 0xFFFFFFFFULL
#define KERNEL_STACK_PAGES    16
#define KERNEL_STACK_TOP_PAD  16

// 64KB at XNU_MEMMAP_PHYS for the relocated memory map
#define MEMMAP_RESERVED_PAGES 16
// XNU's zone limit on memory map descriptors, more only earns a warning
#define XNU_MEMMAP_MAX_DESCRIPTORS 128

// mach_header_64 flag kc-builder sets on a kernel collection
#define MH_DYLIB_IN_CACHE     0x80000000u

// the jump target, set after ExitBootServices. on x86 the copy and the jump run on
// another stack (finish_boot_and_jump), so they go through globals rather than locals
static VOID   *g_jump_entry;
static UINT64  g_jump_args;
static VOID   *g_jump_stack;

#if defined(PD_ARCH_X86)
// the staged kernel and where finish_boot_and_jump copies it
static UINT64  g_copy_src;
static UINT64  g_copy_dst;
static UINT64  g_copy_bytes;

// a stripe along the bottom of the screen for each step after the firmware is gone, the only
// sign of progress on a machine without a serial port. row 0 is the lowest, boot.c uses 4 to 8
static UINT64 g_fb_base;
static UINT32 g_fb_pitch, g_fb_w, g_fb_h;

// off for now, the stripes cover console text on real hardware
#define PD_FB_STRIPES 0

// 16 lines per stripe, the last 4 left as a gap
#define FB_STRIPE_HEIGHT 16
#define FB_STRIPE_GAP    4

// row and colour (0xAARRGGBB) of each step here
#define STRIPE_EBS_RETURNED   0, 0xffff0000   // red, ExitBootServices returned
#define STRIPE_COPY_START     1, 0xffffff00   // yellow, about to copy the kernel
#define STRIPE_COPY_VERIFIED  2, 0xff00ff00   // green, copy landed, jumping
#define STRIPE_FATAL          3, 0xffff00ff   // magenta, stopped for good

VOID fb_stripe(UINT32 row, UINT32 colour)
{
  if (!PD_FB_STRIPES || !g_fb_base || g_fb_h < FB_STRIPE_HEIGHT * (row + 2)) return;
  for (UINT32 y = g_fb_h - FB_STRIPE_HEIGHT * (row + 1);
       y < g_fb_h - FB_STRIPE_HEIGHT * row - FB_STRIPE_GAP; y++) {
    volatile UINT32 *line = (volatile UINT32 *)(UINTN)(g_fb_base + (UINT64)y * g_fb_pitch);
    for (UINT32 x = 0; x < g_fb_w; x++) line[x] = colour;
  }
}
#endif

// TRUE when the command line already has an rd= word
static BOOLEAN boot_args_has_rd(const CHAR8 *args) {
  if (!args)
    return FALSE;
  for (const CHAR8 *p = args; *p; p++) {
    if ((p == args || p[-1] == ' ') && p[0] == 'r' && p[1] == 'd' && p[2] == '=')
      return TRUE;
  }
  return FALSE;
}

// held at power-on like a Mac's command keys: V boots verbose with the text console kept live, S single-user
// keys typed during the firmware are buffered, so a short poll catches them
static VOID boot_keys_apply(AppContext *ctx, CONST CHAR8 **cmdline, BOOLEAN *owned) {
  EFI_INPUT_KEY key;
  BOOLEAN verbose = FALSE, single = FALSE;
  CHAR8 *copy = NULL;
  UINTN len = 0, i, extra;

  if (ST == NULL || ST->ConIn == NULL)
    return;
  for (i = 0; i < BOOT_KEY_POLLS; i++) {
    while (!EFI_ERROR(uefi_call_wrapper(ST->ConIn->ReadKeyStroke, 2, ST->ConIn, &key))) {
      if (key.UnicodeChar == L'v' || key.UnicodeChar == L'V')
        verbose = TRUE;
      if (key.UnicodeChar == L's' || key.UnicodeChar == L'S')
        single = TRUE;
    }
    uefi_call_wrapper(ctx->bs->Stall, 1, BOOT_KEY_POLL_US);
  }

  // a flag the command line already has is not added twice
  verbose = verbose && !boot_cmdline_has_flag(*cmdline, (const CHAR8 *)"-v");
  single = single && !boot_cmdline_has_flag(*cmdline, (const CHAR8 *)"-s");
  if (!verbose && !single)
    return;
  while ((*cmdline)[len] != '\0')
    len++;
  extra = (verbose ? 16 : 0) + (single ? 3 : 0);
  if (EFI_ERROR(uefi_call_wrapper(ctx->bs->AllocatePool, 3, EfiLoaderData, len + extra + 1, (VOID **)&copy)))
    return;
  CopyMem(copy, *cmdline, len);
  if (verbose) {
    CopyMem(copy + len, " -v gopconsole=1", 16);
    len += 16;
  }
  if (single) {
    CopyMem(copy + len, " -s", 3);
    len += 3;
  }
  copy[len] = '\0';
  if (*owned)
    app_free_pool(ctx, (VOID *)(UINTN)*cmdline);
  *cmdline = copy, *owned = TRUE;
  log_info(L"boot keys: using \"%a\"\r\n", copy);
}

#if defined(__aarch64__)
// days from 1970-01-01 to a proleptic Gregorian date
static INT64 days_from_civil(INT64 y, UINT32 m, UINT32 d) {
  y -= m <= 2;
  INT64 era = (y >= 0 ? y : y - 399) / 400;
  UINT32 yoe = (UINT32)(y - era * 400);
  UINT32 doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  UINT32 doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + (INT64)doe - 719468;
}

// arm64 XNU has no RTC driver on most boards, so the firmware clock goes over as pdtime=
// A clock in local time with no zone (the Windows default) is taken as UTC
static VOID boot_time_apply(AppContext *ctx, CONST CHAR8 **cmdline, BOOLEAN *owned) {
  EFI_TIME t;
  CHAR8 num[24], *copy = NULL;
  UINTN len = 0, n = 0;
  INT64 secs;

  for (CONST CHAR8 *p = *cmdline; *p; p++) {
    if ((p == *cmdline || p[-1] == ' ') && CompareMem(p, "pdtime=", 7) == 0)
      return;
  }
  if (ST == NULL || ST->RuntimeServices == NULL ||
      EFI_ERROR(uefi_call_wrapper(ST->RuntimeServices->GetTime, 2, &t, NULL)) ||
      t.Year < 1970 || t.Month < 1 || t.Month > 12 || t.Day < 1 || t.Day > 31)
    return;
  secs = days_from_civil(t.Year, t.Month, t.Day) * 86400 + t.Hour * 3600 + t.Minute * 60 + t.Second;
  if (t.TimeZone != EFI_UNSPECIFIED_TIMEZONE)
    secs += (INT64)t.TimeZone * 60;
  if (secs <= 0)
    return;
  do {
    num[n++] = (CHAR8)('0' + secs % 10);
    secs /= 10;
  } while (secs > 0 && n < sizeof(num));

  while ((*cmdline)[len] != '\0')
    len++;
  if (EFI_ERROR(uefi_call_wrapper(ctx->bs->AllocatePool, 3, EfiLoaderData, len + 8 + n + 1, (VOID **)&copy)))
    return;
  CopyMem(copy, *cmdline, len);
  CopyMem(copy + len, " pdtime=", 8);
  len += 8;
  while (n > 0)
    copy[len++] = num[--n];
  copy[len] = '\0';
  if (*owned)
    app_free_pool(ctx, (VOID *)(UINTN)*cmdline);
  *cmdline = copy, *owned = TRUE;
  log_info(L"firmware clock: %04u-%02u-%02u %02u:%02u:%02u, zone %d\r\n", t.Year, t.Month, t.Day,
           t.Hour, t.Minute, t.Second, (INT32)t.TimeZone);
}
#endif

// appends a space unless the command line has rd= already. unused, its call in
// prepare_handoff is commented out until a ramdisk root works
__attribute__((unused))
static EFI_STATUS append_ramdisk_boot_arg(
    AppContext *ctx, const CHAR8 **cmdline, BOOLEAN *owned) {
  const CHAR8 suffix[] = " ";
  UINTN len = 0;
  CHAR8 *copy = NULL;

  if (!ctx || !cmdline || !*cmdline || !owned)
    return EFI_INVALID_PARAMETER;
  if (boot_args_has_rd(*cmdline))
    return EFI_SUCCESS;

  while ((*cmdline)[len] != '\0')
    len++;
  UINTN suffix_len = sizeof(suffix) - 1;
  EFI_STATUS status = app_alloc_pool(ctx, len + suffix_len + 1, (VOID **)&copy);
  if (EFI_ERROR(status))
    return status;

  CopyMem(copy, *cmdline, len);
  CopyMem(copy + len, suffix, suffix_len + 1);
  if (*owned)
    app_free_pool(ctx, (VOID *)(UINTN)*cmdline);
  *cmdline = copy;
  *owned = TRUE;
  return EFI_SUCCESS;
}

#if defined(__aarch64__)
// Apple's trust caches, merged and laid out as XNU reads them from /chosen/memory-map/TrustCache
// without the file the loader keeps publishing an empty static module. only the size matters
// here, it sets the slack below the kernel, the boot_args code copies the data later
static VOID load_trustcache(AppContext *ctx) {
  EFI_FILE_PROTOCOL *root = NULL;
  FileBuffer file = {0};
  EFI_STATUS status;

  ctx->trustcache_slack = XNU_BOOTINFO_ALIGN;
  status = app_open_self_volume(ctx, &root);
  if (!EFI_ERROR(status)) {
    status = file_read_all(ctx, root, L"\\trustcache.bin", &file);
    uefi_call_wrapper(root->Close, 1, root);
  }
  if (EFI_ERROR(status) || file.size < 8) {
    log_info(L"no trustcache.bin (%r); using an empty static trust cache\r\n", status);
    return;
  }
  ctx->trustcache_data = file.data;
  ctx->trustcache_size = file.size;
  ctx->trustcache_slack = (file.size + XNU_BOOTINFO_ALIGN - 1) & ~(XNU_BOOTINFO_ALIGN - 1);
  log_info(L"trustcache.bin: %lu bytes\r\n", (UINT64)file.size);
}
#endif

// in FILE_READ_CHUNK pieces, *done_out says how far it got
static EFI_STATUS read_all(EFI_FILE_PROTOCOL *file, UINT8 *dst, UINTN size, UINTN *done_out) {
  EFI_STATUS status = EFI_SUCCESS;
  UINTN done = 0;
  while (done < size) {
    UINTN chunk = size - done > FILE_READ_CHUNK ? FILE_READ_CHUNK : size - done;
    status = uefi_call_wrapper(file->Read, 3, file, &chunk, dst + done);
    if (EFI_ERROR(status) || chunk == 0)
      break;
    done += chunk;
  }
  *done_out = done;
  if (done == size)
    return EFI_SUCCESS;
  return EFI_ERROR(status) ? status : EFI_END_OF_FILE;
}

#if defined(XNU_LOADER_HANG_WDT)
// the entry stub's hang watchdog (kernel/arm64.c), identity mapped
#if defined(XNU_LOADER_HANG_WDT_TEGRA)
#define HANG_WDT_RESTART_REG  (XNU_LOADER_HANG_WDT + 0x108)   // WDT0_CMD, start restarts the count
#else
#define HANG_WDT_RESTART_REG  (XNU_LOADER_HANG_WDT + 0x04)    // WDT_RST
#endif

// a long inflate under that watchdog: restart its count
static VOID ramdisk_inflate_tick(VOID) {
  *(volatile UINT32 *)(UINTN)HANG_WDT_RESTART_REG = 1;
}
#define RAMDISK_INFLATE_TICK ramdisk_inflate_tick
#else
#define RAMDISK_INFLATE_TICK NULL
#endif

#if defined(__aarch64__)
// arm64 xnu hands everything above topOfKernelData to the vm, so try to keep the ramdisk
// right after the boot-info block where topOfKernelData can cover it like iboot does
// storage stays empty when no slot is free
static VOID ramdisk_alloc_after_bootinfo(AppContext *ctx, UINTN size, LowMemBuffer *storage) {
  UINTN pages = (size + EFI_PAGE_SIZE - 1) >> EFI_PAGE_SHIFT;
  for (EFI_PHYSICAL_ADDRESS at = XNU_BOOTINFO_END;
       at < XNU_BOOTINFO_END + PLACEMENT_TRIES * XNU_L2_BLOCK_SIZE;
       at = (at + XNU_L2_BLOCK_SIZE) & ~(XNU_L2_BLOCK_SIZE - 1)) {
    EFI_PHYSICAL_ADDRESS try_at = at;
    if (!EFI_ERROR(uefi_call_wrapper(ctx->bs->AllocatePages, 4,
            AllocateAddress, EfiLoaderData, pages, &try_at))) {
      storage->ptr = (VOID *)(UINTN)try_at;
      storage->phys = try_at;
      storage->size = size;
      storage->pages = pages;
      break;
    }
  }
}
#endif

// the ramdisk's pages: after the boot-info block on arm64 if it fits, else low memory
static EFI_STATUS ramdisk_alloc(AppContext *ctx, UINTN size, LowMemBuffer *storage) {
#if defined(__aarch64__)
  ramdisk_alloc_after_bootinfo(ctx, size, storage);
  return storage->ptr ? EFI_SUCCESS
                      : lowmem_alloc_pages(ctx, size, EfiLoaderData, storage);
#else
  return lowmem_alloc_pages(ctx, size, EfiLoaderData, storage);
#endif
}

// read straight into the pages the kernel will use, a second copy of a live-media ramdisk would not fit below 4GB.
// ramdisk.img.gz is the same image gzipped, for a boot path that can only carry a small one (an lk2nd boot image)
// no ramdisk, or an empty one, is not an error
static EFI_STATUS load_ramdisk(AppContext *ctx) {
  EFI_FILE_PROTOCOL *root = NULL, *file = NULL;
  LowMemBuffer storage = {0};
  UINTN size = 0, packed_size = 0;
  UINT8 *packed = NULL;
  BOOLEAN gz = FALSE;
  EFI_STATUS status;

  status = app_open_self_volume(ctx, &root);
  if (!EFI_ERROR(status)) {
    status = file_open(root, L"\\ramdisk.img", EFI_FILE_MODE_READ, 0, &file);
    if (EFI_ERROR(status)) {
      gz = !EFI_ERROR(file_open(root, L"\\ramdisk.img.gz", EFI_FILE_MODE_READ, 0, &file));
      if (gz)
        status = EFI_SUCCESS;
    }
    uefi_call_wrapper(root->Close, 1, root);
  }
  if (!EFI_ERROR(status))
    status = file_get_size(file, &size);
  if (!EFI_ERROR(status) && gz && size) {
    // the compressed copy only lives until it is inflated into the ramdisk pages
    packed_size = size;
    status = uefi_call_wrapper(ctx->bs->AllocatePool, 3, EfiLoaderData, packed_size, (VOID **)&packed);
    if (!EFI_ERROR(status)) {
      UINTN got = 0;
      status = read_all(file, packed, packed_size, &got);
    }
    size = EFI_ERROR(status) ? 0 : gzip_size(packed, packed_size);
    if (!EFI_ERROR(status) && size == 0)
      log_error(L"ramdisk.img.gz is not a gzip stream\r\n");
    log_info(L"ramdisk.img.gz: %lu bytes, %lu inflated\r\n", (UINT64)packed_size, (UINT64)size);
  }

  if (EFI_ERROR(status)) {
    if (file)
      uefi_call_wrapper(file->Close, 1, file);
    if (packed)
      uefi_call_wrapper(ctx->bs->FreePool, 1, packed);
    log_info(L"no ramdisk.img found (%r); continuing without RAMDisk\r\n", status);
    return EFI_SUCCESS;
  }

  if (size == 0) {
    uefi_call_wrapper(file->Close, 1, file);
    if (packed)
      uefi_call_wrapper(ctx->bs->FreePool, 1, packed);
    log_info(L"ramdisk.img is empty; continuing without RAMDisk\r\n");
    return EFI_SUCCESS;
  }

  status = ramdisk_alloc(ctx, size, &storage);
  if (EFI_ERROR(status)) {
    uefi_call_wrapper(file->Close, 1, file);
    if (packed)
      uefi_call_wrapper(ctx->bs->FreePool, 1, packed);
    log_error(L"failed to allocate %lu bytes of RAMDisk pages: %r\r\n", (UINT64)size, status);
    return status;
  }

  if (gz) {
    UINTN out = gzip_inflate(packed, packed_size, (UINT8 *)storage.ptr, size, RAMDISK_INFLATE_TICK);
    uefi_call_wrapper(ctx->bs->FreePool, 1, packed);
    uefi_call_wrapper(file->Close, 1, file);
    if (out != size) {
      lowmem_free(ctx, &storage);
      log_error(L"ramdisk.img.gz: inflated %lu of %lu bytes, corrupt stream\r\n", (UINT64)out, (UINT64)size);
      return EFI_COMPROMISED_DATA;
    }
  } else {
    UINTN done = 0;
    status = read_all(file, (UINT8 *)storage.ptr, size, &done);
    uefi_call_wrapper(file->Close, 1, file);
    if (EFI_ERROR(status)) {
      lowmem_free(ctx, &storage);
      log_error(L"reading ramdisk.img failed at %lu of %lu: %r\r\n", (UINT64)done, (UINT64)size, status);
      return status;
    }
  }

  ctx->ramdisk_phys = storage.phys;
  ctx->ramdisk_size = (UINT64)(storage.pages << EFI_PAGE_SHIFT);
  log_info(L"loaded ramdisk.img RAMDisk phys=0x%lx size=0x%lx\r\n",
           (UINT64)ctx->ramdisk_phys, ctx->ramdisk_size);
  return EFI_SUCCESS;
}

#if defined(__aarch64__)
// every regular file in \EFI\BOOT\firmware goes into pages placed like the ramdisk's, the kernel finds them
// in /chosen/memory-map as Firmware-<name>. a missing directory is not an error and one bad file skips only itself
static VOID load_firmware(AppContext *ctx) {
  EFI_FILE_PROTOCOL *root = NULL, *dir = NULL;
  UINT64 info_buf[128];
  UINT64 total = 0;
  EFI_STATUS status;

  status = app_open_self_volume(ctx, &root);
  if (!EFI_ERROR(status)) {
    status = file_open(root, L"\\EFI\\BOOT\\firmware", EFI_FILE_MODE_READ, 0, &dir);
    uefi_call_wrapper(root->Close, 1, root);
  }
  if (EFI_ERROR(status)) {
    log_info(L"no firmware directory (%r); continuing without firmware\r\n", status);
    return;
  }

  for (;;) {
    EFI_FILE_INFO *info = (EFI_FILE_INFO *)info_buf;
    UINTN info_size = sizeof(info_buf);
    EFI_FILE_PROTOCOL *file = NULL;
    LowMemBuffer storage = {0};
    FirmwareFile *fw;
    UINTN len, size, done = 0;

    status = uefi_call_wrapper(dir->Read, 3, dir, &info_size, info);
    if (EFI_ERROR(status) || info_size == 0)
      break;
    if ((info->Attribute & EFI_FILE_DIRECTORY) || info->FileSize == 0)
      continue;
    if (ctx->firmware_count == FIRMWARE_MAX_FILES) {
      log_info(L"firmware %s skipped, too many files\r\n", info->FileName);
      continue;
    }
    if (total + info->FileSize > FIRMWARE_MAX_BYTES) {
      log_info(L"firmware %s skipped, over the %lu MB limit\r\n", info->FileName,
               FIRMWARE_MAX_BYTES >> 20);
      continue;
    }

    // the property name holds 31 characters
    fw = &ctx->firmware[ctx->firmware_count];
    CopyMem(fw->name, "Firmware-", 9);
    len = 9;
    for (CONST CHAR16 *c = info->FileName; *c && *c <= 0x7E && len < sizeof(fw->name) - 1; c++)
      fw->name[len++] = (CHAR8)*c;
    if (info->FileName[len - 9] != 0) {
      log_info(L"firmware %s skipped, name is not plain ASCII or is too long\r\n", info->FileName);
      continue;
    }
    fw->name[len] = 0;

    size = (UINTN)info->FileSize;
    status = file_open(dir, info->FileName, EFI_FILE_MODE_READ, 0, &file);
    if (!EFI_ERROR(status))
      status = ramdisk_alloc(ctx, size, &storage);
    if (!EFI_ERROR(status))
      status = read_all(file, (UINT8 *)storage.ptr, size, &done);
    if (file)
      uefi_call_wrapper(file->Close, 1, file);
    if (EFI_ERROR(status)) {
      lowmem_free(ctx, &storage);
      log_error(L"firmware %s skipped: %r\r\n", info->FileName, status);
      continue;
    }

    fw->phys = storage.phys;
    fw->size = size;
    fw->alloc_size = (UINT64)(storage.pages << EFI_PAGE_SHIFT);
    ctx->firmware_count++;
    total += size;
    log_info(L"loaded firmware %s phys=0x%lx size=0x%lx\r\n", info->FileName, (UINT64)fw->phys, (UINT64)fw->size);
  }
  uefi_call_wrapper(dir->Close, 1, dir);
  if (ctx->firmware_count == 0)
    log_info(L"firmware directory is empty; continuing without firmware\r\n");
}
#endif

#if defined(PD_ARCH_X86)
// on the loader's own stack after ExitBootServices: copy the staged kernel into place, check it landed, jump
static VOID finish_boot_and_jump(VOID *unused) {
  UINT64 *src64 = (UINT64 *)(UINTN)g_copy_src;
  UINT64 *dst64 = (UINT64 *)(UINTN)g_copy_dst;
  UINTN   words = (UINTN)((g_copy_bytes + 7) >> 3);

  (VOID)unused;

  serial_trace((CONST CHAR8 *)"copy src   ", g_copy_src);
  serial_trace((CONST CHAR8 *)"copy dst   ", g_copy_dst);
  serial_trace((CONST CHAR8 *)"copy end   ", g_copy_dst + g_copy_bytes);
  serial_trace((CONST CHAR8 *)"loader sp  ", (UINT64)(UINTN)&words);

  for (UINTN i = 0; i < words; i++)
    dst64[i] = src64[i];

  // on real hardware low memory can be shadowed, decoded elsewhere or unbacked
  // then the stores above vanish and we jump into whatever was already there
  if (dst64[0] != src64[0] || dst64[words - 1] != src64[words - 1]) {
    serial_mark((CONST CHAR8 *)"FATAL kernel copy did not land");
    fb_stripe(STRIPE_FATAL);
    for (;;) { }
  }
  serial_mark((CONST CHAR8 *)"copy verified");
  fb_stripe(STRIPE_COPY_VERIFIED);
  serial_mark((CONST CHAR8 *)"jumping to kernel");

  jump_to_xnu(g_jump_entry, g_jump_args, g_jump_stack);
}
#endif

#if !defined(__riscv)
// base of the boot-info block, common.h's XNU_BOOTINFO_BASE. x86 finds free memory for it
// (place_bootinfo_in_free_memory), arm64 puts it right after the kernel image (place_bootinfo_after_kernel)
EFI_PHYSICAL_ADDRESS g_xnu_bootinfo_base;
#endif

#if defined(__aarch64__)
// the kernel starts with MMU and caches off, so anything still dirty in the D-cache is invisible to it
// under KVM that showed up as firmware page tables on the exception vector page
static VOID arm64_clean_to_poc(UINT64 base, UINT64 size) {
  UINT64 ctr, line;

  if (size == 0)
    return;
  __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
  line = 4ULL << ((ctr >> 16) & 0xf);   // CTR_EL0.DminLine is log2 of the line in words
  for (UINT64 a = base & ~(line - 1); a < base + size; a += line)
    __asm__ volatile("dc civac, %0" : : "r"(a) : "memory");
  __asm__ volatile("dsb sy" : : : "memory");
}
#endif

// the guard holds the boot-info block's pages so no other allocation lands there
// until boot_build_args, which allocates the block itself, needs them
static EFI_STATUS ReserveBootInfoGuard(AppContext *ctx,
                                       EFI_PHYSICAL_ADDRESS *guard_base,
                                       UINTN *guard_pages) {
  EFI_PHYSICAL_ADDRESS base = XNU_BOOTINFO_BASE;
  UINTN pages = (UINTN)((XNU_BOOTINFO_END - XNU_BOOTINFO_BASE) >> EFI_PAGE_SHIFT);

  EFI_STATUS status = uefi_call_wrapper(ctx->bs->AllocatePages, 4,
      AllocateAddress, EfiLoaderData, pages, &base);
  if (EFI_ERROR(status)) {
    log_error(L"boot-info guard: AllocateAddress(0x%lx, %lu pages) failed: %r\r\n",
              (UINT64)XNU_BOOTINFO_BASE, (UINT64)pages, status);
    return status;
  }

  *guard_base = base;
  *guard_pages = pages;
  log_info(L"boot-info guard: reserved 0x%lx - 0x%lx\r\n",
           (UINT64)base,
           (UINT64)(base + ((UINT64)pages << EFI_PAGE_SHIFT)));
  return EFI_SUCCESS;
}

// a failed release leaves *guard_pages non-zero, the caller checks that
static VOID ReleaseBootInfoGuard(AppContext *ctx,
                                 EFI_PHYSICAL_ADDRESS *guard_base,
                                 UINTN *guard_pages) {
  if (*guard_pages == 0)
    return;

  EFI_STATUS status = uefi_call_wrapper(ctx->bs->FreePages, 2,
      *guard_base, *guard_pages);
  if (EFI_ERROR(status)) {
    log_error(L"boot-info guard: FreePages(0x%lx, %lu pages) failed: %r\r\n",
              (UINT64)*guard_base, (UINT64)*guard_pages, status);
    return;
  }

  log_info(L"boot-info guard: released for boot_build_args\r\n");
  *guard_base = 0;
  *guard_pages = 0;
}

#if defined(__aarch64__)
// XNU manages one contiguous range from physBase, so it gets the largest run
// of RAM without firmware holes, like sunxi's /memreserve/ secure monitor
static UINT64 g_xnu_window_lo, g_xnu_window_hi;

// after ExitBootServices XNU manages every page of the span it is given
static BOOLEAN is_window_memory(const EFI_MEMORY_DESCRIPTOR *desc) {
  UINT32 type = desc->Type;
#if defined(XNU_LOADER_PLATFORM_YOGA_SLIM7X)
  if ((desc->Attribute & EFI_MEMORY_RUNTIME) || !desc->NumberOfPages)
    return FALSE;
  return type == EfiLoaderCode || type == EfiLoaderData ||
         type == EfiBootServicesCode || type == EfiBootServicesData ||
         type == EfiConventionalMemory;
#else
  return type == EfiLoaderCode || type == EfiLoaderData ||
         type == EfiBootServicesCode || type == EfiBootServicesData ||
         type == EfiRuntimeServicesCode || type == EfiRuntimeServicesData ||
         type == EfiConventionalMemory || type == EfiACPIReclaimMemory ||
         type == EfiACPIMemoryNVS || type == EfiPalCode;
#endif
}

static VOID FindXnuWindow(AppContext *ctx) {
  UINTN map_size = 0, key = 0, desc_size = 0;
  UINT32 desc_ver = 0;
  EFI_MEMORY_DESCRIPTOR *mm = NULL;

  // size query, with room for the descriptors our own pool allocation may add
  uefi_call_wrapper(ctx->bs->GetMemoryMap, 5, &map_size, mm, &key, &desc_size, &desc_ver);
  map_size += desc_size * 4;

  if (EFI_ERROR(uefi_call_wrapper(ctx->bs->AllocatePool, 3, EfiLoaderData, map_size, (VOID **)&mm)) || !mm)
    return;

  if (EFI_ERROR(uefi_call_wrapper(ctx->bs->GetMemoryMap, 5, &map_size, mm, &key, &desc_size, &desc_ver))) {
    uefi_call_wrapper(ctx->bs->FreePool, 1, mm);
    return;
  }

  UINTN n = map_size / desc_size;
  for (UINTN i = 0; i < n; i++) {
    EFI_MEMORY_DESCRIPTOR *d = (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)mm + i * desc_size);
    UINT64 lo = d->PhysicalStart, hi = lo + (d->NumberOfPages << EFI_PAGE_SHIFT);
    BOOLEAN grew = TRUE;

    if (!is_window_memory(d))
      continue;

    // the map need not be sorted, keep appending whichever RAM range starts at hi
    while (grew) {
      grew = FALSE;
      for (UINTN j = 0; j < n; j++) {
        EFI_MEMORY_DESCRIPTOR *e = (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)mm + j * desc_size);
        if (is_window_memory(e) && e->PhysicalStart == hi) {
          hi += e->NumberOfPages << EFI_PAGE_SHIFT;
          grew = TRUE;
        }
      }
    }

    if (hi - lo > g_xnu_window_hi - g_xnu_window_lo) {
      g_xnu_window_lo = lo;
      g_xnu_window_hi = hi;
    }
  }

  uefi_call_wrapper(ctx->bs->FreePool, 1, mm);
  log_info(L"xnu window: 0x%lx - 0x%lx\r\n", g_xnu_window_lo, g_xnu_window_hi);
}
#endif

// allocates and zeroes the pages the kernel image is laid out in
// arm64: its final home, at virt_base's offset within an L2 block, as low in the xnu window
// as it fits, with the trust cache slack below and room for the boot-info block above, one allocation
// x86: staging anywhere below 2GB, copied to X86_KERNEL_PHYS after ExitBootServices
EFI_STATUS AllocKernelMemRegion(AppContext *ctx, UINT64 span_bytes, UINT64 virt_base) {
#if defined(__aarch64__)
  UINT64 required_rem = virt_base & (XNU_L2_BLOCK_SIZE - 1);
  UINT64 first = XNU_LOADER_RAM_BASE + XNU_L2_BLOCK_SIZE + required_rem;

  FindXnuWindow(ctx);
#if defined(XNU_LOADER_PLATFORM_YOGA_SLIM7X)
  if (g_xnu_window_hi <= g_xnu_window_lo)
    return EFI_NOT_FOUND;
#endif

  // start inside the window, leaving room below for the trust caches
  UINT64 tc_slack = ctx->trustcache_slack ? ctx->trustcache_slack : XNU_BOOTINFO_ALIGN;
  if (g_xnu_window_lo > XNU_LOADER_RAM_BASE) {
    UINT64 w = (g_xnu_window_lo + tc_slack + XNU_L2_BLOCK_SIZE - 1) & ~(XNU_L2_BLOCK_SIZE - 1);
    if (w + required_rem > first)
      first = w + required_rem;
  }
  // two slacks, one below base for the trust caches, one above to keep the boot-info block inside
  UINTN total_pages = (UINTN)((span_bytes +
                               (XNU_BOOTINFO_END - XNU_BOOTINFO_BASE) +
                               tc_slack + XNU_BOOTINFO_ALIGN +
                               EFI_PAGE_SIZE - 1) >> EFI_PAGE_SHIFT);
  EFI_PHYSICAL_ADDRESS base = 0;
  EFI_STATUS status = EFI_NOT_FOUND;
  for (UINT64 try = first; try < first + PLACEMENT_TRIES * XNU_L2_BLOCK_SIZE; try += XNU_L2_BLOCK_SIZE) {
    // the trust cache pages below the image are part of this allocation,
    // grabbing them separately afterwards fails whenever UEFI already owns them
    base = try - tc_slack;
#if defined(XNU_LOADER_PLATFORM_YOGA_SLIM7X)
    if (base < g_xnu_window_lo || base >= g_xnu_window_hi ||
        total_pages > ((g_xnu_window_hi - base) >> EFI_PAGE_SHIFT))
      break;
#endif
    status = uefi_call_wrapper(ctx->bs->AllocatePages, 4,
      AllocateAddress, EfiLoaderData, total_pages, &base);
    if (!EFI_ERROR(status)) {
      base = try;
      break;
    }
  }
  if (EFI_ERROR(status)) {
    log_error(L"AllocKernelMemRegion: no low-RAM slot for %lu pages: %r\r\n",
              (UINT64)total_pages, status);
    return status;
  }

  SetMem((VOID *)(UINTN)(base - tc_slack),
         (UINTN)((UINT64)total_pages << EFI_PAGE_SHIFT), 0);

  ctx->kernel_region_base = base;
  ctx->kernel_region_end  = base + span_bytes;

  log_info(L"kernel staging: 0x%lx - 0x%lx (%lu pages, low-RAM, virt_base rem 0x%lx)\r\n",
       ctx->kernel_region_base, ctx->kernel_region_end, (UINT64)total_pages, required_rem);
  return EFI_SUCCESS;
#else
  (VOID)virt_base;
  EFI_PHYSICAL_ADDRESS base = X86_STAGING_MAX_ADDR;
  UINTN total_pages = (UINTN)((span_bytes + EFI_PAGE_SIZE - 1) >> EFI_PAGE_SHIFT);

  EFI_STATUS status = uefi_call_wrapper(ctx->bs->AllocatePages, 4,
    AllocateMaxAddress, EfiLoaderData, total_pages, &base);
  if (EFI_ERROR(status)) {
    log_error(L"AllocKernelMemRegion: AllocatePages(%lu pages) failed: %r\r\n",
              (UINT64)total_pages, status);
    return status;
  }

  SetMem((VOID *)(UINTN)base, (UINTN)((UINT64)total_pages << EFI_PAGE_SHIFT), 0);

  ctx->kernel_region_base = base;
  ctx->kernel_region_end  = base + ((UINT64)total_pages << EFI_PAGE_SHIFT);

  log_info(L"kernel staging: 0x%lx - 0x%lx (%lu pages)\r\n",
       ctx->kernel_region_base, ctx->kernel_region_end, (UINT64)total_pages);
  return EFI_SUCCESS;
#endif
}

// everything one boot carries from stage to stage
typedef struct {
  AppContext ctx;
  EFI_HANDLE image;
  CONST CHAR8 *cmdline;
  BOOLEAN cmdline_owned;                   // cmdline is a pool copy to free
  FileBuffer kernel;                       // the kernel file as read
  MachoImage image_info;
  MachoLoadResult load_result;
  EFI_PHYSICAL_ADDRESS bootinfo_guard_base;
  UINTN bootinfo_guard_pages;
  UINT64 entry_vmaddr;
  VOID *host_entry;                        // the entry in the laid out image
  BootArgsState boot_state;
#if defined(__aarch64__)
  arm64_boot_args *arm64_args;
  LowMemBuffer arm64_args_buf;
#endif
  VOID *stack_top;                         // the kernel's first stack
  EFI_PHYSICAL_ADDRESS mm_fixed;           // where the memory map is relocated to
} BootRun;

// boot args and boot keys come first, so a graphical boot is quiet before anything prints
// \EFI\BOOT\boot-args.txt on any volume replaces the default
static VOID read_boot_args(BootRun *b) {
  EFI_STATUS status;
  FileBuffer boot_args_file = {0};
  EFI_STATUS args_status = file_read_all_from_any_volume(
      &b->ctx,
      L"\\EFI\\BOOT\\boot-args.txt",
      &boot_args_file,
      NULL);

  if (!EFI_ERROR(args_status) && boot_args_file.size > 0) {
    UINTN len = boot_args_file.size;
    CHAR8 *bytes = (CHAR8 *)boot_args_file.data;
    // trim trailing CR/LF/whitespace a text editor may have left
    while (len > 0 &&
           (bytes[len - 1] == '\n' || bytes[len - 1] == '\r' ||
            bytes[len - 1] == ' '  || bytes[len - 1] == '\t'))
      len--;

    if (len > 0) {
      CHAR8 *copy = NULL;
      status = uefi_call_wrapper(b->ctx.bs->AllocatePool, 3, EfiLoaderData, len + 1, (VOID **)&copy);
      if (!EFI_ERROR(status)) {
        CopyMem(copy, bytes, len);
        copy[len] = '\0';
        b->cmdline = copy;
        b->cmdline_owned = TRUE;
        log_info(L"boot-args.txt: using \"%a\"\r\n", b->cmdline);
      } else {
        log_error(L"boot-args.txt: AllocatePool failed (%r), using default\r\n", status);
      }
    }
    file_free(&b->ctx, &boot_args_file);
  } else {
    log_info(L"no boot-args.txt found (%r); using default boot args\r\n", args_status);
  }
  boot_keys_apply(&b->ctx, &b->cmdline, &b->cmdline_owned);
#if defined(__aarch64__)
  boot_time_apply(&b->ctx, &b->cmdline, &b->cmdline_owned);
#endif
  if (!boot_cmdline_has_flag(b->cmdline, (const CHAR8 *)"-v"))
    log_screen_quiet();
  boot_save_panic_log(&b->ctx);
}

static VOID log_platform(BootRun *b) {
  log_info(L"XNU EFI loader start\r\n");

#if defined(__aarch64__)
  // TGran16 == 0 means no 16KB granule (hence a 4KB-page kernel), SHA2/SHA1/AES == 0 rule out
  // XNU's accelerated corecrypto assembly, nothing documented about the board is trusted
  {
    UINT64 mmfr0 = 0, isar0 = 0;
    __asm__ volatile ("mrs %0, ID_AA64MMFR0_EL1" : "=r"(mmfr0));
    __asm__ volatile ("mrs %0, ID_AA64ISAR0_EL1" : "=r"(isar0));
    log_info(L"CPU ID_AA64MMFR0_EL1=0x%lx TGran4=%u TGran64=%u TGran16=%u\r\n",
             mmfr0,
             (UINT32)((mmfr0 >> 28) & 0xF),
             (UINT32)((mmfr0 >> 24) & 0xF),
             (UINT32)((mmfr0 >> 20) & 0xF));
    log_info(L"CPU ID_AA64ISAR0_EL1=0x%lx AES=%u SHA1=%u SHA2=%u\r\n",
             isar0,
             (UINT32)((isar0 >> 4) & 0xF),
             (UINT32)((isar0 >> 8) & 0xF),
             (UINT32)((isar0 >> 12) & 0xF));
  }
#endif

  // where the firmware put us, for matching addresses in a crash
  {
    EFI_LOADED_IMAGE *li = NULL;
    if (!EFI_ERROR(app_get_loaded_image(&b->ctx, &li)))
      log_info(L"loader image base=0x%lx size=0x%lx\r\n",
               (UINT64)(UINTN)li->ImageBase, (UINT64)li->ImageSize);
  }
}

// \EFI\BOOT\kernel from the first volume that has it, else TFTP, parsed as Mach-O
// the volume it came from becomes the boot volume
static EFI_STATUS read_kernel(BootRun *b) {
  EFI_STATUS status;
  EFI_HANDLE found_handle = NULL;

  status = file_read_all_from_any_volume(
      &b->ctx,
      L"\\EFI\\BOOT\\kernel",
      &b->kernel,
      &found_handle);

  if (EFI_ERROR(status)) {
    log_info(L"no local kernel file (%r); trying TFTP (netboot)\r\n", status);
    status = file_read_all_via_tftp(&b->ctx, (CONST CHAR8 *)"EFI/BOOT/kernel", &b->kernel);
  }

  if (EFI_ERROR(status)) {
    log_error(L"failed to read kernel from any volume or TFTP: %r\r\n", status);
    return status;
  }
  b->ctx.boot_volume = found_handle;

  log_info(L"kernel size: %lu bytes\r\n", b->kernel.size);

  status = macho_parse(b->kernel.data, b->kernel.size, &b->image_info);
  if (EFI_ERROR(status)) {
    log_error(L"failed to parse Mach-O: %r\r\n", status);
    file_free(&b->ctx, &b->kernel);
    return status;
  }

  status = macho_dump(&b->image_info);
  if (EFI_ERROR(status)) {
    log_error(L"failed to dump Mach-O: %r\r\n", status);
    file_free(&b->ctx, &b->kernel);
    return status;
  }
  return EFI_SUCCESS;
}

#if defined(__aarch64__)
// the trust cache goes in the slack just below the kernel, the boot-info block at the first
// aligned address after it, both inside the staging allocation. the block's pages go back to
// the firmware and are taken again at once as the boot-info guard
static EFI_STATUS place_bootinfo_after_kernel(BootRun *b) {
  EFI_STATUS status;

  if (b->ctx.kernel_region_base < b->ctx.trustcache_slack) {
    log_error(L"trustcache: kernel staging address is too low\r\n");
    file_free(&b->ctx, &b->kernel);
    return EFI_OUT_OF_RESOURCES;
  }
  b->ctx.trustcache_phys = b->ctx.kernel_region_base - b->ctx.trustcache_slack;
  log_info(L"arm64 trustcache page=0x%lx (below kernel)\r\n",
           (UINT64)b->ctx.trustcache_phys);

  g_xnu_bootinfo_base = (b->ctx.kernel_region_end + XNU_BOOTINFO_ALIGN - 1) &
                        ~(EFI_PHYSICAL_ADDRESS)(XNU_BOOTINFO_ALIGN - 1);
  log_info(L"arm64 bootinfo base=0x%lx (after kernel image)\r\n",
           (UINT64)g_xnu_bootinfo_base);
  status = uefi_call_wrapper(b->ctx.bs->FreePages, 2, g_xnu_bootinfo_base,
      (UINTN)((XNU_BOOTINFO_END - XNU_BOOTINFO_BASE) >> EFI_PAGE_SHIFT));
  if (EFI_ERROR(status)) {
    log_error(L"bootinfo: FreePages(0x%lx) failed: %r\r\n",
              (UINT64)g_xnu_bootinfo_base, status);
    file_free(&b->ctx, &b->kernel);
    return status;
  }

  status = ReserveBootInfoGuard(&b->ctx, &b->bootinfo_guard_base, &b->bootinfo_guard_pages);
  if (EFI_ERROR(status)) {
    file_free(&b->ctx, &b->kernel);
    return status;
  }
  return EFI_SUCCESS;
}
#endif

// copy the segments in as one contiguous image, slide it if there is a slide, find the entry
static EFI_STATUS lay_out_kernel(BootRun *b) {
  EFI_STATUS status;

  // single contiguous allocation at phys_base, matching Apple's model
  status = macho_load_segments_contiguous(&b->ctx, &b->image_info, b->ctx.phys_base, &b->load_result);
  if (EFI_ERROR(status)) {
    log_error(L"failed to load segments: %r\r\n", status);
    file_free(&b->ctx, &b->kernel);
    return status;
  }

  if (b->ctx.kslide) {
    status = macho_apply_kaslr_slide(&b->image_info, &b->load_result, b->ctx.kslide);
    if (EFI_ERROR(status)) {
      log_error(L"KASLR: apply slide failed: %r\r\n", status);
      macho_unload_contiguous(&b->ctx, &b->load_result);
      file_free(&b->ctx, &b->kernel);
      return status;
    }
    // XNU rebuilds page tables from its embedded header, slide it too
    status = macho_patch_header_slide(&b->image_info, &b->load_result, b->ctx.kslide);
    if (EFI_ERROR(status)) {
      log_error(L"KASLR: patch embedded header failed: %r\r\n", status);
      macho_unload_contiguous(&b->ctx, &b->load_result);
      file_free(&b->ctx, &b->kernel);
      return status;
    }
  }

  log_info(
      L"loaded image phys_base=0x%lx vm_low=0x%lx span=0x%lx segments=%u\r\n",
      (UINT64)b->load_result.host_base,
      b->load_result.lowest_vmaddr,
      b->load_result.image_size,
      b->load_result.segment_count);

  status = macho_find_entry_vmaddr(&b->image_info, &b->entry_vmaddr);
  if (EFI_ERROR(status)) {
    log_error(L"failed to find entry vmaddr: %r\r\n", status);
    macho_unload_contiguous(&b->ctx, &b->load_result);
    file_free(&b->ctx, &b->kernel);
    return status;
  }

  status = macho_compute_host_entry(&b->load_result, b->entry_vmaddr, &b->host_entry);
  if (EFI_ERROR(status)) {
    log_error(L"failed to compute host entry: %r\r\n", status);
    macho_unload_contiguous(&b->ctx, &b->load_result);
    file_free(&b->ctx, &b->kernel);
    return status;
  }

#ifdef VERBOSE_MACHO
  macho_log_entry_context(&b->image_info, b->entry_vmaddr);
  macho_log_section_host_info(&b->image_info, &b->load_result, "__HIB", "__bootPT");
  macho_dump_entry_bytes(b->host_entry, 32);
#endif // VERBOSE_MACHO

  log_info(L"entry vm=0x%lx -> host=0x%lx\r\n", b->entry_vmaddr, (UINT64)(UINTN)b->host_entry);
  return EFI_SUCCESS;
}

#if defined(PD_ARCH_X86)
#define BOOTINFO_STEP      0x200000ULL
// XNU's early page tables end here, the block has to be inside them
#define BOOTINFO_LIMIT     0x3E000000ULL
// all memory below the block is lost to XNU, so a bigger runtime window than this does not push it up
#define BOOTINFO_MAX_RT    0x4000000ULL
// XNU takes its first page tables, about 2 MB, right behind the block without a look at the memory map
#define BOOTINFO_BEHIND    0x400000ULL

// whether [start, end) is all memory XNU may use, free now or once boot services are gone
static BOOLEAN map_range_usable(const VOID *map, UINTN map_size, UINTN desc_size,
                                UINT64 start, UINT64 end, BOOLEAN free_now) {
  UINT64 found = 0;
  for (UINTN off = 0; off + desc_size <= map_size; off += desc_size) {
    const EFI_MEMORY_DESCRIPTOR *d = (const EFI_MEMORY_DESCRIPTOR *)((const UINT8 *)map + off);
    if (d->Type != EfiConventionalMemory &&
        (free_now || (d->Type != EfiLoaderCode && d->Type != EfiLoaderData &&
                      d->Type != EfiBootServicesCode && d->Type != EfiBootServicesData)))
      continue;
    UINT64 from = d->PhysicalStart > start ? d->PhysicalStart : start;
    UINT64 to = d->PhysicalStart + ((UINT64)d->NumberOfPages << EFI_PAGE_SHIFT);
    if (to > end)
      to = end;
    if (from < to)
      found += to - from;
  }
  return found == end - start;
}

// The lowest free memory above the kernel image and the runtime VAs. Firmware may keep any address
// for itself, AMD boards have ACPI NVS at 0x4000000.
static EFI_STATUS place_bootinfo_in_free_memory(BootRun *b, UINT64 kernel_end) {
  EFI_BOOT_SERVICES *bs = b->ctx.bs;
  EFI_MEMORY_DESCRIPTOR *map = NULL;
  UINTN map_size = 0, key = 0, desc_size = 0;
  UINT32 desc_ver = 0;

  uefi_call_wrapper(bs->GetMemoryMap, 5, &map_size, map, &key, &desc_size, &desc_ver);
  map_size += 8 * desc_size;
  EFI_STATUS status = uefi_call_wrapper(bs->AllocatePool, 3, EfiLoaderData, map_size, (VOID **)&map);
  if (EFI_ERROR(status))
    return status;
  status = uefi_call_wrapper(bs->GetMemoryMap, 5, &map_size, map, &key, &desc_size, &desc_ver);
  if (EFI_ERROR(status)) {
    uefi_call_wrapper(bs->FreePool, 1, map);
    return status;
  }

  UINT64 runtime = 0;
  for (UINTN off = 0; off + desc_size <= map_size; off += desc_size) {
    EFI_MEMORY_DESCRIPTOR *d = (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)map + off);
    if (d->Attribute & EFI_MEMORY_RUNTIME)
      runtime += (UINT64)d->NumberOfPages << EFI_PAGE_SHIFT;
  }
  // one step more, the map can still grow until ExitBootServices
  UINT64 lowest = XNU_RT_VA_BASE + BOOTINFO_STEP;
  if (runtime <= BOOTINFO_MAX_RT)
    lowest += runtime;
  if (lowest < kernel_end)
    lowest = kernel_end;

  UINT64 size = XNU_BOOTINFO_END - XNU_BOOTINFO_BASE;
  UINT64 best = 0;
  for (UINT64 at = (lowest + BOOTINFO_STEP - 1) & ~(BOOTINFO_STEP - 1);
       best == 0 && at + size <= BOOTINFO_LIMIT; at += BOOTINFO_STEP) {
    UINT64 behind = ((at + size + BOOTINFO_STEP - 1) & ~(BOOTINFO_STEP - 1)) + BOOTINFO_BEHIND;
    if (map_range_usable(map, map_size, desc_size, at, at + size, TRUE) &&
        map_range_usable(map, map_size, desc_size, at + size, behind, FALSE))
      best = at;
  }
  uefi_call_wrapper(bs->FreePool, 1, map);

  if (best == 0) {
    log_error(L"boot-info: no free memory between 0x%lx and 0x%lx\r\n", lowest, BOOTINFO_LIMIT);
    return EFI_OUT_OF_RESOURCES;
  }
  g_xnu_bootinfo_base = best;
  log_info(L"boot-info: 0x%lx, runtime regions 0x%lx, kernel end 0x%lx\r\n", best, runtime, kernel_end);
  return EFI_SUCCESS;
}
#endif

// where the kernel lands, its slide, the boot-info block and the entry point
static EFI_STATUS place_kernel(BootRun *b) {
  EFI_STATUS status;

#ifdef KASLR_ENABLED
  b->ctx.kslide = 2 * KASLR_SLIDE_GRANULE;
  log_info(L"KASLR: fixed slide=0x%x\r\n", b->ctx.kslide);
#else
  b->ctx.kslide = 0;
  log_info(L"KASLR: disabled, kslide=0\r\n");
#endif

  // compute the vm range for phys_base before any allocation, as Apple: lo32(lowest_vmaddr) + kslide
  {
    UINT64 lo = 0, hi = 0;
    status = macho_compute_vm_range_pub(&b->image_info, &lo, &hi);
    if (EFI_ERROR(status)) {
      log_error(L"failed to compute vm range: %r\r\n", status);
      file_free(&b->ctx, &b->kernel);
      return status;
    }
    b->ctx.phys_base = (UINT32)lo;  // physical is always unslid, kslide shifts VAs only
    log_info(L"phys_base=0x%lx kslide=0x%x span=0x%lx\r\n",
             (UINT64)b->ctx.phys_base, b->ctx.kslide, hi - lo);
#if defined(PD_ARCH_X86)
    status = place_bootinfo_in_free_memory(b, X86_KERNEL_PHYS + b->ctx.kslide + (hi - lo));
    if (EFI_ERROR(status)) {
      file_free(&b->ctx, &b->kernel);
      return status;
    }
#endif
  }

#if !defined(__aarch64__)
  // x86: reserve the boot-info block before staging can land on it
  // arm64 carves the block out of the staging region afterwards
  status = ReserveBootInfoGuard(&b->ctx, &b->bootinfo_guard_base, &b->bootinfo_guard_pages);
  if (EFI_ERROR(status)) {
    file_free(&b->ctx, &b->kernel);
    return status;
  }
#endif

#if defined(__aarch64__)
  // its size sets the slack below the kernel, so it comes before the allocation
  load_trustcache(&b->ctx);
#endif

  {
    // the range is computed again, its status was checked above
    UINT64 lo2 = 0, hi2 = 0;
    macho_compute_vm_range_pub(&b->image_info, &lo2, &hi2);
    status = AllocKernelMemRegion(&b->ctx, hi2 - lo2, lo2);
  }
  if (EFI_ERROR(status)) {
    log_error(L"AllocKernelMemRegion failed: %r\r\n", status);
    file_free(&b->ctx, &b->kernel);
    return status;
  }
  // phys_base = staging address, on x86 the post-EBS copy moves it to X86_KERNEL_PHYS
  b->ctx.phys_base = b->ctx.kernel_region_base;

#if defined(__aarch64__)
  status = place_bootinfo_after_kernel(b);
  if (EFI_ERROR(status))
    return status;
#endif

  return lay_out_kernel(b);
}

#if defined(__aarch64__)
// the arm64 boot_args on top of the generic ones. XNU manages physBase (the trust cache page)
// to physBase + memSize and believes that over the EFI map, so memSize stays clear of anything not RAM
static EFI_STATUS build_arm64_boot_args(BootRun *b) {
  EFI_STATUS status;
  UINT64 arm64_phys_base = b->ctx.kernel_region_base - b->ctx.trustcache_slack;
  UINT64 arm64_physical_mem_size =
      (XNU_LOADER_RAM_BASE + app_detect_physical_memory_size(&b->ctx))
      - arm64_phys_base;
  // managed memory ends where the window does, before any firmware hole above it
  // the detected size sums RAM around the holes below, so base + size falls short
  if (g_xnu_window_hi > arm64_phys_base)
    arm64_physical_mem_size = g_xnu_window_hi - arm64_phys_base;
  status = arm64_boot_build_args(
      &b->ctx,
      b->cmdline,
      b->load_result.lowest_vmaddr - b->ctx.trustcache_slack,  // virtBase
      arm64_phys_base,                         // physBase, staging is final on arm64
      arm64_physical_mem_size,
      XNU_BOOTINFO_END,                        // topOfKernelData, covers the boot-info block
      (UINT64)(UINTN)b->boot_state.device_tree,
      b->boot_state.device_tree_size,
      &b->arm64_args_buf,
      &b->arm64_args);
  if (EFI_ERROR(status)) {
    log_error(L"failed to build arm64 boot_args: %r\r\n", status);
    return status;
  }
  // QEMU's ramfb sits at the top of RAM and XNU sizes managed pages from physBase/memSize
  // end managed memory at the framebuffer so IOMemoryDescriptor never treats it as RAM
  UINT64 arm64_fb_phys = b->arm64_args->Video.v_baseAddr & ~3ULL;
  if (arm64_fb_phys > arm64_phys_base &&
      arm64_fb_phys <
          arm64_phys_base + arm64_physical_mem_size) {
    arm64_physical_mem_size =
        arm64_fb_phys - arm64_phys_base;
    b->arm64_args->memSize = arm64_physical_mem_size;
  }
  b->arm64_args->memSizeActual = arm64_physical_mem_size;
  // a ramdisk above the boot-info block must stay out of the vm's free pages
  UINT64 top = b->arm64_args->topOfKernelData;
  UINT64 mem_end = arm64_phys_base + arm64_physical_mem_size;
  if (b->ctx.ramdisk_size != 0 && b->ctx.ramdisk_phys >= XNU_BOOTINFO_END &&
      b->ctx.ramdisk_phys + b->ctx.ramdisk_size <= mem_end)
    top = b->ctx.ramdisk_phys + b->ctx.ramdisk_size;
  // firmware files above the boot-info block get the same cover
  for (UINTN i = 0; i < b->ctx.firmware_count; i++) {
    UINT64 end = b->ctx.firmware[i].phys + b->ctx.firmware[i].alloc_size;
    if (b->ctx.firmware[i].phys >= XNU_BOOTINFO_END && end <= mem_end && end > top)
      top = end;
  }
  if (top != b->arm64_args->topOfKernelData)
    b->arm64_args->topOfKernelData = (top + XNU_BOOTINFO_ALIGN - 1) & ~(XNU_BOOTINFO_ALIGN - 1);
  return EFI_SUCCESS;
}
#endif

#ifdef VERBOSE_BOOT
// the handoff values, the last chance to log them before ExitBootServices
static VOID log_handoff(BootRun *b) {
  log_info(L"[D] before exit_boot_services\r\n");
#if defined(__aarch64__)
  log_info(L"boot_args phys = 0x%lx\r\n", (UINT64)(UINTN)b->arm64_args);
  log_info(L"handoff entry_vmaddr=0x%lx host_entry=0x%lx phys_entry=0x%lx\r\n",
           b->entry_vmaddr, (UINT64)(UINTN)b->host_entry, (UINT64)(UINTN)b->host_entry);
  log_info(L"handoff phys_real=0x%lx vm_base=0x%lx\r\n",
           (UINT64)b->ctx.kernel_region_base, b->load_result.lowest_vmaddr);
  log_info(L"handoff physBase=0x%lx topOfKernelData=0x%lx\r\n",
           b->arm64_args->physBase, b->arm64_args->topOfKernelData);
#else
  log_info(L"boot_args phys = 0x%lx\r\n", (UINT64)(UINTN)b->boot_state.args);
  {
    UINT64 handoff_phys_real = X86_KERNEL_PHYS + b->ctx.kslide;
    INT64 handoff_vm_slide = (INT64)handoff_phys_real -
                             (INT64)b->load_result.lowest_vmaddr;
    UINT64 handoff_phys_entry = (UINT64)((INT64)b->entry_vmaddr +
                                         handoff_vm_slide);
    log_info(L"handoff entry_vmaddr=0x%lx host_entry=0x%lx phys_entry=0x%lx\r\n",
             b->entry_vmaddr, (UINT64)(UINTN)b->host_entry, handoff_phys_entry);
    log_info(L"handoff phys_real=0x%lx vm_base=0x%lx kslide=0x%x\r\n",
             handoff_phys_real, b->load_result.lowest_vmaddr, b->ctx.kslide);
    log_info(L"handoff kaddr=0x%lx ksize=0x%x\r\n",
             handoff_phys_real, b->boot_state.args->ksize);
  }
#endif
  log_info(L"stack_top = 0x%lx\r\n",      (UINT64)(UINTN)b->stack_top);
  log_info(L"entry     = 0x%lx\r\n",      (UINT64)(UINTN)b->host_entry);
}
#endif // VERBOSE_BOOT

// everything the kernel is handed: the ramdisk, the memory map, boot args, a stack and the logo
static EFI_STATUS prepare_handoff(BootRun *b) {
  EFI_STATUS status;

  status = load_ramdisk(&b->ctx);
  if (EFI_ERROR(status))
    return status;
#if defined(__aarch64__)
  load_firmware(&b->ctx);
#endif

  // boot_build_args allocates the boot-info block itself, so the guard comes off first
  ReleaseBootInfoGuard(&b->ctx, &b->bootinfo_guard_base, &b->bootinfo_guard_pages);
  if (b->bootinfo_guard_pages != 0) {
    file_free(&b->ctx, &b->kernel);
    return EFI_DEVICE_ERROR;
  }

  status = boot_collect_memory_map(&b->ctx, &b->boot_state);
  if (EFI_ERROR(status)) {
    log_error(L"failed to collect memory map: %r\r\n", status);
    return status;
  }

  // disabled until things work right
  //if (b->ctx.ramdisk_size != 0) {
  //  status = append_ramdisk_boot_arg(&b->ctx, &b->cmdline, &b->cmdline_owned);
  //  if (EFI_ERROR(status)) {
  //    log_error(L"failed to append rd=md0: %r\r\n", status);
  //    return status;
  //  }
  //}

  status = boot_build_args(&b->ctx, b->cmdline, &b->load_result, &b->boot_state);
  if (EFI_ERROR(status)) {
    log_error(L"failed to build boot_args: %r\r\n", status);
    return status;
  }

#if defined(__aarch64__)
  status = build_arm64_boot_args(b);
  if (EFI_ERROR(status))
    return status;
#endif

  // boot_args has its own copy of the command line by now
  if (b->cmdline_owned)
    app_free_pool(&b->ctx, (VOID *)(UINTN)b->cmdline);

  EFI_PHYSICAL_ADDRESS stack_base = KERNEL_STACK_MAX_ADDR;
  UINTN stack_pages = KERNEL_STACK_PAGES;

  status = uefi_call_wrapper(
      b->ctx.bs->AllocatePages, 4,
      AllocateMaxAddress,
      EfiLoaderData,
      stack_pages,
      &stack_base);
  if (EFI_ERROR(status)) {
    log_error(L"failed to allocate stack: %r\r\n", status);
    return status;
  }

  b->stack_top = (VOID *)((UINT8 *)(UINTN)stack_base +
                          (stack_pages << EFI_PAGE_SHIFT) - KERNEL_STACK_TOP_PAD);

#ifdef VERBOSE_BOOT
#if defined(__aarch64__)
  arm64_boot_log_args(b->arm64_args);
#else
  boot_log_args(&b->boot_state);
#endif
#endif // VERBOSE_BOOT

  // 16 pages (64KB) of the boot-info block (>= 0x100000) for the relocated memory map
  // so the map XNU walks survives pmap_lowmem_finalize (see XNU_BOOTINFO_BASE)
  b->mm_fixed = XNU_MEMMAP_PHYS;
  status = uefi_call_wrapper(b->ctx.bs->AllocatePages, 4,
      AllocateAddress, EfiLoaderData, MEMMAP_RESERVED_PAGES, &b->mm_fixed);
  if (EFI_ERROR(status)) {
    log_error(L"reloc: failed to alloc mmap pages: %r\r\n", status);
    return status;
  }

#ifdef VERBOSE_BOOT
  log_handoff(b);
#endif

#if defined(XNU_LOADER_PLATFORM_YOGA_SLIM7X)
  // last thing before the handoff, so no later log line lands on the boot screen
  arm64_boot_draw_logo(b->arm64_args);
#endif
#if !defined(__aarch64__) && !defined(__riscv)
  // last thing before the handoff, so no later log line lands on the boot screen
  boot_draw_logo(b->boot_state.args);
#if defined(PD_ARCH_X86)
  // the stripes are a verbose boot's, a normal boot keeps the logo clean
  if (b->boot_state.args->Video.v_depth == 32 &&
      boot_cmdline_has_flag((const CHAR8 *)b->boot_state.args->CommandLine, (const CHAR8 *)"-v")) {
    g_fb_base = b->boot_state.args->Video.v_baseAddr & ~3ULL;
    g_fb_pitch = b->boot_state.args->Video.v_rowBytes;
    g_fb_w = b->boot_state.args->Video.v_width;
    g_fb_h = b->boot_state.args->Video.v_height;
  }
#endif
#endif

  return EFI_SUCCESS;
}

static EFI_STATUS leave_firmware(BootRun *b) {
  EFI_STATUS status;

  // the kernel owns the framebuffer from here, the log above is already drawn
  console_fb_stop();

  // no logging after this point
  status = exit_boot_services_retry(&b->ctx, b->image, &b->boot_state);
  if (EFI_ERROR(status)) {
    log_error(L"ExitBootServices failed: %r\r\n", status);
    return status;
  }

  serial_mark((CONST CHAR8 *)"exit_boot_services returned");
#if defined(PD_ARCH_X86)
  fb_stripe(STRIPE_EBS_RETURNED);
#endif

  return EFI_SUCCESS;
}

// kc-builder turns the kernel's own header into the MH_FILESET header and sets MH_DYLIB_IN_CACHE,
// so the KC header is the fileoff 0 segment (__TEXT). __HIB sits lower in vmaddr, so phys_real/vm_base
// point elsewhere, see kc-tools/src/fileset.c. XNU rebases the KC in i386_init only when
// KC_hdrs_vaddr is set, and no KASLR reloc pass may run on a KC (kslide is 0)
static VOID set_kc_header(BootRun *b, UINT64 phys_real, UINT64 vm_base) {
  if (b->image_info.header->flags & MH_DYLIB_IN_CACHE) {
    for (UINT32 si = 0; si < b->load_result.segment_count; si++) {
      if (b->load_result.segments[si].fileoff == 0) {
        // same vmaddr->physical delta the loader used for every segment (anchored to the lowest vmaddr)
        b->boot_state.args->KC_hdrs_vaddr =
            phys_real + (b->load_result.segments[si].vmaddr - vm_base);
        break;
      }
    }
  }
}

// relocate the memory map to mm_fixed, loader and boot services memory become free,
// and same-type neighbours are coalesced to stay within XNU's zone limit
static VOID relocate_memory_map(BootRun *b) {
  UINT8 *src = (UINT8 *)(UINTN)b->boot_state.args->MemoryMap;
  UINT8 *dst = (UINT8 *)(UINTN)b->mm_fixed;
  UINTN sz = (UINTN)b->boot_state.args->MemoryMapSize;
  UINTN dsz = (UINTN)b->boot_state.args->MemoryMapDescriptorSize;

  for (UINTN wi = 0; wi < (sz + 7) / 8; wi++)
    ((UINT64 *)dst)[wi] = ((UINT64 *)src)[wi];

  UINTN n = sz / dsz;
  for (UINTN i = 0; i < n; i++) {
    EFI_MEMORY_DESCRIPTOR *d = (EFI_MEMORY_DESCRIPTOR *)(dst + i * dsz);
    if (d->Type == EfiLoaderCode     ||
        d->Type == EfiLoaderData     ||
        d->Type == EfiBootServicesCode ||
        d->Type == EfiBootServicesData)
      d->Type = EfiConventionalMemory;
  }

  serial_trace((CONST CHAR8 *)"mmap src   ", (UINT64)(UINTN)src);
  serial_trace((CONST CHAR8 *)"mmap dst   ", (UINT64)b->mm_fixed);
  serial_trace((CONST CHAR8 *)"mmap bytes ", (UINT64)sz);
  serial_trace((CONST CHAR8 *)"mmap dsz   ", (UINT64)dsz);
  serial_trace((CONST CHAR8 *)"mmap in    ", (UINT64)n);

  // the relocated map must fit the 16 pages reserved at XNU_MEMMAP_PHYS
  if (sz > MEMMAP_RESERVED_PAGES * EFI_PAGE_SIZE) {
    serial_trace((CONST CHAR8 *)"FATAL mmap exceeds reserved bytes ",
                 (UINT64)(MEMMAP_RESERVED_PAGES * EFI_PAGE_SIZE));
    for (;;) { }
  }

  UINTN out = 0;
  for (UINTN i = 0; i < n; i++) {
    EFI_MEMORY_DESCRIPTOR *cur  = (EFI_MEMORY_DESCRIPTOR *)(dst + i * dsz);
    // `out` is the next free slot, so the previous descriptor is out-1
    EFI_MEMORY_DESCRIPTOR *prev =
        out > 0 ? (EFI_MEMORY_DESCRIPTOR *)(dst + (out - 1) * dsz) : NULL;
    if (prev != NULL &&
        cur->Type      == prev->Type &&
        cur->Attribute == prev->Attribute &&
        cur->PhysicalStart ==
            prev->PhysicalStart + (prev->NumberOfPages << EFI_PAGE_SHIFT)) {
      prev->NumberOfPages += cur->NumberOfPages;
    } else {
      if (out != i) {
        EFI_MEMORY_DESCRIPTOR *slot = (EFI_MEMORY_DESCRIPTOR *)(dst + out * dsz);
        for (UINTN k = 0; k < dsz; k++)
          ((UINT8 *)slot)[k] = ((UINT8 *)cur)[k];
      }
      out++;
    }
  }

  serial_trace((CONST CHAR8 *)"mmap out   ", (UINT64)out);

  if (out > XNU_MEMMAP_MAX_DESCRIPTORS)
    serial_trace((CONST CHAR8 *)"WARNING descriptors exceed XNU limit 128, out=",
                 (UINT64)out);

  b->boot_state.args->MemoryMap     = (UINT32)b->mm_fixed;
  b->boot_state.args->MemoryMapSize = (UINT32)(out * dsz);
}

// after ExitBootServices: nothing here may use firmware services or log to ConOut
static VOID relocate_and_jump(BootRun *b) {
#if defined(PD_ARCH_X86)
  // copy the staged kernel to its slid base 0x100000 + kslide, as boot.efi relocates the image
  // the local relocs patched pstart's own immediates (mov cr3, 0x106000 -> 0x506000), so it runs there
  // i386_vm_init panics "inconsistent slide" unless kaddr - 0x100000 equals kslide
  UINT64 phys_real  = X86_KERNEL_PHYS + b->ctx.kslide;

  UINT64 vm_base = b->load_result.lowest_vmaddr;
  INT64  vm_slide = (INT64)phys_real - (INT64)vm_base;

  VOID *phys_entry = (VOID *)(UINTN)((INT64)b->entry_vmaddr + vm_slide);

  b->boot_state.args->kaddr = (UINT32)phys_real;
  b->boot_state.args->kslide = b->ctx.kslide;
#else
  // arm64 needs none of that, the kernel already sits at kernel_region_base and host_entry points into it
  UINT64 vm_base = b->load_result.lowest_vmaddr;
  UINT64 phys_real = b->ctx.kernel_region_base;
  VOID *phys_entry = b->host_entry;
#endif

  set_kc_header(b, phys_real, vm_base);
  relocate_memory_map(b);

  serial_trace((CONST CHAR8 *)"boot_args  ", (UINT64)(UINTN)b->boot_state.args);
  serial_trace((CONST CHAR8 *)"entry      ", (UINT64)(UINTN)phys_entry);
  serial_trace((CONST CHAR8 *)"stack_top  ", (UINT64)(UINTN)b->stack_top);

  g_jump_entry = phys_entry;
#if defined(__aarch64__)
  g_jump_args  = (UINT64)(UINTN)b->arm64_args;
#else
  g_jump_args  = (UINT64)(UINTN)b->boot_state.args;
#endif
  g_jump_stack = b->stack_top;

#if defined(PD_ARCH_X86)
  // the kernel goes to 0x100000 below XNU_BOOTINFO_BASE, a big enough one overwrites boot_args, DT and map
  // the only symptom is an early hang and nothing else checks this
  if (phys_real + b->load_result.image_size > XNU_BOOTINFO_BASE) {
    serial_trace((CONST CHAR8 *)"FATAL kernel overruns bootinfo at ",
                 XNU_BOOTINFO_BASE);
    fb_stripe(STRIPE_FATAL);
    for (;;) { }
  }

  g_copy_src   = b->ctx.kernel_region_base;
  g_copy_dst   = phys_real;
  g_copy_bytes = b->load_result.image_size;

  // some firmware keeps its stack in the low memory the copy overwrites
  {
    UINT64 probe = (UINT64)(UINTN)&phys_real;
    serial_trace((CONST CHAR8 *)"firmware sp", probe);
    if (probe >= phys_real && probe < phys_real + b->load_result.image_size)
      serial_mark((CONST CHAR8 *)"NOTE firmware stack is inside the copy destination, switching stacks");
  }

  // do the copy from a stack we own, clear of the destination
  fb_stripe(STRIPE_COPY_START);
  pd_call_on_stack(b->stack_top, finish_boot_and_jump, NULL);
#else
  // kernel image with its trust-cache page, boot-info block, and the ramdisk
  arm64_clean_to_poc(b->ctx.kernel_region_base - XNU_BOOTINFO_ALIGN,
                     b->ctx.kernel_region_end - (b->ctx.kernel_region_base - XNU_BOOTINFO_ALIGN));
  arm64_clean_to_poc(XNU_BOOTINFO_BASE, XNU_BOOTINFO_END - XNU_BOOTINFO_BASE);
  arm64_clean_to_poc(b->ctx.ramdisk_phys, b->ctx.ramdisk_size);
  for (UINTN i = 0; i < b->ctx.firmware_count; i++)
    arm64_clean_to_poc(b->ctx.firmware[i].phys, b->ctx.firmware[i].alloc_size);
  __asm__ volatile("ic iallu; dsb ish; isb" : : : "memory");
  serial_mark((CONST CHAR8 *)"jumping to kernel");
  jump_to_xnu(g_jump_entry, g_jump_args, g_jump_stack);
#endif
}

// a stage failed before ExitBootServices: the reason is on the screen, but returning at once lets the firmware
// redraw its boot menu over it within a second, so wait for a key first. Keys typed during the boot (V, S)
// are dropped so they don't skip the message, and the firmware's boot watchdog is off while we wait
static EFI_STATUS boot_failed(EFI_STATUS status) {
  EFI_INPUT_KEY key;
  UINTN index;

  if (ST == NULL || ST->ConIn == NULL || ST->BootServices == NULL)
    return status;
  Print(L"\r\nxnu-loader: boot failed (%r). Press any key to return to the firmware.\r\n", status);
  uefi_call_wrapper(ST->BootServices->SetWatchdogTimer, 4, 0, 0, 0, NULL);
  while (!EFI_ERROR(uefi_call_wrapper(ST->ConIn->ReadKeyStroke, 2, ST->ConIn, &key)))
    ;
  if (!EFI_ERROR(uefi_call_wrapper(ST->BootServices->WaitForEvent, 3, 1, &ST->ConIn->WaitForKey, &index)))
    uefi_call_wrapper(ST->ConIn->ReadKeyStroke, 2, ST->ConIn, &key);
  return status;
}

EFI_STATUS efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *st) {
  BootRun run;
  BootRun *b = &run;
  EFI_STATUS status;

  // only these start zeroed, app_init clears ctx and the rest is set before use
  b->kernel = (FileBuffer){0};
  b->load_result = (MachoLoadResult){0};
  b->bootinfo_guard_base = 0;
  b->bootinfo_guard_pages = 0;
  b->entry_vmaddr = 0;
  b->host_entry = NULL;
  b->boot_state = (BootArgsState){0};
#if defined(__aarch64__)
  b->arm64_args_buf = (LowMemBuffer){0};
  b->arm64_args = NULL;
#endif
  b->image = image;
  b->cmdline = DEFAULT_BOOT_ARGS;
  b->cmdline_owned = FALSE;

  status = app_init(&b->ctx, image, st);
  if (EFI_ERROR(status))
    return boot_failed(status);

#if defined(XNU_LOADER_PLATFORM_YOGA_SLIM7X)
  (void)uefi_call_wrapper(st->BootServices->SetWatchdogTimer, 4, 0, 0, 0, NULL);
#endif
  read_boot_args(b);
  console_fb_init(&b->ctx);
  log_platform(b);
  status = read_kernel(b);
  if (EFI_ERROR(status))
    return boot_failed(status);
  status = place_kernel(b);
  if (EFI_ERROR(status))
    return boot_failed(status);
  status = prepare_handoff(b);
  if (EFI_ERROR(status))
    return boot_failed(status);
  // a failed ExitBootServices leaves boot services up, so the wait still works
  status = leave_firmware(b);
  if (EFI_ERROR(status))
    return boot_failed(status);
  relocate_and_jump(b);
  return EFI_LOAD_ERROR;
}
