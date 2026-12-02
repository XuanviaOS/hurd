#define _GNU_SOURCE
#include <elf.h>
#include <errno.h>
#include <error.h>
#include <fcntl.h>
#include <hurd.h>
#include <hurd/fs.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

int
main (int argc, char **argv)
{
  if (argc != 2 || argv[1][0] != '/')
    error (2, 0, "usage: %s NEW-ABSOLUTE-DIRECTORY", argv[0]);
  if (mkdir (argv[1], 0700) < 0 || chdir (argv[1]) < 0)
    error (1, errno, "%s", argv[1]);

  const char translator[] = "/hurd/crash\0--action=core-file"
                            "\0--orphan-action=core-file";
  file_t node = file_name_lookup ("crash", O_NOTRANS | O_CREAT | O_EXCL, 0600);
  if (!MACH_PORT_VALID (node))
    error (1, errno, "create crash translator node");
  error_t err = file_set_translator (node, FS_TRANS_SET, 0, 0,
                                     translator, sizeof (translator),
                                     MACH_PORT_NULL, MACH_MSG_TYPE_COPY_SEND);
  mach_port_deallocate (mach_task_self (), node);
  if (err)
    error (1, err, "install crash translator");

  struct rlimit limit = { RLIM_INFINITY, RLIM_INFINITY };
  if (setenv ("CRASHSERVER", "./crash", 1) < 0
      || setenv ("COREFILE", "./core", 1) < 0
      || setrlimit (RLIMIT_CORE, &limit) < 0)
    error (1, errno, "prepare core dump");

  struct sigaction action = { .sa_handler = SIG_DFL };
  sigset_t unblocked;
  sigemptyset (&action.sa_mask);
  sigemptyset (&unblocked);
  sigaddset (&unblocked, SIGABRT);
  if (sigaction (SIGABRT, &action, NULL) < 0
      || sigprocmask (SIG_UNBLOCK, &unblocked, NULL) < 0)
    error (1, errno, "prepare SIGABRT");

  pid_t child = fork ();
  if (child < 0)
    error (1, errno, "fork");
  if (child == 0)
    {
      raise (SIGABRT);
      _exit (1);
    }

  int status;
  while (waitpid (child, &status, 0) < 0)
    if (errno != EINTR)
      error (1, errno, "waitpid");
  if (!WIFSIGNALED (status) || WTERMSIG (status) != SIGABRT
      || !WCOREDUMP (status))
    error (1, 0, "expected SIGABRT with a core dump, got wait status %#x",
           (unsigned int) status);

  int core = open ("core", O_RDONLY);
  if (core < 0)
    error (1, errno, "open core file");
  unsigned char magic[SELFMAG];
  if (read (core, magic, sizeof (magic)) != sizeof (magic)
      || memcmp (magic, ELFMAG, sizeof (magic)) != 0)
    error (1, 0, "missing ELF magic in core file");
  if (fsync (core) < 0 || close (core) < 0)
    error (1, errno, "sync core file");
  sync ();
  printf ("Core dump passed: SIGABRT, ELF core saved at %s/core\n", argv[1]);
  return 0;
}
