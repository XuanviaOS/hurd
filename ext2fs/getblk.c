/* File block to disk block mapping routines

   Copyright (C) 1995,96,99,2000,2004 Free Software Foundation, Inc.

   Converted to work under the hurd by Miles Bader <miles@gnu.org>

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

/*
 *  linux/fs/ext2/inode.c
 *
 * Copyright (C) 1992, 1993, 1994, 1995
 * Remy Card (card@masi.ibp.fr)
 * Laboratoire MASI - Institut Blaise Pascal
 * Universite Pierre et Marie Curie (Paris VI)
 *
 *  from
 *
 *  linux/fs/minix/inode.c
 *
 *  Copyright (C) 1991, 1992  Linus Torvalds
 *
 *  Goal-directed block allocation by Stephen Tweedie (sct@dcs.ed.ac.uk), 1993
 */

#include <inttypes.h>
#include <string.h>
#include <sys/mman.h>
#include "ext2fs.h"

/* Drop NODE's preallocation window.  Only memory holds it, so this just
   makes its blocks available to other nodes.  The caller holds NODE's
   alloc_lock, or has the only reference to NODE.  */
void
ext2_discard_prealloc (struct node *node)
{
#ifdef EXT2_PREALLOCATE
  struct ext2_inode_info *info = &diskfs_node_disknode (node)->info;

  if (info->i_prealloc_count)
    {
      ext2_debug ("discarding %d prealloced blocks for inode %d",
		  info->i_prealloc_count, node->cache_id);
      ext2_unreserve_blocks (info->i_prealloc_block, info->i_prealloc_count);
      info->i_prealloc_count = 0;
    }
#endif
}

/* Allocate a new block for the file NODE, as close to block GOAL as
   possible, and return it, or 0 if none could be had.  If ZERO is true, then
   zero the block (and add it to NODE's list of modified indirect blocks).  */
static block_t
ext2_alloc_block (struct node *node, block_t goal, int zero)
{
#ifdef EXT2FS_DEBUG
  static unsigned long alloc_hits = 0, alloc_attempts = 0;
#endif
  block_t result;
  diskfs_transaction_t *txn = journal_thread_transaction ();

#ifdef EXT2_PREALLOCATE
  struct ext2_inode_info *info = &diskfs_node_disknode (node)->info;
  int sequential = (goal == info->i_prealloc_block
		    || goal + 1 == info->i_prealloc_block);
  block_t base =
    S_ISREG (node->dn_stat.st_mode)
    ? (sblock->s_prealloc_blocks ?: EXT2_DEFAULT_PREALLOC_BLOCKS)
    : (S_ISDIR (node->dn_stat.st_mode)
       && EXT2_HAS_COMPAT_FEATURE(sblock,
				  EXT2_FEATURE_COMPAT_DIR_PREALLOC))
    ? sblock->s_prealloc_dir_blocks
    : 0;

  if (info->i_prealloc_count && sequential)
    {
      goal = info->i_prealloc_block;
      ext2_debug ("preallocation hit (%lu/%lu) => %u",
		  ++alloc_hits, ++alloc_attempts, goal);
    }
  else
    {
      ext2_debug ("preallocation miss (%lu/%lu)",
		  alloc_hits, ++alloc_attempts);
      ext2_discard_prealloc (node);
      /* A regular file that used up its window and goes on writing
	 sequentially gets a window twice as big, so that a file written
	 alongside others is interleaved with them in ever larger runs.
	 Anything else starts again from the base size.  */
      if (S_ISREG (node->dn_stat.st_mode) && sequential
	  && info->i_prealloc_size)
	info->i_prealloc_size = (info->i_prealloc_size * 2
				 < EXT2_MAX_PREALLOC_BLOCKS
				 ? info->i_prealloc_size * 2
				 : EXT2_MAX_PREALLOC_BLOCKS);
      else
	info->i_prealloc_size = base;
    }
  result = ext2_new_block (goal, info->i_prealloc_size,
			   &info->i_prealloc_count, &info->i_prealloc_block);

  /* Trap trying to allocate superblock, block group descriptor table, or beyond the end */
  assert_backtrace (result == 0 ||
		    (result >= group_desc_block_end
		     && result < store->size >> log2_block_size));
#else
  result = ext2_new_block (goal, 0, 0, 0);
#endif

  if (result && zero)
    {
      char *bh = disk_cache_block_ref (result);
      journal_get_write_access (txn, result);
      memset (bh, 0, block_size);
      /* record_indir_poke handles journal_mark_dirty internally. */
      record_indir_poke (node, bh);
    }

  return result;
}

