/* Fetching and storing the hypermetadata (superblock and bg summary info)

   Copyright (C) 1994,95,96,99,2001,02 Free Software Foundation, Inc.
   Written by Miles Bader <miles@gnu.org>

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

#include <string.h>
#include <stdio.h>
#include <error.h>
#include <inttypes.h>
#include <hurd/store.h>
#include "journal.h"
#include "ext2fs.h"

vm_address_t zeroblock;
unsigned char *modified_global_blocks;
unsigned int group_desc_stride = sizeof (struct ext2_group_desc);
int ext4_metadata_csum;
uint32_t ext4_checksum_seed;

_Static_assert (sizeof (struct ext2_super_block) == 1024,
		"superblock size");
_Static_assert (offsetof (struct ext2_super_block, s_desc_size) == 0xfe,
		"descriptor size offset");
_Static_assert (offsetof (struct ext2_super_block, s_blocks_count_hi) == 0x150,
		"high block count offset");
_Static_assert (offsetof (struct ext2_super_block, s_checksum) == 0x3fc,
		"superblock checksum offset");
_Static_assert (sizeof (struct ext4_group_desc) == 64, "64bit descriptor size");
_Static_assert (sizeof (struct ext2_group_desc) == 32, "descriptor size");

static void
allocate_mod_map (void)
{
  static vm_size_t mod_map_size;

  if (modified_global_blocks && mod_map_size)
    /* Get rid of the old one.  */
    munmap (modified_global_blocks, mod_map_size);

 if (!diskfs_readonly && block_size < vm_page_size)
    /* If the block size is too small, we have to take extra care when
       writing out pages from the global pager, to make sure we don't stomp
       on any file pager blocks.  In this case use a bitmap to record which
       global blocks are actually modified so the pager can write only them. */
    {
      /* One bit per filesystem block.  */
      mod_map_size = ((uint64_t) le32toh (sblock->s_blocks_count) + 7) >> 3;
      modified_global_blocks = mmap (0, mod_map_size, PROT_READ|PROT_WRITE,
				     MAP_ANON, 0, 0);
      assert_backtrace (modified_global_blocks != MAP_FAILED);
    }
  else
    modified_global_blocks = 0;
}

unsigned int sblock_block = SBLOCK_BLOCK; /* in 1k blocks */

static int ext2fs_clean;	/* fs clean before we started writing? */

static void
check_ext4_group_descriptors (uint32_t blocks)
{
  for (uint32_t first = 0; first < groups_count; first += desc_per_block)
    {
      void *buffer = NULL;
      size_t amount = 0;
      block_t block = group_desc_block + first / desc_per_block;
      error_t err = store_read (store, (store_offset_t) block
				<< log2_dev_blocks_per_fs_block,
				block_size, &buffer, &amount);
      if (err || amount != block_size)
	ext2_panic ("cannot read ext4 group descriptors at block %u", block);

      for (unsigned int slot = 0;
	   slot < desc_per_block && first + slot < groups_count; slot++)
	{
	  uint32_t group = first + slot;
	  const struct ext4_group_desc *desc = buffer + slot * group_desc_stride;
	  uint16_t csum = ext4_group_checksum (ext4_checksum_seed, group,
					       group_desc_stride, &desc->low);
	  if (csum != le16toh (desc->low.bg_checksum))
	    ext2_panic ("ext4 group descriptor %u checksum mismatch", group);
	  if (group_desc_stride == sizeof *desc
	      && (desc->bg_inode_table_hi || desc->bg_block_bitmap_hi
		  || desc->bg_inode_bitmap_hi || desc->bg_free_blocks_count_hi
		  || desc->bg_free_inodes_count_hi || desc->bg_used_dirs_count_hi
		  || desc->bg_itable_unused_hi))
	    ext2_panic ("ext4 group %u exceeds supported block or inode counts", group);

	  block_t inode_table = le32toh (desc->low.bg_inode_table);
	  block_t block_bitmap = le32toh (desc->low.bg_block_bitmap);
	  block_t inode_bitmap = le32toh (desc->low.bg_inode_bitmap);
	  if (inode_table < group_desc_block_end
	      || (uint64_t) inode_table + itb_per_group > blocks
	      || block_bitmap < group_desc_block_end || block_bitmap >= blocks
	      || inode_bitmap < group_desc_block_end || inode_bitmap >= blocks
	      || block_bitmap == inode_bitmap
	      || (block_bitmap >= inode_table && block_bitmap - inode_table < itb_per_group)
	      || (inode_bitmap >= inode_table && inode_bitmap - inode_table < itb_per_group))
	    ext2_panic ("invalid ext4 group descriptor %u geometry", group);
	}
      munmap (buffer, amount);
    }
}

