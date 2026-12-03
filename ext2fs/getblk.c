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

static int
file_blocks_valid (uint64_t start, unsigned int length)
{
  return start >= group_desc_block_end
         && start + length <= le32toh (sblock->s_blocks_count);
}

static error_t
zero_data_block (block_t block)
{
  size_t written = 0;
  error_t err = store_write (store, (store_offset_t) block << log2_dev_blocks_per_fs_block,
			     (const void *) zeroblock, block_size, &written);
  return err ? err : written == block_size ? 0 : EIO;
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

  *result = le32toh (diskfs_node_disknode (node)->info.i_data[nr]);
  if (*result)
    return file_blocks_valid (*result, 1) ? 0 : EIO;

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
	      goal = le32toh (diskfs_node_disknode (node)->info.i_data[i]);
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

  if (!zero && journal_thread_transaction ())
    {
      error_t err = zero_data_block (*result);
      if (err)
	{
	  ext2_free_blocks (*result, 1);
	  *result = 0;
	  return err;
	}
    }

  diskfs_node_disknode (node)->info.i_data[nr] = htole32 (*result);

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

  *result = le32toh (bh[nr]);
  if (*result)
    {
      disk_cache_block_deref (bh);
      return file_blocks_valid (*result, 1) ? 0 : EIO;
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
	      goal = le32toh (bh[i]);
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

  error_t err = !zero && txn ? zero_data_block (*result) : 0;
  if (!err)
    err = journal_get_write_access (txn, block);
  if (err)
    {
      disk_cache_block_deref (bh);
      ext2_free_blocks (*result, 1);
      *result = 0;
      return err;
    }

  bh[nr] = htole32 (*result);

  if ((diskfs_synchronous || diskfs_node_disknode (node)->info.i_osync)
      && !ext2_journal)
    {
      /* calls journal_mark_dirty internally */
      sync_global_ptr (bh, 1);
      /* We just wrote a new indirect block pointer.
         If this doesn't hit the platter, the file is corrupt. */
      err = store_sync (store);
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

union extent_entry
{
  struct ext4_extent_leaf leaf;
  struct ext4_extent_index index;
};

_Static_assert (sizeof (union extent_entry) == 12, "ext4 extent entry size");
_Static_assert (sizeof (struct ext4_extent_header) == 12, "ext4 extent header size");

static unsigned int
extent_capacity (size_t size, int external)
{
  size_t tail = external ? sizeof (uint32_t) : 0;
  return (size - sizeof (struct ext4_extent_header) - tail)
    / sizeof (union extent_entry);
}

static unsigned int
extent_length (const struct ext4_extent_leaf *extent)
{
  unsigned int length = le16toh (extent->length);
  return length > 32768 ? length - 32768 : length;
}

static uint64_t
extent_physical (const struct ext4_extent_leaf *extent)
{
  return ((uint64_t) le16toh (extent->physical_high) << 32)
    | le32toh (extent->physical_low);
}

static uint64_t
extent_child (const struct ext4_extent_index *index)
{
  return ((uint64_t) le16toh (index->child_high) << 32)
    | le32toh (index->child_low);
}

static void
extent_header_init (struct ext4_extent_header *header, unsigned int depth,
		    unsigned int capacity, unsigned int count)
{
  *header = (struct ext4_extent_header) {
    .magic = htole16 (EXT4_EXTENT_MAGIC), .depth = htole16 (depth),
    .capacity = htole16 (capacity), .entries = htole16 (count),
  };
}

void
ext4_init_extent_root (struct ext2_inode_info *info)
{
  struct ext4_extent_header header;
  extent_header_init (&header, 0, extent_capacity (sizeof (info->i_data), 0), 0);
  memset (info->i_data, 0, sizeof (info->i_data));
  memcpy (info->i_data, &header, sizeof (header));
  info->i_flags |= EXT4_EXTENTS_FL;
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
      unsigned int length = extent_length (&extent);
      int unwritten = le16toh (extent.length) > 32768;
      uint64_t physical = extent_physical (&extent);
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
  void *cache = NULL;
  struct ext4_extent_header header;
  uint64_t lower = 0, upper = UINT64_C (1) << 32;
  error_t err = EIO;

  memcpy (&header, tree, sizeof (header));
  int depth = le16toh (header.depth);
  if (depth > EXT4_EXTENT_MAX_DEPTH)
    return EIO;

  for (;;)
    {
      memcpy (&header, tree, sizeof (header));
      unsigned int count = le16toh (header.entries);
      unsigned int capacity = le16toh (header.capacity);
      if (le16toh (header.magic) != EXT4_EXTENT_MAGIC
	  || le16toh (header.depth) != depth || !capacity || count > capacity
	  || capacity > extent_capacity (size, (cache || mapped_size) && ext4_metadata_csum))
	break;

      if (ext4_metadata_csum && (cache || mapped_size))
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
	  child = extent_child (&index);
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
      mapped_size = 0;

      if (cache)
	disk_cache_block_deref (cache);
      if (!diskfs_readonly)
	{
	  cache = disk_cache_block_ref (child);
	  tree = cache;
	  size = block_size;
	}
      else
	{
	  void *mapped = NULL;
	  err = store_read (store, (store_offset_t) child << log2_dev_blocks_per_fs_block,
			    block_size, &mapped, &mapped_size);
	  tree = mapped;
	  if (err)
	    {
	      if (err == EINVAL)
		err = EIO;
	      break;
	    }
	  size = mapped_size;
	}
      err = EIO;
      if (size != block_size)
	break;
      depth--;
      lower = child_lower;
      upper = child_upper;
    }

out:
  if (cache)
    disk_cache_block_deref (cache);
  if (mapped_size)
    munmap ((void *) tree, mapped_size);
  return err;
}

struct extent_edit
{
  block_t block;
  void *cache;
  struct ext4_extent_header header;
  union extent_entry *entries;
  unsigned int slot;
};

static error_t
extent_edit_load (struct extent_edit *edit, const void *source, size_t size,
		  unsigned int depth, uint32_t seed, uint64_t lower,
		  uint64_t upper)
{
  memcpy (&edit->header, source, sizeof (edit->header));
  unsigned int capacity = le16toh (edit->header.capacity);
  unsigned int count = le16toh (edit->header.entries);
  int checksummed = edit->block && ext4_metadata_csum;
  if (le16toh (edit->header.magic) != EXT4_EXTENT_MAGIC
      || le16toh (edit->header.depth) != depth || !capacity || count > capacity
      || capacity > extent_capacity (size, checksummed)
      || (!count && (depth || edit->block)))
    return EIO;

  if (checksummed)
    {
      size_t tail = sizeof (edit->header) + capacity * sizeof (*edit->entries);
      if (ext4_crc32c (seed, source, tail)
	  != ext4_get_le32 ((const char *) source + tail))
	return EIO;
    }

  edit->entries = malloc ((capacity + 2) * sizeof (*edit->entries));
  if (!edit->entries)
    return ENOMEM;
  memcpy (edit->entries, (const char *) source + sizeof (edit->header),
	  count * sizeof (*edit->entries));

  for (unsigned int entry = 0; entry < count; entry++)
    {
      const union extent_entry *current = &edit->entries[entry];
      uint64_t start = le32toh (depth ? current->index.logical : current->leaf.logical);
      if (start < lower || start >= upper)
	return EIO;
      if (depth)
	{
	  if (!file_blocks_valid (extent_child (&current->index), 1))
	    return EIO;
	  lower = start + 1;
	}
      else
	{
	  unsigned int length = extent_length (&current->leaf);
	  if (!length || start + length > upper
	      || !file_blocks_valid (extent_physical (&current->leaf), length))
	    return EIO;
	  lower = start + length;
	}
    }
  return 0;
}

static error_t
extent_edit_new (struct extent_edit *edit, const struct extent_edit *source,
		 unsigned int first, unsigned int count, block_t goal)
{
  unsigned int capacity = extent_capacity (block_size, 1);
  edit->entries = malloc (count * sizeof (*edit->entries));
  if (!edit->entries)
    return ENOMEM;
  edit->block = ext2_new_block (goal, 0, NULL, NULL);
  if (!edit->block)
    return ENOSPC;
  edit->cache = disk_cache_block_ref (edit->block);
  extent_header_init (&edit->header, le16toh (source->header.depth), capacity, count);
  memcpy (edit->entries, source->entries + first, count * sizeof (*edit->entries));
  return 0;
}

static void
extent_edit_write (struct node *node, struct extent_edit *edit)
{
  struct ext2_inode_info *info = &diskfs_node_disknode (node)->info;
  char *target = edit->block ? edit->cache : (void *) info->i_data;
  memset (target, 0, edit->block ? block_size : sizeof (info->i_data));
  memcpy (target, &edit->header, sizeof (edit->header));
  memcpy (target + sizeof (edit->header), edit->entries,
	  le16toh (edit->header.entries) * sizeof (*edit->entries));
  if (edit->block)
    {
      if (ext4_metadata_csum)
	{
	  size_t tail = sizeof (edit->header)
	    + le16toh (edit->header.capacity) * sizeof (*edit->entries);
	  uint32_t crc = htole32 (ext4_crc32c (info->i_checksum_seed, target, tail));
	  memcpy (target + tail, &crc, sizeof (crc));
	}
      record_indir_poke (node, target);
      edit->cache = NULL;
    }
}

static unsigned int
extent_edit_leaf (struct extent_edit *edit, block_t logical, block_t physical,
		  int convert)
{
  unsigned int count = le16toh (edit->header.entries);
  unsigned int slot = edit->slot;
  union extent_entry *entries = edit->entries;
  union extent_entry replacements[3];
  unsigned int used = 0;
  struct ext4_extent_leaf block = {
    .logical = htole32 (logical), .length = htole16 (1),
    .physical_low = htole32 (physical),
  };

  if (convert)
    {
      const struct ext4_extent_leaf *previous = &entries[slot].leaf;
      unsigned int prefix = logical - le32toh (previous->logical);
      unsigned int suffix = extent_length (previous) - prefix - 1;
      if (prefix)
	{
	  replacements[used].leaf = *previous;
	  replacements[used++].leaf.length = htole16 (32768 + prefix);
	}
      replacements[used++].leaf = block;
      if (suffix)
	{
	  replacements[used].leaf = block;
	  replacements[used].leaf.logical = htole32 (logical + 1);
	  replacements[used].leaf.physical_low = htole32 (physical + 1);
	  replacements[used++].leaf.length = htole16 (32768 + suffix);
	}
    }
  else
    {
      if (slot)
	{
	  struct ext4_extent_leaf *previous = &entries[slot - 1].leaf;
	  unsigned int length = le16toh (previous->length);
	  if (length < 32768 && (uint64_t) le32toh (previous->logical) + length == logical
	      && extent_physical (previous) + length == physical)
	    {
	      previous->length = htole16 (length + 1);
	      return count;
	    }
	}
      replacements[used++].leaf = block;
    }

  memmove (entries + slot + used, entries + slot + convert,
	   (count - slot - convert) * sizeof (*entries));
  memcpy (entries + slot, replacements, used * sizeof (*entries));
  return count + used - convert;
}

static struct ext4_extent_index
extent_edit_index (const struct extent_edit *edit)
{
  return (struct ext4_extent_index) {
    .logical = le16toh (edit->header.depth) ? edit->entries[0].index.logical
      : edit->entries[0].leaf.logical,
    .child_low = htole32 (edit->block),
  };
}

static error_t
extent_create (struct node *node, block_t logical, block_t *disk_block)
{
  struct ext2_inode_info *info = &diskfs_node_disknode (node)->info;
  const void *source = info->i_data;
  size_t size = sizeof (info->i_data);
  struct extent_edit path[EXT4_EXTENT_MAX_DEPTH + 1] = {};
  struct extent_edit allocated[EXT4_EXTENT_MAX_DEPTH + 1] = {};
  uint64_t lower = 0, upper = UINT64_C (1) << 32;
  struct ext4_extent_header root;
  unsigned int depth, new_nodes = 0;
  block_t physical = 0, new_data = 0;
  diskfs_transaction_t *txn = journal_thread_transaction ();
  error_t err;

  memcpy (&root, source, sizeof (root));
  depth = le16toh (root.depth);
  if (depth > EXT4_EXTENT_MAX_DEPTH)
    return EIO;

  for (unsigned int level = depth; ; level--)
    {
      struct extent_edit *edit = &path[level];
      err = extent_edit_load (edit, source, size, level, info->i_checksum_seed,
			      lower, upper);
      if (err)
	goto out;
      if (!level)
	break;

      unsigned int count = le16toh (edit->header.entries);
      while (edit->slot + 1 < count
	     && le32toh (edit->entries[edit->slot + 1].index.logical) <= logical)
	edit->slot++;
      lower = le32toh (edit->entries[edit->slot].index.logical);
      if (edit->slot + 1 < count)
	upper = le32toh (edit->entries[edit->slot + 1].index.logical);
      struct extent_edit *child = &path[level - 1];
      child->block = extent_child (&edit->entries[edit->slot].index);
      child->cache = disk_cache_block_ref (child->block);
      source = child->cache;
      size = block_size;
    }

  struct extent_edit *leaf = &path[0];
  unsigned int count = le16toh (leaf->header.entries);
  int convert = 0;
  block_t goal = info->i_block_group * EXT2_BLOCKS_PER_GROUP (sblock)
    + le32toh (sblock->s_first_data_block);
  for (; leaf->slot < count; leaf->slot++)
    {
      const struct ext4_extent_leaf *extent = &leaf->entries[leaf->slot].leaf;
      block_t start = le32toh (extent->logical);
      unsigned int length = extent_length (extent);
      if (logical < start)
	break;
      if (logical - start < length)
	{
	  physical = extent_physical (extent) + (logical - start);
	  if (le16toh (extent->length) <= 32768)
	    {
	      *disk_block = physical;
	      goto out;
	    }
	  convert = 1;
	  break;
	}
      goal = extent_physical (extent) + length;
    }

  if (!convert)
    {
      physical = new_data = ext2_new_block (goal, 0, NULL, NULL);
      if (!physical)
	{
	  err = ENOSPC;
	  goto out;
	}
    }
  count = extent_edit_leaf (leaf, logical, physical, convert);

  for (unsigned int level = 0; level <= depth; level++)
    {
      struct extent_edit *edit = &path[level];
      unsigned int capacity = le16toh (edit->header.capacity);
      struct extent_edit *sibling = NULL;
      if (count > capacity)
	{
	  if (level == depth && depth == EXT4_EXTENT_MAX_DEPTH)
	    {
	      err = EFBIG;
	      goto out;
	    }
	  unsigned int split = level == depth ? 0 : count / 2;
	  sibling = &allocated[new_nodes++];
	  err = extent_edit_new (sibling, edit, split, count - split, physical);
	  if (err)
	    goto out;
	  count = split;
	}

      edit->header.entries = htole16 (count);
      if (level == depth)
	{
	  if (sibling)
	    {
	      extent_header_init (&edit->header, depth + 1, capacity, 1);
	      edit->entries[0].index = extent_edit_index (sibling);
	    }
	  break;
	}

      struct extent_edit *parent = &path[level + 1];
      parent->entries[parent->slot].index = extent_edit_index (edit);
      count = le16toh (parent->header.entries);
      if (sibling)
	{
	  unsigned int insert = parent->slot + 1;
	  memmove (parent->entries + insert + 1, parent->entries + insert,
		   (count - insert) * sizeof (*parent->entries));
	  parent->entries[insert].index = extent_edit_index (sibling);
	  count++;
	}
    }

  err = journal_get_write_access (txn, dino_block (node->cache_id));
  if (err)
    goto out;
  for (unsigned int level = 0; level < depth; level++)
    if ((err = journal_get_write_access (txn, path[level].block)))
      goto out;
  for (unsigned int index = 0; index < new_nodes; index++)
    if ((err = journal_get_write_access (txn, allocated[index].block)))
      goto out;

  err = zero_data_block (physical);
  if (err)
    goto out;

  for (unsigned int index = 0; index < new_nodes; index++)
    extent_edit_write (node, &allocated[index]);
  for (unsigned int level = 0; level <= depth; level++)
    extent_edit_write (node, &path[level]);
  node->dn_stat.st_blocks += (new_nodes + !!new_data) << log2_stat_blocks_per_fs_block;
  node->dn_set_ctime = node->dn_set_mtime = node->dn_stat_dirty = 1;
  diskfs_node_update (node, diskfs_synchronous || info->i_osync);
  *disk_block = physical;

out:
  for (unsigned int level = 0; level <= depth; level++)
    {
      if (path[level].cache)
	disk_cache_block_deref (path[level].cache);
      free (path[level].entries);
    }
  for (unsigned int index = 0; index < new_nodes; index++)
    {
      if (allocated[index].cache)
	disk_cache_block_deref (allocated[index].cache);
      if (err && allocated[index].block)
	ext2_free_blocks (allocated[index].block, 1);
      free (allocated[index].entries);
    }
  if (err && new_data)
    ext2_free_blocks (new_data, 1);
  return err;
}

struct extent_free_run
{
  block_t block;
  unsigned int length;
  int metadata;
};

struct extent_trim
{
  struct extent_edit edits[EXT4_EXTENT_MAX_DEPTH + 1];
  struct extent_free_run *runs;
  size_t used, capacity;
  uint64_t blocks;
};

static error_t
extent_trim_add (struct extent_trim *trim, block_t block, unsigned int length,
		 int metadata)
{
  if (trim->used == trim->capacity)
    {
      size_t capacity = trim->capacity ? 2 * trim->capacity : 32;
      if (capacity < trim->capacity)
	return ENOMEM;
      void *runs = reallocarray (trim->runs, capacity, sizeof (*trim->runs));
      if (!runs)
	return ENOMEM;
      trim->runs = runs;
      trim->capacity = capacity;
    }
  trim->runs[trim->used++] = (struct extent_free_run) { block, length, metadata };
  trim->blocks += length;
  return 0;
}

static error_t
extent_trim_node (struct extent_trim *trim, const void *root, block_t block,
		  unsigned int depth, uint32_t seed, uint64_t lower,
		  uint64_t upper, uint64_t end, int *empty)
{
  struct extent_edit edit = { .block = block };
  error_t err;
  if (block)
    edit.cache = disk_cache_block_ref (block);
  err = extent_edit_load (&edit, block ? edit.cache : root,
			  block ? block_size : EXT2_N_BLOCKS * sizeof (block_t),
			  depth, seed, lower, upper);
  if (err)
    goto out;

  unsigned int count = le16toh (edit.header.entries);
  int shortened = 0;
  while (count)
    {
      union extent_entry *entry = &edit.entries[count - 1];
      if (depth)
	{
	  uint64_t start = le32toh (entry->index.logical);
	  if (end >= upper)
	    break;
	  err = extent_trim_node (trim, NULL, extent_child (&entry->index),
				  depth - 1, seed, start, upper, end, empty);
	  if (err || !*empty)
	    break;
	  upper = start;
	}
      else
	{
	  uint64_t start = le32toh (entry->leaf.logical);
	  unsigned int length = extent_length (&entry->leaf);
	  if (end >= start + length)
	    break;
	  unsigned int keep = end > start ? end - start : 0;
	  err = extent_trim_add (trim, extent_physical (&entry->leaf) + keep,
				 length - keep, 0);
	  if (err)
	    break;
	  if (keep)
	    {
	      int unwritten = le16toh (entry->leaf.length) > 32768;
	      entry->leaf.length = htole16 (keep + (unwritten ? 32768 : 0));
	      shortened = 1;
	      break;
	    }
	}
      count--;
      shortened = 1;
    }
  if (err)
    goto out;

  *empty = !count;
  if (block && !count)
    err = extent_trim_add (trim, block, 1, 1);
  else if (shortened)
    {
      if (count)
	edit.header.entries = htole16 (count);
      else
	extent_header_init (&edit.header, 0, le16toh (edit.header.capacity), 0);
      assert_backtrace (!trim->edits[depth].entries);
      trim->edits[depth] = edit;
      return 0;
    }

out:
  if (edit.cache)
    disk_cache_block_deref (edit.cache);
  free (edit.entries);
  return err;
}

static int
extent_compare_runs (const void *left, const void *right)
{
  const struct extent_free_run *first = left, *second = right;
  return (first->block > second->block) - (first->block < second->block);
}

error_t
ext4_truncate_extents (struct node *node, uint64_t end)
{
  struct ext2_inode_info *info = &diskfs_node_disknode (node)->info;
  struct ext4_extent_header root;
  struct extent_trim trim = {};
  diskfs_transaction_t *txn = journal_thread_transaction ();
  int empty;

  memcpy (&root, info->i_data, sizeof (root));
  unsigned int depth = le16toh (root.depth);
  if (depth > EXT4_EXTENT_MAX_DEPTH)
    return EIO;

  error_t err = extent_trim_node (&trim, info->i_data, 0, depth,
				  info->i_checksum_seed, 0, UINT64_C (1) << 32,
				  end, &empty);
  if (err || !trim.used)
    goto out;

  uint64_t sectors = trim.blocks << log2_stat_blocks_per_fs_block;
  if (node->dn_stat.st_blocks < 0 || sectors > (uint64_t) node->dn_stat.st_blocks)
    {
      err = EIO;
      goto out;
    }
  qsort (trim.runs, trim.used, sizeof (*trim.runs), extent_compare_runs);
  for (size_t index = 1; index < trim.used; index++)
    if ((uint64_t) trim.runs[index - 1].block + trim.runs[index - 1].length
	> trim.runs[index].block)
      {
	err = EIO;
	goto out;
      }

  err = journal_get_write_access (txn, dino_block (node->cache_id));
  if (err)
    goto out;
  for (unsigned int level = 0; level < depth; level++)
    if (trim.edits[level].entries
	&& (err = journal_get_write_access (txn, trim.edits[level].block)))
      goto out;

  for (unsigned int level = 0; level <= depth; level++)
    if (trim.edits[level].entries)
      extent_edit_write (node, &trim.edits[level]);
  for (size_t index = 0; index < trim.used; index++)
    {
      const struct extent_free_run *run = &trim.runs[index];
      if (run->metadata)
	flush_global_ptr (disk_cache_block_ref (run->block), 1);
      ext2_free_blocks (run->block, run->length);
    }
  node->dn_stat.st_blocks -= sectors;
  node->dn_stat_dirty = 1;

out:
  for (unsigned int level = 0; level <= depth; level++)
    {
      if (trim.edits[level].cache)
	disk_cache_block_deref (trim.edits[level].cache);
      free (trim.edits[level].entries);
    }
  free (trim.runs);
  return err;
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
	return diskfs_readonly ? EROFS : extent_create (node, block, disk_block);
      return extent_lookup (node, block, disk_block);
    }

  if (block >= EXT2_NDIR_BLOCKS + addr_per_block +
      addr_per_block * addr_per_block +
      (uint64_t) addr_per_block * addr_per_block * addr_per_block)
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
