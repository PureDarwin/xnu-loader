#include "devtree.h"
#include "console.h"
#include "app.h"
#include "boot.h"
#include "platform.h"
#include "ramlog.h"
#include <efiprot.h>

// one NVRAM bank: 0x2000 is the CHRP size and fits the 0x800 common partition plus headers
#define XNU_NVRAM_BANK_SIZE 0x2000

// /defaults serial-device points at /arm-io/uart0, kept far above dtc's phandles
// an imported board tree brings its own and the kernel takes the first match
#define XNU_LOADER_UART0_PHANDLE 0x7ff00001

#ifndef EFI_RNG_PROTOCOL_GUID
#define EFI_RNG_PROTOCOL_GUID \
  { 0x3152bca5, 0xeade, 0x433d, { 0x86, 0x2e, 0xc0, 0x1c, 0xdc, 0x29, 0x1f, 0x44 }}
typedef struct _EFI_RNG_PROTOCOL {
  EFI_STATUS (EFIAPI *GetInfo)(struct _EFI_RNG_PROTOCOL *This,
      UINTN *AlgorithmListSize, EFI_GUID *AlgorithmList);
  EFI_STATUS (EFIAPI *GetRNG)(struct _EFI_RNG_PROTOCOL *This,
      EFI_GUID *Algorithm, UINTN ValueLength, UINT8 *Value);
} EFI_RNG_PROTOCOL;
#endif

// one blank but valid CHRP NVRAM bank: a 2-block "nvram" apple header, then an empty "common" partition
// a zeroed bank fails validateNVRAMVersion with _commonPartitionOffset left at 0xFFFFFFFF, and
// unserializeVariables then reads _nvramImage + 0xFFFFFFFF (far=0xffffffff), iBoot never hands one over
#define CHRP_BLOCK 0x10

static UINT8 chrp_hdr_checksum(const UINT8 *hdr) {
  // sig plus the len and name bytes, folded to 8 bits, the checksum byte itself excluded
  UINT16 sum = hdr[0];
  for (UINTN i = 2; i < CHRP_BLOCK; i++)
    sum += hdr[i];
  while (sum > 0xff)
    sum = (sum & 0xff) + (sum >> 8);
  return (UINT8)(sum & 0xff);
}

static UINT32 chrp_adler32(const UINT8 *buf, UINTN len) {
  UINT32 a = 1, b = 0;
  for (UINTN i = 0; i < len; i++) {
    a = (a + buf[i]) % 65521;
    b = (b + a) % 65521;
  }
  return (b << 16) | a;
}

static VOID chrp_build_blank_bank(UINT8 *bank, UINTN size) {
  const CHAR8 *hdr_name = (const CHAR8 *)"nvram";
  const CHAR8 *com_name = (const CHAR8 *)"common";
  UINTN i;

  SetMem(bank, size, 0);

  // apple_nvram_header: chrp(16) + adler(4) + generation(4) + padding(8)
  bank[0] = 0x5a;                       // sig
  bank[2] = 2; bank[3] = 0;             // len, in 16-byte blocks
  for (i = 0; hdr_name[i]; i++)
    bank[4 + i] = (UINT8)hdr_name[i];
  bank[1] = chrp_hdr_checksum(bank);
  // generation at +20, the adler at +16 is filled in last over [+20, size)
  bank[20] = 1;

  // the common partition fills the rest
  {
    UINT8 *com = bank + 2 * CHRP_BLOCK;
    UINT16 blocks = (UINT16)((size - 2 * CHRP_BLOCK) / CHRP_BLOCK);
    com[0] = 0x70;
    com[2] = (UINT8)(blocks & 0xff);
    com[3] = (UINT8)(blocks >> 8);
    for (i = 0; com_name[i]; i++)
      com[4 + i] = (UINT8)com_name[i];
    com[1] = chrp_hdr_checksum(com);
  }

  {
    UINT32 adler = chrp_adler32(bank + 20, size - 20);
    bank[16] = (UINT8)(adler & 0xff);
    bank[17] = (UINT8)((adler >> 8) & 0xff);
    bank[18] = (UINT8)((adler >> 16) & 0xff);
    bank[19] = (UINT8)((adler >> 24) & 0xff);
  }
}

static UINTN dt_align4(UINTN v) {
  return (v + 3) & ~((UINTN)3);
}

static UINTN dt_ascii_len(const CHAR8 *s) {
  UINTN n = 0;
  if (!s)
    return 0;
  while (s[n] != '\0')
    n++;
  return n;
}

static UINTN dt_wcs_len(const CHAR16 *s) {
  UINTN n = 0;
  if (!s)
    return 0;
  while (s[n] != 0)
    n++;
  return n;
}

DeviceTreeNode *dt_create_node(AppContext *ctx) {
  DeviceTreeNode *node = NULL;
  uefi_call_wrapper(ctx->bs->AllocatePool, 3, EfiBootServicesData, sizeof(DeviceTreeNode), (VOID **)&node);
  if (node)
    SetMem(node, sizeof(DeviceTreeNode), 0);
  return node;
}

DeviceTreeNodeProperty *dt_create_property(AppContext *ctx, const CHAR8 *name, VOID *data, UINT32 len) {
  DeviceTreeNodeProperty *prop = NULL;
  uefi_call_wrapper(ctx->bs->AllocatePool, 3, EfiBootServicesData, sizeof(DeviceTreeNodeProperty), (VOID **)&prop);
  if (!prop)
    return NULL;

  SetMem(prop, sizeof(DeviceTreeNodeProperty), 0);

  UINTN n = dt_ascii_len(name);
  if (n >= DT_MAX_NAME)
    n = DT_MAX_NAME - 1;
  CopyMem(prop->name, name, n);
  prop->name[n] = 0;

  prop->length = len;
  if (len && data) {
    uefi_call_wrapper(ctx->bs->AllocatePool, 3, EfiBootServicesData, len, (VOID **)&prop->value);
    if (prop->value)
      CopyMem(prop->value, data, len);
  }

  return prop;
}

VOID dt_add_property(AppContext *ctx, DeviceTreeNode *node, DeviceTreeNodeProperty *prop) {
  DeviceTreeNodeProperty **newProps = NULL;
  uefi_call_wrapper(ctx->bs->AllocatePool, 3, EfiBootServicesData, sizeof(DeviceTreeNodeProperty*) * (node->nProperties + 1), (VOID **)&newProps);
  if (!newProps)
    return;

  if (node->properties) {
    CopyMem(newProps, node->properties, sizeof(DeviceTreeNodeProperty*) * node->nProperties);
    uefi_call_wrapper(ctx->bs->FreePool, 1, node->properties);
  }

  newProps[node->nProperties++] = prop;
  node->properties = newProps;
}

VOID dt_add_child(AppContext *ctx, DeviceTreeNode *parent, DeviceTreeNode *child) {
  DeviceTreeNode **newChildren = NULL;
  uefi_call_wrapper(ctx->bs->AllocatePool, 3, EfiBootServicesData, sizeof(DeviceTreeNode*) * (parent->nChildren + 1), (VOID **)&newChildren);
  if (!newChildren)
    return;

  if (parent->children) {
    CopyMem(newChildren, parent->children, sizeof(DeviceTreeNode*) * parent->nChildren);
    uefi_call_wrapper(ctx->bs->FreePool, 1, parent->children);
  }

  newChildren[parent->nChildren++] = child;
  parent->children = newChildren;
}

UINT32 dt_flatten_node(DeviceTreeNode *node, UINT8 *buf) {
  UINT32 offset = 0;

  CopyMem(buf + offset, &node->nProperties, sizeof(UINT32)); offset += sizeof(UINT32);
  CopyMem(buf + offset, &node->nChildren, sizeof(UINT32)); offset += sizeof(UINT32);

  for (UINT32 i = 0; i < node->nProperties; i++) {
    DeviceTreeNodeProperty *p = node->properties[i];
    UINTN padded = dt_align4(p->length);
    CopyMem(buf + offset, p->name, DT_MAX_NAME); offset += DT_MAX_NAME;
    CopyMem(buf + offset, &p->length, sizeof(UINT32)); offset += sizeof(UINT32);
    if (p->length && p->value)
      CopyMem(buf + offset, p->value, p->length);
    SetMem(buf + offset + p->length, padded - p->length, 0);
    offset += padded;
  }

  for (UINT32 i = 0; i < node->nChildren; i++) {
    offset += dt_flatten_node(node->children[i], buf + offset);
  }

  return offset;
}

static void dt_prop(AppContext *ctx, DeviceTreeNode *node, const CHAR8 *name, const VOID *data, UINT32 len) {
  DeviceTreeNodeProperty *p = dt_create_property(ctx, name, (VOID *)data, len);
  if (p)
    dt_add_property(ctx, node, p);
}

static void dt_prop_str(AppContext *ctx, DeviceTreeNode *node, const CHAR8 *name, const CHAR8 *val) {
  UINT32 len = (UINT32)(dt_ascii_len(val) + 1);
  dt_prop(ctx, node, name, (VOID *)val, len);
}

static void dt_prop_u32(AppContext *ctx, DeviceTreeNode *node, const CHAR8 *name, UINT32 val) {
  dt_prop(ctx, node, name, &val, 4);
}

// the SMBIOS structure table from the firmware's entry point, a 3.x entry point wins over 2.x
static UINT8 *smbios_table(AppContext *ctx, UINTN *len_out) {
  static const EFI_GUID smbios_guid  =
    {0xeb9d2d31,0x2d88,0x11d3,{0x9a,0x16,0x00,0x90,0x27,0x3f,0xc1,0x4d}};
  static const EFI_GUID smbios3_guid =
    {0xf2fd1544,0x9794,0x4a2c,{0x99,0x2e,0xe5,0xbb,0xcf,0x20,0xe3,0x94}};

  UINT8 *tables = NULL;
  UINTN  tables_len = 0;

  for (UINTN i = 0; i < ctx->st->NumberOfTableEntries; i++) {
    EFI_CONFIGURATION_TABLE *e = &ctx->st->ConfigurationTable[i];
    UINT8 *ep = (UINT8 *)e->VendorTable;
    if (!ep) continue;

    if (!CompareMem(&e->VendorGuid, &smbios3_guid, sizeof(EFI_GUID))) {
      // SMBIOS 3.x entry point: "_SM3_", 8-byte table address at 0x10
      if (ep[0]=='_' && ep[1]=='S' && ep[2]=='M' && ep[3]=='3' && ep[4]=='_') {
        UINT64 addr = 0;
        CopyMem(&addr, ep + 0x10, sizeof(addr));
        UINT32 maxlen = 0;
        CopyMem(&maxlen, ep + 0x0C, sizeof(maxlen));
        tables = (UINT8 *)(UINTN)addr;
        tables_len = maxlen;
        break;
      }
    } else if (!CompareMem(&e->VendorGuid, &smbios_guid, sizeof(EFI_GUID))) {
      // SMBIOS 2.x entry point: "_SM_", 4-byte table address at 0x18
      if (ep[0]=='_' && ep[1]=='S' && ep[2]=='M' && ep[3]=='_') {
        UINT32 addr = 0;
        CopyMem(&addr, ep + 0x18, sizeof(addr));
        UINT16 len = 0;
        CopyMem(&len, ep + 0x16, sizeof(len));
        tables = (UINT8 *)(UINTN)addr;
        tables_len = len;
        // keep looking, a 3.x entry point wins when there is one too
      }
    }
  }

  if (!tables || tables_len < 4) return NULL;
  *len_out = tables_len;
  return tables;
}

// the type 1 (system information) structure, NULL when there is none
static UINT8 *smbios_type1(AppContext *ctx, UINT8 **end_out) {
  UINTN  tables_len = 0;
  UINT8 *tables = smbios_table(ctx, &tables_len);
  if (!tables) return NULL;

  UINT8 *p   = tables;
  UINT8 *end = tables + tables_len;
  while (p + 4 <= end) {
    UINT8 type = p[0];
    UINT8 hdr  = p[1];
    if (hdr < 4) break;
    if (p + hdr > end) break;

    if (type == 127) break;                  // end-of-table
    if (type == 1) {
      *end_out = end;
      return p;
    }

    // skip the formatted area, then the double-NUL-terminated string set
    p += hdr;
    while (p + 1 < end && !(p[0] == 0 && p[1] == 0)) p++;
    p += 2;
  }
  return NULL;
}

// string number idx (1-based) of the structure at p, NULL for 0 or a missing one
static const CHAR8 *smbios_string(UINT8 *p, UINT8 *end, UINT8 idx) {
  if (idx == 0) return NULL;
  const CHAR8 *str = (const CHAR8 *)(p + p[1]);
  while ((UINT8 *)str < end && *str) {
    if (--idx == 0) return str;
    while ((UINT8 *)str < end && *str) str++;
    str++;
  }
  return NULL;
}

