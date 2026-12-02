#include <elf.h>
#include <stddef.h>
#include <stdint.h>

#define EFI_SYSTEM_TABLE_SIGNATURE UINT64_C(0x5453595320494249)
#define EFI_LOAD_ERROR (UINT64_C(1) << 63 | 1)
#define PHYSICAL_MASK UINT64_C(0x0000ffffffffffff)
#define PAGE_SIZE 4096
#define LOW_RAM_END UINT64_C(0x10000000)

typedef uint64_t status_t;

struct efi_table {
  uint64_t signature;
  uint32_t revision, header_size, crc32, reserved;
  void *vendor;
  uint32_t firmware_revision;
  void *console[6], *runtime, *boot;
  size_t table_count;
  void *tables;
};

struct efi_boot_services {
  uint64_t header[3];
  void *tpl[2];
  status_t (*allocate_pages)(int, int, size_t, uint64_t *);
  void *free_pages;
  status_t (*get_memory_map)(size_t *, void *, size_t *, size_t *, uint32_t *);
  void *other[21];
  status_t (*exit_boot_services)(void *, size_t);
};

struct efi_config_entry {
  uint8_t guid[16];
  const void *address;
};

struct handoff {
  struct efi_table system;
  struct efi_config_entry configs[2];
  struct { uint64_t base, size; } initrd;
  unsigned char fdt[];
};

struct console_output {
  void *reset;
  status_t (*write)(void *, const uint16_t *);
};

extern const unsigned char kernel_start[], kernel_end[];
extern const unsigned char initrd_start[], initrd_end[];
extern const unsigned char dtb_start[], dtb_end[];

static const uint8_t fdt_guid[16] = {
  0xd5, 0x21, 0xb6, 0xb1, 0x9c, 0xf1, 0xa5, 0x41,
  0x83, 0x0b, 0xd9, 0x15, 0x2c, 0x69, 0xaa, 0xe0
};
static const uint8_t initrd_guid[16] = {
  0x27, 0xe4, 0x68, 0x55, 0xfc, 0x68, 0x3d, 0x4f,
  0xac, 0x74, 0xca, 0x55, 0x52, 0x31, 0xcc, 0x68
};
static uint64_t memory_map[8192];

static void
copy_bytes(void *dest, const void *src, size_t size)
{
  unsigned char *output = dest;
  const unsigned char *input = src;
  while (size--)
    *output++ = *input++;
}

status_t
efi_main(void *image, struct efi_table *firmware)
{
  struct efi_boot_services *boot = firmware->boot;
  const Elf64_Ehdr *elf = (const void *)kernel_start;
  size_t kernel_size = kernel_end - kernel_start;
  uint64_t low = LOW_RAM_END, high = 0;
  uint64_t entry = elf->e_entry & PHYSICAL_MASK;
  const Elf64_Phdr *segments = (const void *)(kernel_start + elf->e_phoff);
  uint64_t initrd = LOW_RAM_END - 1;
  size_t initrd_size = initrd_end - initrd_start;
  size_t config_offset = (initrd_size + 7) & ~(size_t)7;
  size_t payload_size = config_offset + sizeof(struct handoff) + (dtb_end - dtb_start);
  status_t status;

  if (kernel_size < sizeof(*elf) || elf->e_ident[EI_MAG0] != ELFMAG0 ||
      elf->e_machine != EM_LOONGARCH || elf->e_phentsize != sizeof(*segments) ||
      elf->e_phoff > kernel_size || elf->e_phnum >
      (kernel_size - elf->e_phoff) / sizeof(*segments))
    return EFI_LOAD_ERROR;

  for (unsigned int index = 0; index < elf->e_phnum; ++index) {
    const Elf64_Phdr *segment = &segments[index];
    uint64_t base = segment->p_paddr & PHYSICAL_MASK;
    if (segment->p_type != PT_LOAD)
      continue;
    if (base >= LOW_RAM_END || segment->p_memsz > LOW_RAM_END - base ||
        segment->p_filesz > segment->p_memsz || segment->p_offset > kernel_size ||
        segment->p_filesz > kernel_size - segment->p_offset)
      return EFI_LOAD_ERROR;
    if (base < low)
      low = base;
    if (base + segment->p_memsz > high)
      high = base + segment->p_memsz;
  }
  if (entry < low || entry >= high || (low & (PAGE_SIZE - 1)))
    return EFI_LOAD_ERROR;

  status = boot->allocate_pages(2, 2, (high - low + PAGE_SIZE - 1) / PAGE_SIZE, &low);
  if (status)
    return status;
  for (unsigned int index = 0; index < elf->e_phnum; ++index) {
    const Elf64_Phdr *segment = &segments[index];
    unsigned char *dest = (void *)(segment->p_paddr & PHYSICAL_MASK);
    if (segment->p_type != PT_LOAD)
      continue;
    copy_bytes(dest, kernel_start + segment->p_offset, segment->p_filesz);
    for (size_t offset = segment->p_filesz; offset < segment->p_memsz; ++offset)
      dest[offset] = 0;
  }

  status = boot->allocate_pages(1, 2, (payload_size + PAGE_SIZE - 1) / PAGE_SIZE, &initrd);
  if (status)
    return status;
  copy_bytes((void *)initrd, initrd_start, initrd_size);
  struct handoff *handoff = (void *)(initrd + config_offset);
  handoff->system.signature = EFI_SYSTEM_TABLE_SIGNATURE;
  handoff->system.table_count = 2;
  handoff->system.tables = handoff->configs;
  copy_bytes(handoff->configs[0].guid, fdt_guid, sizeof(fdt_guid));
  handoff->configs[0].address = handoff->fdt;
  copy_bytes(handoff->configs[1].guid, initrd_guid, sizeof(initrd_guid));
  handoff->configs[1].address = &handoff->initrd;
  copy_bytes(handoff->fdt, dtb_start, dtb_end - dtb_start);
  handoff->initrd.base = initrd;
  handoff->initrd.size = payload_size;

  struct console_output *console = firmware->console[3];
  if (console)
    console->write(console, L"XuanviaOS: LoongArch UEFI handoff\r\n");

  for (unsigned int attempt = 0; attempt < 2; ++attempt) {
    size_t size = sizeof(memory_map), key, descriptor_size;
    uint32_t version;
    status = boot->get_memory_map(&size, memory_map, &key, &descriptor_size, &version);
    if (status)
      return status;
    status = boot->exit_boot_services(image, key);
    if (!status) {
      __asm__ volatile ("dbar 0; ibar 0" ::: "memory");
      ((void (*)(uint64_t, uint64_t, void *))entry)(0, 0, &handoff->system);
      __builtin_unreachable();
    }
  }
  return status;
}
