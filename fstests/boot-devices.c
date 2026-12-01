#define _GNU_SOURCE 1
#include <errno.h>
#include <error.h>
#include <hurd.h>
#include <hurd/store.h>
#include <mach/mach_host.h>
#include <mach/processor_info.h>
#include <mach/thread_info.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

enum { sector_size = 512, seed_sector = 2048, workers = 4, rounds = 32 };
static const store_offset_t high_sector = (1LL << 32) + seed_sector;
static const store_offset_t disk_size = 3LL << 40;
static const store_offset_t readonly_size = 16LL << 20;
static const char disk_seed[sector_size] = "Hurd boot device scratch\n";
static const char readonly_seed[sector_size] = "Hurd boot device read-only\n";
static __thread unsigned int worker_id;

struct workload
{
  struct store *store;
  pthread_barrier_t start;
  pthread_barrier_t finish;
};

struct worker_group
{
  processor_t processor;
  processor_set_t control;
  processor_set_name_t name;
  integer_t slot;
};

struct worker
{
  struct workload *workload;
  const struct worker_group *group;
  unsigned int index;
  integer_t slots[rounds];
};

static void
check_mach (kern_return_t err, const char *operation)
{
  if (err)
    error (EXIT_FAILURE, err, "%s", operation);
}

static void
wait_for_workers (pthread_barrier_t *barrier, const char *operation)
{
  int err = pthread_barrier_wait (barrier);
  if (err && err != PTHREAD_BARRIER_SERIAL_THREAD)
    error (EXIT_FAILURE, err, "%s", operation);
}

static void
release_port (mach_port_t port)
{
  check_mach (mach_port_deallocate (mach_task_self (), port),
              "releasing a Mach port");
}

static void
check_processor_group (const struct worker_group *group,
                       processor_set_name_t expected)
{
  processor_set_name_t assigned;
  check_mach (processor_get_assignment (group->processor, &assigned),
              "reading a processor's set assignment");
  if (assigned != expected)
    error (EXIT_FAILURE, 0, "processor slot %d in the wrong set", group->slot);
  release_port (assigned);
}

static void
prepare_worker_groups (struct worker_group groups[workers],
                       const integer_t *slots, mach_msg_type_number_t count)
{
  host_priv_t host_priv;
  processor_array_t processors;
  mach_msg_type_number_t processor_count;
  unsigned int next_ap = 1;
  unsigned char seen[workers] = { 0 };
  int found_bsp = 0;

  check_mach (get_privileged_ports (&host_priv, NULL), "getting the host port");
  check_mach (processor_set_default (mach_host_self (), &groups[0].name),
              "getting the default processor set");
  check_mach (host_processors (host_priv, &processors, &processor_count),
              "getting processor control ports");
  if (processor_count != count)
    error (EXIT_FAILURE, 0, "processor control ports do not match online CPUs");

  for (mach_msg_type_number_t index = 0; index < processor_count; index++)
    {
      processor_basic_info_data_t info;
      mach_msg_type_number_t length = PROCESSOR_BASIC_INFO_COUNT;
      host_t host;
      check_mach (processor_info (processors[index], PROCESSOR_BASIC_INFO,
                                 &host, (processor_info_t) &info, &length),
                  "reading processor info");
      release_port (host);
      if (length != PROCESSOR_BASIC_INFO_COUNT || !info.running)
        error (EXIT_FAILURE, 0, "expected a running processor");
      mach_msg_type_number_t slot_index = 0;
      while (slot_index < count && slots[slot_index] != info.slot_num)
        slot_index++;
      if (slot_index == count || seen[slot_index])
        error (EXIT_FAILURE, 0, "unexpected processor slot %d", info.slot_num);
      seen[slot_index] = 1;

      if (info.is_master)
        {
          if (found_bsp)
            error (EXIT_FAILURE, 0, "more than one boot processor");
          found_bsp = 1;
          groups[0].processor = processors[index];
          groups[0].slot = info.slot_num;
        }
      else
        {
          if (next_ap == count)
            error (EXIT_FAILURE, 0, "missing the boot processor");
          struct worker_group *group = &groups[next_ap++];
          group->processor = processors[index];
          group->slot = info.slot_num;
          check_mach (processor_set_create (host_priv, &group->control,
                                           &group->name),
                      "creating an exclusive processor set");
          check_mach (processor_assign (group->processor, group->control, TRUE),
                      "assigning an AP to its exclusive processor set");
        }
    }
  if (!found_bsp)
    error (EXIT_FAILURE, 0, "missing the boot processor");
  for (mach_msg_type_number_t index = 0; index < count; index++)
    {
      check_processor_group (&groups[index], groups[index].name);
      for (mach_msg_type_number_t previous = 0; previous < index; previous++)
        if (groups[previous].name == groups[index].name)
          error (EXIT_FAILURE, 0, "processor slot %d is not in an exclusive set",
                 groups[index].slot);
      if (index != 0)
        printf ("Hurd strict SMP isolated AP slot %d\n", groups[index].slot);
    }
  printf ("Hurd strict SMP retained BSP slot %d in the default set\n",
          groups[0].slot);
  check_mach (vm_deallocate (mach_task_self (), (vm_address_t) processors,
                            processor_count * sizeof (*processors)),
              "releasing the processor port array");
  release_port (host_priv);
}

