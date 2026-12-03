/* Main entry point for the ext2 file system translator

   Copyright (C) 1994,95,96,97,98,99,2002 Free Software Foundation, Inc.

   Converted for ext2fs by Miles Bader <miles@gnu.ai.mit.edu>

   This program is free software; you can redistribute it and/or
   modify it under the terms of the GNU General Public License as
   published by the Free Software Foundation; either version 2, or (at
   your option) any later version.

   This program is distributed in the hope that it will be useful, but
   WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
   General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 675 Mass Ave, Cambridge, MA 02139, USA. */

#include <stdarg.h>
#include <stdio.h>
#include <device/device.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <error.h>
#include <argz.h>
#include <argp.h>
#include <inttypes.h>
#include <hurd/store.h>
#include <version.h>
#include "ext2fs.h"
#include "journal.h"

/* ---------------------------------------------------------------- */

int diskfs_link_max = EXT2_LINK_MAX;
int diskfs_name_max = EXT2_NAME_LEN;
int diskfs_maxsymlinks = 8;
int diskfs_shortcut_symlink = 1;
int diskfs_shortcut_chrdev = 1;
int diskfs_shortcut_blkdev = 1;
int diskfs_shortcut_fifo = 1;
int diskfs_shortcut_ifsock = 1;

char *diskfs_server_name = "ext2fs";
char *diskfs_server_version = HURD_VERSION;
char *diskfs_extra_version = "GNU Hurd; ext2 " EXT2FS_VERSION;

int diskfs_synchronous;

struct node *diskfs_root_node;

struct store *store;
struct store *external_journal_store;
struct store_parsed *store_parsed;

char *diskfs_disk_name;

pthread_spinlock_t global_lock = PTHREAD_SPINLOCK_INITIALIZER;
pthread_spinlock_t modified_global_blocks_lock = PTHREAD_SPINLOCK_INITIALIZER;

struct ext2_super_block *sblock;
int sblock_dirty;
uint16_t global_inode_size;

unsigned int block_size;
unsigned int log2_block_size;

unsigned log2_dev_blocks_per_fs_block;

unsigned log2_stat_blocks_per_fs_block;

unsigned long frag_size;
unsigned long frags_per_block;
unsigned long inodes_per_block;

unsigned long itb_per_group;
unsigned long db_per_group;
unsigned long desc_per_block;
unsigned long addr_per_block;

unsigned long groups_count;
struct journal *ext2_journal = NULL;

/* ---------------------------------------------------------------- */

unsigned long next_generation;

char *group_desc_image;

struct pokel global_pokel;


#ifdef EXT2FS_DEBUG
int ext2_debug_flag;
#endif

/* Use extended attribute-based translator records.  */
int use_xattr_translator_records = 1;
#define NO_XATTR_TRANSLATOR_RECORDS	-1

enum { REPLAY_JOURNAL = 256, JOURNAL_STORE };
static int replay_journal;
static const char *journal_store_name;
static int readonly_after_replay;
int ext2_replay_orphans;

/* Ext2fs-specific options.  */
static const struct argp_option
options[] =
{
  {"debug", 'D', 0, 0, "Toggle debugging output"
#ifndef EXT2FS_DEBUG
   " (not compiled in)"
#endif
  },
  {"no-xattr-translator-records", NO_XATTR_TRANSLATOR_RECORDS, 0, 0,
   "Do not store translator records in extended attributes (legacy)"},
#ifdef ALTERNATE_SBLOCK
  /* XXX This is not implemented.  */
  {"sblock", 'S', "BLOCKNO", 0,
   "Use alternate superblock location (1kb blocks)"},
#endif
  {0}
};