static error_t
inode_getblk (struct node *node, int nr, int create, int zero,
	      block_t new_block, block_t *result)
{
  int i;
  block_t goal = 0;
  int sync_pass = 0;
#ifdef EXT2FS_DEBUG
  block_t hint;
#endif

  assert_backtrace (0 <= nr && nr < EXT2_N_BLOCKS);

  *result = diskfs_node_disknode (node)->info.i_data[nr];
  if (*result)
    {
      /* Trap trying to access superblock, block group descriptor table, or beyond the end */
      assert_backtrace (*result >= group_desc_block_end
		     && *result < store->size >> log2_block_size);
      return 0;
    }

  if (!create)
    return EINVAL;

  if (diskfs_node_disknode (node)->info.i_next_alloc_block == new_block)
    goal = diskfs_node_disknode (node)->info.i_next_alloc_goal;

#ifdef EXT2FS_DEBUG
  hint = goal;
#endif

  if (!goal)
    {
      for (i = nr - 1; i >= 0; i--)
	{
	  if (diskfs_node_disknode (node)->info.i_data[i])
	    {
	      goal = diskfs_node_disknode (node)->info.i_data[i];
	      break;
	    }
	}
      if (!goal)
	goal =
	  (diskfs_node_disknode (node)->info.i_block_group
           * EXT2_BLOCKS_PER_GROUP (sblock))
	  + le32toh (sblock->s_first_data_block);
    }

  *result = ext2_alloc_block (node, goal, zero);

  ext2_debug ("%screate, hint = %u, goal = %u => %u",
	      create ? "" : "no", hint, goal, *result);

  if (!*result)
    return ENOSPC;

  diskfs_node_disknode (node)->info.i_data[nr] = *result;

  diskfs_node_disknode (node)->info.i_next_alloc_block = new_block;
  diskfs_node_disknode (node)->info.i_next_alloc_goal = *result;
  node->dn_set_ctime = node->dn_set_mtime = 1;
  node->dn_stat.st_blocks += 1 << log2_stat_blocks_per_fs_block;
  node->dn_stat_dirty = 1;

  sync_pass = (diskfs_synchronous ||
    diskfs_node_disknode (node)->info.i_osync);
  diskfs_node_update (node, sync_pass);

  return 0;
}

static error_t
block_getblk (struct node *node, block_t block, int nr, int create, int zero,
	      block_t new_block, block_t *result)
{
  int i;
  block_t goal = 0;
  block_t *bh = (block_t *)disk_cache_block_ref (block);
  diskfs_transaction_t *txn;

  *result = bh[nr];
  if (*result)
    {
      disk_cache_block_deref (bh);
      return 0;
    }

  if (!create)
    {
      disk_cache_block_deref (bh);
      return EINVAL;
    }
  txn = journal_thread_transaction ();

  if (diskfs_node_disknode (node)->info.i_next_alloc_block == new_block)
    goal = diskfs_node_disknode (node)->info.i_next_alloc_goal;
  if (!goal)
    {
      for (i = nr - 1; i >= 0; i--)
	{
	  if (bh[i])
	    {
	      goal = bh[i];
	      break;
	    }
	}
      if (!goal)
	goal = block;
    }

  *result = ext2_alloc_block (node, goal, zero);
  if (!*result)
    {
      disk_cache_block_deref (bh);
      return ENOSPC;
    }

  journal_get_write_access (txn, block);
  bh[nr] = *result;

  if ((diskfs_synchronous || diskfs_node_disknode (node)->info.i_osync)
      && !ext2_journal)
    {
      /* calls journal_mark_dirty internally */
      sync_global_ptr (bh, 1);
      /* We just wrote a new indirect block pointer.
         If this doesn't hit the platter, the file is corrupt. */
      error_t err = store_sync (store);
      if (err && err != EOPNOTSUPP)
	ext2_warning ("indirect block flush failed: %s", strerror (err));
    }
  else
    {
      /* record_indir_poke handles journal_mark_dirty internally */
      record_indir_poke (node, bh);
      /* With a journal, the commit puts the pointer on disk.  */
      if (diskfs_synchronous || diskfs_node_disknode (node)->info.i_osync)
	diskfs_journal_set_sync (txn);
    }

  diskfs_node_disknode (node)->info.i_next_alloc_block = new_block;
  diskfs_node_disknode (node)->info.i_next_alloc_goal = *result;
  node->dn_set_ctime = node->dn_set_mtime = 1;
  node->dn_stat.st_blocks += 1 << log2_stat_blocks_per_fs_block;
  node->dn_stat_dirty = 1;

  return 0;
}

struct ext4_extent_header
{
  uint16_t magic, entries, capacity, depth;
  uint32_t generation;
};