static void
restore_worker_groups (const struct worker_group groups[workers],
                       mach_msg_type_number_t count)
{
  for (mach_msg_type_number_t index = 1; index < count; index++)
    {
      check_mach (processor_set_destroy (groups[index].control),
                  "restoring an AP to the default processor set");
      release_port (groups[index].control);
      release_port (groups[index].name);
    }
  for (mach_msg_type_number_t index = 0; index < count; index++)
    {
      check_processor_group (&groups[index], groups[0].name);
      release_port (groups[index].processor);
    }
  release_port (groups[0].name);
}

static void
check_sector (struct store *store, store_offset_t sector, const char *expected)
{
  char sector_data[sector_size];
  void *data = sector_data;
  size_t length = sizeof (sector_data);
  error_t err = store_read (store, sector, sizeof (sector_data), &data, &length);
  if (err || length != sizeof (sector_data) || memcmp (data, expected, length))
    error (EXIT_FAILURE, err, "reading sector %lld (got %zu bytes)",
           (long long) sector, length);
  if (data != sector_data)
    {
      err = vm_deallocate (mach_task_self (), (vm_address_t) data, length);
      if (err)
        error (EXIT_FAILURE, err, "unmapping sector data");
    }
}

static void *
exercise_store (void *arg)
{
  struct worker *worker = arg;
  struct workload *workload = worker->workload;
  store_offset_t sector = high_sector + worker->index;
  if (worker_id != 0)
    error (EXIT_FAILURE, 0, "initial TLS for worker %u", worker->index);
  worker_id = worker->index + 1;
  thread_t self = mach_thread_self ();
  if (worker->group)
    {
      processor_set_name_t assigned;
      check_mach (thread_get_assignment (self, &assigned),
                  "getting the I/O worker's processor set");
      if (assigned != worker->group->name)
        error (EXIT_FAILURE, 0, "worker %u in the wrong processor set",
               worker->index);
      release_port (assigned);
    }

  for (unsigned int round = 1; round <= rounds; round++)
    {
      if (round == 1 || worker->group)
        wait_for_workers (&workload->start, "starting concurrent store I/O");
      char data[sector_size] = { 0 };
      size_t amount = 0;
      snprintf (data, sizeof (data), "Hurd worker %u round %u\n",
                worker->index, round);
      error_t err = store_write (workload->store, sector, data, sizeof (data),
                                 &amount);
      if (err || amount != sizeof (data))
        error (EXIT_FAILURE, err, "writing sector %lld (wrote %zu bytes)",
               (long long) sector, amount);
      check_sector (workload->store, sector, data);
      if (worker_id != worker->index + 1)
        error (EXIT_FAILURE, 0, "TLS changed for worker %u", worker->index);
      thread_sched_info_data_t info;
      mach_msg_type_number_t count = THREAD_SCHED_INFO_COUNT;
      err = thread_info (self, THREAD_SCHED_INFO, (thread_info_t) &info,
                         &count);
      if (err || count != THREAD_SCHED_INFO_COUNT)
        error (EXIT_FAILURE, err, "sampling CPU slot for worker %u",
               worker->index);
      if (worker->group && info.last_processor != worker->group->slot)
        error (EXIT_FAILURE, 0, "worker %u ran on slot %d, expected slot %d",
               worker->index, info.last_processor, worker->group->slot);
      worker->slots[round - 1] = info.last_processor;
    }
  if (worker->group)
    {
      wait_for_workers (&workload->finish, "finishing concurrent store I/O");
      wait_for_workers (&workload->finish, "waiting for the store flush");
    }
  release_port (self);
  return NULL;
}

