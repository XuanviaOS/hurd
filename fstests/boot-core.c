#define _GNU_SOURCE 1
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <hurd.h>
#include <hurd/fsys.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

static __thread int tls_value = 18;
static volatile sig_atomic_t signal_seen;

static void
record_signal (int signo)
{
  signal_seen = signo;
}

static void *
check_tls (void *result)
{
  if (tls_value == 18)
    {
      tls_value = 29;
      *(int *) result = tls_value;
    }
  return NULL;
}

static int
check_devices (void)
{
  static const char path[] = "/libexec/boot-devices";
  if (access (path, X_OK) != 0)
    {
      if (errno == ENOENT)
        return 0;
      perror (path);
      return 1;
    }

  pid_t child = fork ();
  if (child == 0)
    {
      execl (path, path, (char *) NULL);
      perror (path);
      _exit (1);
    }
  if (child < 0)
    {
      perror ("forking the device probe");
      return 1;
    }

  int status;
  if (waitpid (child, &status, 0) != child)
    {
      perror ("waiting for the device probe");
      return 1;
    }
  if (!WIFEXITED (status) || WEXITSTATUS (status) != 0)
    {
      fprintf (stderr, "Device probe failed (wait status %#x)\n", status);
      return 1;
    }
  puts ("Hurd device probe exited successfully");
  fflush (stdout);
  return 0;
}

static int
check_translator_attribute (const char *path, const char *expected,
                            size_t length)
{
  char value[768];
  int fd = open (path, O_RDONLY | O_NOTRANS);
  if (fd < 0)
    {
      perror (path);
      return 1;
    }
  ssize_t amount = fgetxattr (fd, "gnu.translator", value, sizeof (value));
  if (amount < 0)
    perror (path);
  if (close (fd) || amount != (ssize_t) length || memcmp (value, expected, length))
    {
      fprintf (stderr, "unexpected ext4 translator attribute on %s\n", path);
      return 1;
    }
  return 0;
}

static int
check_ext4_metadata (void)
{
  static const char existing[] = "/etc/boot-core-sparse";
  int fd = open (existing, O_RDONLY | O_CREAT, 0600);
  if (fd < 0 || close (fd))
    {
      perror ("opening an existing file with O_CREAT on ext4");
      return 1;
    }
  fd = open (existing, O_RDONLY | O_CREAT | O_EXCL, 0600);
  if (fd >= 0 || errno != EEXIST)
    {
      if (fd >= 0)
        close (fd);
      fputs ("unexpected O_EXCL result for an existing ext4 file\n", stderr);
      return 1;
    }

  static const char translator[] = "/hurd/null";
  char block_value[768];
  memcpy (block_value, translator, sizeof (translator));
  memset (block_value + sizeof (translator), 'Z',
          sizeof (block_value) - sizeof (translator) - 1);
  block_value[sizeof (block_value) - 1] = '\0';
  if (check_translator_attribute ("/etc/boot-core-inline-xattr", translator,
                                  sizeof (translator))
      || check_translator_attribute ("/etc/boot-core-block-xattr", block_value,
                                     sizeof (block_value)))
    return 1;

  static const char indexed[] = "/etc/boot-core-indexed";
  DIR *directory = opendir (indexed);
  if (directory == NULL)
    {
      perror ("opening indexed ext4 directory");
      return 1;
    }
  static const char last[] = "entry-159-abcdefghijklmnopqrstuvwxyz0123456789";
  unsigned int entries = 0;
  int found = 0;
  struct dirent *entry;
  errno = 0;
  while ((entry = readdir (directory)) != NULL)
    if (strncmp (entry->d_name, "entry-", sizeof ("entry-") - 1) == 0)
      {
        entries++;
        found |= strcmp (entry->d_name, last) == 0;
      }
  int read_error = errno;
  fd = openat (dirfd (directory), last, O_RDONLY);
  int entry_error = fd < 0 || close (fd);
  if (closedir (directory) || read_error || entry_error || !found || entries != 160)
    {
      fprintf (stderr, "unexpected indexed ext4 directory contents (%u entries)\n",
               entries);
      return 1;
    }

  puts ("Hurd ext4 metadata passed");
  return 0;
}