void
get_hypermetadata (void)
{
  error_t err;
  size_t read = 0;
  uint32_t block_log, blocks, blocks_per_group, inodes_per_group;
  unsigned int inode_size;
  uint32_t compat, incompat, ro_compat;
  uint32_t compat_supported = EXT2_FEATURE_COMPAT_SUPP;
  uint32_t incompat_supported = EXT2_FEATURE_INCOMPAT_SUPP;
  uint32_t ro_compat_supported = EXT2_FEATURE_RO_COMPAT_SUPP;

  if (sblock != NULL)
    munmap (sblock, SBLOCK_SIZE);

  if (store->block_size > SBLOCK_SIZE)
    ext2_panic ("device block size %zu is larger than the superblock",
		store->block_size);
  err = store_read (store, SBLOCK_OFFS >> store->log2_block_size,
		    SBLOCK_SIZE, (void **)&sblock, &read);
  if (err || read != SBLOCK_SIZE)
    ext2_panic ("Cannot read hypermetadata");

  if (sblock->s_magic != htole16 (EXT2_SUPER_MAGIC)
#ifdef EXT2FS_PRE_02B_COMPAT
      && sblock->s_magic != htole16 (EXT2_PRE_02B_MAGIC)
#endif
      )
    ext2_panic ("bad magic number %#x (should be %#x)",
		le16toh (sblock->s_magic), EXT2_SUPER_MAGIC);

  compat = le32toh (sblock->s_feature_compat);
  incompat = le32toh (sblock->s_feature_incompat);
  ro_compat = le32toh (sblock->s_feature_ro_compat);
  ext4_metadata_csum = !!(ro_compat & EXT4_FEATURE_RO_COMPAT_METADATA_CSUM);
  if (ext4_metadata_csum)
    {
      if (sblock->s_checksum_type != 1)
	ext2_panic ("unsupported ext4 metadata checksum type %u",
		    sblock->s_checksum_type);
      if (ext4_superblock_checksum (sblock) != sblock->s_checksum)
	ext2_panic ("ext4 superblock checksum mismatch");
      if (sblock->s_creator_os != htole32 (EXT2_OS_LINUX)
	  || !(incompat & EXT4_FEATURE_INCOMPAT_EXTENTS))
	ext2_panic ("ext4 metadata checksums require Linux inode format and extents");

      ext4_checksum_seed = (incompat & EXT4_FEATURE_INCOMPAT_CSUM_SEED)
	? le32toh (sblock->s_checksum_seed)
	: ext4_crc32c (UINT32_MAX, sblock->s_uuid, sizeof sblock->s_uuid);
      compat_supported |= EXT4_FEATURE_COMPAT_ORPHAN_FILE;
      incompat_supported |= EXT4_FEATURE_INCOMPAT_64BIT
	| EXT4_FEATURE_INCOMPAT_FLEX_BG | EXT4_FEATURE_INCOMPAT_CSUM_SEED
	| EXT4_FEATURE_INCOMPAT_INLINE_DATA;
      ro_compat_supported |= EXT4_FEATURE_RO_COMPAT_HUGE_FILE
	| EXT4_FEATURE_RO_COMPAT_DIR_NLINK | EXT4_FEATURE_RO_COMPAT_EXTRA_ISIZE
	| EXT4_FEATURE_RO_COMPAT_METADATA_CSUM | EXT4_FEATURE_RO_COMPAT_ORPHAN_PRESENT
	| EXT4_FEATURE_RO_COMPAT_BIGALLOC;
    }

  if (compat & ~compat_supported || incompat & ~incompat_supported
      || ro_compat & ~ro_compat_supported)
    ext2_panic ("unsupported features (compat %#x, incompat %#x, ro-compat %#x)",
		compat & ~compat_supported, incompat & ~incompat_supported,
		ro_compat & ~ro_compat_supported);

  group_desc_stride = sizeof (struct ext2_group_desc);
  if (incompat & EXT4_FEATURE_INCOMPAT_64BIT)
    {
      group_desc_stride = le16toh (sblock->s_desc_size);
      if (group_desc_stride != sizeof (struct ext4_group_desc))
	ext2_panic ("unsupported ext4 64bit group descriptor size %u", group_desc_stride);
      if (sblock->s_blocks_count_hi || sblock->s_r_blocks_count_hi
	  || sblock->s_free_blocks_count_hi)
	ext2_panic ("ext4 filesystem exceeds the supported 32-bit block range");
    }

  block_log = le32toh (sblock->s_log_block_size);
  if (block_log > 2)
    ext2_panic ("unsupported filesystem block-size exponent %u", block_log);
  log2_block_size = EXT2_MIN_BLOCK_LOG_SIZE + block_log;
  block_size = 1U << log2_block_size;

  if (log2_block_size < store->log2_block_size)
    ext2_panic ("block size %d isn't a power-of-two multiple of the device"
		" block size (%zd)!",
		block_size, store->block_size);
  log2_dev_blocks_per_fs_block = log2_block_size - store->log2_block_size;

  log2_stat_blocks_per_fs_block = 0;
  while ((512 << log2_stat_blocks_per_fs_block) < block_size)
    log2_stat_blocks_per_fs_block++;
  if ((512 << log2_stat_blocks_per_fs_block) != block_size)
    ext2_panic ("block size %d isn't a power-of-two multiple of 512!",
		block_size);

  if ((store->size >> log2_block_size) < le32toh (sblock->s_blocks_count))
    ext2_panic ("disk size (%qd bytes) too small; superblock says we need %qd",
		(long long int) store->size,
	       (long long int) le32toh (sblock->s_blocks_count) << log2_block_size);
  if (log2_dev_blocks_per_fs_block != 0
      && (store->size & ((1 << log2_dev_blocks_per_fs_block) - 1)) != 0)
    ext2_warning ("%" PRIi64 " (%zd byte) device blocks "
		  " unused after last filesystem (%d byte) block",
		  (store->size & ((1 << log2_dev_blocks_per_fs_block) - 1)),
		  store->block_size, block_size);

  int bigalloc = (ro_compat & EXT4_FEATURE_RO_COMPAT_BIGALLOC) != 0;
  uint32_t cluster_log = le32toh (sblock->s_log_frag_size);
  if (bigalloc ? (cluster_log < block_log || cluster_log > 19)
               : cluster_log != block_log)
    ext2_panic ("unsupported ext4 cluster or fragment size");
  frag_size = block_size;
  frags_per_block = 1;

  if (le32toh (sblock->s_rev_level) > EXT2_DYNAMIC_REV)
    ext2_panic ("unsupported superblock revision %u", le32toh (sblock->s_rev_level));

  inode_size = EXT2_INODE_SIZE (sblock);
  if (inode_size < EXT2_GOOD_OLD_INODE_SIZE || inode_size > block_size
      || (inode_size & (inode_size - 1)))
    ext2_panic ("unsupported inode size %u", inode_size);
  inodes_per_block = block_size / inode_size;

  if (external_journal_store)
    {
      if (!(compat & EXT3_FEATURE_COMPAT_HAS_JOURNAL) || sblock->s_journal_inum)
	ext2_panic ("--journal-store requires an external journal filesystem");
      char journal_super[block_size];
      error_t err = journal_read_external_super (sblock, block_size, journal_super);
      if (err)
	ext2_panic ("invalid external journal: %s", strerror (err));
    }
  else if ((compat & EXT3_FEATURE_COMPAT_HAS_JOURNAL)
	   && (!sblock->s_journal_inum || sblock->s_journal_dev))
    ext2_panic ("external journals require --journal-store=TYPE:NAME");
  if ((incompat & EXT3_FEATURE_INCOMPAT_RECOVER)
      && !(compat & EXT3_FEATURE_COMPAT_HAS_JOURNAL))
    ext2_panic ("filesystem needs recovery but lacks a journal");

  if (incompat & EXT4_FEATURE_INCOMPAT_EXTENTS)
    {
      if (incompat & EXT3_FEATURE_INCOMPAT_RECOVER
	  || le16toh (sblock->s_state) != EXT2_VALID_FS
	  || (!ext2_replay_orphans
	      && (sblock->s_last_orphan || ro_compat & EXT4_FEATURE_RO_COMPAT_ORPHAN_PRESENT)))
	ext2_panic ("extent filesystem needs recovery; check it offline with e2fsck");
      if (!(compat & EXT3_FEATURE_COMPAT_HAS_JOURNAL))
	{
	  if (!diskfs_hard_readonly)
	    ext2_warning ("mounted read-only because extents require a journal for writes");
	  diskfs_readonly = diskfs_hard_readonly = 1;
	}
    }

  if (bigalloc || (incompat & EXT4_FEATURE_INCOMPAT_INLINE_DATA))
    {
      ext2_warning ("mounted read-only because ext4 %s allocation is not supported for writes",
		    bigalloc ? "bigalloc" : "inline_data");
      diskfs_readonly = diskfs_hard_readonly = 1;
    }

  blocks = le32toh (sblock->s_blocks_count);
  blocks_per_group = le32toh (sblock->s_blocks_per_group);
  inodes_per_group = le32toh (sblock->s_inodes_per_group);
  uint32_t first_data_block = le32toh (sblock->s_first_data_block);
  uint32_t clusters_per_group = bigalloc ? le32toh (sblock->s_frags_per_group)
    : blocks_per_group;
  if (first_data_block != (!bigalloc && block_size == EXT2_MIN_BLOCK_SIZE)
      || blocks <= first_data_block
      || !clusters_per_group || clusters_per_group > block_size * 8
      || blocks_per_group != (uint64_t) clusters_per_group << (cluster_log - block_log)
      || !inodes_per_group || inodes_per_group > block_size * 8
      || (ext4_metadata_csum && (clusters_per_group % 8 || inodes_per_group % 8))
      || inodes_per_group % inodes_per_block)
    ext2_panic ("invalid block or inode group geometry");

  groups_count = 1 + (blocks - first_data_block - 1) / blocks_per_group;
  itb_per_group = inodes_per_group / inodes_per_block;
  desc_per_block = block_size / group_desc_stride;
  addr_per_block = block_size / sizeof (block_t);
  db_per_group = 1 + (groups_count - 1) / desc_per_block;
  if (groups_count > UINT32_MAX / group_desc_stride
      || db_per_group + 1 >= DISK_CACHE_BLOCKS
      || (uint64_t) group_desc_block + db_per_group > blocks
      || le32toh (sblock->s_inodes_count) < EXT2_ROOT_INO
      || le32toh (sblock->s_inodes_count) != (uint64_t) groups_count * inodes_per_group)
    ext2_panic ("invalid group descriptor or inode count");

  if ((compat & EXT4_FEATURE_COMPAT_ORPHAN_FILE)
      && (le32toh (sblock->s_orphan_file_inum) <= EXT2_ROOT_INO
	  || le32toh (sblock->s_orphan_file_inum) > le32toh (sblock->s_inodes_count)
	  || sblock->s_orphan_file_inum == sblock->s_journal_inum))
    ext2_panic ("invalid ext4 orphan-file inode number");

  if (ext4_metadata_csum)
    check_ext4_group_descriptors (blocks);

  ext2fs_clean = sblock->s_state & htole16 (EXT2_VALID_FS);
  if (! ext2fs_clean)
    {
      ext2_warning ("FILESYSTEM NOT UNMOUNTED CLEANLY; PLEASE fsck");
      if (! diskfs_readonly)
	{
	  diskfs_readonly = 1;
	  ext2_warning ("MOUNTED READ-ONLY; MUST USE `fsysopts --writable'");
	}
    }

  allocate_mod_map ();

  /* A handy source of page-aligned zeros.  */
  if (zeroblock == 0)
    {
      zeroblock = (vm_address_t) mmap (0, block_size, PROT_READ, MAP_ANON, 0, 0);
      assert_backtrace (zeroblock != (vm_address_t) MAP_FAILED);
    }
}