// the SMBIOS system UUID, for the 16-byte /options platform-uuid that
// IOPlatformExpertDevice::generatePlatformUUID() reads on x86_64
static BOOLEAN smbios_system_uuid(AppContext *ctx, UINT8 out[16]) {
  UINT8 *end = NULL;
  UINT8 *p = smbios_type1(ctx, &end);
  if (!p) return FALSE;

  if (p[1] >= 0x18) {                       // UUID at offset 0x08
    UINT8 *u = p + 0x08;
    // all-zero and all-ones mean "not settable"
    BOOLEAN all0 = TRUE, all1 = TRUE;
    for (UINTN i = 0; i < 16; i++) {
      if (u[i] != 0x00) all0 = FALSE;
      if (u[i] != 0xFF) all1 = FALSE;
    }
    if (!all0 && !all1) {
      // SMBIOS >= 2.6 stores the first three fields little-endian, swapped so the value
      // matches what the host reports for this machine
      out[0]=u[3]; out[1]=u[2]; out[2]=u[1]; out[3]=u[0];
      out[4]=u[5]; out[5]=u[4];
      out[6]=u[7]; out[7]=u[6];
      for (UINTN i = 8; i < 16; i++) out[i] = u[i];
      return TRUE;
    }
  }
  return FALSE;
}

// TRUE when a starts with the n characters of b
static BOOLEAN smbios_prefix(const CHAR8 *a, const CHAR8 *b, UINTN n) {
  for (UINTN i = 0; i < n; i++)
    if (a[i] != b[i]) return FALSE;
  return TRUE;
}

// a vendor placeholder rather than a name
static BOOLEAN smbios_junk(const CHAR8 *s) {
  static const CHAR8 *junk[] = {
    "None", "Not Applicable", "Not Specified", "Default string", "System Version",
    "System Product Name", "System manufacturer", "To be filled by O.E.M.", "O.E.M.", "INVALID", "Unknown",
  };
  if (!s) return TRUE;
  while (*s == ' ') s++;
  if (!*s) return TRUE;
  for (UINTN i = 0; i < sizeof(junk) / sizeof(junk[0]); i++)
    if (smbios_prefix(s, junk[i], dt_ascii_len(junk[i]) + 1)) return TRUE;
  return FALSE;
}

// the machine's name from SMBIOS type 1 for the root model, FALSE when there is none or
// the firmware is QEMU's, which keeps the "ACPI" placeholder and with it the virtual machine identity.
// Lenovo puts the machine type in Product Name ("83ED", "21BXCTO1WW") and the marketing name
// in Version ("Yoga Slim 7 14Q8X9", "ThinkPad X13s Gen 1"), most others the name in Product Name
static BOOLEAN smbios_system_model(AppContext *ctx, CHAR8 *out, UINTN len) {
  UINT8 *end = NULL;
  UINT8 *p = smbios_type1(ctx, &end);
  if (!p || p[1] < 0x08 || len < 2) return FALSE;

  const CHAR8 *maker   = smbios_string(p, end, p[0x04]);
  const CHAR8 *product = smbios_string(p, end, p[0x05]);
  const CHAR8 *version = smbios_string(p, end, p[0x06]);
  if (smbios_junk(maker)) maker = NULL;
  if (maker && smbios_prefix(maker, "QEMU", 4)) return FALSE;

  const CHAR8 *name = product;
  BOOLEAN lenovo = maker && smbios_prefix(maker, "LENOVO", 7);
  if (lenovo && !smbios_junk(version)) name = version;
  if (smbios_junk(name)) return FALSE;

  UINTN n = 0;
  if (maker) {
    // the name alone when it already starts with the maker
    const CHAR8 *m = lenovo ? (const CHAR8 *)"Lenovo" : maker;
    UINTN ml = dt_ascii_len(m);
    if (!smbios_prefix(name, m, ml) && !smbios_prefix(name, maker, ml)) {
      for (; *m && n + 2 < len; m++) out[n++] = *m;
      out[n++] = ' ';
    }
  }
  for (; *name && n + 1 < len; name++) out[n++] = *name;
  // trailing spaces are common padding
  while (n > 0 && out[n - 1] == ' ') n--;
  out[n] = 0;
  return n > 0;
}

#if defined(__aarch64__)
// the MPIDR of each GICC entry (type 0x0B) in the ACPI MADT, returns how many were stored
// flags (bit 0 = enabled) are at offset 12 and the MPIDR at 68, offsets 20 and 40 are the
// performance interrupt and the GICV base and read as zero for every CPU
static UINTN acpi_cpu_mpidrs(AppContext *ctx, UINT64 *out, UINTN max) {
  static const EFI_GUID acpi20 = ACPI_20_TABLE_GUID;
  static const EFI_GUID acpi10 = ACPI_TABLE_GUID;
  UINT8 *rsdp = NULL;
  UINTN found = 0;

  for (UINTN i = 0; i < ctx->st->NumberOfTableEntries; i++) {
    EFI_CONFIGURATION_TABLE *e = &ctx->st->ConfigurationTable[i];
    if (!CompareMem(&e->VendorGuid, &acpi20, sizeof(EFI_GUID)) ||
        (rsdp == NULL && !CompareMem(&e->VendorGuid, &acpi10, sizeof(EFI_GUID))))
      rsdp = (UINT8 *)e->VendorTable;
  }
  if (!rsdp || CompareMem(rsdp, "RSD PTR ", 8))
    return 0;

  UINT8 *sdt = NULL;
  UINTN entry_size = 0;
  if (rsdp[15] >= 2) {                       // revision 2+: XSDT, 8-byte entries
    UINT64 xsdt = 0;
    CopyMem(&xsdt, rsdp + 24, sizeof(xsdt));
    sdt = (UINT8 *)(UINTN)xsdt;
    entry_size = 8;
  } else {
    UINT32 rsdt = 0;
    CopyMem(&rsdt, rsdp + 16, sizeof(rsdt));
    sdt = (UINT8 *)(UINTN)rsdt;
    entry_size = 4;
  }
  if (!sdt)
    return 0;

  UINT32 sdt_len = 0;
  CopyMem(&sdt_len, sdt + 4, sizeof(sdt_len));
  if (sdt_len < 36)
    return 0;

  for (UINTN off = 36; off + entry_size <= sdt_len; off += entry_size) {
    UINT64 addr = 0;
    CopyMem(&addr, sdt + off, entry_size);
    UINT8 *tbl = (UINT8 *)(UINTN)addr;
    if (!tbl || CompareMem(tbl, "APIC", 4))
      continue;

    UINT32 madt_len = 0;
    CopyMem(&madt_len, tbl + 4, sizeof(madt_len));
    for (UINTN e = 44; e + 2 <= madt_len && found < max;) {
      UINT8 type = tbl[e], len = tbl[e + 1];
      if (len < 2)
        break;
      if (type == 0x0B && len >= 76) {
        UINT32 flags = 0;
        UINT64 mpidr = 0;
        CopyMem(&flags, tbl + e + 12, sizeof(flags));
        CopyMem(&mpidr, tbl + e + 68, sizeof(mpidr));
        if (flags & 1)
          out[found++] = mpidr;
      }
      e += len;
    }
    break;
  }
  return found;
}

// booti hands over an fdt and no acpi, so the cpu list comes from its /cpus node
static UINT32 fdt_be32(const UINT8 *p) {
  return (UINT32)p[0] << 24 | (UINT32)p[1] << 16 | (UINT32)p[2] << 8 | p[3];
}

static BOOLEAN fdt_str_eq(const CHAR8 *a, const CHAR8 *b) {
  while (*a && *a == *b) {
    ++a;
    ++b;
  }
  return *a == *b;
}

// each enabled cpu's MPIDR, and its capacity-dmips-mhz (0 when absent) for telling core types apart
static UINTN fdt_cpu_mpidrs(AppContext *ctx, UINT64 *out, UINT32 *cap, UINTN max) {
  static const EFI_GUID dtb_guid = { 0xb1b621d5, 0xf19c, 0x41a5,
                                     { 0x83, 0x0b, 0xd9, 0x15, 0x2c, 0x69, 0xaa, 0xe0 } };
  const UINT8 *h = NULL;
  UINTN found = 0;

  for (UINTN i = 0; i < ctx->st->NumberOfTableEntries; i++) {
    EFI_CONFIGURATION_TABLE *e = &ctx->st->ConfigurationTable[i];
    if (!CompareMem(&e->VendorGuid, &dtb_guid, sizeof(EFI_GUID)))
      h = (const UINT8 *)e->VendorTable;
  }
  if (!h || fdt_be32(h) != 0xd00dfeedU)
    return 0;

  const UINT8 *st = h + fdt_be32(h + 8);
  const CHAR8 *strings = (const CHAR8 *)(h + fdt_be32(h + 12));
  UINT32 depth = 0, cells = 1;
  BOOLEAN in_cpus = FALSE, is_cpu = FALSE, disabled = FALSE, have_reg = FALSE;
  UINT64 reg = 0;
  UINT32 capacity = 0;

  for (;;) {
    UINT32 tok = fdt_be32(st);
    st += 4;
    if (tok == 1) {                                    // begin node
      const CHAR8 *name = (const CHAR8 *)st;
      UINTN len = 0;
      while (name[len])
        ++len;
      st += (len + 4) & ~3UL;
      ++depth;
      if (depth == 2)
        in_cpus = fdt_str_eq(name, "cpus");
      if (depth == 3 && in_cpus) {
        is_cpu = disabled = have_reg = FALSE;
        reg = 0;
        capacity = 0;
      }
    } else if (tok == 2) {                             // end node
      if (depth == 3 && in_cpus && is_cpu && have_reg && !disabled && found < max) {
        cap[found] = capacity;
        out[found++] = reg;
      }
      if (depth == 2)
        in_cpus = FALSE;
      --depth;
    } else if (tok == 3) {                             // property
      UINT32 len = fdt_be32(st);
      const CHAR8 *pname = strings + fdt_be32(st + 4);
      const UINT8 *v = st + 8;
      st += 8 + ((len + 3) & ~3U);
      if (depth == 2 && in_cpus && fdt_str_eq(pname, "#address-cells") && len >= 4) {
        cells = fdt_be32(v);
      } else if (depth == 3 && in_cpus) {
        if (fdt_str_eq(pname, "device_type"))
          is_cpu = fdt_str_eq((const CHAR8 *)v, "cpu");
        else if (fdt_str_eq(pname, "status"))
          disabled = !fdt_str_eq((const CHAR8 *)v, "okay") && !fdt_str_eq((const CHAR8 *)v, "ok");
        else if (fdt_str_eq(pname, "reg") && len >= 4 * cells) {
          reg = 0;
          for (UINT32 c = 0; c < cells; c++)
            reg = reg << 32 | fdt_be32(v + 4 * c);
          have_reg = TRUE;
        } else if (fdt_str_eq(pname, "capacity-dmips-mhz") && len >= 4) {
          capacity = fdt_be32(v);
        }
      }
    } else if (tok == 4) {                             // nop
      continue;
    } else {
      break;
    }
  }
  return found;
}
#endif

static BOOLEAN uuid_str_to_bytes(const CHAR8 *str, UINT8 out[16]) {
  UINTN oi = 0;
  for (UINTN i = 0; str[i] && oi < 16; i++) {
    if (str[i] == '-') continue;
    CHAR8 hi = str[i], lo = str[i + 1];
    if (!lo) return FALSE;
    UINT8 v = 0;
    for (UINTN half = 0; half < 2; half++) {
      CHAR8 c = half ? lo : hi;
      UINT8 n;
      if (c >= '0' && c <= '9') n = (UINT8)(c - '0');
      else if (c >= 'a' && c <= 'f') n = (UINT8)(c - 'a' + 10);
      else if (c >= 'A' && c <= 'F') n = (UINT8)(c - 'A' + 10);
      else return FALSE;
      v = (UINT8)((v << 4) | n);
    }
    out[oi++] = v;
    i++;
  }
  return oi == 16;
}


static void dt_prop_u64(AppContext *ctx, DeviceTreeNode *node, const CHAR8 *name, UINT64 val) {
  dt_prop(ctx, node, name, &val, 8);
}

#if defined(PD_ARCH_X86)
static UINT64 rdtsc64_raw(void) {
  UINT32 lo, hi;
  __asm__ volatile ("rdtsc" : "=a"(lo), "=d"(hi));
  return ((UINT64)hi << 32) | lo;
}
#elif defined(__aarch64__)
// CNTVCT_EL0, arm64's free-running counter, ticking at CNTFRQ_EL0
static UINT64 rdtsc64_raw(void) {
  UINT64 v;
  __asm__ volatile ("mrs %0, cntvct_el0" : "=r"(v));
  return v;
}
#elif defined(__riscv)
// the time csr, ticking at /cpus timebase-frequency
static UINT64 rdtsc64_raw(void) {
  UINT64 v;
  __asm__ volatile ("rdtime %0" : "=r"(v));
  return v;
}
#else
#error "devtree.c: unsupported architecture"
#endif

