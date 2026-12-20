{
  description = "UEFI NVMe boot test package";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";
  };

  outputs = { self, nixpkgs }: let
    systems = [ "x86_64-linux" "x86_64-darwin" "aarch64-linux" "aarch64-darwin" ];
    forAllSystems = nixpkgs.lib.genAttrs systems;
  in {
    packages = forAllSystems (system: let
      pkgs = import nixpkgs { inherit system; };
      # x86 targets are cross built from other hosts, like the arm ones; same-platform
      # pkgsCross is the native set. ia32 keeps multilib on x86_64-linux.
      x86 = pkgs.pkgsCross.gnu64;
      i686 = if system == "x86_64-linux" then pkgs.pkgsi686Linux else pkgs.pkgsCross.gnu32;
      # grub-mkimage runs here but packs x86 modules, which nixpkgs grub only has on x86_64-linux
      grubTools = target: platform: pkgs.callPackage ./kernel/grub-tools.nix {
        inherit target platform;
        targetCc = x86.stdenv.cc;
      };
      grubPc = if system == "x86_64-linux" then pkgs.grub2 else grubTools "i386" "pc";
      grubEfi = if system == "x86_64-linux" then pkgs.grub2_efi else grubTools "x86_64" "efi";
    in {
      default = x86.callPackage ./. {};
      arm64 = pkgs.pkgsCross.aarch64-multiplatform.callPackage ./. {
        arch = "aarch64";
        platform = "bcm2837";
      };
      arm64-virt = pkgs.pkgsCross.aarch64-multiplatform.callPackage ./. {
        arch = "aarch64";
        platform = "qemuvirt";
      };
      # Allwinner H616/H618 - Orange Pi Zero 3.
      arm64-sun50i = pkgs.pkgsCross.aarch64-multiplatform.callPackage ./. {
        arch = "aarch64";
        platform = "sun50i";
      };
      arm64-yoga-slim7x = pkgs.pkgsCross.aarch64-multiplatform.callPackage ./. {
        arch = "aarch64";
        platform = "yoga-slim7x";
      };
      arm64-sc8280xp = pkgs.pkgsCross.aarch64-multiplatform.callPackage ./. {
        arch = "aarch64";
        platform = "sc8280xp";
      };
      # the x13s tree for EFI/BOOT/board.dtb (docs/BOARD-DTB.txt). 0x7ff00002 is the loader's
      # /arm-io/gic, one interrupt cell, the GIC INTID
      dtb-sc8280xp-x13s = let
        tlmm = "/soc@0/pinctrl@f100000";
        qup2 = "/soc@0/geniqup@8c0000";
        i2c21 = "${qup2}/i2c@894000";
        i2c4 = "/soc@0/geniqup@9c0000/i2c@990000";      # touchscreen
        i2c11 = "/soc@0/geniqup@ac0000/i2c@a8c000";     # pm8008
        usb2 = "/soc@0/usb@a4f8800/usb@a400000";        # the multiport controller's core
        usb0 = "/soc@0/usb@a6f8800/usb@a600000";
        usb1 = "/soc@0/usb@a8f8800/usb@a800000";
        gpu = "/soc@0/gpu@3d00000";
        gmu = "/soc@0/gmu@3d6a000";
        gpusmmu = "/soc@0/iommu@3da0000";
        pcie4 = "/soc@0/pcie@1c00000";                  # the WCN6855 wifi
      in pkgs.callPackage ./nix/linux-dtb.nix {
        linuxSrc = pkgs.fetchurl {
          url = "https://cdn.kernel.org/pub/linux/kernel/v7.x/linux-7.2.9.tar.xz";
          hash = "sha256-tMXfvlGjZKbH8DhpIA+IyOH3dANTkAXxS3/GvJG42Lo=";
        };
        dts = "qcom/sc8280xp-lenovo-thinkpad-x13s.dts";
        fixups = [
          # PDQcomTLMM counts pins from ngpios, the tree says it with gpio-ranges
          { node = tlmm; prop = "ngpios"; type = "u"; value = "230"; }
          { node = tlmm; prop = "interrupt-parent"; type = "x"; value = "0x7ff00002"; }
          { node = tlmm; prop = "interrupts"; type = "u"; value = "240"; }        # SPI 208
          { node = i2c21; prop = "interrupt-parent"; type = "x"; value = "0x7ff00002"; }
          { node = i2c21; prop = "interrupts"; type = "u"; value = "619"; }       # SPI 587
          { node = i2c4; prop = "interrupt-parent"; type = "x"; value = "0x7ff00002"; }
          { node = i2c4; prop = "interrupts"; type = "u"; value = "637"; }        # SPI 605
          { node = i2c11; prop = "interrupt-parent"; type = "x"; value = "0x7ff00002"; }
          { node = i2c11; prop = "interrupts"; type = "u"; value = "388"; }       # SPI 356
          { node = usb2; prop = "interrupt-parent"; type = "x"; value = "0x7ff00002"; }
          { node = usb2; prop = "interrupts"; type = "u"; value = "165"; }        # SPI 133
          { node = usb0; prop = "interrupt-parent"; type = "x"; value = "0x7ff00002"; }
          { node = usb0; prop = "interrupts"; type = "u"; value = "835"; }        # SPI 803
          { node = usb1; prop = "interrupt-parent"; type = "x"; value = "0x7ff00002"; }
          { node = usb1; prop = "interrupts"; type = "u"; value = "842"; }        # SPI 810
          # PDDRMmsm's a690 (PureDarwin spec/a690-sc8280xp-bringup.md section 2)
          { node = gpu; prop = "interrupt-parent"; type = "x"; value = "0x7ff00002"; }
          { node = gpu; prop = "interrupts"; type = "u"; value = "332"; }         # SPI 300
          { node = gmu; prop = "interrupt-parent"; type = "x"; value = "0x7ff00002"; }
          { node = gmu; prop = "interrupts"; type = "u"; value = [ "336" "337" ]; }  # SPI 304 hfi, 305 gmu
          # 2 global SPIs 672-673, then the 12 context SPIs 678-689
          { node = gpusmmu; prop = "interrupt-parent"; type = "x"; value = "0x7ff00002"; }
          { node = gpusmmu; prop = "interrupts"; type = "u";
            value = [ "704" "705" ] ++ map toString (pkgs.lib.range 710 721); }
          # probing pcie3a (the wwan slot) reset the machine right after its root port was read
          { node = "/soc@0/pcie@1c10000"; prop = "status"; value = "disabled"; }
          # PDDesignWarePCI's iMSI for the WCN6855: msi0-3 (SPI 141-144) as GIC INTIDs, and 64MiB
          # below 4GiB for its 32-bit dma, which the loader allocates at boot (puredarwin,dma32)
          { node = pcie4; prop = "interrupt-parent"; type = "x"; value = "0x7ff00002"; }
          { node = pcie4; prop = "interrupts"; type = "u"; value = [ "173" "174" "175" "176" ]; }
          { node = pcie4; prop = "puredarwin,dma32-size"; type = "x"; value = "0x4000000"; }
        ];
      };
      ia32 = i686.callPackage ./. {
        arch = "x86_64";
        loaderArch = "ia32";
      };

      legacy-boot = x86.callPackage ./legacy { };
      # The loader as an arm64 Linux Image (U-Boot booti, QEMU -kernel).
      kernel-arm64 = pkgs.pkgsCross.aarch64-multiplatform.callPackage ./kernel/arm64.nix { };
      kernel-arm64-sun50i = pkgs.pkgsCross.aarch64-multiplatform.callPackage ./kernel/arm64.nix {
        platform = "sun50i";
      };
      kernel-arm64-sg2002 = pkgs.pkgsCross.aarch64-multiplatform.callPackage ./kernel/arm64.nix {
        platform = "sg2002";
      };
      # any board whose device tree describes it, such as the orange pi zero 4 (a733) which marks on uart0
      kernel-arm64-generic = pkgs.pkgsCross.aarch64-multiplatform.callPackage ./kernel/arm64.nix {
        platform = "generic";
      };
      # the pixel 3a (sdm670): its ABL wants text_offset 0x80000, and the loader log is drawn on the boot
      # splash framebuffer, so a boot is readable without the usb-c debug uart
      kernel-arm64-sdm670 = pkgs.pkgsCross.aarch64-multiplatform.callPackage ./kernel/arm64.nix {
        platform = "generic";
        fbcon = true;
        textOffset = "0x80000";
      };
      kernel-arm64-a733 = pkgs.pkgsCross.aarch64-multiplatform.callPackage ./kernel/arm64.nix {
        platform = "generic";
        markUart = "0x02500000";
      };
      # msm8916 boards booted by lk2nd (the uz801 4g stick): no reachable uart, so the console is
      # a ram log at 0x9c000000 read back after the apss watchdog or a psci reset
      kernel-arm64-msm8916 = pkgs.pkgsCross.aarch64-multiplatform.callPackage ./kernel/arm64.nix {
        platform = "generic";
        kernel4k = true;
        ramlog = "0x9c000000";
        hangWdt = "0x0b017000";
        hangWdtBark = "35";   # SPI 3
        noWfi = true;
      };
      # jetson tx1 (tegra210): marks on uarta, ram log below where mainline u-boot relocates itself
      kernel-arm64-tx1 = pkgs.pkgsCross.aarch64-multiplatform.callPackage ./kernel/arm64.nix {
        platform = "generic";
        kernel4k = true;
        markUart = "0x70006000";
        ramlog = "0xf0000000";
      };
      # the same for rcm-loaded u-boot: a hang ends in a WDT0 reset into RCM, where the ram log is read
      kernel-arm64-tx1-wdt = pkgs.pkgsCross.aarch64-multiplatform.callPackage ./kernel/arm64.nix {
        platform = "generic";
        kernel4k = true;
        markUart = "0x70006000";
        ramlog = "0xf0000000";
        hangWdt = "0x60005000";
        hangWdtKind = "tegra";
        hangWdtSeconds = 120;
        hangWdtRcmSip = true;
      };
      # the loader as a riscv64 linux Image (opensbi, u-boot booti, qemu -kernel), clang and lld
      kernel-riscv64 = pkgs.callPackage ./kernel/riscv64.nix {
        compilerRt = pkgs.pkgsCross.riscv64.llvmPackages.compiler-rt;
      };
      # xnu arm32 boot shim as a Linux zImage (QEMU -kernel, U-Boot bootz)
      kernel-arm32 = pkgs.pkgsCross.armv7l-hf-multiplatform.callPackage ./arm32 { };
      # Luckfox Pico (RV1103/RV1106) and QEMU's virt Cortex-A7, fixed at build time
      arm32 = pkgs.pkgsCross.armv7l-hf-multiplatform.callPackage ./arm32 {
        platform = "rv1106";
      };
      arm32-virt = pkgs.pkgsCross.armv7l-hf-multiplatform.callPackage ./arm32 {
        platform = "qemuvirt";
      };
      # luckfox lyra (rk3506)
      arm32-rk3506 = pkgs.pkgsCross.armv7l-hf-multiplatform.callPackage ./arm32 {
        platform = "rk3506";
      };
      # allwinner a20 (sun7i), e.g. Banana Pi
      arm32-a20 = pkgs.pkgsCross.armv7l-hf-multiplatform.callPackage ./arm32 {
        platform = "a20";
      };
      # The loader as a Multiboot2 ELF kernel (GRUB etc.).
      kernel-multiboot2 = x86.callPackage ./kernel { };
      kernel-grub-bios = pkgs.callPackage ./kernel/grub-bios.nix {
        grub2 = grubPc;
        loaderKernel = x86.callPackage ./kernel { };
      };
      kernel-grub-efi = pkgs.callPackage ./kernel/grub-efi.nix {
        grub2_efi = grubEfi;
        loaderKernel = x86.callPackage ./kernel { };
      };
    });
  };
}