struct ext4_extent_index
{
  uint32_t logical, child_low;
  uint16_t child_high, unused;
};

struct ext4_extent_leaf
{
  uint32_t logical;
  uint16_t length, physical_high;
  uint32_t physical_low;
};

static int
file_blocks_valid (uint64_t start, unsigned int length)
{
  return start >= group_desc_block_end
         && start + length <= le32toh (sblock->s_blocks_count);
}

static error_t
extent_leaf_lookup (const char *entries, unsigned int count, block_t logical,
		    uint64_t lower, uint64_t upper, block_t *disk_block)
{
  error_t err = EINVAL;

  for (unsigned int entry = 0; entry < count; entry++)
    {
      struct ext4_extent_leaf extent;
      memcpy (&extent, entries + entry * sizeof (extent), sizeof (extent));
      uint64_t start = le32toh (extent.logical);
      unsigned int length = le16toh (extent.length);
      int unwritten = length > 32768;
      if (unwritten)
	length -= 32768;
      uint64_t physical = ((uint64_t) le16toh (extent.physical_high) << 32)
			  | le32toh (extent.physical_low);
      if (!length || start < lower || start + length > upper
	  || !file_blocks_valid (physical, length))
	return EIO;
      lower = start + length;
      if (!unwritten && logical >= start && logical < lower)
	{
	  *disk_block = physical + logical - start;
	  err = 0;
	}
    }
  return err;
}

static error_t
extent_lookup (struct node *node, block_t logical, block_t *disk_block)
{
  const struct ext2_inode_info *info = &diskfs_node_disknode (node)->info;
  const void *tree = info->i_data;
  size_t size = sizeof (info->i_data);
  size_t mapped_size = 0;
  struct ext4_extent_header header;
  uint64_t lower = 0, upper = UINT64_C (1) << 32;
  error_t err = EIO;

  memcpy (&header, tree, sizeof (header));
  int depth = le16toh (header.depth);
  if (depth > 5)
    return EIO;

  for (;;)
    {
      memcpy (&header, tree, sizeof (header));
      unsigned int count = le16toh (header.entries);
      unsigned int capacity = le16toh (header.capacity);
      if (le16toh (header.magic) != 0xf30a
	  || le16toh (header.depth) != depth || count > capacity
	  || capacity > (size - sizeof (header)) / sizeof (struct ext4_extent_leaf))
	break;

      if (ext4_metadata_csum && mapped_size)
	{
	  size_t tail = sizeof (header) + capacity * sizeof (struct ext4_extent_leaf);
	  if (size - tail < sizeof (uint32_t)
	      || ext4_crc32c (info->i_checksum_seed, tree, tail)
		 != ext4_get_le32 (tree + tail))
	    {
	      ext2_warning ("ext4 extent block checksum mismatch at inode %" PRIu64,
			    node->cache_id);
	      break;
	    }
	}

      const char *entries = (const char *) tree + sizeof (header);
      if (depth == 0)
	{
	  err = extent_leaf_lookup (entries, count, logical, lower, upper,
				    disk_block);
	  break;
	}

      uint64_t child = 0, child_lower = lower, child_upper = upper;
      for (unsigned int entry = 0; entry < count; entry++)
	{
	  struct ext4_extent_index index;
	  memcpy (&index, entries + entry * sizeof (index), sizeof (index));
	  uint64_t start = le32toh (index.logical);
	  if (start < lower || start >= upper)
	    goto out;
	  lower = start + 1;
	  if (logical < start)
	    {
	      if (child_upper == upper)
		child_upper = start;
	      continue;
	    }
	  child = ((uint64_t) le16toh (index.child_high) << 32)
		  | le32toh (index.child_low);
	  if (!file_blocks_valid (child, 1))
	    goto out;
	  child_lower = start;
	}
      if (!child)
	{
	  err = count ? EINVAL : EIO;
	  break;
	}

      if (mapped_size)
	munmap ((void *) tree, mapped_size);
      void *mapped = NULL;
      mapped_size = 0;
      err = store_read (store, (store_offset_t) child << log2_dev_blocks_per_fs_block,
			block_size, &mapped, &mapped_size);
      tree = mapped;
      if (err)
	{
	  if (err == EINVAL)
	    err = EIO;
	  break;
	}
      err = EIO;
      size = mapped_size;
      if (size != block_size)
	break;
      depth--;
      lower = child_lower;
      upper = child_upper;
    }

out:
  if (mapped_size)
    munmap ((void *) tree, mapped_size);
  return err;
}