// counter ticks per second over one firmware wait
static UINT64 counter_hz_from_stall(AppContext *ctx) {
  const UINTN usec = 20000;
  UINT64 start = rdtsc64_raw();
  uefi_call_wrapper(ctx->bs->Stall, 1, usec);
  UINT64 end = rdtsc64_raw();

  return end > start ? ((end - start) * 1000000ULL) / usec : 0;
}

#if defined(PD_ARCH_X86)
#define PM_TIMER_HZ     3579545ULL  // fixed by the ACPI specification
#define PM_TIMER_MASK   0xFFFFFFU   // 24 bits are always there, 32 only with TMR_VAL_EXT
#define FADT_PM_TMR_BLK 76
#define FADT_PM_TMR_LEN 91
#define FADT_MIN_LEN    116

static UINT32 pm_timer_read(UINT16 port) {
  UINT32 v;
  __asm__ volatile ("inl %1, %0" : "=a"(v) : "Nd"(port));
  return v & PM_TIMER_MASK;
}

// the tightest of a few reads, so an SMI or a VM exit in between does not shift the pair
static UINT32 pm_timer_sample(UINT16 port, UINT64 *tsc) {
  UINT64 best = ~0ULL;
  UINT32 tick = 0;
  for (UINTN i = 0; i < 16; i++) {
    UINT64 before = rdtsc64_raw();
    UINT32 v = pm_timer_read(port);
    UINT64 width = rdtsc64_raw() - before;
    if (width < best) {
      best = width;
      tick = v;
      *tsc = before + width / 2;
    }
  }
  return tick;
}

// the TSC against the ACPI power management timer over 50 ms, 0 without a working timer
static UINT64 tsc_hz_from_pm_timer(AppContext *ctx) {
  UINT64 fadt = acpi_find_table(ctx, "FACP");
  if (!fadt || *(UINT32 *)(UINTN)(fadt + 4) < FADT_MIN_LEN)
    return 0;
  const UINT8 *t = (const UINT8 *)(UINTN)fadt;
  UINT32 port = (UINT32)t[FADT_PM_TMR_BLK] | (UINT32)t[FADT_PM_TMR_BLK + 1] << 8 |
                (UINT32)t[FADT_PM_TMR_BLK + 2] << 16 | (UINT32)t[FADT_PM_TMR_BLK + 3] << 24;
  if (port == 0 || port > 0xFFFC || t[FADT_PM_TMR_LEN] != 4)
    return 0;

  UINT64 start = 0, end = 0;
  UINT32 first = pm_timer_sample((UINT16)port, &start);
  UINT32 ticks = 0;
  // bounded, a dead timer never advances
  for (UINTN i = 0; i < 1000000 && ticks < PM_TIMER_HZ / 20; i++)
    ticks = (pm_timer_read((UINT16)port) - first) & PM_TIMER_MASK;
  if (ticks < PM_TIMER_HZ / 20)
    return 0;
  ticks = (pm_timer_sample((UINT16)port, &end) - first) & PM_TIMER_MASK;
  return ticks && end > start ? (end - start) * PM_TIMER_HZ / ticks : 0;
}
#endif

static UINT64 estimate_tsc_frequency(AppContext *ctx, UINT64 *initial_tsc) {
  if (initial_tsc)
    *initial_tsc = rdtsc64_raw();

  UINT64 hz = counter_hz_from_stall(ctx);
#if defined(PD_ARCH_X86)
  // a timer far off the firmware's own wait is broken
  UINT64 pm = tsc_hz_from_pm_timer(ctx);
  if (pm && (!hz || (pm > hz - hz / 10 && pm < hz + hz / 10))) {
    log_info(L"TSC: %lu Hz by the ACPI timer, %lu Hz by the firmware's wait\r\n", pm, hz);
    return pm;
  }
#endif
  // a wait only ever runs long, so the lowest result is the closest one
  for (UINTN i = 0; i < 2; i++) {
    UINT64 again = counter_hz_from_stall(ctx);
    if (again && (!hz || again < hz))
      hz = again;
  }
  return hz;
}

// a 16-byte EFI GUID (LE Data1/2/3, BE Data4) as a UUID string, out37 holds at least 37 bytes
static void fmt_guid_uuid(const UINT8 *g, CHAR8 *out37) {
  static const CHAR8 H[] = "0123456789ABCDEF";
  UINTN i = 0;
  // Data1: 4 LE bytes, printed big-endian
  for (int b = 3; b >= 0; b--) { out37[i++]=H[g[b]>>4]; out37[i++]=H[g[b]&0xF]; }
  out37[i++] = '-';
  // Data2: 2 LE bytes
  out37[i++]=H[g[5]>>4]; out37[i++]=H[g[5]&0xF];
  out37[i++]=H[g[4]>>4]; out37[i++]=H[g[4]&0xF];
  out37[i++] = '-';
  // Data3: 2 LE bytes
  out37[i++]=H[g[7]>>4]; out37[i++]=H[g[7]&0xF];
  out37[i++]=H[g[6]>>4]; out37[i++]=H[g[6]&0xF];
  out37[i++] = '-';
  // Data4[0..1]
  out37[i++]=H[g[8]>>4]; out37[i++]=H[g[8]&0xF];
  out37[i++]=H[g[9]>>4]; out37[i++]=H[g[9]&0xF];
  out37[i++] = '-';
  // Data4[2..7]
  for (int b = 10; b < 16; b++) { out37[i++]=H[g[b]>>4]; out37[i++]=H[g[b]&0xF]; }
  out37[i] = '\0';
}

static BOOLEAN is_uuid_char(CHAR8 c) {
  return (c >= '0' && c <= '9') ||
         (c >= 'a' && c <= 'f') ||
         (c >= 'A' && c <= 'F') ||
         c == '-';
}

static BOOLEAN boot_arg_get_uuid(const CHAR8 *boot_args, const CHAR8 *key, CHAR8 uuid_str[37]) {
  UINTN key_len = 0;
  while (key[key_len]) key_len++;

  for (const CHAR8 *p = boot_args; p && *p; p++) {
    if (p != boot_args && p[-1] != ' ')
      continue;

    UINTN i = 0;
    while (i < key_len && p[i] == key[i]) i++;
    if (i != key_len || p[i] != '=')
      continue;

    p += key_len + 1;
    for (i = 0; i < 36; i++) {
      if (!is_uuid_char(p[i]))
        return FALSE;
      uuid_str[i] = p[i];
    }
    if (p[36] && p[36] != ' ')
      return FALSE;
    uuid_str[36] = '\0';
    return TRUE;
  }

  return FALSE;
}

static BOOLEAN boot_arg_get_value(const CHAR8 *boot_args, const CHAR8 *key,
                                  CHAR8 *out, UINTN out_size) {
  if (!boot_args || !key || !out || out_size == 0)
    return FALSE;

  UINTN key_len = 0;
  while (key[key_len]) key_len++;

  for (const CHAR8 *p = boot_args; *p; p++) {
    if (p != boot_args && p[-1] != ' ')
      continue;

    UINTN i = 0;
    while (i < key_len && p[i] == key[i]) i++;
    if (i != key_len || p[i] != '=')
      continue;

    p += key_len + 1;
    UINTN n = 0;
    while (p[n] && p[n] != ' ' && n + 1 < out_size) {
      out[n] = p[n];
      n++;
    }
    out[n] = '\0';
    return n != 0;
  }

  return FALSE;
}

typedef struct {
  UINT32 state[4];
  UINT64 bit_count;
  UINT8 buffer[64];
} Md5Context;

static UINT32 md5_rol(UINT32 x, UINT32 n) {
  return (x << n) | (x >> (32 - n));
}

static UINT32 rd32le(const UINT8 *p) {
  return (UINT32)p[0] | ((UINT32)p[1] << 8) |
         ((UINT32)p[2] << 16) | ((UINT32)p[3] << 24);
}

static UINT64 rd64le(const UINT8 *p) {
  return (UINT64)rd32le(p) | ((UINT64)rd32le(p + 4) << 32);
}

static UINT16 rd16be(const UINT8 *p) {
  return ((UINT16)p[0] << 8) | (UINT16)p[1];
}

static void wr32le(UINT8 *p, UINT32 v) {
  p[0] = (UINT8)v;
  p[1] = (UINT8)(v >> 8);
  p[2] = (UINT8)(v >> 16);
  p[3] = (UINT8)(v >> 24);
}

static void md5_transform(UINT32 state[4], const UINT8 block[64]) {
  static const UINT32 k[64] = {
    0xd76aa478U,0xe8c7b756U,0x242070dbU,0xc1bdceeeU,
    0xf57c0fafU,0x4787c62aU,0xa8304613U,0xfd469501U,
    0x698098d8U,0x8b44f7afU,0xffff5bb1U,0x895cd7beU,
    0x6b901122U,0xfd987193U,0xa679438eU,0x49b40821U,
    0xf61e2562U,0xc040b340U,0x265e5a51U,0xe9b6c7aaU,
    0xd62f105dU,0x02441453U,0xd8a1e681U,0xe7d3fbc8U,
    0x21e1cde6U,0xc33707d6U,0xf4d50d87U,0x455a14edU,
    0xa9e3e905U,0xfcefa3f8U,0x676f02d9U,0x8d2a4c8aU,
    0xfffa3942U,0x8771f681U,0x6d9d6122U,0xfde5380cU,
    0xa4beea44U,0x4bdecfa9U,0xf6bb4b60U,0xbebfbc70U,
    0x289b7ec6U,0xeaa127faU,0xd4ef3085U,0x04881d05U,
    0xd9d4d039U,0xe6db99e5U,0x1fa27cf8U,0xc4ac5665U,
    0xf4292244U,0x432aff97U,0xab9423a7U,0xfc93a039U,
    0x655b59c3U,0x8f0ccc92U,0xffeff47dU,0x85845dd1U,
    0x6fa87e4fU,0xfe2ce6e0U,0xa3014314U,0x4e0811a1U,
    0xf7537e82U,0xbd3af235U,0x2ad7d2bbU,0xeb86d391U
  };
  static const UINT8 s[64] = {
    7,12,17,22, 7,12,17,22, 7,12,17,22, 7,12,17,22,
    5, 9,14,20, 5, 9,14,20, 5, 9,14,20, 5, 9,14,20,
    4,11,16,23, 4,11,16,23, 4,11,16,23, 4,11,16,23,
    6,10,15,21, 6,10,15,21, 6,10,15,21, 6,10,15,21
  };
  UINT32 m[16];
  UINT32 a = state[0], b = state[1], c = state[2], d = state[3];

  for (UINTN i = 0; i < 16; i++)
    m[i] = rd32le(block + i * 4);

  for (UINTN i = 0; i < 64; i++) {
    UINT32 f, g;
    if (i < 16) {
      f = (b & c) | ((~b) & d);
      g = (UINT32)i;
    } else if (i < 32) {
      f = (d & b) | ((~d) & c);
      g = (UINT32)((5 * i + 1) & 15);
    } else if (i < 48) {
      f = b ^ c ^ d;
      g = (UINT32)((3 * i + 5) & 15);
    } else {
      f = c ^ (b | (~d));
      g = (UINT32)((7 * i) & 15);
    }
    UINT32 tmp = d;
    d = c;
    c = b;
    b = b + md5_rol(a + f + k[i] + m[g], s[i]);
    a = tmp;
  }

  state[0] += a;
  state[1] += b;
  state[2] += c;
  state[3] += d;
}

static void md5_init(Md5Context *ctx) {
  ctx->bit_count = 0;
  ctx->state[0] = 0x67452301U;
  ctx->state[1] = 0xefcdab89U;
  ctx->state[2] = 0x98badcfeU;
  ctx->state[3] = 0x10325476U;
  SetMem(ctx->buffer, sizeof(ctx->buffer), 0);
}

static void md5_update(Md5Context *ctx, const UINT8 *data, UINTN len) {
  UINTN index = (UINTN)((ctx->bit_count >> 3) & 63);
  ctx->bit_count += (UINT64)len << 3;

  UINTN part_len = 64 - index;
  UINTN i = 0;
  if (len >= part_len) {
    CopyMem(&ctx->buffer[index], data, part_len);
    md5_transform(ctx->state, ctx->buffer);
    for (i = part_len; i + 63 < len; i += 64)
      md5_transform(ctx->state, data + i);
    index = 0;
  }
  if (i < len)
    CopyMem(&ctx->buffer[index], data + i, len - i);
}

