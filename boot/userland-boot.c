/* boot_script.c support functions for running in a Mach user task.
   Copyright (C) 2001 Free Software Foundation, Inc.

   This file is part of the GNU Hurd.

   The GNU Hurd is free software; you can redistribute it and/or
   modify it under the terms of the GNU General Public License as
   published by the Free Software Foundation; either version 2, or (at
   your option) any later version.

   The GNU Hurd is distributed in the hope that it will be useful, but
   WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
   General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 675 Mass Ave, Cambridge, MA 02139, USA. */

#include <a.out.h>
#include <elf.h>
#include <endian.h>
#include <fcntl.h>
#include <mach.h>
#include <mach/thread_status.h>
#include <mach/machine/vm_param.h> /* For VM_XXX_ADDRESS */
#include <mach/gnumach.h> /* For task_set_name */
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <errno.h>
#include <error.h>
#include <link.h>
#include <assert-backtrace.h>

#include "boot_script.h"
#include "private.h"

#if defined (i386_THREAD_STATE)
typedef struct i386_thread_state boot_thread_state_t;
# define BOOT_THREAD_STATE i386_THREAD_STATE
# define BOOT_THREAD_STATE_COUNT i386_THREAD_STATE_COUNT
# if defined (__x86_64__)
#  define BOOT_ELF_MACHINE EM_X86_64
#  define BOOT_THREAD_PC rip
#  define BOOT_THREAD_SP ursp
# else
#  define BOOT_ELF_MACHINE EM_386
#  define BOOT_THREAD_PC eip
#  define BOOT_THREAD_SP uesp
# endif
# define BOOT_STACK_ALIGN sizeof (intptr_t)
#elif defined (ALPHA_THREAD_STATE)
# define BOOT_ELF_MACHINE EM_ALPHA
typedef struct alpha_thread_state boot_thread_state_t;
# define BOOT_THREAD_STATE ALPHA_THREAD_STATE
# define BOOT_THREAD_STATE_COUNT ALPHA_THREAD_STATE_COUNT
# define BOOT_THREAD_PC pc
# define BOOT_THREAD_SP r30
# define BOOT_STACK_ALIGN sizeof (intptr_t)
#elif defined (AARCH64_THREAD_STATE)
# define BOOT_ELF_MACHINE EM_AARCH64
typedef struct aarch64_thread_state boot_thread_state_t;
# define BOOT_THREAD_STATE AARCH64_THREAD_STATE
# define BOOT_THREAD_STATE_COUNT AARCH64_THREAD_STATE_COUNT
# define BOOT_THREAD_PC pc
# define BOOT_THREAD_SP sp
# define BOOT_STACK_ALIGN 16
#elif defined (RISCV64_THREAD_STATE)
# define BOOT_ELF_MACHINE EM_RISCV
typedef struct riscv64_thread_state boot_thread_state_t;
# define BOOT_THREAD_STATE RISCV64_THREAD_STATE
# define BOOT_THREAD_STATE_COUNT RISCV64_THREAD_STATE_COUNT
# define BOOT_THREAD_PC pc
# define BOOT_THREAD_SP x[2]
# define BOOT_STACK_ALIGN 16
#elif defined (LOONGARCH64_THREAD_STATE)
# define BOOT_ELF_MACHINE EM_LOONGARCH
typedef struct loongarch64_thread_state boot_thread_state_t;
# define BOOT_THREAD_STATE LOONGARCH64_THREAD_STATE
# define BOOT_THREAD_STATE_COUNT LOONGARCH64_THREAD_STATE_COUNT
# define BOOT_THREAD_PC pc
# define BOOT_THREAD_SP x[3]
# define BOOT_STACK_ALIGN 16
#elif defined (MIPS64EL_THREAD_STATE)
# define BOOT_ELF_MACHINE EM_MIPS
typedef struct mips64el_thread_state boot_thread_state_t;
# define BOOT_THREAD_STATE MIPS64EL_THREAD_STATE
# define BOOT_THREAD_STATE_COUNT MIPS64EL_THREAD_STATE_COUNT
# define BOOT_THREAD_PC pc
# define BOOT_THREAD_SP x[29]
# define BOOT_STACK_ALIGN 16
#else
# error needs to be ported
#endif

#if __ELF_NATIVE_CLASS == 64
# define BOOT_ELF_CLASS ELFCLASS64
#else
# define BOOT_ELF_CLASS ELFCLASS32
#endif

#if __BYTE_ORDER == __LITTLE_ENDIAN
# define BOOT_ELF_DATA ELFDATA2LSB
#else
# define BOOT_ELF_DATA ELFDATA2MSB
#endif