static int
check_filesystem (int *filesystem_only)
{
  char filesystem[5];
  char mode[9];
  char checks[11];
  char extra_check[15];
  FILE *config = fopen ("/etc/boot-core-filesystem", "r");
  if (!config)
    {
      perror ("opening /etc/boot-core-filesystem");
      return 1;
    }
  int fields = fscanf (config, "%4s %8s %10s %14s", filesystem, mode, checks,
                       extra_check);
  int check_metadata = fields == 4 && strcmp (extra_check, "checksummed") == 0;
  int check_replay = fields == 4 && strcmp (extra_check, "journal-replay") == 0;
  int check_mixed = fields == 4 && strcmp (extra_check, "mixed-mapping") == 0;
  if (fclose (config) || (fields != 3 && fields != 4)
      || (strcmp (mode, "readonly") && strcmp (mode, "writable"))
      || (strcmp (checks, "filesystem") && strcmp (checks, "full"))
      || (fields == 4 && !check_metadata && !check_replay && !check_mixed))
    {
      fputs ("invalid /etc/boot-core-filesystem\n", stderr);
      return 1;
    }
  *filesystem_only = strcmp (checks, "filesystem") == 0;

  static const char fixture[] = "extent fixture\n";
  static const char replayed[] = "replayed block\n";
  char data[sizeof (fixture)] = { 0 };
  int fd = open ("/etc/boot-core-sparse", O_RDONLY);
  if (fd < 0)
    {
      perror ("opening /etc/boot-core-sparse");
      return 1;
    }
  for (int block = 0; block <= 10; block++)
    {
      static const char zeros[sizeof (fixture) - 1];
      const char *expected = block == 0 && check_replay ? replayed
                             : block % 2 ? zeros : fixture;
      ssize_t length = pread (fd, data, sizeof (zeros), (off_t) block * 4096);
      if (length < 0)
        {
          fprintf (stderr, "reading sparse fixture block %d: %s\n",
                   block, strerror (errno));
          return 1;
        }
      if (length != (ssize_t) sizeof (zeros) || memcmp (data, expected, sizeof (zeros)))
        {
          fprintf (stderr, "unexpected sparse fixture data in block %d (%zd bytes)\n",
                   block, length);
          return 1;
        }
    }
  if (check_mixed)
    {
      enum { first_triple = 12 + 1024 + 1024 * 1024 };
      static const int blocks[] = { 11, 12, 13, 1035, 1036, first_triple - 1,
                                    first_triple };
      static const char zeros[sizeof (fixture) - 1];
      for (size_t index = 0; index < sizeof (blocks) / sizeof (blocks[0]); index++)
        {
          int block = blocks[index];
          const char *expected = block == 12 || block == 1036 || block == first_triple
            ? fixture : zeros;
          if (pread (fd, data, sizeof (zeros), (off_t) block * 4096) != sizeof (zeros)
              || memcmp (data, expected, sizeof (zeros)))
            {
              fprintf (stderr, "unexpected indirect fixture data in block %d\n", block);
              return 1;
            }
        }
    }
  if (close (fd))
    return 1;
  if (check_mixed)
    {
      fd = open ("/etc/boot-core-extent", O_RDONLY);
      if (fd < 0 || read (fd, data, sizeof (data)) != sizeof (fixture) - 1
          || memcmp (data, fixture, sizeof (fixture) - 1) || close (fd))
        {
          fputs ("unexpected mixed extent fixture data\n", stderr);
          return 1;
        }
      puts ("Hurd ext4 mixed mapping passed");
    }

  int readonly = strcmp (mode, "readonly") == 0;
  file_t root = file_name_lookup ("/", O_NOLINK, 0);
  fsys_t control;
  if (!MACH_PORT_VALID (root))
    {
      perror ("looking up the root directory");
      return 1;
    }
  error_t err = file_getcontrol (root, &control);
  mach_port_deallocate (mach_task_self (), root);
  if (err)
    {
      fprintf (stderr, "getting the root filesystem control port: %s\n",
               strerror (err));
      return 1;
    }
  char writable[] = "--writable";
  err = fsys_set_options (control, writable, sizeof (writable), 0);
  if (err != (readonly ? EROFS : 0))
    {
      fprintf (stderr, "root mount mode: %s\n", strerror (err));
      return 1;
    }

  static const char path[] = "/tmp/boot-core-write";
  fd = open (path, O_RDWR | O_CREAT | O_EXCL, 0600);
  if (readonly)
    {
      if (fd >= 0 || errno != EROFS)
        {
          fprintf (stderr, "creating a file on the read-only root: %s\n",
                   fd < 0 ? strerror (errno) : "unexpected success");
          return 1;
        }
    }
  else
    {
      if (fd < 0 || write (fd, fixture, sizeof (fixture)) != sizeof (fixture)
          || fsync (fd) || close (fd))
        return 1;
      char read_only[] = "--readonly";
      err = fsys_set_options (control, read_only, sizeof (read_only), 0);
      if (err)
        {
          fprintf (stderr, "root read-only remount: %s\n", strerror (err));
          return 1;
        }
      fd = open (path, O_RDONLY);
      if (fd < 0 || read (fd, data, sizeof (data)) != sizeof (data)
          || memcmp (data, fixture, sizeof (data)) || close (fd))
        return 1;
      if (open (path, O_WRONLY) >= 0 || errno != EROFS)
        return 1;
    }
  mach_port_deallocate (mach_task_self (), control);
  if (check_metadata && check_ext4_metadata ())
    return 1;
  if (check_replay)
    printf ("Hurd %s journal replay passed\n", filesystem);
  printf ("Hurd root filesystem passed: %s (%s)\n", filesystem, mode);
  return 0;
}