static struct ext2_super_block *mapped_sblock;

void
map_hypermetadata (void)
{
  mapped_sblock = (struct ext2_super_block *) boffs_ptr (SBLOCK_OFFS);

  /* Cache a convenient pointer to the block group descriptors for allocation.
     These are stored in the filesystem blocks following the superblock.  */
  group_desc_image = bptr (group_desc_block);

  global_inode_size = EXT2_INODE_SIZE (sblock);
}

error_t
diskfs_set_hypermetadata (int wait, int clean)
{
  error_t err = 0;
  int dirty;
  diskfs_transaction_t *txn = diskfs_journal_start_transaction ();

  /* SBLOCK and sblock_dirty change under global_lock: the allocators
     set the flag in the same critical section as the field, but not
     necessarily after it.  A copy made without the lock could take the
     flag and miss the field, and the writer's own copy would then find
     the flag clear.  */
  pthread_spin_lock (&global_lock);

  /* The needs_recovery flag is not handled here: see
     ext2_set_needs_recovery and ext2_clear_needs_recovery.  */
  if (clean)
    {
      /* Only set EXT2_VALID_FS if it was clean when we mounted it */
      if (ext2fs_clean && !(sblock->s_state & htole16 (EXT2_VALID_FS)))
        {
          sblock->s_state |= htole16 (EXT2_VALID_FS);
          sblock_dirty = 1;
        }
    }
  else
    {
      /* Clear EXT2_VALID_FS */
      if (sblock->s_state & htole16 (EXT2_VALID_FS))
        {
          sblock->s_state &= htole16 (~EXT2_VALID_FS);
          sblock_dirty = 1;
          wait = 1;
        }
    }
  dirty = sblock_dirty;
  pthread_spin_unlock (&global_lock);

  if (dirty)
    {
      if (diskfs_readonly)
        {
          err = EROFS; /* impossible to write */
          goto out;
        }

      /* The reservation can wait: take it before the lock.  */
      block_t blk = boffs_block (bptr_offs (mapped_sblock));
      journal_get_write_access (txn, blk);

      pthread_spin_lock (&global_lock);
      /* Before writing, set the time of write */
      sblock->s_wtime = htole32 (diskfs_mtime->seconds);
      if (ext4_metadata_csum)
	sblock->s_checksum = ext4_superblock_checksum (sblock);
      sblock_dirty = 0;
      memcpy (mapped_sblock, sblock, SBLOCK_SIZE);
      pthread_spin_unlock (&global_lock);

      disk_cache_block_ref_ptr (mapped_sblock);
      record_global_poke (mapped_sblock);
    }

  if (!ext2_journal)
    {
      sync_global (wait);
      if (wait)
	{
	  error_t err = store_sync (store);
	  /* Ignore EOPNOTSUPP (legacy drivers), but warn on real I/O errors */
	  if (err && err != EOPNOTSUPP && err != D_INVALID_OPERATION)
	    ext2_warning ("device flush failed: %s", strerror (err));
	}
    }
  else if (wait)
    diskfs_journal_set_sync (txn);

out:
  diskfs_journal_stop_transaction (txn);
  return err;
}