static unsigned int
report_worker_slots (const struct worker args[workers], const integer_t *slots,
                     mach_msg_type_number_t count)
{
  unsigned char seen[HOST_INFO_MAX] = { 0 };
  unsigned int observed = 0;
  for (unsigned int worker = 0; worker < workers; worker++)
    for (unsigned int round = 0; round < rounds; round++)
      {
        integer_t slot = args[worker].slots[round];
        mach_msg_type_number_t index = 0;
        while (index < count && slots[index] != slot)
          index++;
        if (index == count)
          error (EXIT_FAILURE, 0, "worker %u sampled unlisted CPU slot %d",
                 worker, slot);
        if (!seen[index])
          {
            seen[index] = 1;
            observed++;
          }
      }
  printf ("Hurd VirtIO workers sampled %u of %u Mach CPU slots\n",
          observed, count);
  return observed;
}

static void
flush_store (struct store *store)
{
  error_t err = store_sync (store);
  if (err)
    error (EXIT_FAILURE, err, "flushing the scratch VirtIO disk");
  check_sector (store, seed_sector, disk_seed);
}

static void
check_store (const integer_t *slots, mach_msg_type_number_t count, int strict,
             int require_all_slots)
{
  struct workload workload;
  struct store *writable = NULL;
  int saw_readonly = 0;
  static const char *const devices[] = { "vd0", "vd1" };
  error_t err;
  for (size_t index = 0; index < sizeof (devices) / sizeof (devices[0]); index++)
    {
      struct store *store;
      err = store_device_open (devices[index], 0, &store);
      if (err)
        error (EXIT_FAILURE, err, "opening scratch VirtIO disk %s", devices[index]);
      if (store->block_size != sector_size || !(store->flags & STORE_ENFORCED))
        error (EXIT_FAILURE, 0, "unexpected scratch disk geometry for %s",
               devices[index]);
      if (store->size == readonly_size && !saw_readonly
          && (store->flags & STORE_HARD_READONLY))
        {
          check_sector (store, seed_sector, readonly_seed);
          size_t amount = 0;
          err = store_write (store, seed_sector, disk_seed, sizeof (disk_seed), &amount);
          if (err != ED_READ_ONLY && err != EROFS)
            error (EXIT_FAILURE, err, "expected write rejection from %s", devices[index]);
          check_sector (store, seed_sector, readonly_seed);
          store_free (store);
          saw_readonly = 1;
        }
      else if (store->size == disk_size && writable == NULL
               && !(store->flags & (STORE_READONLY | STORE_HARD_READONLY)))
        writable = store;
      else
        error (EXIT_FAILURE, 0, "unexpected scratch disk size or access for %s",
               devices[index]);
    }
  if (!saw_readonly || writable == NULL)
    error (EXIT_FAILURE, 0, "missing a scratch VirtIO disk");
  puts ("Hurd VirtIO read-only disk passed");

  workload.store = writable;
  check_sector (workload.store, seed_sector, disk_seed);

  pthread_t threads[workers];
  struct worker args[workers];
  struct worker_group groups[workers] = { 0 };
  if (strict)
    {
      prepare_worker_groups (groups, slots, count);
      err = pthread_barrier_init (&workload.finish, NULL, workers + 1);
      if (err)
        error (EXIT_FAILURE, err, "initializing the completion barrier");
    }
  err = pthread_barrier_init (&workload.start, NULL, workers);
  if (err)
    error (EXIT_FAILURE, err, "initializing the worker barrier");
  for (unsigned int index = 0; index < workers; index++)
    {
      args[index].workload = &workload;
      args[index].index = index;
      args[index].group = strict ? &groups[index % count] : NULL;
      if (args[index].group && args[index].group->control != MACH_PORT_NULL)
        check_mach (task_assign (mach_task_self (), args[index].group->control,
                               FALSE),
                    "selecting the processor set for a new I/O worker");
      err = pthread_create (&threads[index], NULL, exercise_store, &args[index]);
      if (args[index].group && args[index].group->control != MACH_PORT_NULL)
        check_mach (task_assign_default (mach_task_self (), FALSE),
                    "restoring the task's default processor set");
      if (err)
        error (EXIT_FAILURE, err, "creating worker %u", index);
    }
  if (strict)
    {
      wait_for_workers (&workload.finish, "collecting bound worker samples");
      report_worker_slots (args, slots, count);
      flush_store (workload.store);
      printf ("Hurd strict SMP VirtIO I/O and flush completed: %u slots\n",
              count);
      wait_for_workers (&workload.finish, "releasing the bound workers");
    }
  for (unsigned int index = 0; index < workers; index++)
    {
      err = pthread_join (threads[index], NULL);
      if (err)
        error (EXIT_FAILURE, err, "joining worker %u", index);
    }
  if (strict)
    puts ("Hurd strict SMP VirtIO workers joined");
  if (!strict)
    {
      unsigned int observed = report_worker_slots (args, slots, count);
      flush_store (workload.store);
      if (require_all_slots)
        {
          if (observed != count)
            error (EXIT_FAILURE, 0, "unbound I/O workers missed %u Mach slots",
                   count - observed);
          printf ("Hurd all-slot SMP VirtIO passed: %u slots\n", count);
        }
    }
  store_free (workload.store);
  pthread_barrier_destroy (&workload.start);
  if (strict)
    {
      err = pthread_barrier_destroy (&workload.finish);
      if (err)
        error (EXIT_FAILURE, err, "destroying the completion barrier");
      restore_worker_groups (groups, count);
      printf ("Hurd strict SMP VirtIO passed: %u slots\n", count);
    }
  puts ("Hurd VirtIO concurrent read/write and flush past 2 TiB passed");
}