/* Parse a command line option.  */
static error_t
parse_opt (int key, char *arg, struct argp_state *state)
{
  /* We save our parsed values in this structure, hung off STATE->hook.
     Only after parsing all options successfully will we use these values.  */
  struct
  {
    int debug_flag;
    int use_xattr_translator_records;
#ifdef ALTERNATE_SBLOCK
    unsigned int sb_block;
#endif
  } *values = state->hook;

  switch (key)
    {
    case 'D':
      values->debug_flag = 1;
      break;
    case NO_XATTR_TRANSLATOR_RECORDS:
      values->use_xattr_translator_records = 0;
      break;
#ifdef ALTERNATE_SBLOCK
    case 'S':
      values->sb_block = strtoul (arg, &arg, 0);
      if (!arg || *arg != '\0')
	{
	  argp_error (state, "invalid number for --sblock");
	  return EINVAL;
	}
      break;
#endif

    case ARGP_KEY_INIT:
      state->child_inputs[0] = state->input;
      values = malloc (sizeof *values);
      if (values == 0)
	return ENOMEM;
      state->hook = values;
      memset (values, 0, sizeof *values);
      values->use_xattr_translator_records = use_xattr_translator_records;
#ifdef ALTERNATE_SBLOCK
      values->sb_block = SBLOCK_BLOCK;
#endif
      break;

    case ARGP_KEY_SUCCESS:
      /* All options parse successfully, so implement ours if possible.  */
      if (values->debug_flag)
	{
#ifdef EXT2FS_DEBUG
	  ext2_debug_flag = !ext2_debug_flag;
#else
	  argp_failure (state, 2, 0, "debugging support not compiled in");
	  return EINVAL;
#endif
	}

      use_xattr_translator_records = values->use_xattr_translator_records;
      break;

    default:
      return ARGP_ERR_UNKNOWN;
    }
  return 0;
}

/* Override the standard diskfs routine so we can add our own output.  */
error_t
diskfs_append_args (char **argz, size_t *argz_len)
{
  error_t err;

  /* Get the standard things.  */
  err = diskfs_append_std_options (argz, argz_len);

  if (!err && !use_xattr_translator_records)
    err = argz_add (argz, argz_len, "--no-xattr-translator-records");

#ifdef EXT2FS_DEBUG
  if (!err && ext2_debug_flag)
    err = argz_add (argz, argz_len, "--debug");
#endif
  if (!err && journal_store_name)
    {
      char *option;
      if (asprintf (&option, "--journal-store=%s", journal_store_name) < 0)
	return ENOMEM;
      err = argz_add (argz, argz_len, option);
      free (option);
    }
  if (! err)
    err = store_parsed_append_args (store_parsed, argz, argz_len);

  return err;
}

static const struct argp_option replay_options[] =
{
  {"replay-journal", REPLAY_JOURNAL, "readonly", OPTION_ARG_OPTIONAL,
   "Replay a supported ext3/ext4 journal at startup with exclusive store access; optionally mount read-only afterward"},
  {"journal-store", JOURNAL_STORE, "TYPE:NAME", 0,
   "Open the external ext3/ext4 journal on a separate, exclusively accessed store"},
  {0}
};

static error_t
parse_replay_opt (int key, char *arg, struct argp_state *state)
{
  if (key == JOURNAL_STORE)
    {
      journal_store_name = arg;
      return 0;
    }
  if (key != REPLAY_JOURNAL)
    return ARGP_ERR_UNKNOWN;

  if (arg && strcmp (arg, "readonly"))
    {
      argp_error (state, "expected --replay-journal or --replay-journal=readonly");
      return EINVAL;
    }
  replay_journal = 1;
  readonly_after_replay = arg != NULL;
  return 0;
}

static const struct argp replay_argp = {replay_options, parse_replay_opt};

/* Add our startup arguments to the standard diskfs set.  */
static const struct argp_child startup_children[] =
  {{&diskfs_store_startup_argp}, {&replay_argp}, {0}};
static struct argp startup_argp = {options, parse_opt, 0, 0, startup_children};

/* Similarly at runtime.  */
static const struct argp_child runtime_children[] =
  {{&diskfs_std_runtime_argp}, {0}};
static struct argp runtime_argp = {options, parse_opt, 0, 0, runtime_children};

/* Set while the journal's log holds transactions that were never
   replayed.  Writing would overwrite the log, so the filesystem is kept
   hard read-only until a
   remount, after e2fsck has replayed it, finds the log empty.  */
static int journal_blocks_writes;
/* diskfs_hard_readonly before journal_blocks_writes was set, for a store
   that is read-only on its own.  */