/* Set (SET nonzero) or clear the needs_recovery flag in SBLOCK, in the
   cached superblock, and in the superblock on disk, and flush.  Only the
   flag is changed on disk, outside the journal: the rest of SBLOCK may
   hold changes that are not committed yet, and diskfs_set_hypermetadata
   cannot write while the filesystem is going read-only.  */
static error_t
write_needs_recovery_flag (int set)
{
  uint32_t flag = htole32 (EXT3_FEATURE_INCOMPAT_RECOVER);
  uint32_t orphan_flag = htole32 (EXT4_FEATURE_RO_COMPAT_ORPHAN_PRESENT);
  struct ext2_super_block *disk_sblock = NULL;
  size_t amount = 0;
  error_t err;

  /* Under global_lock, as diskfs_set_hypermetadata copies SBLOCK over
     MAPPED_SBLOCK under it.  */
  pthread_spin_lock (&global_lock);
  if (set)
    {
      sblock->s_feature_incompat |= flag;
      /* Later writes of the superblock's block come from this image.  */
      mapped_sblock->s_feature_incompat |= flag;
    }
  else
    {
      sblock->s_feature_incompat &= ~flag;
      mapped_sblock->s_feature_incompat &= ~flag;
      sblock->s_feature_ro_compat &= ~orphan_flag;
      mapped_sblock->s_feature_ro_compat &= ~orphan_flag;
    }
  if (ext4_metadata_csum)
    {
      sblock->s_checksum = ext4_superblock_checksum (sblock);
      mapped_sblock->s_checksum = ext4_superblock_checksum (mapped_sblock);
    }
  pthread_spin_unlock (&global_lock);

  err = store_read (store, SBLOCK_OFFS >> store->log2_block_size,
		    SBLOCK_SIZE, (void **) &disk_sblock, &amount);
  if (!err && amount != SBLOCK_SIZE)
    err = EIO;
  if (!err)
    {
      if (set)
	disk_sblock->s_feature_incompat |= flag;
      else
	{
	  disk_sblock->s_feature_incompat &= ~flag;
	  disk_sblock->s_feature_ro_compat &= ~orphan_flag;
	}
      if (ext4_metadata_csum)
	disk_sblock->s_checksum = ext4_superblock_checksum (disk_sblock);
      err = store_write (store, SBLOCK_OFFS >> store->log2_block_size,
			 disk_sblock, SBLOCK_SIZE, &amount);
      if (!err && amount != SBLOCK_SIZE)
	err = EIO;
    }
  if (disk_sblock)
    munmap (disk_sblock, SBLOCK_SIZE);
  if (!err)
    err = store_sync (store);
  return err;
}