void *
boot_script_malloc (unsigned int size)
{
  return malloc (size);
}

void
boot_script_free (void *ptr, unsigned int size)
{
  free (ptr);
}


int
boot_script_task_create (struct cmd *cmd)
{
  error_t err;

  if (verbose)
    fprintf (stderr, "Creating task '%s'.\r\n", cmd->path);

  err = task_create (mach_task_self (), 0, &cmd->task);
  if (err)
    {
      error (0, err, "%s: task_create", cmd->path);
      return BOOT_SCRIPT_MACH_ERROR;
    }

  task_set_name (cmd->task, cmd->path);

  err = task_suspend (cmd->task);
  if (err)
    {
      error (0, err, "%s: task_suspend", cmd->path);
      return BOOT_SCRIPT_MACH_ERROR;
    }
  return 0;
}

int
boot_script_task_resume (struct cmd *cmd)
{
  error_t err;

  if (verbose)
    fprintf (stderr, "Resuming task '%s'.\r\n", cmd->path);

  err = task_resume (cmd->task);
  if (err)
    {
      error (0, err, "%s: task_resume", cmd->path);
      return BOOT_SCRIPT_MACH_ERROR;
    }
  return 0;
}

int
boot_script_prompt_task_resume (struct cmd *cmd)
{
  int c;

  printf ("Hit return to resume %s...", cmd->path);
  do {
    c = fgetc (stdin);
  } while (c != EOF && c != '\n');

  return boot_script_task_resume (cmd);
}

void
boot_script_free_task (task_t task, int aborting)
{
  if (aborting)
    task_terminate (task);
  else
    mach_port_deallocate (mach_task_self (), task);
}

int
boot_script_insert_right (struct cmd *cmd, mach_port_t port, mach_port_t *name)
{
  error_t err;

  *name = MACH_PORT_NULL;
  do
    {
      *name += 1;
      err = mach_port_insert_right (cmd->task,
                                    *name, port, MACH_MSG_TYPE_COPY_SEND);
    }
  while (err == KERN_NAME_EXISTS);

  if (err)
    {
      error (0, err, "%s: mach_port_insert_right", cmd->path);
      return BOOT_SCRIPT_MACH_ERROR;
    }

  return 0;
}

int
boot_script_insert_task_port (struct cmd *cmd, task_t task, mach_port_t *name)
{
  return boot_script_insert_right (cmd, task, name);
}

char *useropen_dir;

static int
useropen (const char *name, int flags, int mode)
{
  if (useropen_dir)
    {
      static int dlen;
      if (!dlen) dlen = strlen (useropen_dir);
      {
	int len = strlen (name);
	char try[dlen + 1 + len + 1];
	int fd;
	memcpy (try, useropen_dir, dlen);
	try[dlen] = '/';
	memcpy (&try[dlen + 1], name, len + 1);
	fd = open (try, flags, mode);
	if (fd >= 0)
	  return fd;
      }
    }
  return open (name, flags, mode);
}