static int journal_saved_hard_readonly;

/* Look at the journal's log, when the journal is not running: at mount,
   and on each remount, which re-reads the superblock while the
   filesystem is read-only.  */
void
ext2_check_journal_log (void)
{
  struct node *jnode = NULL;
  enum journal_state state = JOURNAL_NEEDS_REPLAY;

  if (!EXT2_HAS_COMPAT_FEATURE (sblock, EXT3_FEATURE_COMPAT_HAS_JOURNAL)
      || ext2_journal)
    return;

  if (external_journal_store
      || (!diskfs_cached_lookup (le32toh (sblock->s_journal_inum), &jnode) && jnode))
    state = journal_check (jnode);
  if (jnode)
    diskfs_nput (jnode);

  if (EXT2_HAS_INCOMPAT_FEATURE (sblock, EXT3_FEATURE_INCOMPAT_RECOVER)
      || (sblock->s_last_orphan && !ext2_replay_orphans))
    state = JOURNAL_NEEDS_REPLAY;
  if (state == JOURNAL_NEEDS_REPLAY
      && EXT2_HAS_INCOMPAT_FEATURE (sblock, EXT4_FEATURE_INCOMPAT_EXTENTS))
    ext2_panic ("extent filesystem has an unreadable or unclean journal; "
		"check it offline with e2fsck");

  error_t sync_error = 0;
  int media_readonly = journal_blocks_writes ? journal_saved_hard_readonly
    : diskfs_hard_readonly;
  if (state == JOURNAL_USABLE && !media_readonly)
    {
      sync_error = store_sync (store);
      if (!sync_error && external_journal_store)
	sync_error = external_journal_store->flags & (STORE_HARD_READONLY | STORE_READONLY)
	  ? EROFS : store_sync (external_journal_store);
    }

  if (state != JOURNAL_USABLE || sync_error)
    {
      if (!journal_blocks_writes)
	{
	  if (state == JOURNAL_NEEDS_REPLAY)
	    ext2_warning ("the journal needs recovery: read-only until e2fsck "
			  "has checked it and the filesystem is remounted");
	  else if (sync_error)
	    ext2_warning ("mounted read-only because the store cannot flush "
			  "the journal: %s", strerror (sync_error));
	  else
	    ext2_warning ("mounted read-only because the journal uses "
			  "an unsupported format");
	  journal_saved_hard_readonly = diskfs_hard_readonly;
	}
      journal_blocks_writes = 1;
      diskfs_hard_readonly = 1;
    }
  else if (journal_blocks_writes)
    {
      journal_blocks_writes = 0;
      diskfs_hard_readonly = journal_saved_hard_readonly;
    }
}

void
ext2_start_journal (void)
{
  struct node *jnode = NULL;

  if (!external_journal_store
      && (diskfs_cached_lookup (le32toh (sblock->s_journal_inum), &jnode) || !jnode))
    ext2_panic ("cannot find the journal inode");

  ext2_set_needs_recovery ();

  /* Pager threads read it without a lock (journal_store_read and
     journal_store_write): they must see the journal initialized.  */
  __atomic_store_n (&ext2_journal, journal_create (jnode), __ATOMIC_RELEASE);
  if (jnode)
    diskfs_nput (jnode);

  fprintf (stderr, "ext2fs: journaling enabled on %s\n", diskfs_disk_name);
  JRNL_LOG_DEBUG ("Global Journal Initialized at %p", ext2_journal);
}

struct argp *diskfs_runtime_argp = (struct argp *)&runtime_argp;