/* Set the needs_recovery flag on disk, outside the journal, and flush.
   The flag must be on disk before the journal
   commits anything, and must not wait for the journal to write the
   superblock home.  Called when the journal starts on a writable
   filesystem, or when such a filesystem becomes writable, before any
   transaction holds the superblock.  The flag stays set until the journal
   is empty on disk; see ext2_clear_needs_recovery.  */
void
ext2_set_needs_recovery (void)
{
  error_t err;

  if (sblock->s_feature_incompat & htole32 (EXT3_FEATURE_INCOMPAT_RECOVER))
    return;

  err = write_needs_recovery_flag (1);
  if (err)
    ext2_panic ("cannot persist the needs_recovery flag: %s", strerror (err));
}

/* Clear the needs_recovery flag on disk.  Called once the journal is
   stopped and empty on disk.  */
void
ext2_clear_needs_recovery (void)
{
  error_t err;

  assert_backtrace (!ext2_journal);

  if (!(sblock->s_feature_incompat & htole32 (EXT3_FEATURE_INCOMPAT_RECOVER)))
    return;

  err = write_needs_recovery_flag (0);
  if (err)
    ext2_panic ("cannot persist clearing the needs_recovery flag: %s",
		strerror (err));
}

void
diskfs_readonly_changed (int readonly)
{
  /* Like ext4 on a read-only remount: checkpoint the journal, empty the
     log and clear the needs_recovery flag, while the store is still
     writable.  diskfs_set_readonly has already synced.  */
  if (readonly && ext2_journal)
    diskfs_journal_shutdown ();

  allocate_mod_map ();

  (*(readonly ? store_set_flags : store_clear_flags)) (store, STORE_READONLY);

  mprotect (disk_cache, disk_cache_size,
	    PROT_READ | (readonly ? 0 : PROT_WRITE));

  if (!readonly && !(sblock->s_state & htole16 (EXT2_VALID_FS)))
    ext2_warning ("UNCLEANED FILESYSTEM NOW WRITABLE");

  /* diskfs_hard_readonly keeps an unsupported or unclean journal from
     being started here.  */
  if (!readonly && !ext2_journal
      && EXT2_HAS_COMPAT_FEATURE (sblock, EXT3_FEATURE_COMPAT_HAS_JOURNAL))
    ext2_start_journal ();

  /* A filesystem mounted read-only, as the root is, gets here before
     anything frees its orphans: the mount leaves them alone.  */
  if (!readonly)
    ext2_recover_orphan_list ();
}
