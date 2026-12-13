#ifndef XNU_LOADER_FDT_BOARD_H
#define XNU_LOADER_FDT_BOARD_H

#include <efi.h>

// what the loader needs to know about an arm64 board, read from its flattened device tree
typedef enum {
  FDT_UART_NONE = 0,
  FDT_UART_PL011,
  FDT_UART_16550,
  FDT_UART_MSM,     // qualcomm uartdm (msm8916 and friends), tx only
} FdtUartKind;

typedef struct {
  BOOLEAN from_fdt;
  BOOLEAN is_qemu_virt;
  BOOLEAN has_pci_ecam;
  // the host bridge's config space from the fdt, zero when the tree did not give one
  UINT64 pci_ecam_base, pci_ecam_size;

  UINT64 ram_base;

  // the arm-io window XNU sees, zero means derive it from the devices below
  UINT64 soc_base, soc_size;

  FdtUartKind uart_kind;
  UINT64 uart_base, uart_size;
  UINT32 uart_shift, uart_width;
  BOOLEAN uart_dw;                // designware: USR at 0x7c, busy-detect on LCR writes
  UINT32 uart_clock, uart_baud;   // clock 0: take it from the divisor firmware left

  UINT32 psci_method;             // 0 unknown, 1 hvc, 2 smc

  UINT32 timer_virt_intid;        // the virtual timer's INTID from /timer, 0 when the tree has none

  UINT64 gicr_stride;
  UINT32 gic_version;             // 2 or 3, 0 when there is none
  UINT64 gicd_base, gicd_size;
  UINT64 gic2_base, gic2_size;    // gicv2 cpu interface, or the gicv3 redistributor region
} FdtBoard;

extern FdtBoard g_board;

// the build's defaults, used as-is when there is no fdt
VOID fdt_board_defaults(VOID);
BOOLEAN fdt_board_parse(CONST VOID *fdt);
CONST VOID *fdt_board_find(EFI_SYSTEM_TABLE *st);

#endif