int
main (int argc, char **argv)
{
  error_t err;
  mach_port_t bootstrap;
  struct ext2_orphan_replay orphans = {};

  /* Initialize the diskfs library, parse arguments, and open the store.
     This starts the first diskfs thread for us.  */
  store = diskfs_init_main (&startup_argp, argc, argv,
			    &store_parsed, &bootstrap);

  if (store->size < SBLOCK_OFFS + SBLOCK_SIZE)
    ext2_panic ("device too small for superblock (%" PRIi64 " bytes)", store->size);
  if (store->log2_blocks_per_page < 0)
    ext2_panic ("device block size (%zu) greater than page size (%lu)",
		store->block_size, (unsigned long)vm_page_size);

  if (journal_store_name)
    {
      err = store_typed_open (journal_store_name, 0, NULL,
			      &external_journal_store);
      if (err)
	ext2_panic ("cannot open external journal store: %s", strerror (err));
    }

  if (replay_journal)
    {
      err = ext2fs_replay_journal (store, &orphans);
      if (err)
	ext2_panic ("journal replay refused: %s", strerror (err));
      ext2_replay_orphans = orphans.legacy || orphans.count;
      if (readonly_after_replay && !ext2_replay_orphans)
	{
	  err = store_set_flags (store, STORE_READONLY);
	  if (err)
	    ext2_panic ("cannot set store read-only after journal replay: %s",
			strerror (err));
	  diskfs_readonly = 1;
	}
    }

  /* Map the entire disk. */
  create_disk_pager ();

  pokel_init (&global_pokel, diskfs_disk_pager, disk_cache);

  map_hypermetadata ();

  if (EXT2_HAS_COMPAT_FEATURE (sblock, EXT3_FEATURE_COMPAT_HAS_JOURNAL))
    {
      int readonly = diskfs_readonly;
      diskfs_readonly = 1;
      ext2_check_journal_log ();
      if (!readonly && journal_blocks_writes)
	diskfs_readonly_changed (1);
      else
	diskfs_readonly = readonly;
      if (!diskfs_readonly)
	ext2_start_journal ();
    }

  /* Reading the root can dirty metadata, so initialize the journal first.  */
  diskfs_transaction_t *txn = diskfs_journal_start_transaction ();
  err = diskfs_cached_lookup (EXT2_ROOT_INO, &diskfs_root_node);
  if (err)
    ext2_panic ("can't get root: %s", strerror (err));
  else if ((diskfs_root_node->dn_stat.st_mode & S_IFMT) == 0)
    ext2_panic ("no root node!");
  if (ext4_metadata_csum)
    {
      char block[block_size];
      mach_msg_type_number_t amount;
      if (!S_ISDIR (diskfs_root_node->dn_stat.st_mode)
	  || diskfs_node_rdwr (diskfs_root_node, block, 0, block_size, 0, NULL, &amount)
	  || amount != block_size)
	ext2_panic ("cannot read ext4 root directory");
    }
  pthread_mutex_unlock (&diskfs_root_node->lock);
  diskfs_journal_stop_transaction (txn);

  /* Recover unlinked but open inodes left from a previous shutdown.
     It won't run unless readonly flag is false. So not for the root
     filesystem and not for the unclean translator.  */
  ext2_recover_orphan_list ();
  if (ext2_replay_orphans)
    {
      if (sblock->s_last_orphan)
	ext2_panic ("cannot finish journal orphan recovery");
      ext2_recover_orphan_file (&orphans);
      ext2_replay_orphans = 0;
      if (readonly_after_replay)
	{
	  err = diskfs_set_readonly (1);
	  if (err)
	    ext2_panic ("cannot mount read-only after orphan recovery: %s", strerror (err));
	}
    }
  free (orphans.entries);

  /* Now that we are all set up to handle requests, and diskfs_root_node is
     set properly, it is safe to export our fsys control port to the
     outside world.  */
  diskfs_startup_diskfs (bootstrap, 0);

  /* and so we die, leaving others to do the real work.  */
  pthread_exit (NULL);
  /* NOTREACHED */
  return 0;
}

error_t
diskfs_reload_global_state (void)
{
  error_t err;

  if (ext4_metadata_csum)
    return EOPNOTSUPP;

  pokel_flush (&global_pokel);
  pager_flush (diskfs_disk_pager, 1);

  /* libdiskfs is not responsible for inhibiting paging.  */
  err = inhibit_ext2_pager ();
  if (err)
    return err;

  get_hypermetadata ();
  map_hypermetadata ();

  resume_ext2_pager ();

  /* e2fsck may have replayed the journal since the last look.  */
  ext2_check_journal_log ();

  return 0;
}
