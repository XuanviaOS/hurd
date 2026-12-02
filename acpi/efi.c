#include <mach.h>
#include <mach/host_info.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define __KERNEL__
#include <acpi/acpi.h>

#ifdef HOST_EFI_SYSTAB

#define EFI_SYSTEM_TABLE_SIGNATURE UINT64_C (0x5453595320494249)
#define EFI_MAX_CONFIG_TABLES 1024

struct efi_header
{
  uint64_t signature;
  uint32_t revision;
  uint32_t size;
  uint32_t crc32;
  uint32_t reserved;
};

struct efi_system_table32
{
  struct efi_header header;
  uint32_t fields[10];
  uint32_t entries;
  uint32_t tables;
};

struct efi_system_table64
{
  struct efi_header header;
  uint64_t fields[10];
  uint64_t entries;
  uint64_t tables;
};

static bool
read_efi_memory (uint64_t address, void *buffer, size_t size)
{
  if (!address || address > UINT32_MAX || size - 1 > UINT32_MAX - address)
    return false;

  void *mapping = acpi_os_map_memory (address, size);
  if (!mapping || mapping == MAP_FAILED)
    return false;

  memcpy (buffer, mapping, size);
  size_t alignment = (uintptr_t) mapping % getpagesize ();
  munmap ((char *) mapping - alignment, size + alignment);
  return true;
}

static acpi_physical_address
efi_root_pointer (int flavor, bool wide)
{
  static const uint8_t acpi_20_guid[16] =
    { 0x71, 0xe8, 0x68, 0x88, 0xf1, 0xe4, 0xd3, 0x11,
      0xbc, 0x22, 0x00, 0x80, 0xc7, 0x3c, 0x88, 0x81 };
  static const uint8_t acpi_10_guid[16] =
    { 0x30, 0x2d, 0x9d, 0xeb, 0x88, 0x2d, 0xd3, 0x11,
      0x9a, 0x16, 0x00, 0x90, 0x27, 0x3f, 0xc1, 0x4d };
  host_efi_systab_data_t systab;
  mach_msg_type_number_t count = HOST_EFI_SYSTAB_COUNT;
  kern_return_t err = host_info (mach_host_self (), flavor,
				 (host_info_t) &systab, &count);
  if (err || count != HOST_EFI_SYSTAB_COUNT || systab == HOST_NO_UEFI)
    return 0;

  uint64_t entries, tables;
  if (wide)
    {
      struct efi_system_table64 table;
      if (!read_efi_memory (systab, &table, sizeof table)
	  || table.header.signature != EFI_SYSTEM_TABLE_SIGNATURE
	  || table.header.size < sizeof table)
	return 0;
      entries = table.entries;
      tables = table.tables;
    }
  else
    {
      struct efi_system_table32 table;
      if (!read_efi_memory (systab, &table, sizeof table)
	  || table.header.signature != EFI_SYSTEM_TABLE_SIGNATURE
	  || table.header.size < sizeof table)
	return 0;
      entries = table.entries;
      tables = table.tables;
    }

  const size_t stride = sizeof acpi_20_guid + (wide ? 8 : 4);
  if (!entries || entries > EFI_MAX_CONFIG_TABLES || !tables
      || tables > UINT32_MAX || entries * stride - 1 > UINT32_MAX - tables)
    return 0;

  void *mapping = acpi_os_map_memory (tables, entries * stride);
  if (!mapping || mapping == MAP_FAILED)
    return 0;

  uint64_t legacy = 0, preferred = 0;
  const uint8_t *entry = mapping;
  for (size_t index = 0; index < entries; ++index, entry += stride)
    {
      uint64_t address = 0;
      memcpy (&address, entry + sizeof acpi_20_guid,
	      stride - sizeof acpi_20_guid);
      if (!address || address > UINT32_MAX - 36)
	continue;
      if (memcmp (entry, acpi_20_guid, sizeof acpi_20_guid) == 0)
	preferred = address;
      else if (memcmp (entry, acpi_10_guid, sizeof acpi_10_guid) == 0)
	legacy = address;
    }

  size_t alignment = (uintptr_t) mapping % getpagesize ();
  munmap ((char *) mapping - alignment, entries * stride + alignment);
  return preferred ? preferred : legacy;
}
#endif

static pthread_once_t root_pointer_once = PTHREAD_ONCE_INIT;
static acpi_physical_address root_pointer;

static void
find_root_pointer (void)
{
#ifdef HOST_EFI_SYSTAB
  root_pointer = efi_root_pointer (HOST_EFI_SYSTAB, true);
  if (root_pointer)
    {
      fputs ("ACPI: RSDP from EFI64\n", stderr);
      return;
    }
#ifdef HOST_EFI_SYSTAB32
  root_pointer = efi_root_pointer (HOST_EFI_SYSTAB32, false);
  if (root_pointer)
    {
      fputs ("ACPI: RSDP from EFI32\n", stderr);
      return;
    }
#endif
#endif
  if (ACPI_FAILURE (acpi_find_root_pointer (&root_pointer)))
    root_pointer = 0;
}

acpi_physical_address
__wrap_acpi_os_get_root_pointer (void)
{
  pthread_once (&root_pointer_once, find_root_pointer);
  return root_pointer;
}