static vm_address_t
load_image (task_t t,
	    char *file, vm_prot_t *stack_prot)
{
  ssize_t err;
  int fd;
  union
    {
      struct exec a;
      ElfW(Ehdr) e;
    } hdr;
  char msg[] = ": cannot open bootstrap file\n";

  fd = useropen (file, O_RDONLY, 0);

  if (fd == -1)
    {
      size_t len = strlen (file);
      err = write (2, file, len);
      assert_backtrace (err == len);
      err = write (2, msg, sizeof msg - 1);
      assert_backtrace (err == (sizeof msg - 1));
      task_terminate (t);
      exit (1);
    }

  err = read (fd, &hdr, sizeof hdr);
  if (err < SELFMAG)
    goto bad_image;
  if (memcmp (hdr.e.e_ident, ELFMAG, SELFMAG) == 0)
    {
      if (err != sizeof hdr || hdr.e.e_ident[EI_CLASS] != BOOT_ELF_CLASS
	  || hdr.e.e_ident[EI_DATA] != BOOT_ELF_DATA
	  || hdr.e.e_ident[EI_VERSION] != EV_CURRENT
	  || hdr.e.e_version != EV_CURRENT || hdr.e.e_type != ET_EXEC
	  || hdr.e.e_machine != BOOT_ELF_MACHINE
	  || hdr.e.e_ehsize != sizeof (ElfW(Ehdr))
	  || hdr.e.e_phentsize != sizeof (ElfW(Phdr)) || !hdr.e.e_phnum
	  || hdr.e.e_phnum == PN_XNUM)
	goto bad_image;

      ElfW(Phdr) phdrs[hdr.e.e_phnum], *ph;
      err = pread (fd, phdrs, sizeof phdrs, hdr.e.e_phoff);
      if (err != sizeof phdrs)
	goto bad_image;
      for (ph = phdrs; ph < phdrs + hdr.e.e_phnum; ++ph)
	if (ph->p_type == PT_INTERP)
	  goto bad_image;

      *stack_prot = VM_PROT_ALL;
      for (ph = phdrs; ph < &phdrs[sizeof phdrs/sizeof phdrs[0]]; ++ph)
	if (ph->p_type == PT_GNU_STACK)
	  *stack_prot = ((ph->p_flags & PF_R) ? VM_PROT_READ : 0) |
			((ph->p_flags & PF_W) ? VM_PROT_WRITE : 0) |
			((ph->p_flags & PF_X) ? VM_PROT_EXECUTE : 0);
	else if (ph->p_type == PT_LOAD)
	  {
	    vm_address_t address = trunc_page (ph->p_vaddr);
	    vm_size_t offset = ph->p_vaddr - address;
	    vm_size_t memsz = round_page (offset + ph->p_memsz);

	    if (ph->p_memsz == 0)
	      continue;
	    assert_backtrace (ph->p_filesz <= ph->p_memsz);
	    err = vm_allocate (t, &address, memsz, FALSE);
	    assert_backtrace (err == KERN_SUCCESS);

	    if (ph->p_filesz != 0)
	      {
		vm_size_t bufsz = round_page (offset + ph->p_filesz);
		char *buf = mmap (0, bufsz, PROT_READ | PROT_WRITE,
				  MAP_ANON, -1, 0);
		assert_backtrace (buf != MAP_FAILED);
		err = pread (fd, buf + offset, ph->p_filesz, ph->p_offset);
		assert_backtrace (err == ph->p_filesz);

		err = vm_write (t, address, (vm_address_t) buf, bufsz);
		assert_backtrace (err == KERN_SUCCESS);
		munmap (buf, bufsz);
	      }

	    err = vm_protect (t, address, memsz, FALSE,
			      ((ph->p_flags & PF_R) ? VM_PROT_READ : 0) |
			      ((ph->p_flags & PF_W) ? VM_PROT_WRITE : 0) |
			      ((ph->p_flags & PF_X) ? VM_PROT_EXECUTE : 0));
	    assert_backtrace (err == KERN_SUCCESS);
	  }
      close (fd);
      return hdr.e.e_entry;
    }
#if defined (i386_THREAD_STATE) || defined (ALPHA_THREAD_STATE)
  if (err >= sizeof hdr.a && !N_BADMAG (hdr.a))
    {
      /* a.out */
      int magic = N_MAGIC (hdr.a);
      int headercruft;
      vm_address_t base = 0x10000;
      int rndamount, amount;
      vm_address_t bsspagestart, bssstart;
      char *buf;

      headercruft = sizeof (struct exec) * (magic == ZMAGIC);

      amount = headercruft + hdr.a.a_text + hdr.a.a_data;
      rndamount = round_page (amount);
      buf = mmap (0, rndamount, PROT_READ|PROT_WRITE, MAP_ANON, 0, 0);
      assert_backtrace (buf != MAP_FAILED);
      lseek (fd, sizeof hdr.a - headercruft, SEEK_SET);
      err = read (fd, buf, amount);
      assert_backtrace (err == amount);
      err = vm_allocate (t, &base, rndamount, 0);
      assert_backtrace (err == KERN_SUCCESS);

      err = vm_write (t, base, (vm_address_t) buf, rndamount);
      assert_backtrace (err == KERN_SUCCESS);

      if (magic != OMAGIC)
	{
	  err = vm_protect (t, base, trunc_page (headercruft + hdr.a.a_text),
			    0, VM_PROT_READ | VM_PROT_EXECUTE);
	  assert_backtrace (err == KERN_SUCCESS);
	}
      munmap ((caddr_t) buf, rndamount);

      bssstart = base + hdr.a.a_text + hdr.a.a_data + headercruft;
      bsspagestart = round_page (bssstart);
      err = vm_allocate (t, &bsspagestart,
			 hdr.a.a_bss - (bsspagestart - bssstart), 0);
      assert_backtrace (err == KERN_SUCCESS);

      close (fd);
      return hdr.a.a_entry;
    }
#endif

bad_image:
  close (fd);
  task_terminate (t);
  error (1, ENOEXEC, "%s", file);
  return 0;
}