static void md5_final(Md5Context *ctx, UINT8 digest[16]) {
  UINT8 bits[8];
  UINT8 pad[64];
  UINTN index = (UINTN)((ctx->bit_count >> 3) & 63);
  UINTN pad_len = (index < 56) ? (56 - index) : (120 - index);

  for (UINTN i = 0; i < 8; i++)
    bits[i] = (UINT8)(ctx->bit_count >> (8 * i));
  SetMem(pad, sizeof(pad), 0);
  pad[0] = 0x80;

  md5_update(ctx, pad, pad_len);
  md5_update(ctx, bits, sizeof(bits));

  for (UINTN i = 0; i < 4; i++)
    wr32le(digest + i * 4, ctx->state[i]);
}

static void fmt_uuid_bytes(const UINT8 uuid[16], CHAR8 *out37) {
  static const CHAR8 H[] = "0123456789ABCDEF";
  UINTN j = 0;
  for (UINTN i = 0; i < 16; i++) {
    if (i == 4 || i == 6 || i == 8 || i == 10)
      out37[j++] = '-';
    out37[j++] = H[uuid[i] >> 4];
    out37[j++] = H[uuid[i] & 0xF];
  }
  out37[j] = '\0';
}

static void hfs_uuid_from_finder_info(const UINT8 hfs_uuid[8], CHAR8 uuid_str[37]) {
  static const UINT8 fs_uuid_namespace[16] = {
    0xB3,0xE2,0x0F,0x39,0xF2,0x92,0x11,0xD6,
    0x97,0xA4,0x00,0x30,0x65,0x43,0xEC,0xAC
  };
  UINT8 uuid[16];
  Md5Context md5;

  if ((hfs_uuid[0] == 0 && hfs_uuid[1] == 0 && hfs_uuid[2] == 0 && hfs_uuid[3] == 0) ||
      (hfs_uuid[4] == 0 && hfs_uuid[5] == 0 && hfs_uuid[6] == 0 && hfs_uuid[7] == 0)) {
    SetMem(uuid, sizeof(uuid), 0);
  } else {
    md5_init(&md5);
    md5_update(&md5, fs_uuid_namespace, sizeof(fs_uuid_namespace));
    md5_update(&md5, hfs_uuid, 8);
    md5_final(&md5, uuid);
    uuid[6] = (uuid[6] & 0x0F) | 0x30;
    uuid[8] = (uuid[8] & 0x3F) | 0x80;
  }

  fmt_uuid_bytes(uuid, uuid_str);
}

typedef struct {
  UINT64 Revision;
  EFI_BLOCK_IO_MEDIA *MediaInfo;
  EFI_STATUS (EFIAPI *Reset)(VOID *This, BOOLEAN ExtendedVerification);
  EFI_STATUS (EFIAPI *ReadBlocks)(VOID *This, UINT32 MediaId, EFI_LBA LBA,
                                  UINTN BufferSize, VOID *Buffer);
  EFI_STATUS (EFIAPI *WriteBlocks)(VOID *This, UINT32 MediaId, EFI_LBA LBA,
                                   UINTN BufferSize, VOID *Buffer);
  EFI_STATUS (EFIAPI *FlushBlocks)(VOID *This);
} XnuBlockIoProtocol;

static BOOLEAN guid_eq_raw(const UINT8 *a, const UINT8 *b) {
  for (UINTN i = 0; i < 16; i++) {
    if (a[i] != b[i])
      return FALSE;
  }
  return TRUE;
}

static BOOLEAN read_hfs_uuid_from_blockio(XnuBlockIoProtocol *bio, CHAR8 uuid_str[37]) {
  static const UINT8 apple_hfs_guid[16] = {
    0x00,0x53,0x46,0x48,0x00,0x00,0xAA,0x11,
    0xAA,0x11,0x00,0x30,0x65,0x43,0xEC,0xAC
  };
  UINT8 block[512] __attribute__((aligned(512)));
  UINT8 hfs_uuid[8];
  UINT64 part_lba = 0;
  UINT64 entries_lba;
  UINT32 entry_size;
  UINT32 entry_count;
  UINT32 media_id;

  if (!bio || !bio->MediaInfo || bio->MediaInfo->BlockSize != 512)
    return FALSE;

  media_id = bio->MediaInfo->MediaId;
  if (EFI_ERROR(uefi_call_wrapper(bio->ReadBlocks, 5,
                                  bio, media_id, 1, sizeof(block), block)))
    return FALSE;
  if (CompareMem(block, "EFI PART", 8) != 0)
    return FALSE;

  entries_lba = rd64le(block + 72);
  entry_count = rd32le(block + 80);
  entry_size = rd32le(block + 84);
  if (entry_size < 128 || entry_size > 512 || entry_count == 0)
    return FALSE;

  for (UINT32 idx = 0; idx < entry_count && idx < 128; idx++) {
    UINT64 lba = entries_lba + ((UINT64)idx * entry_size) / 512;
    UINTN off = (UINTN)(((UINT64)idx * entry_size) % 512);
    if (EFI_ERROR(uefi_call_wrapper(bio->ReadBlocks, 5,
                                    bio, media_id, lba, sizeof(block), block)))
      return FALSE;
    if (!guid_eq_raw(block + off, apple_hfs_guid))
      continue;
    part_lba = rd64le(block + off + 32);
    break;
  }

  if (part_lba == 0)
    return FALSE;

  if (EFI_ERROR(uefi_call_wrapper(bio->ReadBlocks, 5,
                                  bio, media_id, part_lba + 2, sizeof(block), block)))
    return FALSE;
  if (rd16be(block) != 0x482B && rd16be(block) != 0x4858)
    return FALSE;

  CopyMem(hfs_uuid, block + 104, sizeof(hfs_uuid));
  hfs_uuid_from_finder_info(hfs_uuid, uuid_str);
  log_info(L"DT: found HFS boot UUID %a at GPT LBA %lu\r\n", uuid_str, part_lba);
  return TRUE;
}

static BOOLEAN read_ext4_uuid_from_blockio(XnuBlockIoProtocol *bio, CHAR8 uuid_str[37]) {
  static const UINT8 linux_fs_guid[16] = {
    0xAF,0x3D,0xC6,0x0F,0x83,0x84,0x72,0x47,
    0x8E,0x79,0x3D,0x69,0xD8,0x47,0x7D,0xE4
  };
  UINT8 block[4096] __attribute__((aligned(4096)));
  UINT8 *sb;
  UINT64 entries_lba;
  UINT32 entry_size, entry_count, media_id, block_size;
  UINT64 found_lba = 0;

  if (!bio || !bio->MediaInfo)
    return FALSE;
  block_size = bio->MediaInfo->BlockSize;
  if (block_size < 512 || block_size > sizeof(block))
    return FALSE;

  media_id = bio->MediaInfo->MediaId;
  if (EFI_ERROR(uefi_call_wrapper(bio->ReadBlocks, 5,
                                  bio, media_id, 1, block_size, block)))
    return FALSE;
  if (CompareMem(block, "EFI PART", 8) != 0)
    return FALSE;

  entries_lba = rd64le(block + 72);
  entry_count = rd32le(block + 80);
  entry_size = rd32le(block + 84);
  if (entry_size < 128 || entry_size > 512 || entry_count == 0)
    return FALSE;

  // a disk shared with Linux has other partitions of this type: the ext4 volume with a label of ours, the images' or
  // the installer's, else the first ext4
  for (UINT32 idx = 0; idx < entry_count && idx < 128; idx++) {
    UINT64 lba = entries_lba + ((UINT64)idx * entry_size) / block_size;
    UINTN off = (UINTN)(((UINT64)idx * entry_size) % block_size);
    BOOLEAN labelled;
    UINT64 part_lba;

    if (EFI_ERROR(uefi_call_wrapper(bio->ReadBlocks, 5,
                                    bio, media_id, lba, block_size, block)))
      break;
    if (!guid_eq_raw(block + off, linux_fs_guid))
      continue;
    part_lba = rd64le(block + off + 32);
    if (part_lba == 0)
      continue;

    // superblock at partition byte 1024
    if (EFI_ERROR(uefi_call_wrapper(bio->ReadBlocks, 5,
                                    bio, media_id, part_lba + 1024 / block_size, block_size, block)))
      continue;
    sb = block + 1024 % block_size;
    if ((UINT16)(sb[0x38] | ((UINT16)sb[0x39] << 8)) != 0xEF53)
      continue;

    labelled = CompareMem(sb + 0x78, "darwin-ext4", 12) == 0 ||
               CompareMem(sb + 0x78, "PureDarwin", 11) == 0;
    if (found_lba && !labelled)
      continue;
    fmt_uuid_bytes(sb + 0x68, uuid_str);
    found_lba = part_lba;
    if (labelled)
      break;
  }

  if (found_lba == 0)
    return FALSE;
  log_info(L"DT: found ext4 boot UUID %a at GPT LBA %lu\r\n", uuid_str, found_lba);
  return TRUE;
}

static UINTN dp_total_size(EFI_DEVICE_PATH *dp) {
  EFI_DEVICE_PATH *n = dp;
  UINTN len = 0;
  while (n && !(n->Type == 0x7F)) {
    UINTN nlen = (UINTN)n->Length[0] | ((UINTN)n->Length[1] << 8);
    if (nlen < 4) break;                 // malformed, stop rather than spin
    len += nlen;
    n = (EFI_DEVICE_PATH *)((UINT8 *)n + nlen);
  }
  return len;
}

static BOOLEAN dp_is_boot_disk(AppContext *ctx, EFI_HANDLE cand) {
  static EFI_GUID dp_guid = EFI_DEVICE_PATH_PROTOCOL_GUID;
  EFI_DEVICE_PATH *boot_dp = NULL, *cand_dp = NULL;

  if (!ctx->boot_volume) return FALSE;
  if (EFI_ERROR(uefi_call_wrapper(ctx->bs->HandleProtocol, 3,
                                  ctx->boot_volume, &dp_guid, (VOID **)&boot_dp)))
    return FALSE;
  if (EFI_ERROR(uefi_call_wrapper(ctx->bs->HandleProtocol, 3,
                                  cand, &dp_guid, (VOID **)&cand_dp)))
    return FALSE;

  UINTN cand_len = dp_total_size(cand_dp);
  if (cand_len == 0 || cand_len > dp_total_size(boot_dp)) return FALSE;

  // the disk handle's path must be a proper prefix of the ESP's path
  for (UINTN i = 0; i < cand_len; i++) {
    if (((UINT8 *)cand_dp)[i] != ((UINT8 *)boot_dp)[i]) return FALSE;
  }
  return TRUE;
}

// the CONTAINER uuid, not a volume uuid: it sits at a fixed offset in one block, while a volume
// superblock would mean walking the checkpoint ring and an object map here in the loader
static BOOLEAN read_apfs_uuid_from_blockio(XnuBlockIoProtocol *bio, CHAR8 uuid_str[37]) {
  UINT8 block[512] __attribute__((aligned(512)));
  UINT64 entries_lba;
  UINT32 entry_size, entry_count, media_id;

  if (!bio || !bio->MediaInfo || bio->MediaInfo->BlockSize != 512)
    return FALSE;

  media_id = bio->MediaInfo->MediaId;
  if (EFI_ERROR(uefi_call_wrapper(bio->ReadBlocks, 5,
                                  bio, media_id, 1, sizeof(block), block)))
    return FALSE;
  if (CompareMem(block, "EFI PART", 8) != 0)
    return FALSE;

  entries_lba = rd64le(block + 72);
  entry_count = rd32le(block + 80);
  entry_size = rd32le(block + 84);
  if (entry_size < 128 || entry_size > 512 || entry_count == 0)
    return FALSE;

  for (UINT32 idx = 0; idx < entry_count && idx < 128; idx++) {
    UINT64 lba = entries_lba + ((UINT64)idx * entry_size) / 512;
    UINTN off = (UINTN)(((UINT64)idx * entry_size) % 512);
    UINT64 part_lba;

    if (EFI_ERROR(uefi_call_wrapper(bio->ReadBlocks, 5,
                                    bio, media_id, lba, sizeof(block), block)))
      return FALSE;
    part_lba = rd64le(block + off + 32);
    if (part_lba == 0)
      continue;                          // unused entry

    if (EFI_ERROR(uefi_call_wrapper(bio->ReadBlocks, 5,
                                    bio, media_id, part_lba, sizeof(block), block)))
      continue;
    if (CompareMem(block + 32, "NXSB", 4) != 0)
      continue;

    fmt_uuid_bytes(block + 72, uuid_str);
    log_info(L"DT: found APFS container UUID %a at GPT LBA %lu\r\n", uuid_str, part_lba);
    return TRUE;
  }
  return FALSE;
}

static BOOLEAN uuid_str_is_zero(const CHAR8 *uuid_str) {
  for (UINTN i = 0; uuid_str[i]; i++) {
    if (uuid_str[i] != '0' && uuid_str[i] != '-')
      return FALSE;
  }
  return TRUE;
}

typedef BOOLEAN (*BlockIoUuidReader)(XnuBlockIoProtocol *bio, CHAR8 uuid_str[37]);