int
main (int argc, char **argv)
{
  struct utsname system;
  struct sigaction action = { .sa_handler = record_signal };
  pthread_t thread;
  int status, filesystem_only, thread_value = 0;
  pid_t child;

  if (argc == 3 && strcmp (argv[1], "--exec-child") == 0)
    {
      const char *value = getenv ("HURD_BOOT_EXEC");
      return getpid () > 1 && strcmp (argv[2], "argument") == 0
        && value && strcmp (value, "environment") == 0 && tls_value == 18 ? 29 : 1;
    }

  if (!MACH_PORT_VALID (getauth ()) || uname (&system) != 0
      || getpid () != 1 || getuid () != 0)
    return 1;
  puts ("Hurd auth and uname passed");
  printf ("Hurd first user process: %s %s pid=%d uid=%u\n",
          system.sysname, system.machine, getpid (), getuid ());
  fflush (stdout);

  tls_value = 25;
  if (pthread_create (&thread, NULL, check_tls, &thread_value) != 0
      || pthread_join (thread, NULL) != 0 || thread_value != 29
      || tls_value != 25)
    return 2;
  puts ("Hurd pthread and TLS passed");
  fflush (stdout);

  if (check_filesystem (&filesystem_only))
    return 3;
  fflush (stdout);
  if (check_devices ())
    return 7;
  if (filesystem_only)
    {
      for (;;)
        pause ();
    }

  puts ("Hurd entering fork");
  fflush (stdout);
  child = fork ();
  if (child == 0)
    _exit (29);
  if (child < 0)
    {
      perror ("fork");
      return 4;
    }
  puts ("Hurd fork returned to parent");
  fflush (stdout);
  if (waitpid (child, &status, 0) != child
      || !WIFEXITED (status) || WEXITSTATUS (status) != 29)
    return 4;
  puts ("Hurd fork and waitpid passed");
  fflush (stdout);

  child = fork ();
  if (child == 0)
    {
      if (setenv ("HURD_BOOT_EXEC", "environment", 1) == 0)
        execl ("/libexec/runsystem", "runsystem", "--exec-child", "argument",
               (char *) NULL);
      perror ("exec child");
      _exit (1);
    }
  if (child < 0 || waitpid (child, &status, 0) != child
      || !WIFEXITED (status) || WEXITSTATUS (status) != 29)
    {
      fputs ("exec child did not exit successfully\n", stderr);
      return 5;
    }
  puts ("Hurd exec passed");
  fflush (stdout);

  sigemptyset (&action.sa_mask);
  if (sigaction (SIGUSR1, &action, NULL) != 0 || raise (SIGUSR1) != 0
      || signal_seen != SIGUSR1)
    return 6;
  puts ("Hurd signal handling passed");
  fflush (stdout);
  for (;;)
    pause ();
}