static void
check_timer (void)
{
  struct timespec before, after;
  struct timespec delay = { .tv_nsec = 50000000 };
  if (clock_gettime (CLOCK_MONOTONIC, &before))
    error (EXIT_FAILURE, errno, "reading the monotonic clock before sleep");
  while (nanosleep (&delay, &delay))
    if (errno != EINTR)
      error (EXIT_FAILURE, errno, "waiting for the timer");
  if (clock_gettime (CLOCK_MONOTONIC, &after))
    error (EXIT_FAILURE, errno, "reading the monotonic clock after sleep");
  if ((after.tv_sec - before.tv_sec) * 1000000000LL
      + after.tv_nsec - before.tv_nsec < 50000000)
    error (EXIT_FAILURE, 0, "timer returned before the requested sleep elapsed");
  puts ("Hurd timer wakeup passed");
}

static void
check_console (void)
{
  static const char token[] = "hurd-serial-42";
  char received[sizeof (token) - 1];
  struct termios saved, raw;

  if (tcgetattr (STDIN_FILENO, &saved))
    error (EXIT_FAILURE, errno, "getting console settings");
  raw = saved;
  cfmakeraw (&raw);
  if (tcsetattr (STDIN_FILENO, TCSAFLUSH, &raw))
    error (EXIT_FAILURE, errno, "setting the console to raw mode");

  puts ("Hurd serial input ready");
  fflush (stdout);
  size_t offset = 0;
  int read_error = 0;
  while (offset < sizeof (received))
    {
      ssize_t length = read (STDIN_FILENO, received + offset,
                             sizeof (received) - offset);
      if (length > 0)
        offset += length;
      else if (length == 0 || errno != EINTR)
        {
          read_error = length == 0 ? EIO : errno;
          break;
        }
    }
  if (tcsetattr (STDIN_FILENO, TCSANOW, &saved))
    error (EXIT_FAILURE, errno, "restoring console settings");
  if (read_error || memcmp (received, token, sizeof (received)))
    error (EXIT_FAILURE, read_error, "reading the expected serial input");
  puts ("Hurd serial console round trip passed");
}

int
main (void)
{
  setlinebuf (stdout);
  host_t host = mach_host_self ();
  host_basic_info_data_t basic;
  mach_msg_type_number_t count = HOST_BASIC_INFO_COUNT;
  error_t err = host_info (host, HOST_BASIC_INFO, (host_info_t) &basic, &count);
  if (err || count != HOST_BASIC_INFO_COUNT || basic.avail_cpus <= 0)
    error (EXIT_FAILURE, err, "reading the Mach available CPU count");
  host_info_data_t slots;
  count = HOST_INFO_MAX;
  err = host_info (host, HOST_PROCESSOR_SLOTS, slots, &count);
  if (err || count > HOST_INFO_MAX
      || count != (mach_msg_type_number_t) basic.avail_cpus)
    error (EXIT_FAILURE, err, "Mach available CPUs and running slots disagree");
  printf ("Hurd Mach running CPU slots: %u\n", count);

  int strict = access ("/etc/boot-devices-strict-smp", F_OK) == 0;
  if (!strict && errno != ENOENT)
    error (EXIT_FAILURE, errno, "checking the strict SMP test marker");
  if (strict && count != 2 && count != 4)
    error (EXIT_FAILURE, 0, "strict SMP requires 2 or 4 online slots");
  int require_all_slots = access ("/etc/boot-devices-require-all-slots", F_OK) == 0;
  if (!require_all_slots && errno != ENOENT)
    error (EXIT_FAILURE, errno, "checking the all-slot SMP test marker");
  if (strict && require_all_slots)
    error (EXIT_FAILURE, 0, "strict and all-slot SMP are mutually exclusive");
  check_timer ();
  check_store (slots, count, strict, require_all_slots);
  check_console ();
  return 0;
}