// one volume UUID from the disk the loader came from (boot_disk) or from every other disk
// an all-zero UUID (HFS+ with empty finder info) names nothing, keep looking
static BOOLEAN find_volume_uuid(AppContext *ctx, BlockIoUuidReader read_uuid,
                                BOOLEAN boot_disk, CHAR8 uuid_str[37]) {
  static EFI_GUID block_io_guid =
      { 0x964e5b21, 0x6459, 0x11d2, { 0x8e,0x39,0x00,0xa0,0xc9,0x69,0x72,0x3b } };
  EFI_HANDLE *handles = NULL;
  UINTN count = 0;

  if (EFI_ERROR(uefi_call_wrapper(ctx->bs->LocateHandleBuffer, 5,
                                  ByProtocol, &block_io_guid, NULL, &count, &handles)))
    return FALSE;

  for (UINTN i = 0; i < count; i++) {
    XnuBlockIoProtocol *bio = NULL;

    if (dp_is_boot_disk(ctx, handles[i]) != boot_disk)
      continue;
    if (EFI_ERROR(uefi_call_wrapper(ctx->bs->HandleProtocol, 3,
                                    handles[i], &block_io_guid, (VOID **)&bio)))
      continue;
    if (!read_uuid(bio, uuid_str))
      continue;
    if (uuid_str_is_zero(uuid_str)) {
      log_info(L"DT: skipping zero volume UUID\r\n");
      continue;
    }
    log_info(L"DT: volume UUID %a found on %a disk\r\n", uuid_str,
             boot_disk ? "boot" : "non-boot (fallback)");
    uefi_call_wrapper(ctx->bs->FreePool, 1, handles);
    return TRUE;
  }

  uefi_call_wrapper(ctx->bs->FreePool, 1, handles);
  return FALSE;
}

// the GPT partition UUID from the boot volume's device path: a HARDDRIVE_DEVICE_PATH
// (Type=4, SubType=1) with SignatureType=2, fills uuid_str[37] and returns TRUE when found
static BOOLEAN dp_get_partition_uuid(AppContext *ctx, CHAR8 uuid_str[37]) {
  if (!ctx->boot_volume) return FALSE;
  static EFI_GUID dp_guid = EFI_DEVICE_PATH_PROTOCOL_GUID;
  EFI_DEVICE_PATH *dp = NULL;
  if (EFI_ERROR(uefi_call_wrapper(ctx->bs->HandleProtocol, 3,
                                   ctx->boot_volume, &dp_guid, (VOID **)&dp)))
    return FALSE;
  EFI_DEVICE_PATH *n = dp;
  while (!(n->Type == 0x7F && n->SubType == 0xFF)) {
    UINT32 nlen = (UINT32)(n->Length[0] | ((UINT32)n->Length[1] << 8));
    // HARDDRIVE_DEVICE_PATH: Type=4, SubType=1, Length=42
    if (n->Type == 4 && n->SubType == 1 && nlen >= 42) {
      UINT8 *hd = (UINT8 *)n;
      UINT8 sig_type = hd[41];
      if (sig_type == 2) { // GPT GUID at hd[24..39]
        fmt_guid_uuid(hd + 24, uuid_str);
        return !uuid_str_is_zero(uuid_str);
      }
    }
    n = (EFI_DEVICE_PATH *)((UINT8 *)n + nlen);
  }
  return FALSE;
}

#if defined(XNU_LOADER_PLATFORM_SC8280XP) || defined(XNU_LOADER_PLATFORM_YOGA_SLIM7X)
// /arm-io/gic, the interrupt-parent board.dtb's fixups name: one cell, the INTID
#define PD_GIC_PHANDLE    0x7ff00002
#endif