static error_t
ext4_indirect_lookup (const struct ext2_inode_info *info, block_t logical,
		     block_t *disk_block)
{
  uint64_t index = logical;
  uint64_t span = 1;
  unsigned int slot;

  if (index < EXT2_NDIR_BLOCKS)
    slot = index;
  else
    {
      index -= EXT2_NDIR_BLOCKS;
      for (slot = EXT2_IND_BLOCK; slot <= EXT2_TIND_BLOCK; slot++)
	{
	  span *= addr_per_block;
	  if (index < span)
	    break;
	  index -= span;
	}
      if (slot > EXT2_TIND_BLOCK)
	return EIO;
    }

  block_t physical = le32toh (info->i_data[slot]);
  for (;;)
    {
      if (!physical)
	return EINVAL;
      if (!file_blocks_valid (physical, 1))
	return EIO;
      if (span == 1)
	{
	  *disk_block = physical;
	  return 0;
	}

      void *data = NULL;
      size_t size = 0;
      error_t err = store_read (store,
				(store_offset_t) physical << log2_dev_blocks_per_fs_block,
				block_size, &data, &size);
      span /= addr_per_block;
      if (!err && size == block_size)
	physical = ext4_get_le32 (data + (index / span) * sizeof (uint32_t));
      else if (!err || err == EINVAL)
	err = EIO;
      if (size)
	munmap (data, size);
      if (err)
	return err;
      index %= span;
    }
}

/* Returns in DISK_BLOCK the disk block corresponding to BLOCK in NODE.
   If there is no such block yet, but CREATE is true, then it is created,
   otherwise EINVAL is returned.  */
error_t
ext2_getblk (struct node *node, block_t block, int create, block_t *disk_block)
{
  error_t err;
  block_t indir, b;
  unsigned long addr_per_block = EXT2_ADDR_PER_BLOCK (sblock);
  const struct ext2_inode_info *info = &diskfs_node_disknode (node)->info;

  if (info->i_flags & EXT4_EXTENTS_FL)
    {
      if (!EXT2_HAS_INCOMPAT_FEATURE (sblock, EXT4_FEATURE_INCOMPAT_EXTENTS))
	return EIO;
      if (create)
	return EROFS;
      return extent_lookup (node, block, disk_block);
    }

  if (ext4_metadata_csum)
    {
      if (create)
	return EROFS;
      return ext4_indirect_lookup (info, block, disk_block);
    }

  if (block > EXT2_NDIR_BLOCKS + addr_per_block +
      addr_per_block * addr_per_block +
      addr_per_block * addr_per_block * addr_per_block)
    {
      ext2_warning ("block > big: %u", block);
      return EIO;
    }
  /*
     * If this is a sequential block allocation, set the next_alloc_block
     * to this block now so that all the indblock and data block
     * allocations use the same goal zone
   */

  ext2_debug ("block = %u, next = %u, goal = %u", block,
	      diskfs_node_disknode (node)->info.i_next_alloc_block,
	      diskfs_node_disknode (node)->info.i_next_alloc_goal);

  if (block == diskfs_node_disknode (node)->info.i_next_alloc_block + 1)
    {
      diskfs_node_disknode (node)->info.i_next_alloc_block++;
      diskfs_node_disknode (node)->info.i_next_alloc_goal++;
    }

  b = block;

  if (block < EXT2_NDIR_BLOCKS)
    return inode_getblk (node, block, create, 0, b, disk_block);

  block -= EXT2_NDIR_BLOCKS;
  if (block < addr_per_block)
    {
      err = inode_getblk (node, EXT2_IND_BLOCK, create, 1, b, &indir);
      if (!err)
	err = block_getblk (node, indir, block, create, 0, b, disk_block);
      return err;
    }

  block -= addr_per_block;
  if (block < addr_per_block * addr_per_block)
    {
      err = inode_getblk (node, EXT2_DIND_BLOCK, create, 1, b, &indir);
      if (!err)
	err = block_getblk (node, indir, block / addr_per_block, create, 1,
			    b, &indir);
      if (!err)
	err = block_getblk (node, indir, block & (addr_per_block - 1),
			    create, 0, b, disk_block);
      return err;
    }

  block -= addr_per_block * addr_per_block;
  err = inode_getblk (node, EXT2_TIND_BLOCK, create, 1, b, &indir);
  if (!err)
    err = block_getblk (node, indir, block / (addr_per_block * addr_per_block),
			create, 1, b, &indir);
  if (!err)
    err =
      block_getblk (node, indir,
		    (block / addr_per_block) & (addr_per_block - 1),
		    create, 1, b, &indir);
  if (!err)
    err = block_getblk (node, indir, block & (addr_per_block - 1), create, 0,
			b, disk_block);

  return err;
}
