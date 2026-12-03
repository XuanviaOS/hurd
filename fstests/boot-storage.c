#define _GNU_SOURCE 1
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <hurd.h>
#include <hurd/fs.h>
#include <hurd/fsys.h>
#include <mach.h>
#include <mach/host_info.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/xattr.h>
#include <unistd.h>

static int
failure (const char *operation, error_t error)
{
  char message[256];
  snprintf (message, sizeof message, "\nHurd bootstrap storage: %s (%d)\n",
            operation, error);
  mach_print (message);
  return 1;
}

static int
check_mapped_overwrite (int fd, const char *payload, size_t size)
{
  void *mapped = mmap (NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (mapped == MAP_FAILED)
    return failure ("map existing file for overwrite", errno);
  memcpy (mapped, payload, size);
  if (fsync (fd))
    return failure ("sync mapped overwrite of existing file", errno);
  if (munmap (mapped, size))
    return failure ("unmap synced file", errno);
  return 0;
}

static int
check_online_cpus (void)
{
  FILE *marker = fopen ("/etc/boot-storage-cpus", "r");
  if (!marker)
    return errno == ENOENT ? 0 : failure ("open CPU count fixture", errno);
  int expected;
  int parsed = fscanf (marker, "%d", &expected);
  if (fclose (marker) || parsed != 1 || expected < 2)
    return failure ("read CPU count fixture", EINVAL);

  host_basic_info_data_t info;
  mach_msg_type_number_t count = HOST_BASIC_INFO_COUNT;
  host_t host = mach_host_self ();
  error_t err = host_info (host, HOST_BASIC_INFO, (host_info_t) &info, &count);
  mach_port_deallocate (mach_task_self (), host);
  if (err || count != HOST_BASIC_INFO_COUNT || info.avail_cpus != expected)
    return failure ("verify online CPU count", err ? err : EIO);

  char message[80];
  snprintf (message, sizeof message, "\nHurd bootstrap storage: %d CPUs online\n",
	    info.avail_cpus);
  mach_print (message);
  return 0;
}

static int
set_translator_xattr (const char *path, const char *value, size_t len)
{
  file_t file = file_name_lookup (path, O_NOTRANS, 0);
  if (!MACH_PORT_VALID (file))
    return failure ("open ext4 translator inode", errno);
  error_t err = file_set_translator (file, FS_TRANS_SET, 0, 0,
				     value, len, MACH_PORT_NULL, MACH_MSG_TYPE_COPY_SEND);
  mach_port_deallocate (mach_task_self (), file);
  if (err)
    return failure ("write ext4 translator xattr", err);

  char actual[768];
  int fd = open (path, O_RDONLY | O_NOTRANS);
  if (fd < 0)
    return failure ("reopen ext4 translator inode", errno);
  if (!len)
    {
      struct stat status;
      if (fstat (fd, &status) || close (fd))
	return failure ("stat ext4 inode after translator removal", errno);
      if (status.st_mode & S_IPTRANS)
	return failure ("ext4 inode still has a passive translator", EIO);
      return 0;
    }
  ssize_t bytes = fgetxattr (fd, "gnu.translator", actual, sizeof actual);
  error_t read_err = errno;
  if (close (fd))
    return failure ("close ext4 translator inode", errno);
  if (bytes < 0 || (size_t) bytes != len || memcmp (value, actual, len))
    {
      char operation[160];
      snprintf (operation, sizeof operation,
		"verify ext4 translator xattr %s (expected %zu, got %zd)",
		path, len, bytes);
      return failure (operation, bytes < 0 ? read_err : EIO);
    }
  return 0;
}

static int
check_indirect_file (void)
{
  static const char data[] = "indirect block\n";
  static const char hole[sizeof data];
  char actual[sizeof data];
  int fd = open ("/etc/boot-core-indirect", O_RDWR);
  struct statfs fs;
  if (fd < 0 || fstatfs (fd, &fs))
    return failure ("open ext4 indirect fixture", errno);

  off_t single = 12 * fs.f_bsize;
  off_t doubly = single + (off_t) fs.f_bsize * (fs.f_bsize / 4);
  const off_t offsets[] = { 0, single, doubly };
  for (size_t index = 0; index < sizeof offsets / sizeof offsets[0]; index++)
    if (pwrite (fd, data, sizeof data, offsets[index]) != sizeof data)
      return failure ("allocate ext4 indirect data", errno);
  for (size_t index = 0; index < sizeof offsets / sizeof offsets[0]; index++)
    if (pread (fd, actual, sizeof actual, offsets[index]) != sizeof actual
        || memcmp (actual, data, sizeof data))
      return failure ("read ext4 indirect data", EIO);
  if (pread (fd, actual, sizeof actual, fs.f_bsize) != sizeof actual
      || memcmp (actual, hole, sizeof hole))
    return failure ("read ext4 indirect hole", EIO);

  if (ftruncate (fd, single + sizeof data) || fsync (fd) || close (fd))
    return failure ("truncate ext4 double indirect branch", errno);
  return 0;
}

static int
check_ext4 (int writable)
{
  static const char fixture[] = "extent fixture\n";
  static const char hole[sizeof fixture - 1];
  static const char last[] = "entry-159-abcdefghijklmnopqrstuvwxyz0123456789";
  static const char translator[] = "/hurd/null";
  char data[768];
  int fd = open ("/etc/boot-core-sparse", O_RDONLY);
  if (fd < 0)
    return failure ("open ext4 extent fixture", errno);
  for (unsigned int block = 0; block <= 10; block++)
    {
      const char *expected = block % 2 ? hole : fixture;
      if (pread (fd, data, sizeof hole, block * 4096) != sizeof hole
          || memcmp (data, expected, sizeof hole))
        return failure ("read ext4 extent or hole", EIO);
    }
  if (close (fd))
    return failure ("close ext4 extent fixture", errno);

  DIR *directory = opendir ("/etc/boot-core-indexed");
  if (!directory)
    return failure ("open ext4 indexed directory", errno);
  fd = openat (dirfd (directory), last, O_RDONLY);
  if (fd < 0 || close (fd))
    return failure ("lookup ext4 indexed entry", errno);
  unsigned int entries = 0;
  struct dirent *entry;
  errno = 0;
  while ((entry = readdir (directory)))
    entries += strncmp (entry->d_name, "entry-", 6) == 0;
  if (errno || closedir (directory) || entries != 160)
    return failure ("enumerate ext4 indexed directory", EIO);

  fd = open ("/etc/boot-core-inline-xattr", O_RDONLY | O_NOTRANS);
  if (fd < 0 || fgetxattr (fd, "gnu.translator", data, sizeof data) != sizeof translator
      || memcmp (data, translator, sizeof translator) || close (fd))
    return failure ("read ext4 inline xattr", EIO);
  fd = open ("/etc/boot-core-block-xattr", O_RDONLY | O_NOTRANS);
  if (fd < 0 || fgetxattr (fd, "gnu.translator", data, sizeof data) != sizeof data
      || memcmp (data, translator, sizeof translator) || close (fd))
    return failure ("read ext4 xattr block", EIO);
  for (size_t offset = sizeof translator; offset < sizeof data - 1; offset++)
    if (data[offset] != 'Z')
      return failure ("validate ext4 xattr block", EIO);
  if (data[sizeof data - 1] != '\0')
    return failure ("validate ext4 xattr block length", EIO);

  if (writable)
    {
      static const char inline_value[] = "/hurd/null\0--value";
      data[sizeof translator] = 'X';
      if (set_translator_xattr ("/etc/boot-core-inline-xattr", inline_value,
				sizeof inline_value)
	  || set_translator_xattr ("/etc/boot-core-inline-xattr", data, sizeof data)
	  || set_translator_xattr ("/etc/boot-core-block-xattr", NULL, 0))
	return 1;

      const char from[] = "/etc/boot-core-indexed/new-entry";
      const char to[] = "/etc/boot-core-indexed/renamed-entry";
      const char removed[] = "/etc/boot-core-indexed/remove-entry";
      fd = open (from, O_CREAT | O_EXCL | O_WRONLY, 0600);
      if (fd < 0 || close (fd) || rename (from, to))
        return failure ("modify ext4 indexed directory", errno);
      fd = open (removed, O_CREAT | O_EXCL | O_WRONLY, 0600);
      if (fd < 0 || close (fd) || unlink (removed))
        return failure ("modify ext4 indexed directory", errno);
      fd = open ("/etc/boot-core-sparse", O_RDWR);
      if (fd < 0 || pwrite (fd, fixture, sizeof hole, 4096) != sizeof hole
          || pread (fd, data, sizeof hole, 4096) != sizeof hole
          || memcmp (data, fixture, sizeof hole) || fsync (fd) || close (fd))
        return failure ("write ext4 unwritten extent", errno);
      if (check_indirect_file ())
        return 1;
    }
  else if (open ("/tmp/boot-core-write", O_CREAT | O_EXCL | O_WRONLY, 0600) >= 0
           || errno != EROFS)
    return failure ("create on read-only ext4", errno);
  mach_print ("\nHurd ext4 metadata passed\n");
  return 0;
}

static error_t
remount_readonly (fsys_t control)
{
  char readonly[] = "--readonly";
  error_t err;

  for (unsigned int attempt = 0; attempt < 100; attempt++)
    {
      err = fsys_set_options (control, readonly, sizeof readonly, 0);
      if (err != EBUSY)
	return err;
      usleep (20000);
    }
  return EBUSY;
}

static int
check_inline_file (const char *name, const char *expected)
{
  char buffer[128];
  size_t length = strlen (expected);
  struct stat info;
  int fd = open (name, O_RDONLY);
  if (fd < 0 || fstat (fd, &info) || info.st_size != length || info.st_blocks
      || read (fd, buffer, sizeof buffer) != length
      || memcmp (buffer, expected, length))
    return failure ("read ext4 inline file", EIO);
  const char *mapped = mmap (NULL, length, PROT_READ, MAP_SHARED, fd, 0);
  if (mapped == MAP_FAILED || memcmp (mapped, expected, length)
      || munmap ((void *) mapped, length) || close (fd))
    return failure ("map ext4 inline file", EIO);
  return 0;
}

static int
check_ext4_inline (void)
{
  static const char body[] = "/etc/boot-core-inline-body";
  static const char tail[] = "/etc/boot-core-inline-tail";
  static const char path[] = "/etc/boot-core-inline-dir";
  static const char expected[] =
    "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789abcdefghijklmnopqrstuvwxyz";
  static const char *const names[] = { ".", "..", "first", "tail-entry" };

  int invalid = open ("/etc/boot-storage-inline-invalid", O_RDONLY);
  if (invalid >= 0)
    {
      if (close (invalid))
	return failure ("close malformed inline fixture marker", errno);
      if (open (body, O_RDONLY) >= 0 || errno != EIO)
	return failure ("reject malformed inline inode size", errno);
    }
  else if (errno != ENOENT || check_inline_file (body, "small inline body\n"))
    return 1;

  if (check_inline_file (tail, expected)
      || check_inline_file ("/etc/boot-core-inline-dir/tail-entry", expected))
    return 1;
  if (open ("/etc/boot-core-inline-dir/missing", O_RDONLY) >= 0 || errno != ENOENT)
    return failure ("look up missing ext4 inline directory entry", errno);

  DIR *dir = opendir (path);
  if (!dir)
    return failure ("open ext4 inline directory", errno);
  struct stat current, parent, etc;
  if (fstat (dirfd (dir), &current) || current.st_size != 84 || current.st_blocks
      || fstatat (dirfd (dir), "..", &parent, 0) || stat ("/etc", &etc)
      || parent.st_ino != etc.st_ino)
    return failure ("validate ext4 inline directory inode and parent", EIO);
  for (size_t index = 0; index < sizeof names / sizeof names[0]; index++)
    {
      struct dirent *entry = readdir (dir);
      if (!entry || strcmp (entry->d_name, names[index]))
	return failure ("enumerate ext4 inline directory", EIO);
    }
  errno = 0;
  if (readdir (dir) || errno || closedir (dir))
    return failure ("finish ext4 inline directory enumeration", EIO);
  mach_print ("\nHurd ext4 inline data passed\n");
  return 0;
}

static int
check_ext4_bigalloc (void)
{
  static const char zeros[64];
  char data[sizeof zeros];
  struct statfs fs;
  int fd = open ("/etc/boot-core-sparse", O_RDONLY);
  if (fd < 0 || fstatfs (fd, &fs))
    return failure ("open ext4 bigalloc fixture", errno);
  if ((fs.f_bsize != 1024 && fs.f_bsize != 4096)
      || fs.f_bfree % (16384 / fs.f_bsize)
      || pread (fd, data, sizeof data, 49152) != sizeof data
      || memcmp (data, zeros, sizeof data) || close (fd))
    return failure ("read ext4 bigalloc unwritten extent and cluster accounting", EIO);
  mach_print ("\nHurd ext4 bigalloc passed\n");
  return 0;
}

static int
check_feature_recovery (void)
{
  static const char name[] = "/etc/replayed-feature";
  char data[1024];
  int fd = open ("/etc/boot-storage-feature-recovery", O_RDONLY);
  if (fd < 0)
    return errno == ENOENT ? 0 : failure ("open feature recovery marker", errno);
  ssize_t amount = read (fd, data, sizeof data);
  if (close (fd))
    return failure ("close feature recovery marker", errno);
  if (amount == 12 && !memcmp (data, "inline_data\n", 12))
    return check_inline_file (name,
			      "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWX");
  if (amount != 9 || memcmp (data, "bigalloc\n", 9))
    return failure ("read feature recovery marker", EIO);

  fd = open (name, O_RDONLY);
  if (fd < 0)
    return failure ("open replayed bigalloc file", errno);
  for (size_t total = 0; total < 4096; total += amount)
    {
      amount = read (fd, data, sizeof data);
      if (amount <= 0 || (size_t) amount > 4096 - total)
	return failure ("read replayed bigalloc file", EIO);
      for (size_t offset = 0; offset < (size_t) amount; offset++)
	if (data[offset] != 'R')
	  return failure ("validate replayed bigalloc data", EIO);
    }
  if (read (fd, data, 1) != 0 || close (fd))
    return failure ("validate replayed bigalloc size", EIO);
  return 0;
}

int
main (void)
{
  static const char scratch[] = "/tmp/boot-storage-scratch";
  static const char removed[] = "/tmp/boot-storage-removed";
  static const char result[] = "/tmp/boot-core-write";
  static const char payload[] = "extent fixture\n";
  static const char synced_payload[] = "synced fixture\n";
  static const char hole[sizeof payload];
  char data[sizeof payload];
  char writable[] = "--writable";
  if (check_online_cpus ())
    return 1;
  int fd = open ("/etc/boot-storage-recovery", O_RDONLY);
  if (fd >= 0)
    {
      if (close (fd))
	return failure ("close recovery fixture marker", errno);
      if (check_feature_recovery ())
	return 1;
      if (open (result, O_CREAT | O_EXCL | O_WRONLY, 0600) >= 0 || errno != EROFS)
	return failure ("create after read-only journal replay", errno);
      mach_print ("\nHurd journal recovery mounted read-only\n");
      return 0;
    }
  if (errno != ENOENT)
    return failure ("check recovery fixture marker", errno);

  fd = open ("/etc/boot-storage-crash", O_RDONLY);
  int crash = fd >= 0;
  if (crash)
    {
      if (close (fd))
	return failure ("close crash fixture", errno);
      fd = open (result, O_RDONLY);
      if (fd >= 0)
	{
	  if (read (fd, data, sizeof data) != sizeof data
	      || memcmp (data, synced_payload, sizeof data) || close (fd))
	    return failure ("validate journal replay data", EIO);
	  if (open (result, O_WRONLY) >= 0 || errno != EROFS)
	    return failure ("write after read-only journal replay", errno);
	  mach_print ("\nHurd journal recovery mounted read-only\n");
	  return 0;
	}
      if (errno != ENOENT)
	return failure ("look up journal replay data", errno);
    }
  else if (errno != ENOENT)
    return failure ("check crash fixture", errno);

  file_t root = file_name_lookup ("/", O_NOLINK, 0);
  fsys_t control;
  if (!MACH_PORT_VALID (root))
    return failure ("root lookup", errno);
  error_t error = file_getcontrol (root, &control);
  mach_port_deallocate (mach_task_self (), root);
  if (error)
    return failure ("root control port", error);
  fd = open ("/etc/boot-storage-ext4", O_RDONLY);
  if (fd >= 0)
    {
      if (close (fd))
        return failure ("close ext4 fixture marker", errno);
      int inline_marker = open ("/etc/boot-storage-inline", O_RDONLY);
      if (inline_marker < 0 && errno != ENOENT)
	return failure ("check ext4 inline fixture marker", errno);
      int bigalloc_marker = open ("/etc/boot-storage-bigalloc", O_RDONLY);
      if (bigalloc_marker < 0 && errno != ENOENT)
	return failure ("check ext4 bigalloc fixture marker", errno);
      int inline_data = inline_marker >= 0;
      int bigalloc = bigalloc_marker >= 0;
      if ((inline_data && close (inline_marker)) || (bigalloc && close (bigalloc_marker)))
	return failure ("close ext4 feature fixture marker", errno);
      if (inline_data || bigalloc)
	{
	  error = fsys_set_options (control, writable, sizeof writable, 0);
	  if (error != EROFS)
	    return failure ("refuse writable remount of ext4 feature volume", error);
	}
      mach_port_deallocate (mach_task_self (), control);
      if (check_ext4 (0) || (inline_data && check_ext4_inline ())
          || (bigalloc && check_ext4_bigalloc ()))
        return 1;
      mach_print ("\nHurd bootstrap storage checks passed\n");
      return 0;
    }
  if (errno != ENOENT)
    return failure ("check ext4 fixture marker", errno);
  error = fsys_set_options (control, writable, sizeof writable, 0);
  if (error)
    return failure ("writable remount", error);

  fd = open ("/etc/boot-storage-ext4-writable", O_RDONLY);
  if (fd >= 0)
    {
      if (close (fd) || check_ext4 (1))
        return 1;
    }
  else if (errno != ENOENT)
    return failure ("check writable ext4 fixture marker", errno);

  fd = open (scratch, O_CREAT | O_EXCL | O_RDWR, 0600);
  if (fd < 0 || pwrite (fd, payload, sizeof payload, 65536) != sizeof payload
      || pread (fd, data, sizeof data, 4096) != sizeof data
      || memcmp (data, hole, sizeof data)
      || pread (fd, data, sizeof data, 65536) != sizeof data
      || memcmp (data, payload, sizeof data))
    return failure ("create and sparse write", errno);
  if (ftruncate (fd, sizeof payload)
      || pwrite (fd, payload, sizeof payload, 0) != sizeof payload
      || fsync (fd) || close (fd) || rename (scratch, removed)
      || link (removed, result) || unlink (removed))
    return failure ("truncate, rename, link and unlink", errno);

  if (crash)
    {
      const char *orphans[] = { scratch, removed };
      for (unsigned int index = 0; index < sizeof orphans / sizeof orphans[0]; index++)
	{
	  fd = open (orphans[index], O_CREAT | O_EXCL | O_RDWR, 0600);
	  if (fd < 0 || pwrite (fd, payload, sizeof payload, 65536) != sizeof payload
	      || unlink (orphans[index]) || fsync (fd))
	    return failure ("commit an open unlinked file", errno);
	}
      fd = open (result, O_RDWR);
      if (fd < 0 || fsync (fd) || close (fd))
        return failure ("journal commit", errno);
      int sync_marker = open ("/etc/boot-storage-osync", O_RDONLY);
      if (sync_marker >= 0)
	{
	  if (close (sync_marker))
	    return failure ("close O_SYNC fixture marker", errno);
	  fd = open (result, O_WRONLY | O_SYNC);
	  if (fd < 0 || pwrite (fd, synced_payload, sizeof synced_payload, 0)
	      != sizeof synced_payload)
	    return failure ("overwrite existing file with O_SYNC", errno);
	  mach_print ("\nHurd O_SYNC overwrite completed\n");
	}
      else
	{
	  if (errno != ENOENT)
	    return failure ("check O_SYNC fixture marker", errno);
	  fd = open (result, O_RDWR);
	  if (fd < 0)
	    return failure ("reopen existing file for mapped overwrite", errno);
	  if (check_mapped_overwrite (fd, synced_payload, sizeof synced_payload))
	    return 1;
	  if (close (fd))
	    return failure ("close synced file", errno);
	}
      mach_print ("\nHurd bootstrap storage journal committed\n");
      for (;;)
	pause ();
    }

  fd = open (removed, O_CREAT | O_EXCL | O_RDWR, 0600);
  if (fd < 0 || write (fd, payload, sizeof payload) != sizeof payload
      || unlink (removed) || fsync (fd)
      || pread (fd, data, sizeof data, 0) != sizeof data
      || memcmp (data, payload, sizeof data) || close (fd))
    return failure ("use and close an open unlinked file", errno);

  error = remount_readonly (control);
  if (error)
    return failure ("read-only remount", error);
  fd = open (result, O_RDONLY);
  if (fd < 0 || read (fd, data, sizeof data) != sizeof data
      || memcmp (data, payload, sizeof data) || read (fd, data, 1) != 0
      || close (fd))
    return failure ("read after remount", errno);
  if (open (result, O_WRONLY) >= 0 || errno != EROFS)
    return failure ("write on read-only root", errno);

  error = fsys_set_options (control, writable, sizeof writable, 0);
  if (error)
    return failure ("restore writable mount", error);
  if (link (result, scratch) || unlink (scratch))
    return failure ("update directory after writable remount", errno);
  error = remount_readonly (control);
  mach_port_deallocate (mach_task_self (), control);
  if (error)
    return failure ("final read-only remount", error);

  mach_print ("\nHurd bootstrap storage checks passed\n");
  return 0;
}