EFI_STATUS dt_build(
    AppContext *ctx,
    VOID **out_blob,
    UINT32 *out_size,
    LowMemBuffer *out_buf,
    const CHAR8 *boot_args,
    UINT64 rt_table_phys)
{
  if (!ctx || !out_blob || !out_size || !out_buf || !boot_args)
    return EFI_INVALID_PARAMETER;

  // 8 KB for the DT blob in the boot-info block (>= 0x100000), it survives pmap_lowmem_finalize
  EFI_PHYSICAL_ADDRESS dt_addr = XNU_DEVTREE_PHYS;
  EFI_STATUS status = uefi_call_wrapper(ctx->bs->AllocatePages, 4,
      AllocateAddress,
      EfiLoaderData,
      XNU_DEVTREE_PAGES,
      &dt_addr);
  if (EFI_ERROR(status)) {
    log_info(L"DT: AllocatePages failed: %r\n", status);
    return status;
  }

  UINTN dt_size = EFI_PAGE_SIZE * XNU_DEVTREE_PAGES;
  UINT8 *dt_base = (UINT8 *)(UINTN)dt_addr;
  SetMem(dt_base, dt_size, 0);

  DeviceTreeNode *chosen = dt_create_node(ctx);
  // function scope so the /options platform-uuid fallback below can reuse it
  CHAR8 boot_uuid_str[37];
  boot_uuid_str[0] = '\0';

  dt_prop_str(ctx, chosen, "name", "chosen");
  dt_prop_str(ctx, chosen, "boot-args", boot_args);

  // kmutil panics "failed to get manifest properties" without /chosen/manifest-properties
  // and "non-sensical crypto hash method" without crypto-hash-method
  {
    DeviceTreeNode *manifest = dt_create_node(ctx);
    dt_prop_str(ctx, manifest, "name", "manifest-properties");
    dt_prop_str(ctx, manifest, "crypto-hash-method", "sha2-384");
    dt_add_child(ctx, chosen, manifest);
    dt_prop_str(ctx, chosen, "crypto-hash-method", "sha2-384");
  }

  // generatePlatformUUID hashes these two, without them IOPlatformUUID never appears
  // and gethostuuid (opendirectoryd) blocks forever
  {
    static const UINT8 unique_chip_id[8] = { 0x50, 0x44, 0x56, 0x4d, 0x00, 0x00, 0x00, 0x01 };
    dt_prop(ctx, chosen, "unique-chip-id", unique_chip_id, sizeof(unique_chip_id));
    dt_prop_u32(ctx, chosen, "chip-id", 0xfe00);
  }

  // arm64 xnu (CONFIG_CSR_FROM_DT) reads SIP from /chosen/asmb: lp-sip0 is csr_config
  // lp-sip1 the "unauthenticated root allowed" bit (kern_csr.c csr_bootstrap)
  {
    UINT32 csr;
    if (boot_cmdline_csr_config(boot_args, &csr)) {
      DeviceTreeNode *asmb = dt_create_node(ctx);
      dt_prop_str(ctx, asmb, "name", "asmb");
      dt_prop_u64(ctx, asmb, "lp-sip0", csr);
      dt_prop_u32(ctx, asmb, "lp-sip1", (csr & (1u << 11)) ? 1 : 0);
      dt_add_child(ctx, chosen, asmb);
    }
  }

  // xnu 12377 needs the whole bank triple in /chosen or panics "IONVRAMCHRPHandler creation failed"
  // nvram-proxy-data must be exactly nvram-bank-size, a blank image still gets the CHRP handler
  {
    static UINT8 nvram_blank[XNU_NVRAM_BANK_SIZE];
    chrp_build_blank_bank(nvram_blank, sizeof(nvram_blank));
    dt_prop_u32(ctx, chosen, "nvram-total-size",   XNU_NVRAM_BANK_SIZE);
    dt_prop_u32(ctx, chosen, "nvram-bank-size",    XNU_NVRAM_BANK_SIZE);
    dt_prop_u32(ctx, chosen, "nvram-bank-count",   1);
    dt_prop_u32(ctx, chosen, "nvram-current-bank", 0);
    dt_prop(ctx, chosen, "nvram-proxy-data", nvram_blank, sizeof(nvram_blank));
  }

  // ml_unsafe_kernel_text_init() asserts on DEVELOPMENT/DEBUG when this is absent
  // zero says CTRR stays off, true for QEMU virt built NO_MONITOR
  dt_prop_u32(ctx, chosen, "kernel-ctrr-to-be-enabled", 0);

  // boot-uuid / apfs-preboot-uuid: prefer an explicit root UUID
  // the ESP's device path is usually some other volume and must never become a strict root match
  {
    CHAR8 uuid_str[37];
    BOOLEAN got_uuid = boot_arg_get_uuid(boot_args, "boot-uuid", uuid_str) ||
                       boot_arg_get_uuid(boot_args, "root-uuid", uuid_str);
    BOOLEAN got_hfs_uuid = FALSE;
    BOOLEAN got_ext4_uuid = FALSE;
    BOOLEAN got_apfs_uuid = FALSE;
    BOOLEAN got_boot_volume_uuid = FALSE;

    // HFS, then ext4, then APFS, all on the disk the loader came from before any other disk:
    // an internal disk's volume must not shadow the root on a USB stick (issue 256)
    for (UINTN pass = 0; pass < 2 && !got_uuid && !got_hfs_uuid && !got_ext4_uuid &&
                         !got_apfs_uuid; pass++) {
      BOOLEAN boot_disk = pass == 0;

      got_hfs_uuid = find_volume_uuid(ctx, read_hfs_uuid_from_blockio, boot_disk, uuid_str);

      // no HFS volume: try ext4, whose driver publishes boot-uuid-media like AppleFileSystemDriver
      // without a firmware disk (Linux-image entry) ext4-uuid names it, an MBR partition has no GPT UUID
      if (!got_hfs_uuid) {
        got_ext4_uuid = (boot_disk && boot_arg_get_uuid(boot_args, "ext4-uuid", uuid_str)) ||
                        find_volume_uuid(ctx, read_ext4_uuid_from_blockio, boot_disk, uuid_str);
      }

      // then an APFS container, whose driver publishes boot-uuid-media matching nx_uuid from block zero
      // no firmware disk (Linux-image entry): the container UUID may come from boot-args as if read from block zero
      if (!got_hfs_uuid && !got_ext4_uuid) {
        got_apfs_uuid = boot_disk && boot_arg_get_uuid(boot_args, "apfs-container-uuid", uuid_str);
        // IOUUIDMatching compares exactly and APFS media publish their uuids in upper case
        for (UINTN _c = 0; got_apfs_uuid && _c < 36; _c++)
          if (uuid_str[_c] >= 'a' && uuid_str[_c] <= 'f') uuid_str[_c] -= 'a' - 'A';
        got_apfs_uuid = got_apfs_uuid ||
                        find_volume_uuid(ctx, read_apfs_uuid_from_blockio, boot_disk, uuid_str);
      }
    }

    if (!got_uuid && !got_hfs_uuid && !got_ext4_uuid && !got_apfs_uuid) {
      got_boot_volume_uuid = dp_get_partition_uuid(ctx, uuid_str);
    }

    if (!got_uuid && !got_hfs_uuid && !got_ext4_uuid && !got_apfs_uuid &&
        !got_boot_volume_uuid) {
      CHAR8 fallback[] = "dd5c6498-90d9-4b35-a95f-1944ebc01791";
      for (UINTN _i = 0; _i < 37; _i++) uuid_str[_i] = fallback[_i];
    }
    dt_prop_str(ctx, chosen, "boot-uuid", uuid_str);
    for (UINTN _u = 0; _u < 37; _u++) boot_uuid_str[_u] = uuid_str[_u];
    dt_prop_str(ctx, chosen, "apfs-preboot-uuid", uuid_str);

    // strict UUID matching only for an explicit root UUID, IOMedia's UUID is the GPT partition's
    // for a discovered HFS UUID, IOKitBSDInit and AppleFileSystemDriver publish boot-uuid(-media)
    if (got_uuid) {
      CHAR8 rm[256];
      CHAR8 *p = rm;
      // <dict><key>IOProviderClass</key><string>IOMedia</string>
      // <key>IOPropertyMatch</key><dict><key>UUID</key><string>UUID</string></dict></dict>
      static const CHAR8 rm_a[] = "<dict><key>IOProviderClass</key><string>IOMedia</string>"
                                   "<key>IOPropertyMatch</key><dict><key>UUID</key><string>";
      static const CHAR8 rm_b[] = "</string></dict></dict>";
      UINTN la = 0; while (rm_a[la]) la++;
      UINTN lb = 0; while (rm_b[lb]) lb++;
      for (UINTN _i = 0; _i < la; _i++) *p++ = rm_a[_i];
      for (UINTN _i = 0; _i < 36; _i++) *p++ = uuid_str[_i];
      for (UINTN _i = 0; _i < lb; _i++) *p++ = rm_b[_i];
      *p++ = '\0';
      dt_prop_str(ctx, chosen, "root-matching", rm);
    } else {
      dt_prop_str(ctx, chosen, "root-matching",
          "<dict><key>IOProviderClass</key><string>IOMedia</string>"
          "<key>IOPropertyMatch</key><dict><key>Whole Media</key></dict></dict>");
    }
  }

  {
    CHAR8 volgroup_uuid[37];
    if (boot_arg_get_uuid(boot_args, "associated-volume-group", volgroup_uuid) ||
        boot_arg_get_uuid(boot_args, "volgroup-uuid", volgroup_uuid)) {
      dt_prop_str(ctx, chosen, "associated-volume-group", volgroup_uuid);
    }
  }

  {
    CHAR8 boot_objects_path[256];
    if (boot_arg_get_value(boot_args, "boot-objects-path",
                           boot_objects_path, sizeof(boot_objects_path))) {
      dt_prop_str(ctx, chosen, "boot-objects-path", boot_objects_path);
    }
  }

  // boot-file: path to the kernel on the boot volume
  dt_prop_str(ctx, chosen, "boot-file", "\\EFI\\BOOT\\kernel");

  // boot-device-path is the boot volume's EFI device path, boot-file-path adds the kernel FilePath node
  // falls back to a 4-byte end node without a volume handle
  {
    static const UINT8 devpath_end[4] = { 0x7F, 0xFF, 0x04, 0x00 };
    static EFI_GUID dp_guid = EFI_DEVICE_PATH_PROTOCOL_GUID;

    EFI_DEVICE_PATH *vol_dp = NULL;
    UINT32 vol_dp_len = 0;   // bytes up to and including end node

    if (ctx->boot_volume &&
        !EFI_ERROR(uefi_call_wrapper(ctx->bs->HandleProtocol, 3,
                                     ctx->boot_volume, &dp_guid,
                                     (VOID **)&vol_dp)) && vol_dp) {
      // measure length up to the end node, plus 4 for it
      EFI_DEVICE_PATH *n = vol_dp;
      while (!(n->Type == 0x7F && n->SubType == 0xFF)) {
        UINT32 nlen = (UINT32)(n->Length[0] | ((UINT32)n->Length[1] << 8));
        vol_dp_len += nlen;
        n = (EFI_DEVICE_PATH *)((UINT8 *)n + nlen);
      }
      vol_dp_len += 4; // include end node
    }

    // boot-device-path
    if (vol_dp_len >= 4) {
      dt_prop(ctx, chosen, "boot-device-path", (VOID *)vol_dp, vol_dp_len);
    } else {
      dt_prop(ctx, chosen, "boot-device-path", (VOID *)devpath_end, 4);
    }

    // boot-file-path: volume path (minus its end node) + FilePath node + end
    {
      static const CHAR16 kpath[] = L"\\EFI\\BOOT\\kernel";
      // kpath is 16 chars + null = 34 bytes, node = 4 + 34 = 38
      UINT32 fp_node_len = (UINT32)(4 + (16 + 1) * 2);
      UINT32 vol_prefix  = (vol_dp_len >= 4) ? (vol_dp_len - 4) : 0;
      UINT32 file_dp_len = vol_prefix + fp_node_len + 4;

      UINT8 *file_dp_buf = NULL;
      if (!EFI_ERROR(uefi_call_wrapper(ctx->bs->AllocatePool, 3,
                                       EfiBootServicesData, file_dp_len,
                                       (VOID **)&file_dp_buf))) {
        if (vol_prefix)
          CopyMem(file_dp_buf, vol_dp, vol_prefix);

        // FilePath node at offset vol_prefix
        UINT8 *fp = file_dp_buf + vol_prefix;
        fp[0] = 4;   // type: Media
        fp[1] = 4;   // subtype: File Path
        fp[2] = (UINT8)(fp_node_len & 0xFF);
        fp[3] = (UINT8)(fp_node_len >> 8);
        CopyMem(fp + 4, kpath, (16 + 1) * 2);

        // end node
        UINT8 *ep = fp + fp_node_len;
        ep[0] = 0x7F; ep[1] = 0xFF; ep[2] = 0x04; ep[3] = 0x00;

        dt_prop(ctx, chosen, "boot-file-path", (VOID *)file_dp_buf, file_dp_len);
        uefi_call_wrapper(ctx->bs->FreePool, 1, file_dp_buf);
      } else {
        dt_prop(ctx, chosen, "boot-file-path", (VOID *)devpath_end, 4);
      }
    }
  }

  // boot-kernelcache-adler32 is zero without a prelinked kernel cache
  {
    UINT32 adler = 0;
    dt_prop(ctx, chosen, "boot-kernelcache-adler32", &adler, 4);
  }

  // entropy for PE_get_random_seed(): EFI_RNG_PROTOCOL if present, else counter + xorshift
  {
    // 256 bytes: arm64 xnu asks for 4*SHA512_DIGEST_LENGTH and panics in bootseed_init_bootloader on less
    // x86_64 only reads 64
    UINT8 seed[256];
    static EFI_GUID rng_guid = EFI_RNG_PROTOCOL_GUID;
    EFI_RNG_PROTOCOL *rng = NULL;
    BOOLEAN got_rng = FALSE;

    if (!EFI_ERROR(uefi_call_wrapper(ctx->bs->LocateProtocol, 3,
                                     &rng_guid, NULL, (VOID **)&rng)) && rng) {
      // must use uefi_call_wrapper, firmware methods are MS x64 ABI and a direct call faults
      // OVMF has no RNG protocol, so this only crashed on real hardware after "found HFS boot UUID"
      if (!EFI_ERROR(uefi_call_wrapper(rng->GetRNG, 4, rng, NULL, sizeof(seed), seed)))
        got_rng = TRUE;
    }

    if (!got_rng) {
      // fallback: xorshift64 seeded from TSC on x86_64, CNTVCT_EL0 on arm64
      UINT64 state = rdtsc64_raw();
      if (!state)
        state = 0xDEADBEEFCAFEBABEULL;
      for (UINTN si = 0; si < sizeof(seed); si++) {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        seed[si] = (UINT8)state;
      }
    }

    dt_prop(ctx, chosen, "random-seed", seed, sizeof(seed));
  }

  // booter-name: boot.efi writes "boot.efi" (9 bytes incl null)
  dt_prop_str(ctx, chosen, "booter-name", "boot.efi");

  static const CHAR8 binfo[] = "boot.efi";
  dt_prop_str(ctx, chosen, "booter-build-info", binfo);

  // machine-signature: FACS.HardwareSignature as boot.efi reads it via FACP, 0 on OVMF
  {
    UINT32 sig = 0;
    dt_prop_u32(ctx, chosen, "machine-signature", sig);
  }

  // boot.efi sets these from the FileVault unlock state, read by IOHibernate and loginwindow
  // unencrypted boot: kIOScreenLockNoLock (1) and no user matched (0)
  {
    UINT32 io_screen_lock_state = 1; // kIOScreenLockNoLock
    UINT32 io_fde_user_matched  = 0;
    dt_prop_u32(ctx, chosen, "IOScreenLockState", io_screen_lock_state);
    dt_prop_u32(ctx, chosen, "IOFDEUserMatched", io_fde_user_matched);
  }

  typedef struct {
    UINT64 paddr;
    UINT64 length;
  } MemoryMapFileInfo;

  DeviceTreeNode *memory_map = NULL;

#if defined(__aarch64__)
  // dram-base / dram-size: the real RAM extent as iBoot reports it, beyond physBase/memSize
  // arm_init() panics if either is missing, gDramBase/gDramSize feed pmap accounting
  {
    UINT64 dram_base = XNU_LOADER_RAM_BASE;
    // the DRAM extent includes reserved gaps, a sum of usable bytes makes XNU treat upper RAM as device memory
    UINT64 dram_size = app_detect_physical_memory_extent(ctx, dram_base);
    log_info(L"DT: DRAM extent base=0x%lx size=0x%lx\r\n", dram_base, dram_size);
    dt_prop(ctx, chosen, "dram-base", &dram_base, sizeof(dram_base));
    dt_prop(ctx, chosen, "dram-size", &dram_size, sizeof(dram_size));
  }

  {
    typedef struct {
      UINT32 version;
      UINT8  uuid[16];
      UINT32 num_entries;
    } TrustCacheModule1Empty;

    EFI_PHYSICAL_ADDRESS tc_phys = ctx->trustcache_phys;
    EFI_STATUS tc_status = EFI_SUCCESS;
    if (tc_phys == 0) {
      tc_phys = XNU_TRUSTCACHE_PHYS;
      tc_status = uefi_call_wrapper(ctx->bs->AllocatePages, 4,
          AllocateAddress, EfiLoaderData, 1, &tc_phys);
    }
    if (!EFI_ERROR(tc_status) && ctx->trustcache_data != NULL) {
      // Apple's trust caches from \trustcache.bin, already in the offsets header + modules layout
      CopyMem((VOID *)(UINTN)tc_phys, ctx->trustcache_data, ctx->trustcache_size);

      if (memory_map == NULL) {
        memory_map = dt_create_node(ctx);
        dt_prop_str(ctx, memory_map, "name", "memory-map");
      }

      MemoryMapFileInfo tc_info;
      tc_info.paddr = (UINT64)tc_phys;
      tc_info.length = ctx->trustcache_size;
      dt_prop(ctx, memory_map, "TrustCache", &tc_info, sizeof(tc_info));

      log_info(L"DT: TrustCache at 0x%lx, %lu bytes\r\n", (UINT64)tc_phys, ctx->trustcache_size);
    } else if (!EFI_ERROR(tc_status)) {
      TrustCacheModule1Empty *tc = (TrustCacheModule1Empty *)(UINTN)tc_phys;
      SetMem(tc, EFI_PAGE_SIZE, 0);
      tc->version = 1;
      tc->num_entries = 0;

      if (memory_map == NULL) {
        memory_map = dt_create_node(ctx);
        dt_prop_str(ctx, memory_map, "name", "memory-map");
      }

      MemoryMapFileInfo tc_info;
      tc_info.paddr = (UINT64)tc_phys;
      tc_info.length = sizeof(TrustCacheModule1Empty);
      dt_prop(ctx, memory_map, "TrustCache", &tc_info, sizeof(tc_info));

      log_info(L"DT: empty static TrustCache at 0x%lx\r\n", (UINT64)tc_phys);
    } else {
      log_info(L"DT: TrustCache page alloc failed: %r (skipping)\r\n", tc_status);
    }
  }
#endif
#if defined(__riscv)
  // the kernel panics without dram-base and dram-size, the bank that holds the kernel
  {
    UINT64 dram_base = ctx->dram_base;
    UINT64 dram_size = ctx->dram_size;
    dt_prop(ctx, chosen, "dram-base", &dram_base, sizeof(dram_base));
    dt_prop(ctx, chosen, "dram-size", &dram_size, sizeof(dram_size));
  }
  if (ctx->fdt_copy_size != 0) {
    if (memory_map == NULL) {
      memory_map = dt_create_node(ctx);
      dt_prop_str(ctx, memory_map, "name", "memory-map");
    }
    MemoryMapFileInfo fdt_info;
    fdt_info.paddr = (UINT64)ctx->fdt_copy_phys;
    fdt_info.length = ctx->fdt_copy_size;
    dt_prop(ctx, memory_map, "FDT", &fdt_info, sizeof(fdt_info));
  }
#endif

  if (ctx->ramdisk_size != 0) {
    if (memory_map == NULL) {
      memory_map = dt_create_node(ctx);
      dt_prop_str(ctx, memory_map, "name", "memory-map");
    }
    MemoryMapFileInfo ramdisk_info;
    ramdisk_info.paddr = (UINT64)ctx->ramdisk_phys;
    ramdisk_info.length = ctx->ramdisk_size;
    dt_prop(ctx, memory_map, "RAMDisk", &ramdisk_info, sizeof(ramdisk_info));
    log_info(L"DT: RAMDisk at 0x%lx size=0x%lx\r\n",
             (UINT64)ctx->ramdisk_phys, ctx->ramdisk_size);
  }

  for (UINTN i = 0; i < ctx->firmware_count; i++) {
    if (memory_map == NULL) {
      memory_map = dt_create_node(ctx);
      dt_prop_str(ctx, memory_map, "name", "memory-map");
    }
    MemoryMapFileInfo fw_info;
    fw_info.paddr = (UINT64)ctx->firmware[i].phys;
    fw_info.length = ctx->firmware[i].size;
    dt_prop(ctx, memory_map, ctx->firmware[i].name, &fw_info, sizeof(fw_info));
    log_info(L"DT: %a at 0x%lx size=0x%lx\r\n", ctx->firmware[i].name,
             (UINT64)fw_info.paddr, fw_info.length);
  }

  if (memory_map != NULL)
    dt_add_child(ctx, chosen, memory_map);

  DeviceTreeNode *platform = dt_create_node(ctx);
  dt_prop_str(ctx, platform, "name", "platform");

  UINT64 initial_tsc = 0;
  UINT64 tsc_frequency = estimate_tsc_frequency(ctx, &initial_tsc);
  if (tsc_frequency == 0)
    tsc_frequency = 1500000000ULL;

  // FSBFrequency: Ivy Bridge-E (Mac Pro 6,1) has a 100 MHz BCLK
  // tsc_init combines it with MSR_IA32_PERF_STATUS for the TSC frequency
  dt_prop_u64(ctx, platform, "FSBFrequency", 100000000ULL);

  // TSCFrequency/InitialTSC: for PureDarwin's tsc_init where the ratio MSRs are missing or unsafe
  dt_prop_u64(ctx, platform, "TSCFrequency", tsc_frequency);
  dt_prop_u64(ctx, platform, "InitialTSC", initial_tsc);
  log_info(L"TSC: initial=0x%lx estimated frequency=%lu Hz\r\n",
           initial_tsc, tsc_frequency);

  // system-id: 16-byte hardware UUID, boot.efi takes it from the DT or EFI variable "p"
  // a fixed Mac Pro 6,1 style UUID for QEMU
  {
    UINT8 uuid[16] = {
      0xDE, 0xAD, 0xBE, 0xEF, 0xCA, 0xFE, 0x00, 0x01,
      0x80, 0x00, 0x00, 0x26, 0xB9, 0x58, 0x4C, 0x4A
    };
    dt_prop(ctx, platform, "system-id", uuid, 16);
  }

  // one child per ConfigurationTable entry with "guid" and "table", ACPI entries also get "alias"
  // XNU finds ACPI through these without scanning memory
  log_info(L"DT: config-table loop (%lu entries)\r\n",
           (UINT64)ctx->st->NumberOfTableEntries);
  DeviceTreeNode *cfg_tbl = dt_create_node(ctx);
  dt_prop_str(ctx, cfg_tbl, "name", "configuration-table");

  static const EFI_GUID acpi20_guid = ACPI_20_TABLE_GUID;
  static const EFI_GUID acpi_guid   = ACPI_TABLE_GUID;

  for (UINTN ci = 0; ci < ctx->st->NumberOfTableEntries; ci++) {
    EFI_CONFIGURATION_TABLE *entry = &ctx->st->ConfigurationTable[ci];

    DeviceTreeNode *child = dt_create_node(ctx);

    {
      CHAR8 gname[37];
      EFI_GUID *g = &entry->VendorGuid;
      UINT8 *b = (UINT8 *)g;
      // format as xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx
      UINTN gi = 0;
      // Data1 (4 bytes, big-endian display)
      for (int j = 3; j >= 0; j--) { gname[gi++] = "0123456789abcdef"[b[j]>>4]; gname[gi++] = "0123456789abcdef"[b[j]&0xf]; }
      gname[gi++] = '-';
      for (int j = 5; j >= 4; j--) { gname[gi++] = "0123456789abcdef"[b[j]>>4]; gname[gi++] = "0123456789abcdef"[b[j]&0xf]; }
      gname[gi++] = '-';
      for (int j = 7; j >= 6; j--) { gname[gi++] = "0123456789abcdef"[b[j]>>4]; gname[gi++] = "0123456789abcdef"[b[j]&0xf]; }
      gname[gi++] = '-';
      for (int j = 8; j <= 9; j++) { gname[gi++] = "0123456789abcdef"[b[j]>>4]; gname[gi++] = "0123456789abcdef"[b[j]&0xf]; }
      gname[gi++] = '-';
      for (int j = 10; j <= 15; j++) { gname[gi++] = "0123456789abcdef"[b[j]>>4]; gname[gi++] = "0123456789abcdef"[b[j]&0xf]; }
      gname[gi] = '\0';
      dt_prop_str(ctx, child, "name", gname);
    }

    dt_prop(ctx, child, "guid", &entry->VendorGuid, 16);
    UINT64 tbl_addr = (UINT64)(UINTN)entry->VendorTable;
    dt_prop(ctx, child, "table", &tbl_addr, 8);

    if (CompareMem(&entry->VendorGuid, &acpi20_guid, 16) == 0)
      dt_prop_str(ctx, child, "alias", "ACPI_20");
    else if (CompareMem(&entry->VendorGuid, &acpi_guid, 16) == 0)
      dt_prop_str(ctx, child, "alias", "ACPI");

    dt_add_child(ctx, cfg_tbl, child);
  }
  log_info(L"DT: config-table done\r\n");

  DeviceTreeNode *rt_svcs = dt_create_node(ctx);
  dt_prop_str(ctx, rt_svcs, "name", "runtime-services");

  // table: the original RT physical address, boot.c's copy at tbl_phys+0x200 is unknown here
  // XNU sets up runtime calls from it using the SVAM-adjusted VA
  {
    UINT64 rt_phys = rt_table_phys
        ? rt_table_phys
        : (UINT64)(UINTN)(ctx->st->RuntimeServices);
    dt_prop_u64(ctx, rt_svcs, "table", rt_phys);
  }

  DeviceTreeNode *kcompat = dt_create_node(ctx);
  dt_prop_str(ctx, kcompat, "name", "kernel-compatibility");
// describes the kernel: an ia32 loader still boots x86_64
#if defined(CONFIG_x86_64)
  dt_prop_u32(ctx, kcompat, "x86_64", 1);
#elif defined(__aarch64__)
  // a real arm64/BCM2837 boot needs its own tree (FDT board info, mailbox memory layout, no ACPI)
  // this only lets the kcompat marker match the compiling arch
  dt_prop_u32(ctx, kcompat, "arm64", 1);
#elif defined(__riscv)
  dt_prop_u32(ctx, kcompat, "riscv64", 1);
#else
#error "devtree.c: unsupported architecture"
#endif

  DeviceTreeNode *efi = dt_create_node(ctx);
  dt_prop_str(ctx, efi, "name", "efi");

  // firmware-vendor: UTF-16 from the system table, (wcslen + 1) * 2 bytes with the null
  {
    CHAR16 *vendor = ctx->st->FirmwareVendor;
    UINTN wlen = dt_wcs_len(vendor);
    UINT32 blen = (UINT32)((wlen + 1) * 2);
    dt_prop(ctx, efi, "firmware-vendor", vendor, blen);
  }

  // firmware-revision: 4-byte UINT32 from EFI System Table
  dt_prop_u32(ctx, efi, "firmware-revision", ctx->st->FirmwareRevision);

  // firmware-abi: "EFI64" for 64-bit mode (efiMode=64 in boot_args)
  dt_prop_str(ctx, efi, "firmware-abi", "EFI64");

  dt_add_child(ctx, efi, platform);
  dt_add_child(ctx, efi, cfg_tbl);
  dt_add_child(ctx, efi, rt_svcs);
  dt_add_child(ctx, efi, kcompat);

#if defined(__aarch64__)
  // xnu takes every child of /cpus for a cpu, so the firmware's idle states go under /psci
  DeviceTreeNode *idle_states = dt_create_node(ctx);
  DeviceTreeNode *cpus = dt_create_node(ctx);
  dt_prop_str(ctx, cpus, "name", "cpus");

  // keep this node to the ARM device-tree binding, XNU accepts a 32-bit reg
  // but other consumers decode CPU IDs with the parent cell sizes
  dt_prop_u32(ctx, cpus, "#address-cells", 2);
  dt_prop_u32(ctx, cpus, "#size-cells", 0);

  // one node per enabled processor, xnu's virt config caps MAX_CPUS at 8
  // only the boot CPU has state "running", which is how xnu picks it out
  {
    UINT64 mpidr[32];
    UINT32 cap[32] = { 0 }, cap_min = 0, cap_max = 0;
    UINTN ncpu = acpi_cpu_mpidrs(ctx, mpidr, 32);
    if (ncpu == 0) {
      ncpu = fdt_cpu_mpidrs(ctx, mpidr, cap, 32);
    } else {
      // the MADT does not tell core types apart, a device tree beside it (board.dtb) does
      UINT64 fdt_mpidr[32];
      UINT32 fdt_cap[32] = { 0 };
      UINTN nfdt = fdt_cpu_mpidrs(ctx, fdt_mpidr, fdt_cap, 32);
      for (UINTN ci = 0; ci < ncpu; ci++) {
        for (UINTN fi = 0; fi < nfdt; fi++) {
          if ((mpidr[ci] & 0xff00ffffffULL) == (fdt_mpidr[fi] & 0xff00ffffffULL))
            cap[ci] = fdt_cap[fi];
        }
      }
    }
    for (UINTN ci = 0; ci < ncpu; ci++) {
      if (cap[ci] != 0 && (cap_min == 0 || cap[ci] < cap_min))
        cap_min = cap[ci];
      if (cap[ci] > cap_max)
        cap_max = cap[ci];
    }
    UINT64 cntfrq;

    __asm__ volatile ("mrs %0, cntfrq_el0" : "=r"(cntfrq));
    UINT64 boot_affinity;
    __asm__ volatile ("mrs %0, mpidr_el1" : "=r"(boot_affinity));
    boot_affinity &= 0xff00ffffffULL;
    UINTN boot_index = 0;
    while (boot_index < ncpu && (mpidr[boot_index] & 0xff00ffffffULL) != boot_affinity)
      ++boot_index;
    if (boot_index == ncpu) {
      // the cpu running this is kept even when the firmware leaves it out of the list
      if (ncpu == 32) --boot_index;
      else ++ncpu;
      mpidr[boot_index] = boot_affinity;
      cap[boot_index] = 0;
    }
    for (UINTN ci = 0; ci < ncpu; ci++) {
      CHAR8 name[8] = { 'c', 'p', 'u', '@', 0, 0, 0, 0 };
      DeviceTreeNode *cpu = dt_create_node(ctx);

      if (ci >= 10) {
        name[4] = (CHAR8)('0' + (ci / 10));
        name[5] = (CHAR8)('0' + (ci % 10));
      } else {
        name[4] = (CHAR8)('0' + ci);
      }
      dt_prop_str(ctx, cpu, "name", name);
      dt_prop_str(ctx, cpu, "device_type", "cpu");
      dt_prop_str(ctx, cpu, "state", ci == boot_index ? "running" : "waiting");
      dt_prop_u64(ctx, cpu, "reg", mpidr[ci]);
      dt_prop_u32(ctx, cpu, "timebase-frequency", (UINT32)cntfrq);
      // mixed core types (capacity-dmips-mhz differs): "P" for the fastest, "E" for the rest, as Apple's
      // device trees spell cluster-type. xnu then makes one cluster of each. A cpu of unknown capacity is
      // "E" too, an AMP xnu panics on one with no types
      if (cap_min != 0 && cap_min != cap_max) {
        if (cap[ci] == 0)
          log_info(L"DT: cpu%lu (mpidr 0x%lx) has no capacity in the device tree, tagged E\r\n",
                  (UINT64)ci, mpidr[ci]);
        dt_prop_str(ctx, cpu, "cluster-type", cap[ci] == cap_max ? "P" : "E");
      }
      dt_add_child(ctx, cpus, cpu);
    }
    log_info(L"DT: published %lu cpu node(s)\r\n", (UINT64)ncpu);
  }

  DeviceTreeNode *armio = dt_create_node(ctx);
  dt_prop_str(ctx, armio, "name", "arm-io");
#if defined(XNU_LOADER_PLATFORM_GENERIC)
  // platform expert board drivers still key on this tag, so known boards keep theirs
  // anything else read from its device tree is "fdt-io"
  {
    CONST CHAR8 *io_type = "fdt-io";
    if (g_board.is_qemu_virt)
      io_type = "qemuvirt-io";
#if defined(XNU_LOADER_PLATFORM_SUN50I)
    io_type = "sun50i-io";
#elif defined(XNU_LOADER_PLATFORM_SG2002)
    io_type = "sg2002-io";
#endif
    dt_prop_str(ctx, armio, "device_type", io_type);
  }
  {
    // peripheral window: pe_arm_get_soc_base_phys() returns the second cell, reg offsets below are relative to it
    UINT64 ranges[3] = { 0, g_board.soc_base, g_board.soc_size };
    dt_prop(ctx, armio, "ranges", ranges, sizeof(ranges));
  }
#if defined(XNU_LOADER_RAMLOG)
  // a board built with a ram log has no reachable uart, the log is XNU's console
  BOOLEAN xnu_console = TRUE;
#else
  BOOLEAN xnu_console = g_board.uart_kind != FDT_UART_NONE;
#endif
  if (xnu_console) {
    // xnu 12377's serial_init matches "compatible" on the node /defaults serial-device names, so the
    // node needs both, every 16550 goes to pe_serial.c's DesignWare driver with layout and clock spelled out
    DeviceTreeNode *uart0 = dt_create_node(ctx);
    UINT64 uart_reg[2] = { g_board.uart_base - g_board.soc_base, g_board.uart_size };
#if defined(XNU_LOADER_RAMLOG)
    uart_reg[0] = XNU_LOADER_RAMLOG - g_board.soc_base;
    uart_reg[1] = RAMLOG_TOTAL;
#endif
    dt_prop_str(ctx, uart0, "name", "uart0");
    dt_prop_u32(ctx, uart0, "AAPL,phandle", XNU_LOADER_UART0_PHANDLE);
    dt_prop(ctx, uart0, "reg", uart_reg, sizeof(uart_reg));
#if defined(XNU_LOADER_RAMLOG)
    if (TRUE) {
      dt_prop_str(ctx, uart0, "compatible", "pd,ramlog");
    } else
#endif
    if (g_board.uart_kind == FDT_UART_PL011) {
      dt_prop_str(ctx, uart0, "compatible", "arm,pl011");
    } else {
      dt_prop_str(ctx, uart0, "compatible", "snps,dw-apb-uart");
      dt_prop_u32(ctx, uart0, "reg-shift", g_board.uart_shift);
      dt_prop_u32(ctx, uart0, "reg-io-width", g_board.uart_width);
      if (g_board.uart_clock)
        dt_prop_u32(ctx, uart0, "clock-frequency", g_board.uart_clock);
      dt_prop_u32(ctx, uart0, "current-speed", g_board.uart_baud);
    }
    dt_add_child(ctx, armio, uart0);
  }
  if (g_board.gic_version) {
    // gic-400: distributor then cpu interface. gic-v3: distributor then the
    // redistributor region, walked per cpu by GICR_TYPER.
    DeviceTreeNode *gic = dt_create_node(ctx);
    UINT64 gic_reg[4] = { g_board.gicd_base - g_board.soc_base, g_board.gicd_size,
                          g_board.gic2_base - g_board.soc_base, g_board.gic2_size };
    dt_prop_str(ctx, gic, "name", "gic");
    dt_prop_str(ctx, gic, "compatible", g_board.gic_version == 3 ? "arm,gic-v3" : "arm,gic-400");
    dt_prop(ctx, gic, "reg", gic_reg, sizeof(gic_reg));
    if (g_board.gic_version == 3 && g_board.gicr_stride)
      dt_prop_u64(ctx, gic, "redistributor-stride", g_board.gicr_stride);
    // the virtual timer's INTID when the board's /timer gives one, 27 is xnu's default
    if (g_board.timer_virt_intid)
      dt_prop_u32(ctx, gic, "timer-ppi", g_board.timer_virt_intid);
#if defined(XNU_LOADER_PLATFORM_SC8280XP) || defined(XNU_LOADER_PLATFORM_YOGA_SLIM7X)
    // the controller for device interrupts (PDArmGICSPI)
    dt_prop(ctx, gic, "interrupt-controller", NULL, 0);
    dt_prop_u32(ctx, gic, "#interrupt-cells", 1);
    dt_prop_u32(ctx, gic, "AAPL,phandle", PD_GIC_PHANDLE);
#endif
    dt_add_child(ctx, armio, gic);
  }
#if defined(XNU_LOADER_HANG_WDT) && !defined(XNU_LOADER_HANG_WDT_TEGRA)
  {
    // the qualcomm apss watchdog the entry stub armed, for xnu to pet (osfmk/arm64/sleh.c), reg in the
    // arm-io window and "pd,bark-intid" the bark's GIC INTID, not "interrupts": arm-io has no
    // #interrupt-cells, so IODTMapInterrupts would step by zero cells and never return
    DeviceTreeNode *wdt = dt_create_node(ctx);
    UINT64 wdt_reg[2] = { XNU_LOADER_HANG_WDT - g_board.soc_base, 0x1000 };
    dt_prop_str(ctx, wdt, "name", "wdt");
    dt_prop_str(ctx, wdt, "compatible", "qcom,kpss-wdt");
    dt_prop(ctx, wdt, "reg", wdt_reg, sizeof(wdt_reg));
#if defined(XNU_LOADER_HANG_WDT_BARK)
    dt_prop_u32(ctx, wdt, "pd,bark-intid", XNU_LOADER_HANG_WDT_BARK);
#endif
    dt_add_child(ctx, armio, wdt);
  }
#endif
  log_info(L"DT: board uart 0x%lx gic%u 0x%lx/0x%lx timer INTID %u arm-io 0x%lx+0x%lx%s\r\n",
           g_board.uart_base, g_board.gic_version, g_board.gicd_base, g_board.gic2_base,
           g_board.timer_virt_intid, g_board.soc_base, g_board.soc_size,
           g_board.from_fdt ? L" (from fdt)" : L"");
#else
  dt_prop_str(ctx, armio, "device_type", "bcm2837-io");
  {
    UINT64 ranges[3] = { 0, 0x3F000000ULL, 0x01000000ULL };
    dt_prop(ctx, armio, "ranges", ranges, sizeof(ranges));
  }
#endif

#if defined(XNU_LOADER_PLATFORM_GENERIC)
  // only boards whose tree has a generic ecam host bridge, qemu virt's
  DeviceTreeNode *pci = g_board.has_pci_ecam ? dt_create_node(ctx) : NULL;
  if (pci) {
    UINT32 bus_range[2] = { 0, 255 };
    dt_prop_str(ctx, pci, "name", "pci");
    dt_prop_str(ctx, pci, "device_type", "pci");
    dt_prop_str(ctx, pci, "compatible", "pci-host-ecam-generic");
    dt_prop_u32(ctx, pci, "#address-cells", 3);
    dt_prop_u32(ctx, pci, "#size-cells", 2);
    // firmware in ACPI mode installs no fdt, so MCFG's first allocation names the ecam there
    if (!g_board.pci_ecam_base) {
      UINT64 mcfg = acpi_find_table(ctx, "MCFG");
      if (mcfg && *(UINT32 *)(UINTN)(mcfg + 4) >= 60) {
        UINT64 base = *(UINT64 *)(UINTN)(mcfg + 44);
        UINT8 first = *(UINT8 *)(UINTN)(mcfg + 54), last = *(UINT8 *)(UINTN)(mcfg + 55);
        if (base && last >= first) {
          // the allocation's base is where bus 0 would be, even when the first bus is not 0
          g_board.pci_ecam_base = base;
          g_board.pci_ecam_size = ((UINT64)last + 1) << 20;
        }
      }
    }
    // one MiB of config space per bus, PDArmPCI maps what pd-ecam names
    if (g_board.pci_ecam_base && g_board.pci_ecam_size) {
      UINT64 ecam[2] = { g_board.pci_ecam_base, g_board.pci_ecam_size };
      UINT64 buses = g_board.pci_ecam_size >> 20;
      bus_range[1] = (UINT32)((buses > 256 ? 256 : buses) - 1);
      dt_prop(ctx, pci, "pd-ecam", ecam, sizeof(ecam));
    }
    dt_prop(ctx, pci, "bus-range", bus_range, sizeof(bus_range));
  }
#endif
#endif

  DeviceTreeNode *root = dt_create_node(ctx);
  dt_prop_str(ctx, root, "name", "device-tree");
#if defined(__riscv)
  // the board's own nodes, compatible and model come over from the fdt
  status = dt_import_fdt(ctx, root, chosen, NULL);
  if (EFI_ERROR(status)) {
    uefi_call_wrapper(ctx->bs->FreePages, 2, dt_addr, XNU_DEVTREE_PAGES);
    return status;
  }
#else
  // AppleI386GenericPlatform matches on these two root properties
  // without them no IOKit driver starts and XNU hangs waiting for root
  dt_prop_str(ctx, root, "compatible", "ACPI");
#if defined(__aarch64__)
  // on arm64 the model names the machine from SMBIOS when it is not QEMU's, the platform
  // expert tells a real machine from QEMU virt by it
  {
    static CHAR8 model[128];
    dt_prop_str(ctx, root, "model", smbios_system_model(ctx, model, sizeof(model)) ? model : (CHAR8 *)"ACPI");
  }
#else
  dt_prop_str(ctx, root, "model", "ACPI");
#endif
#if defined(__aarch64__) && defined(XNU_LOADER_PLATFORM_GENERIC)
  // a real board's enabled devices come over from its tree so the platform expert publishes nubs
  // for them, QEMU virt keeps the tree it always had
#if !defined(XNU_LOADER_NO_FDT_IMPORT)
  if (g_board.from_fdt && !g_board.is_qemu_virt)
    dt_import_fdt(ctx, root, chosen, idle_states);
#endif
#endif
#endif
  dt_add_child(ctx, root, chosen);

  // XNU's IODTPlatformExpert requires the standard NVRAM options node
  {
    DeviceTreeNode *options = dt_create_node(ctx);
    dt_prop_str(ctx, options, "name", "options");

    {
      UINT8 pu[16];
      BOOLEAN have = smbios_system_uuid(ctx, pu);
      if (!have && boot_uuid_str[0]) have = uuid_str_to_bytes(boot_uuid_str, pu);
      if (have) dt_prop(ctx, options, "platform-uuid", pu, sizeof(pu));
    }

    dt_add_child(ctx, root, options);
  }

  // macOS userland (kmutil) panics with "failed to get product node" without /product
  {
    DeviceTreeNode *product = dt_create_node(ctx);
    dt_prop_str(ctx, product, "name", "product");
    dt_prop_str(ctx, product, "product-name", "PureDarwin Virtual Machine");
    dt_add_child(ctx, root, product);
  }
#if defined(__aarch64__)
  dt_add_child(ctx, root, cpus);
  dt_add_child(ctx, root, armio);
#if defined(XNU_LOADER_PLATFORM_GENERIC)
  if (pci)
    dt_add_child(ctx, root, pci);
  if (g_board.psci_method) {
    // how to reach psci firmware, an hvc with no el2 underneath is an undefined instruction
    DeviceTreeNode *psci = dt_create_node(ctx);
    dt_prop_str(ctx, psci, "name", "psci");
    dt_prop_str(ctx, psci, "compatible", "arm,psci-1.0");
    dt_prop_str(ctx, psci, "method", g_board.psci_method == 2 ? "smc" : "hvc");
    for (UINT32 i = 0; i < idle_states->nChildren; i++)
      dt_add_child(ctx, psci, idle_states->children[i]);
    dt_add_child(ctx, root, psci);
  }
#endif

  // /defaults must exist, as iBoot always provides it: pmap_compute_io_rgns() looks it up unconditionally
  // only an assert guards that, and a missing pmap-io-ranges inside is handled
  {
    DeviceTreeNode *defaults = dt_create_node(ctx);
    dt_prop_str(ctx, defaults, "name", "defaults");
#if defined(XNU_LOADER_PLATFORM_GENERIC)
    // kern.hv_vmm_present reads this, userland only takes its paravirtualised paths with it
    // a real board described by its own tree is bare metal
    if (g_board.is_qemu_virt || !g_board.from_fdt)
      dt_prop_u32(ctx, defaults, "vmm-present", 1);
    // without it serial_init() returns early and the kernel is silent
#if defined(XNU_LOADER_RAMLOG)
    dt_prop_u32(ctx, defaults, "serial-device", XNU_LOADER_UART0_PHANDLE);
#else
    if (g_board.uart_kind != FDT_UART_NONE)
      dt_prop_u32(ctx, defaults, "serial-device", XNU_LOADER_UART0_PHANDLE);
#endif
#else
    dt_prop_u32(ctx, defaults, "vmm-present", 1);
#endif
    dt_add_child(ctx, root, defaults);
  }
#endif
#if defined(__riscv)
  {
    // pmap and the platform expert look /defaults up even when it is empty
    DeviceTreeNode *defaults = dt_create_node(ctx);
    dt_prop_str(ctx, defaults, "name", "defaults");
    if (dt_riscv_fdt_is_qemu(ctx))
      dt_prop_u32(ctx, defaults, "vmm-present", 1);
    dt_add_child(ctx, root, defaults);
  }
#endif
  dt_add_child(ctx, root, efi);

  log_info(L"DT: flattening into %lu-byte buffer\r\n", (UINT64)dt_size);
#if defined(__riscv) || defined(__aarch64__)
  // measured first, a converted fdt can be larger than the buffer
  if (dt_flat_size(root) > dt_size) {
    log_info(L"DT: tree needs %u bytes, more than %u\r\n", dt_flat_size(root), (UINT32)dt_size);
    uefi_call_wrapper(ctx->bs->FreePages, 2, dt_addr, XNU_DEVTREE_PAGES);
    return EFI_BUFFER_TOO_SMALL;
  }
#endif
  UINT32 used = dt_flatten_node(root, dt_base);
  if (used > dt_size) {
    log_info(L"DT: overflow %u > %u\n", used, (UINT32)dt_size);
    uefi_call_wrapper(ctx->bs->FreePages, 2, dt_addr, XNU_DEVTREE_PAGES);
    return EFI_BUFFER_TOO_SMALL;
  }

  log_info(L"DT: built %u bytes\n", used);

  *out_blob = (VOID *)(UINTN)dt_addr;
  *out_size = used;

  out_buf->ptr = (VOID *)(UINTN)dt_addr;
  out_buf->phys = dt_addr;
  out_buf->size = used;
  out_buf->pages = 2;

  return EFI_SUCCESS;
}