int
boot_script_exec_cmd (void *hook,
		      mach_port_t task, char *path, int argc,
		      char **argv, char *strings, int stringlen)
{
  char *args, *p;
  int arg_len, i;
  boot_thread_state_t regs;
  mach_msg_type_number_t reg_size = BOOT_THREAD_STATE_COUNT;
  void *arg_pos;
  vm_offset_t stack_start, stack_end;
  vm_prot_t stack_prot = VM_PROT_DEFAULT;
  vm_address_t startpc, str_start;
  thread_t thread;
  ssize_t err;
  size_t len;

  len = strlen (path);
  err = write (2, path, len);
  assert_backtrace (err == len);
  for (i = 1; i < argc; ++i)
    {
      int quote = !! index (argv[i], ' ') || !! index (argv[i], '\t');
      err = write (2, " ", 1);
      assert_backtrace (err == 1);
      if (quote)
	{
	  err = write (2, "\"", 1);
	  assert_backtrace (err == 1);
	}
      len = strlen (argv[i]);
      err = write (2, argv[i], len);
      assert_backtrace (err == len);
      if (quote)
	{
	  err = write (2, "\"", 1);
	  assert_backtrace (err == 1);
	}
    }
  err = write (2, "\r\n", 2);
  assert_backtrace (err == 2);

  startpc = load_image (task, path, &stack_prot);
  arg_len = stringlen + (argc + 2) * sizeof (char *) + sizeof (intptr_t);
  stack_end = VM_MAX_ADDRESS;
  stack_start = VM_MAX_ADDRESS - 16 * 1024 * 1024;
  err = vm_allocate (task, &stack_start, stack_end - stack_start, FALSE);
  assert_backtrace (err == KERN_SUCCESS);
  arg_pos = (void *) ((stack_end - arg_len)
		     & ~((vm_offset_t) BOOT_STACK_ALIGN - 1));
  args = mmap (0, stack_end - trunc_page ((vm_offset_t) arg_pos),
	       PROT_READ|PROT_WRITE, MAP_ANON, 0, 0);
  assert_backtrace (args != MAP_FAILED);
  str_start = ((vm_address_t) arg_pos
	       + (argc + 2) * sizeof (char *) + sizeof (intptr_t));
  p = args + ((vm_address_t) arg_pos & (vm_page_size - 1));
  *(intptr_t *) p = argc;
  p = (void *) p + sizeof (intptr_t);
  for (i = 0; i < argc; i++)
    {
      *(char **) p = argv[i] - strings + (char *) str_start;
      p = (void *) p + sizeof (char *);
    }
  *(char **) p = 0;
  p = (void *) p + sizeof (char *);
  *(char **) p = 0;
  p = (void *) p + sizeof (char *);
  memcpy (p, strings, stringlen);
  memset (args, 0, (vm_offset_t)arg_pos & (vm_page_size - 1));
  err = vm_write (task, trunc_page ((vm_offset_t) arg_pos), (vm_address_t) args,
		  stack_end - trunc_page ((vm_offset_t) arg_pos));
  assert_backtrace (err == KERN_SUCCESS);

  munmap ((caddr_t) args,
	  stack_end - trunc_page ((vm_offset_t) arg_pos));

  if (stack_prot != VM_PROT_DEFAULT)
    {
      err = vm_protect (task, stack_start, stack_end - stack_start, FALSE,
			stack_prot);
      assert_backtrace (err == KERN_SUCCESS);
    }

  err = thread_create (task, &thread);
  if (err)
    goto thread_error;

  err = thread_get_state (thread, BOOT_THREAD_STATE,
			  (thread_state_t) &regs, &reg_size);
  if (err == 0 && reg_size != BOOT_THREAD_STATE_COUNT)
    err = KERN_INVALID_ARGUMENT;
  if (err == 0)
    {
      regs.BOOT_THREAD_PC = startpc;
      regs.BOOT_THREAD_SP = (uintptr_t) arg_pos;
#if defined (MIPS64EL_THREAD_STATE)
      regs.x[25] = startpc;
#endif
      err = thread_set_state (thread, BOOT_THREAD_STATE,
			      (thread_state_t) &regs, reg_size);
    }
  if (err == 0)
    err = thread_resume (thread);

  mach_port_deallocate (mach_task_self (), thread);
  if (err == 0)
    return 0;

thread_error:
  error (0, err, "%s: cannot start bootstrap thread", path);
  return BOOT_SCRIPT_MACH_ERROR;
}
