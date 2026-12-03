#include <endian.h>
#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "ext2fs.h"
#include "journal.h"
#include "jbd2_format.h"

enum { REPLAY_MAX_BLOCK_SIZE = 4096, REPLAY_MAX_JOURNAL_BLOCKS = 8192 };
enum { REPLAY_MAX_GROUPS = 1 << 18 };
enum { REPLAY_MAX_ORPHANS = 1 << 16 };
enum { REPLAY_MAX_ORPHAN_FILE_BLOCKS = 8192 };
enum { EXT4_ORPHAN_BLOCK_MAGIC = 0x0b10ca04 };

struct group_metadata_range
{
  uint32_t start;
  uint32_t end;
};

struct replay_record
{
  uint32_t target;
  uint32_t data_block;
  uint32_t transaction;
  uint32_t checksum;
  int escaped;
};

struct replay_state
{
  struct store *store;
  struct store *log_store;
  struct ext2_super_block super;
  unsigned int block_size;
  unsigned int inode_size;
  uint32_t blocks;
  uint32_t first;
  uint32_t super_block;
  uint32_t groups;
  uint32_t blocks_per_group;
  uint32_t clusters_per_group;
  unsigned int cluster_shift;
  uint32_t inode_table_blocks;
  uint32_t descriptor_blocks;
  unsigned int descriptor_size;
  unsigned int descriptors_per_block;
  unsigned int flex_shift;
  bool metadata_csum;
  bool readonly_features;
  uint32_t filesystem_seed;
  uint32_t inode_seed;
  struct ext4_group_desc *descriptors;
  struct group_metadata_range *metadata;
  uint32_t journal_inode_block;
  unsigned int journal_inode_offset;
  unsigned char inode_block[REPLAY_MAX_BLOCK_SIZE];
  union
  {
    journal_superblock_t header;
    unsigned char bytes[REPLAY_MAX_BLOCK_SIZE];
  } journal;
  uint32_t journal_blocks;
  uint32_t mapped;
  uint32_t *map;
  uint32_t *protected;
  size_t protected_count;
  uint32_t cached_group;
  unsigned char bitmap[REPLAY_MAX_BLOCK_SIZE];
  uint32_t cursor;
  uint32_t remaining;
  uint32_t sequence;
  bool checksummed;
  bool wide_blocks;
  uint32_t checksum_seed;
  size_t commits;
  struct replay_record *records;
  size_t count;
  size_t capacity;
  unsigned char *payloads;
};

static error_t
read_exact (struct store *store, uint64_t offset, void *data, size_t length)
{
  void *buffer = NULL;
  size_t amount = 0;
  error_t err = store_read (store, offset >> store->log2_block_size,
			    length, &buffer, &amount);
  if (!err && amount != length)
    err = EIO;
  if (!err)
    memcpy (data, buffer, length);
  if (buffer && amount)
    munmap (buffer, amount);
  return err;
}

static error_t
write_exact (struct store *store, uint64_t offset, const void *data,
	     size_t length)
{
  size_t amount = 0;
  error_t err = store_write (store, offset >> store->log2_block_size,
			     data, length, &amount);
  return err ? err : amount == length ? 0 : EIO;
}

static error_t
read_block (struct replay_state *state, uint32_t block, void *data)
{
  return read_exact (state->store, (uint64_t) block * state->block_size,
		     data, state->block_size);
}

static uint64_t
log_offset (const struct replay_state *state, uint32_t block)
{
  uint32_t physical = state->map ? state->map[block] : block;
  if (!state->map && !block)
    physical = SBLOCK_OFFS / state->block_size + 1;
  return (uint64_t) physical * state->block_size;
}

static error_t
read_log_block (struct replay_state *state, uint32_t block, void *data)
{
  return read_exact (state->log_store, log_offset (state, block), data,
		     state->block_size);
}

static error_t
read_filesystem (struct replay_state *state)
{
  struct ext2_super_block *super = &state->super;
  error_t err = read_exact (state->store, SBLOCK_OFFS, super, SBLOCK_SIZE);
  if (err)
    return err;

  const uint32_t incompat = le32toh (super->s_feature_incompat);
  const uint32_t compat = le32toh (super->s_feature_compat);
  const uint32_t ro_compat = le32toh (super->s_feature_ro_compat);
  uint32_t supported_compat = EXT2_FEATURE_COMPAT_SUPP;
  uint32_t supported_incompat = EXT2_FEATURE_INCOMPAT_SUPP;
  uint32_t supported_ro_compat = EXT2_FEATURE_RO_COMPAT_SUPP;
  const uint32_t inode_group = le32toh (super->s_inodes_per_group);
  const uint32_t block_log = le32toh (super->s_log_block_size);
  const uint32_t cluster_log = le32toh (super->s_log_frag_size);
  const bool bigalloc = ro_compat & EXT4_FEATURE_RO_COMPAT_BIGALLOC;

  state->descriptor_size = sizeof (struct ext2_group_desc);
  state->metadata_csum = ro_compat & EXT4_FEATURE_RO_COMPAT_METADATA_CSUM;
  if (state->metadata_csum)
    {
      if (super->s_checksum_type != 1 || super->s_creator_os != htole32 (EXT2_OS_LINUX)
	  || !(incompat & EXT4_FEATURE_INCOMPAT_EXTENTS))
	return EOPNOTSUPP;
      if (ext4_superblock_checksum (super) != super->s_checksum)
	return EBADMSG;
      state->filesystem_seed = (incompat & EXT4_FEATURE_INCOMPAT_CSUM_SEED)
	? le32toh (super->s_checksum_seed)
	: ext4_crc32c (UINT32_MAX, super->s_uuid, sizeof super->s_uuid);
      supported_compat |= EXT4_FEATURE_COMPAT_ORPHAN_FILE;
      supported_incompat |= EXT4_FEATURE_INCOMPAT_64BIT
	| EXT4_FEATURE_INCOMPAT_FLEX_BG | EXT4_FEATURE_INCOMPAT_CSUM_SEED
	| EXT4_FEATURE_INCOMPAT_INLINE_DATA;
      supported_ro_compat |= EXT4_FEATURE_RO_COMPAT_HUGE_FILE
	| EXT4_FEATURE_RO_COMPAT_DIR_NLINK | EXT4_FEATURE_RO_COMPAT_EXTRA_ISIZE
	| EXT4_FEATURE_RO_COMPAT_METADATA_CSUM | EXT4_FEATURE_RO_COMPAT_ORPHAN_PRESENT
	| EXT4_FEATURE_RO_COMPAT_BIGALLOC;
      if ((ro_compat & EXT4_FEATURE_RO_COMPAT_ORPHAN_PRESENT)
	  && !(compat & EXT4_FEATURE_COMPAT_ORPHAN_FILE))
	return EINVAL;
      if (incompat & EXT4_FEATURE_INCOMPAT_64BIT)
	{
	  if (le16toh (super->s_desc_size) != sizeof (struct ext4_group_desc)
	      || super->s_r_blocks_count_hi || super->s_free_blocks_count_hi)
	    return EOPNOTSUPP;
	  state->descriptor_size = sizeof (struct ext4_group_desc);
	}
      if (incompat & EXT4_FEATURE_INCOMPAT_FLEX_BG)
	{
	  state->flex_shift = super->s_log_groups_per_flex;
	  if (state->flex_shift >= 32)
	    return EINVAL;
	}
    }
  if (super->s_magic != htole16 (EXT2_SUPER_MAGIC)
      || super->s_rev_level != htole32 (EXT2_DYNAMIC_REV)
      || (super->s_creator_os != htole32 (EXT2_OS_LINUX)
	  && super->s_creator_os != htole32 (EXT2_OS_HURD))
      || !(compat & EXT3_FEATURE_COMPAT_HAS_JOURNAL)
      || (compat & ~supported_compat) || (incompat & ~supported_incompat)
      || (ro_compat & ~supported_ro_compat)
      || (external_journal_store ? super->s_journal_inum != 0
	  : (super->s_journal_inum != htole32 (EXT2_JOURNAL_INO) || super->s_journal_dev))
      || super->s_block_group_nr
      || super->s_blocks_count_hi
      || (le16toh (super->s_state) & ~EXT2_VALID_FS)
      || block_log > 2
      || (bigalloc ? cluster_log < block_log || cluster_log > 19
	           : cluster_log != block_log))
    return EOPNOTSUPP;

  state->block_size = 1024U << block_log;
  state->inode_size = le16toh (super->s_inode_size);
  state->first = le32toh (super->s_first_data_block);
  state->super_block = SBLOCK_OFFS / state->block_size;
  state->blocks = le32toh (super->s_blocks_count);
  state->blocks_per_group = le32toh (super->s_blocks_per_group);
  state->clusters_per_group = le32toh (super->s_frags_per_group);
  state->cluster_shift = cluster_log - block_log;
  state->readonly_features = bigalloc || (incompat & EXT4_FEATURE_INCOMPAT_INLINE_DATA);
  if (state->first != (!bigalloc && block_log == 0)
      || state->blocks <= state->super_block + 1
      || (uint64_t) state->blocks * state->block_size > (uint64_t) state->store->size
      || !state->clusters_per_group
      || state->clusters_per_group > 8 * state->block_size
      || state->blocks_per_group != ((uint64_t) state->clusters_per_group
				     << state->cluster_shift)
      || inode_group < EXT2_JOURNAL_INO || inode_group > 8 * state->block_size
      || (state->metadata_csum && (state->clusters_per_group % 8 || inode_group % 8))
      || state->inode_size < EXT2_GOOD_OLD_INODE_SIZE
      || state->inode_size > state->block_size
      || (state->inode_size & (state->inode_size - 1))
      || inode_group % (state->block_size / state->inode_size))
    return EINVAL;

  state->groups = (state->blocks - state->first - 1)
    / state->blocks_per_group + 1;
  if (state->groups > REPLAY_MAX_GROUPS)
    return EOPNOTSUPP;
  if ((uint64_t) state->groups * inode_group != le32toh (super->s_inodes_count))
    return EINVAL;
  state->inode_table_blocks = inode_group / (state->block_size / state->inode_size);
  state->descriptors_per_block = state->block_size / state->descriptor_size;
  state->descriptor_blocks = (state->groups - 1) / state->descriptors_per_block + 1;
  if (state->descriptor_blocks >= state->blocks_per_group - (state->super_block - state->first)
      || state->descriptor_blocks >= state->blocks - state->super_block)
    return EINVAL;
  return 0;
}

static uint32_t
group_reserved_blocks (const struct replay_state *state, uint32_t group)
{
  if (!ext4_group_has_super (&state->super, group))
    return 0;
  return 1 + state->descriptor_blocks + le16toh (state->super.s_padding1)
    + (group == 0 ? state->super_block - state->first : 0);
}

static error_t
decode_group (const struct replay_state *state, uint32_t group,
	      const unsigned char *data, struct ext4_group_desc *desc)
{
  memset (desc, 0, sizeof *desc);
  memcpy (desc, data + group % state->descriptors_per_block * state->descriptor_size,
	  state->descriptor_size);
  if (state->metadata_csum)
    {
      uint16_t crc = ext4_group_checksum (state->filesystem_seed, group,
					 state->descriptor_size, &desc->low);
      if (crc != le16toh (desc->low.bg_checksum))
	return EBADMSG;
    }
  if (desc->bg_inode_table_hi || desc->bg_block_bitmap_hi
      || desc->bg_inode_bitmap_hi || desc->bg_free_blocks_count_hi
      || desc->bg_free_inodes_count_hi || desc->bg_used_dirs_count_hi
      || desc->bg_itable_unused_hi)
    return EOPNOTSUPP;
  return 0;
}

static error_t
metadata_range (const struct replay_state *state, uint32_t group,
		uint32_t start, uint32_t length, struct group_metadata_range *range)
{
  if (start < state->first || start >= state->blocks || length > state->blocks - start)
    return EINVAL;
  uint32_t relative = start - state->first;
  uint32_t physical_group = relative / state->blocks_per_group;
  uint32_t index = relative % state->blocks_per_group;
  if ((physical_group >> state->flex_shift) != (group >> state->flex_shift)
      || index < group_reserved_blocks (state, physical_group)
      || length > state->blocks_per_group - index)
    return EINVAL;
  *range = (struct group_metadata_range) {start, start + length};
  return 0;
}

static int
compare_ranges (const void *left, const void *right)
{
  const struct group_metadata_range *first = left;
  const struct group_metadata_range *second = right;
  return (first->start > second->start) - (first->start < second->start);
}

static error_t
read_descriptors (struct replay_state *state)
{
  size_t count = (size_t) state->groups * 3;
  state->descriptors = calloc (state->groups, sizeof *state->descriptors);
  state->metadata = calloc (count, sizeof *state->metadata);
  if (!state->descriptors || !state->metadata)
    return ENOMEM;

  unsigned char data[REPLAY_MAX_BLOCK_SIZE];
  for (uint32_t group = 0; group < state->groups; group++)
    {
      error_t err = 0;
      if (group % state->descriptors_per_block == 0)
	err = read_block (state, state->super_block + 1 + group / state->descriptors_per_block,
			  data);
      if (!err)
	err = decode_group (state, group, data, &state->descriptors[group]);
      if (err)
	return err;
      const struct ext2_group_desc *desc = &state->descriptors[group].low;
      struct group_metadata_range *ranges = &state->metadata[3 * group];
      if (metadata_range (state, group, le32toh (desc->bg_block_bitmap), 1, &ranges[0])
	  || metadata_range (state, group, le32toh (desc->bg_inode_bitmap), 1, &ranges[1])
	  || metadata_range (state, group, le32toh (desc->bg_inode_table),
			     state->inode_table_blocks, &ranges[2]))
	return EINVAL;
    }

  qsort (state->metadata, count, sizeof *state->metadata, compare_ranges);
  for (size_t index = 1; index < count; index++)
    if (state->metadata[index].start < state->metadata[index - 1].end)
      return EINVAL;
  return 0;
}

static bool
is_group_metadata (const struct replay_state *state, uint32_t block)
{
  size_t low = 0;
  size_t high = (size_t) state->groups * 3;
  while (low < high)
    {
      size_t middle = low + (high - low) / 2;
      const struct group_metadata_range *range = &state->metadata[middle];
      if (block < range->start)
	high = middle;
      else if (block >= range->end)
	low = middle + 1;
      else
	return true;
    }
  return false;
}

static error_t
read_group_bitmap (struct replay_state *state, uint32_t group)
{
  const struct ext2_group_desc *desc = &state->descriptors[group].low;
  if (le16toh (desc->bg_flags) & EXT4_BG_BLOCK_UNINIT)
    return EINVAL;
  error_t err = read_block (state, le32toh (desc->bg_block_bitmap), state->bitmap);
  if (!err)
    state->cached_group = group;
  return err;
}

static int
compare_blocks (const void *left, const void *right)
{
  const uint32_t first = *(const uint32_t *) left;
  const uint32_t second = *(const uint32_t *) right;
  return (first > second) - (first < second);
}

static error_t
protect_journal_block (struct replay_state *state, uint32_t block)
{
  if (block <= state->super_block || block >= state->blocks
      || state->protected_count >= 2 * state->journal_blocks)
    return EINVAL;

  const uint32_t group = (block - state->first) / state->blocks_per_group;
  const uint32_t index = (block - state->first) % state->blocks_per_group;
  const uint32_t bit = index >> state->cluster_shift;
  error_t err;
  if (group != state->cached_group && (err = read_group_bitmap (state, group)))
    return err;
  if (!(state->bitmap[bit / 8] & (1U << (bit % 8)))
      || is_group_metadata (state, block)
      || index < group_reserved_blocks (state, group))
    return EINVAL;

  state->protected[state->protected_count++] = block;
  return 0;
}

static error_t
map_journal_branch (struct replay_state *state, uint32_t block, unsigned int level)
{
  error_t err = protect_journal_block (state, block);
  if (err)
    return err;
  if (level == 0)
    {
      state->map[state->mapped++] = block;
      return 0;
    }

  uint32_t addresses[REPLAY_MAX_BLOCK_SIZE / sizeof (uint32_t)];
  err = read_block (state, block, addresses);
  if (err)
    return err;
  for (unsigned int index = 0; index < state->block_size / sizeof *addresses
       && state->mapped < state->journal_blocks; index++)
    {
      err = map_journal_branch (state, le32toh (addresses[index]), level - 1);
      if (err)
	return err;
    }
  return 0;
}

struct replay_extent_tree
{
  error_t (*read) (struct replay_state *, uint32_t, void *);
  error_t (*visit) (struct replay_state *, struct replay_extent_tree *,
		    uint32_t, bool);
  void *context;
  uint32_t seed;
  uint32_t mapped;
};

static error_t
visit_journal_extent (struct replay_state *state, struct replay_extent_tree *tree,
		      uint32_t block, bool data)
{
  error_t err = protect_journal_block (state, block);
  if (!err && data)
    state->map[tree->mapped] = block;
  return err;
}

static error_t
walk_replay_extents (struct replay_state *state, struct replay_extent_tree *tree,
		     const void *node, size_t size, unsigned int depth, uint32_t end)
{
  struct ext4_extent_header header;
  memcpy (&header, node, sizeof header);
  const unsigned int count = le16toh (header.entries);
  const unsigned int capacity = le16toh (header.capacity);
  if (le16toh (header.magic) != EXT4_EXTENT_MAGIC
      || le16toh (header.depth) != depth || depth > EXT4_EXTENT_MAX_DEPTH
      || !count || count > capacity
      || capacity > (size - sizeof header) / sizeof (struct ext4_extent_leaf))
    return EINVAL;
  if (state->metadata_csum && size == state->block_size)
    {
      size_t tail = sizeof header + capacity * sizeof (struct ext4_extent_leaf);
      if (size - tail < sizeof (uint32_t)
          || ext4_get_le32 (node + tail) != ext4_crc32c (tree->seed, node, tail))
	return EBADMSG;
    }

  const unsigned char *entry = (const unsigned char *) node + sizeof header;
  for (unsigned int index = 0; index < count; index++)
    {
      if (depth)
	{
	  struct ext4_extent_index branch;
	  memcpy (&branch, entry, sizeof branch);
	  entry += sizeof branch;
	  uint32_t limit = end;
	  if (index + 1 < count)
	    {
	      memcpy (&limit, entry, sizeof limit);
	      limit = le32toh (limit);
	    }
	  if (le32toh (branch.logical) != tree->mapped
	      || limit <= tree->mapped || limit > end || branch.child_high)
	    return EINVAL;
	  const uint32_t block = le32toh (branch.child_low);
	  error_t err = tree->visit (state, tree, block, false);
	  if (err)
	    return err;
	  unsigned char child[REPLAY_MAX_BLOCK_SIZE];
	  err = tree->read (state, block, child);
	  if (!err)
	    err = walk_replay_extents (state, tree, child, state->block_size,
				       depth - 1, limit);
	  if (err)
	    return err;
	}
      else
	{
	  struct ext4_extent_leaf extent;
	  memcpy (&extent, entry, sizeof extent);
	  entry += sizeof extent;
	  const unsigned int length = le16toh (extent.length);
	  const uint32_t first = le32toh (extent.physical_low);
	  if (le32toh (extent.logical) != tree->mapped || extent.physical_high
	      || !length || length > 32768 || length > end - tree->mapped
	      || first >= state->blocks || length > state->blocks - first)
	    return EINVAL;
	  for (unsigned int offset = 0; offset < length; offset++)
	    {
	      error_t err = tree->visit (state, tree, first + offset, true);
	      if (err)
		return err;
	      tree->mapped++;
	    }
	}
    }
  return tree->mapped == end ? 0 : EINVAL;
}

static error_t
verify_log_checksum (const struct replay_state *state, const void *data,
		     size_t offset)
{
  if (!state->checksummed)
    return 0;
  uint32_t checksum;
  memcpy (&checksum, (const unsigned char *) data + offset, sizeof checksum);
  return be32toh (checksum) == ext4_crc32c_zero (state->checksum_seed,
					       data, state->block_size,
					       offset, sizeof checksum) ? 0 : EBADMSG;
}

static error_t
read_internal_journal (struct replay_state *state)
{
  const struct ext2_group_desc *first_group = &state->descriptors[0].low;
  unsigned char inode_bitmap[REPLAY_MAX_BLOCK_SIZE];
  error_t err = read_block (state, le32toh (first_group->bg_inode_bitmap), inode_bitmap);
  if (err)
    return err;
  if (!(inode_bitmap[(EXT2_JOURNAL_INO - 1) / 8]
	& (1U << ((EXT2_JOURNAL_INO - 1) % 8))))
    return EINVAL;
  const unsigned int offset = (EXT2_JOURNAL_INO - 1) * state->inode_size;
  state->journal_inode_block = le32toh (first_group->bg_inode_table)
    + offset / state->block_size;
  state->journal_inode_offset = offset % state->block_size;
  err = read_block (state, state->journal_inode_block, state->inode_block);
  if (err)
    return err;
  state->cached_group = UINT32_MAX;

  struct ext2_inode inode;
  memcpy (&inode, state->inode_block + state->journal_inode_offset, sizeof inode);
  if (state->metadata_csum)
    {
      const void *raw_inode = state->inode_block + state->journal_inode_offset;
      err = ext4_check_inode_checksum (raw_inode, state->inode_size,
				       state->filesystem_seed, EXT2_JOURNAL_INO,
				       &state->inode_seed);
      if (err)
	return err;
    }
  const uint32_t size = le32toh (inode.i_size);
  const uint32_t flags = le32toh (inode.i_flags);
  if (!S_ISREG (le16toh (inode.i_mode)) || !inode.i_links_count || inode.i_dtime
      || inode.i_dir_acl || (flags & ~EXT4_EXTENTS_FL) || size % state->block_size
      || (flags && !(le32toh (state->super.s_feature_incompat)
		     & EXT4_FEATURE_INCOMPAT_EXTENTS)))
    return EINVAL;
  state->journal_blocks = size / state->block_size;
  if (state->journal_blocks < 3 || state->journal_blocks > REPLAY_MAX_JOURNAL_BLOCKS)
    return EOPNOTSUPP;

  state->map = calloc (state->journal_blocks, sizeof *state->map);
  state->protected = calloc (2 * state->journal_blocks, sizeof *state->protected);
  if (!state->map || !state->protected)
    return ENOMEM;
  if (flags & EXT4_EXTENTS_FL)
    {
      struct ext4_extent_header header;
      struct replay_extent_tree tree = {
	.read = read_block,
	.visit = visit_journal_extent,
	.seed = state->inode_seed,
      };
      memcpy (&header, inode.i_block, sizeof header);
      err = walk_replay_extents (state, &tree, inode.i_block, sizeof inode.i_block,
				 le16toh (header.depth), state->journal_blocks);
      if (err)
	return err;
      state->mapped = tree.mapped;
    }
  else
    for (unsigned int index = 0; index < EXT2_N_BLOCKS
	 && state->mapped < state->journal_blocks; index++)
      {
	unsigned int level = index < EXT2_IND_BLOCK ? 0 : index - EXT2_IND_BLOCK + 1;
	err = map_journal_branch (state, le32toh (inode.i_block[index]), level);
	if (err)
	  return err;
      }
  if (state->mapped != state->journal_blocks)
    return EINVAL;
  qsort (state->protected, state->protected_count, sizeof *state->protected,
	 compare_blocks);
  for (size_t index = 1; index < state->protected_count; index++)
    if (state->protected[index] == state->protected[index - 1])
      return EINVAL;

  return read_log_block (state, 0, state->journal.bytes);
}

static error_t
read_journal (struct replay_state *state)
{
  static const unsigned char zero_uuid[16];
  const journal_superblock_t *journal = &state->journal.header;
  error_t err;
  state->cached_group = UINT32_MAX;
  if (external_journal_store)
    {
      err = journal_read_external_super (&state->super, state->block_size,
				         state->journal.bytes);
      if (!err)
	{
	  state->journal_blocks = be32toh (journal->s_maxlen);
	  if (state->journal_blocks > REPLAY_MAX_JOURNAL_BLOCKS)
	    err = EOPNOTSUPP;
	}
    }
  else
    err = read_internal_journal (state);
  if (err)
    return err;
  const uint32_t supported = JBD2_FEATURE_INCOMPAT_REVOKE
    | JBD2_FEATURE_INCOMPAT_64BIT | JBD2_FEATURE_INCOMPAT_CSUM_V3;
  const uint32_t incompat = be32toh (journal->s_feature_incompat);
  if (be32toh (journal->s_header[0]) != JBD2_MAGIC_NUMBER
      || be32toh (journal->s_header[1]) != JBD2_SUPERBLOCK_V2
      || be32toh (journal->s_blocksize) != state->block_size
      || be32toh (journal->s_maxlen) != state->journal_blocks
      || be32toh (journal->s_nr_users) != 1 || journal->s_dynsuper
      || journal->s_errno || journal->s_feature_compat || journal->s_feature_ro_compat
      || journal->s_num_fc_blks || (incompat & ~supported)
      || (!external_journal_store
	  && (memcmp (journal->s_uuid, state->super.s_uuid, sizeof journal->s_uuid)
	      || (memcmp (state->super.s_journal_uuid, zero_uuid, sizeof zero_uuid)
		  && memcmp (state->super.s_journal_uuid, journal->s_uuid, sizeof zero_uuid)))))
    return EOPNOTSUPP;

  state->checksummed = (incompat & JBD2_FEATURE_INCOMPAT_CSUM_V3) != 0;
  state->wide_blocks = (incompat & JBD2_FEATURE_INCOMPAT_64BIT) != 0;
  if (state->checksummed)
    {
      if (journal->s_checksum_type != JBD2_CRC32C_CHKSUM)
	return EOPNOTSUPP;
      if (journal->s_checksum != jbd2_superblock_checksum (journal))
	return EBADMSG;
      state->checksum_seed = ext4_crc32c (UINT32_MAX, journal->s_uuid,
					 sizeof journal->s_uuid);
    }

  const uint32_t first = be32toh (journal->s_first);
  state->cursor = be32toh (journal->s_start);
  if (!first || first >= state->journal_blocks - 1
      || (state->cursor && (state->cursor < first || state->cursor >= state->journal_blocks)))
    return EINVAL;
  state->remaining = state->journal_blocks - first;
  state->sequence = be32toh (journal->s_sequence);
  return 0;
}

static uint32_t
next_log_block (struct replay_state *state)
{
  const uint32_t block = state->cursor++;
  if (state->cursor == state->journal_blocks)
    state->cursor = be32toh (state->journal.header.s_first);
  state->remaining--;
  return block;
}

static error_t
record_target (struct replay_state *state, uint64_t target, uint32_t data_block,
	       uint32_t checksum, int escaped)
{
  if (target < state->super_block || target >= state->blocks)
    return EINVAL;
  const uint32_t block = target;
  if (state->protected_count
      && bsearch (&block, state->protected, state->protected_count,
		  sizeof *state->protected, compare_blocks))
    return EINVAL;
  if (state->count == state->capacity)
    {
      size_t capacity = state->capacity ? 2 * state->capacity : 64;
      if (capacity > (size_t) REPLAY_MAX_JOURNAL_BLOCKS * 16)
	return E2BIG;
      struct replay_record *records = realloc (state->records,
					       capacity * sizeof *records);
      if (!records)
	return ENOMEM;
      state->records = records;
      state->capacity = capacity;
    }
  state->records[state->count++] = (struct replay_record) {
    block, data_block, state->commits, checksum, escaped
  };
  return 0;
}

static error_t
scan_descriptor (struct replay_state *state, const unsigned char *data)
{
  static const unsigned char zero_uuid[16];
  size_t offset = sizeof (journal_header_t);
  size_t tag_size = sizeof (journal_block_tag_t);
  if (state->checksummed)
    tag_size = sizeof (journal_block_tag3_t);
  else if (state->wide_blocks)
    tag_size += sizeof (uint32_t);
  const size_t limit = state->block_size - (state->checksummed ? sizeof (uint32_t) : 0);
  error_t err = verify_log_checksum (state, data, limit);
  if (err)
    return err;
  while (offset + tag_size <= limit)
    {
      journal_block_tag3_t tag = { 0 };
      memcpy (&tag, data + offset, tag_size);
      offset += tag_size;
      const uint32_t flags = be32toh (tag.t_flags);
      if (flags & ~(JBD2_FLAG_ESCAPE | JBD2_FLAG_SAME_UUID | JBD2_FLAG_LAST_TAG))
	return EOPNOTSUPP;
      if (!(flags & JBD2_FLAG_SAME_UUID))
	{
	  size_t length = sizeof state->journal.header.s_uuid;
	  if (offset + length > limit
	      || (memcmp (data + offset, state->journal.header.s_uuid, length)
		  && memcmp (data + offset, zero_uuid, length)))
	    return EINVAL;
	  offset += length;
	}
      if (!state->remaining)
	return EINVAL;
      uint64_t target = be32toh (tag.t_blocknr);
      if (state->wide_blocks)
	target |= (uint64_t) be32toh (tag.t_blocknr_high) << 32;
      err = record_target (state, target, next_log_block (state),
			   be32toh (tag.t_checksum), flags & JBD2_FLAG_ESCAPE);
      if (err || (flags & JBD2_FLAG_LAST_TAG))
	return err;
    }
  return EINVAL;
}

static error_t
scan_revoke (struct replay_state *state, const unsigned char *data)
{
  journal_revoke_header_t header;
  memcpy (&header, data, sizeof header);
  const uint32_t count = be32toh (header.r_count);
  const size_t record_size = state->wide_blocks ? sizeof (uint64_t) : sizeof (uint32_t);
  const size_t limit = state->block_size - (state->checksummed ? sizeof (uint32_t) : 0);
  error_t err = verify_log_checksum (state, data, limit);
  if (err)
    return err;
  if (!(be32toh (state->journal.header.s_feature_incompat) & JBD2_FEATURE_INCOMPAT_REVOKE)
      || count < sizeof header || count > limit
      || (count - sizeof header) % record_size)
    return EINVAL;

  for (size_t offset = sizeof header; offset < count; offset += record_size)
    {
      uint32_t words[2];
      memcpy (words, data + offset, record_size);
      uint64_t target = be32toh (words[0]);
      if (state->wide_blocks)
	target = (target << 32) | be32toh (words[1]);
      err = record_target (state, target, 0, 0, 0);
      if (err)
	return err;
    }
  return 0;
}

static error_t
verify_payloads (struct replay_state *state, size_t first)
{
  if (!state->checksummed)
    return 0;
  unsigned char data[REPLAY_MAX_BLOCK_SIZE];
  const uint32_t sequence = htobe32 (state->sequence);
  const uint32_t seed = ext4_crc32c (state->checksum_seed, &sequence,
				   sizeof sequence);
  for (size_t index = first; index < state->count; index++)
    {
      const struct replay_record *record = &state->records[index];
      if (!record->data_block)
	continue;
      error_t err = read_log_block (state, record->data_block, data);
      if (err)
	return err;
      if (record->checksum != ext4_crc32c (seed, data, state->block_size))
	return EBADMSG;
    }
  return 0;
}

static error_t
scan_journal (struct replay_state *state)
{
  unsigned char data[REPLAY_MAX_BLOCK_SIZE];
  size_t committed = 0;
  while (state->remaining)
    {
      error_t err = read_log_block (state, next_log_block (state), data);
      if (err)
	return err;
      journal_header_t header;
      memcpy (&header, data, sizeof header);
      if (be32toh (header.h_magic) != JBD2_MAGIC_NUMBER
	  || be32toh (header.h_sequence) != state->sequence)
	{
	  state->count = committed;
	  return 0;
	}

      switch (be32toh (header.h_blocktype))
	{
	case JBD2_DESCRIPTOR_BLOCK:
	  err = scan_descriptor (state, data);
	  break;
	case JBD2_REVOKE_BLOCK:
	  err = scan_revoke (state, data);
	  break;
	case JBD2_COMMIT_BLOCK:
	  err = verify_log_checksum (state, data,
				     offsetof (journal_commit_csum_t, checksum));
	  if (!err)
	    err = verify_payloads (state, committed);
	  if (err)
	    return err;
	  committed = state->count;
	  state->commits++;
	  state->sequence++;
	  break;
	default:
	  return EINVAL;
	}
      if (err)
	return err;
    }
  return EINVAL;
}

static int
compare_records (const void *left, const void *right)
{
  const struct replay_record *first = left;
  const struct replay_record *second = right;
  int result = compare_blocks (&first->target, &second->target);
  if (result)
    return result;
  result = compare_blocks (&first->transaction, &second->transaction);
  if (result)
    return result;
  return compare_blocks (&first->data_block, &second->data_block);
}

static error_t
check_payload (struct replay_state *state, uint32_t target, unsigned char *data)
{
  if (state->map && target == state->journal_inode_block
      && memcmp (data + state->journal_inode_offset,
		 state->inode_block + state->journal_inode_offset, state->inode_size))
    return EOPNOTSUPP;
  if (target == state->super_block)
    {
      struct ext2_super_block updated;
      size_t offset = SBLOCK_OFFS % state->block_size;
      memcpy (&updated, data + offset, sizeof updated);
      if (state->metadata_csum
	  && updated.s_checksum != ext4_superblock_checksum (&updated))
	return EBADMSG;
      if (le16toh (updated.s_state) & ~EXT2_VALID_FS)
	return EOPNOTSUPP;
      updated.s_feature_incompat |= htole32 (EXT3_FEATURE_INCOMPAT_RECOVER);
      struct ext2_super_block expected = state->super;
      expected.s_free_blocks_count = updated.s_free_blocks_count;
      expected.s_free_inodes_count = updated.s_free_inodes_count;
      expected.s_wtime = updated.s_wtime;
      expected.s_state = updated.s_state;
      expected.s_last_orphan = updated.s_last_orphan;
      if (state->metadata_csum)
	{
	  expected.s_checksum = 0;
	  updated.s_checksum = 0;
	}
      if (memcmp (&expected, &updated, sizeof expected))
	return EOPNOTSUPP;
      if (state->metadata_csum)
	updated.s_checksum = ext4_superblock_checksum (&updated);
      memcpy (data + offset, &updated, sizeof updated);
    }
  return 0;
}

static const unsigned char *
staged_block (const struct replay_state *state, uint32_t block)
{
  size_t start = 0, end = state->count;
  while (start < end)
    {
      size_t middle = start + (end - start) / 2;
      if (state->records[middle].target < block)
	start = middle + 1;
      else
	end = middle;
    }
  return start < state->count && state->records[start].target == block
    ? state->payloads + start * state->block_size : NULL;
}

static error_t
check_staged_bitmap (struct replay_state *state, const unsigned char *data,
		     uint32_t block, size_t size, uint32_t expected)
{
  unsigned char buffer[REPLAY_MAX_BLOCK_SIZE];
  if (!data)
    {
      error_t err = read_block (state, block, buffer);
      if (err)
	return err;
      data = buffer;
    }
  uint32_t calculated = ext4_crc32c (state->filesystem_seed, data, size);
  if (state->descriptor_size == sizeof (struct ext2_group_desc))
    calculated &= UINT16_MAX;
  return calculated == expected ? 0 : EBADMSG;
}

static error_t
check_journal_location (struct replay_state *state)
{
  for (uint32_t group = 0; group < state->groups; group++)
    {
      const unsigned char *desc_data = staged_block (
	state, state->super_block + 1 + group / state->descriptors_per_block);
      struct ext4_group_desc *desc = &state->descriptors[group];
      if (desc_data)
	{
	  struct ext4_group_desc updated;
	  error_t err = decode_group (state, group, desc_data, &updated);
	  if (err)
	    return err;
	  if (updated.low.bg_inode_table != desc->low.bg_inode_table
	      || updated.low.bg_block_bitmap != desc->low.bg_block_bitmap
	      || updated.low.bg_inode_bitmap != desc->low.bg_inode_bitmap)
	    return EOPNOTSUPP;
	  *desc = updated;
	}

      const uint16_t flags = le16toh (desc->low.bg_flags);
      const uint32_t inode_block = le32toh (desc->low.bg_inode_bitmap);
      const unsigned char *inode_data = staged_block (state, inode_block);
      if (group == 0
	  && ((flags & EXT4_BG_INODE_UNINIT)
	      || (inode_data && !(inode_data[(EXT2_JOURNAL_INO - 1) / 8]
				  & (1U << ((EXT2_JOURNAL_INO - 1) % 8))))))
	return EOPNOTSUPP;

      if (!state->metadata_csum)
	continue;
      if (!(flags & EXT4_BG_INODE_UNINIT) && (desc_data || inode_data))
	{
	  uint32_t expected = ext4_bitmap_checksum (&desc->low, state->descriptor_size, 1);
	  error_t err = check_staged_bitmap (state, inode_data, inode_block,
					    le32toh (state->super.s_inodes_per_group) / 8,
					    expected);
	  if (err)
	    return err;
	}

      const uint32_t block_bitmap = le32toh (desc->low.bg_block_bitmap);
      const unsigned char *block_data = staged_block (state, block_bitmap);
      if (!(flags & EXT4_BG_BLOCK_UNINIT) && (desc_data || block_data))
	{
	  uint32_t expected = ext4_bitmap_checksum (&desc->low, state->descriptor_size, 0);
	  error_t err = check_staged_bitmap (state, block_data, block_bitmap,
					    state->clusters_per_group / 8, expected);
	  if (err)
	    return err;
	}
    }

  size_t index = 0;
  while (index < state->protected_count)
    {
      uint32_t group = (state->protected[index] - state->first) / state->blocks_per_group;
      const struct ext2_group_desc *desc = &state->descriptors[group].low;
      if (le16toh (desc->bg_flags) & EXT4_BG_BLOCK_UNINIT)
	return EOPNOTSUPP;
      const unsigned char *data = staged_block (state, le32toh (desc->bg_block_bitmap));
      while (index < state->protected_count)
	{
	  const uint32_t relative = state->protected[index] - state->first;
	  if (relative / state->blocks_per_group != group)
	    break;
	  const uint32_t bit = (relative % state->blocks_per_group) >> state->cluster_shift;
	  if (data && !(data[bit / 8] & (1U << (bit % 8))))
	    return EOPNOTSUPP;
	  index++;
	}
    }
  return 0;
}

static error_t
read_staged_block (struct replay_state *state, uint32_t block, void *buffer)
{
  const unsigned char *staged = staged_block (state, block);
  if (!staged)
    return read_block (state, block, buffer);
  memcpy (buffer, staged, state->block_size);
  return 0;
}

static error_t
read_staged_inode (struct replay_state *state, uint32_t inum,
		   unsigned char *buffer, const struct ext2_inode **result)
{
  const uint32_t per_group = le32toh (state->super.s_inodes_per_group);
  const uint32_t group = (inum - 1) / per_group;
  const uint32_t index = (inum - 1) % per_group;
  const struct ext4_group_desc *desc = &state->descriptors[group];
  if (le16toh (desc->low.bg_flags) & EXT4_BG_INODE_UNINIT)
    return EINVAL;

  error_t err = read_staged_block (state, le32toh (desc->low.bg_inode_bitmap), buffer);
  if (err)
    return err;
  if (state->metadata_csum)
    {
      uint32_t expected = ext4_bitmap_checksum (&desc->low, state->descriptor_size, 1);
      err = check_staged_bitmap (state, buffer, 0, per_group / 8, expected);
      if (err)
	return err;
    }
  if (!(buffer[index / 8] & (1U << (index % 8))))
    return EINVAL;

  const uint32_t offset = index * state->inode_size;
  err = read_staged_block (state, le32toh (desc->low.bg_inode_table)
			   + offset / state->block_size, buffer);
  if (err)
    return err;
  const struct ext2_inode *inode = (const void *) (buffer + offset % state->block_size);
  if (state->metadata_csum)
    {
      uint32_t seed;
      err = ext4_check_inode_checksum (inode, state->inode_size, state->filesystem_seed,
				       inum, &seed);
      if (err)
	return err;
    }
  *result = inode;
  return 0;
}

static error_t
check_orphan_inode (struct replay_state *state, uint32_t inum, uint32_t *next)
{
  const struct ext2_super_block *super = &state->super;
  if (inum < EXT2_FIRST_INO (super) || inum <= EXT2_JOURNAL_INO
      || inum > le32toh (super->s_inodes_count)
      || inum == le32toh (super->s_orphan_file_inum))
    return EINVAL;

  unsigned char buffer[REPLAY_MAX_BLOCK_SIZE];
  const struct ext2_inode *inode;
  error_t err = read_staged_inode (state, inum, buffer, &inode);
  if (err)
    return err;
  mode_t mode = le16toh (inode->i_mode);
  if (!S_ISREG (mode) && !S_ISDIR (mode) && !S_ISLNK (mode))
    return EOPNOTSUPP;
  if (inode->i_links_count && !S_ISREG (mode))
    return EOPNOTSUPP;
  if ((le32toh (super->s_feature_incompat) & EXT4_FEATURE_INCOMPAT_EXTENTS)
      && !(le32toh (inode->i_flags) & EXT4_EXTENTS_FL))
    return EOPNOTSUPP;

  if (next)
    *next = le32toh (inode->i_dtime);
  else if (inode->i_dtime)
    return EINVAL;
  return 0;
}

static int
compare_orphan_entries (const void *left, const void *right)
{
  const struct ext2_orphan_file_entry *first = left;
  const struct ext2_orphan_file_entry *second = right;
  return (first->inum > second->inum) - (first->inum < second->inum);
}

static error_t
check_legacy_orphans (struct replay_state *state, struct ext2_orphan_replay *orphans)
{
  const unsigned char *data = staged_block (state, state->super_block);
  struct ext2_super_block super = state->super;
  if (data)
    memcpy (&super, data + SBLOCK_OFFS % state->block_size, sizeof super);

  uint32_t inum = le32toh (super.s_last_orphan);
  uint32_t anchor = inum;
  uint64_t distance = 0, window = 1;
  orphans->legacy = inum != 0;
  while (inum)
    {
      struct ext2_orphan_file_entry key = { .inum = inum };
      if (orphans->count && bsearch (&key, orphans->entries, orphans->count,
				    sizeof key, compare_orphan_entries))
	return EINVAL;
      error_t err = check_orphan_inode (state, inum, &inum);
      if (err)
	return err;
      if (inum == anchor)
	return EINVAL;
      if (++distance == window)
	{
	  anchor = inum;
	  distance = 0;
	  window *= 2;
	}
    }
  return 0;
}

struct orphan_file_block
{
  uint32_t block;
  bool data;
};

struct orphan_file_map
{
  struct orphan_file_block *blocks;
  size_t count;
  size_t capacity;
  uint32_t cached_group;
  unsigned char bitmap[REPLAY_MAX_BLOCK_SIZE];
};

static int
compare_orphan_file_blocks (const void *left, const void *right)
{
  const struct orphan_file_block *first = left;
  const struct orphan_file_block *second = right;
  return compare_blocks (&first->block, &second->block);
}

static error_t
visit_orphan_extent (struct replay_state *state, struct replay_extent_tree *tree,
		     uint32_t block, bool data)
{
  struct orphan_file_map *map = tree->context;
  if (block <= state->super_block || block >= state->blocks || map->count == map->capacity
      || is_group_metadata (state, block)
      || (state->protected_count
	  && bsearch (&block, state->protected, state->protected_count,
		      sizeof *state->protected, compare_blocks)))
    return EINVAL;

  const uint32_t group = (block - state->first) / state->blocks_per_group;
  const uint32_t bit = ((block - state->first) % state->blocks_per_group)
    >> state->cluster_shift;
  const struct ext2_group_desc *desc = &state->descriptors[group].low;
  if ((le16toh (desc->bg_flags) & EXT4_BG_BLOCK_UNINIT)
      || bit < group_reserved_blocks (state, group))
    return EINVAL;

  if (map->cached_group != group)
    {
      error_t err = read_staged_block (state, le32toh (desc->bg_block_bitmap),
				       map->bitmap);
      if (!err)
	err = check_staged_bitmap (state, map->bitmap, 0, state->clusters_per_group / 8,
				   ext4_bitmap_checksum (desc, state->descriptor_size, 0));
      if (err)
	return err;
      map->cached_group = group;
    }
  if (!(map->bitmap[bit / 8] & (1U << (bit % 8))))
    return EINVAL;

  map->blocks[map->count++] = (struct orphan_file_block) { block, data };
  return 0;
}

static error_t
read_orphan_extent_entries (struct replay_state *state, struct ext2_orphan_replay *orphans,
			    const struct orphan_file_map *map, uint32_t seed)
{
  unsigned char buffer[REPLAY_MAX_BLOCK_SIZE];
  const size_t tail = state->block_size - 2 * sizeof (uint32_t);
  size_t entry_capacity = 0;
  for (size_t index = 0; index < map->count; index++)
    {
      if (index && map->blocks[index - 1].block == map->blocks[index].block)
	return EINVAL;
      if (!map->blocks[index].data)
	continue;
      uint32_t block = map->blocks[index].block;
      error_t err = read_staged_block (state, block, buffer);
      if (err)
	return err;
      const uint64_t physical = htole64 (block);
      uint32_t checksum = ext4_crc32c (seed, &physical, sizeof physical);
      if (ext4_get_le32 (buffer + tail) != EXT4_ORPHAN_BLOCK_MAGIC
	  || ext4_crc32c (checksum, buffer, tail) != ext4_get_le32 (buffer + tail + 4))
	return EBADMSG;

      for (size_t position = 0; position < tail; position += sizeof (uint32_t))
	{
	  uint32_t candidate = ext4_get_le32 (buffer + position);
	  if (!candidate)
	    continue;
	  err = check_orphan_inode (state, candidate, NULL);
	  if (err)
	    return err;
	  if (orphans->count == REPLAY_MAX_ORPHANS)
	    return EOPNOTSUPP;
	  if (orphans->count == entry_capacity)
	    {
	      entry_capacity = entry_capacity ? 2 * entry_capacity : 32;
	      void *entries = realloc (orphans->entries,
				       entry_capacity * sizeof *orphans->entries);
	      if (!entries)
		return ENOMEM;
	      orphans->entries = entries;
	    }
	  orphans->entries[orphans->count++] = (struct ext2_orphan_file_entry) {
	    .inum = candidate, .block = block, .offset = position,
	    .checksum_seed = checksum
	  };
	}
    }
  return 0;
}

static error_t
check_orphan_file (struct replay_state *state, struct ext2_orphan_replay *orphans)
{
  if (!(le32toh (state->super.s_feature_ro_compat)
	& EXT4_FEATURE_RO_COMPAT_ORPHAN_PRESENT))
    return 0;

  const uint32_t inum = le32toh (state->super.s_orphan_file_inum);
  if (inum <= EXT2_ROOT_INO || inum == EXT2_JOURNAL_INO
      || inum > le32toh (state->super.s_inodes_count))
    return EINVAL;

  unsigned char buffer[REPLAY_MAX_BLOCK_SIZE];
  const struct ext2_inode *raw;
  error_t err = read_staged_inode (state, inum, buffer, &raw);
  if (err)
    return err;
  struct ext2_inode inode;
  memcpy (&inode, raw, sizeof inode);
  uint32_t seed = ext4_inode_checksum_seed (state->filesystem_seed, inum,
					    inode.i_generation);
  const uint32_t bytes = le32toh (inode.i_size);
  if (!S_ISREG (le16toh (inode.i_mode)) || !inode.i_links_count || inode.i_dtime
      || inode.i_dir_acl || le32toh (inode.i_flags) != EXT4_EXTENTS_FL
      || !bytes || bytes % state->block_size)
    return EOPNOTSUPP;

  const uint32_t blocks = bytes / state->block_size;
  if (blocks > REPLAY_MAX_ORPHAN_FILE_BLOCKS)
    return EOPNOTSUPP;
  struct orphan_file_map map = {
    .capacity = blocks * (1 + EXT4_EXTENT_MAX_DEPTH),
    .cached_group = UINT32_MAX,
  };
  map.blocks = malloc (map.capacity * sizeof *map.blocks);
  if (!map.blocks)
    return ENOMEM;
  struct replay_extent_tree tree = {
    .read = read_staged_block,
    .visit = visit_orphan_extent,
    .context = &map,
    .seed = seed,
  };
  struct ext4_extent_header header;
  memcpy (&header, inode.i_block, sizeof header);
  err = walk_replay_extents (state, &tree, inode.i_block, sizeof inode.i_block,
			     le16toh (header.depth), blocks);
  if (!err)
    {
      qsort (map.blocks, map.count, sizeof *map.blocks, compare_orphan_file_blocks);
      err = read_orphan_extent_entries (state, orphans, &map, seed);
    }
  free (map.blocks);
  if (err)
    return err;

  if (orphans->count)
    qsort (orphans->entries, orphans->count, sizeof *orphans->entries,
	   compare_orphan_entries);
  for (size_t index = 1; index < orphans->count; index++)
    if (orphans->entries[index - 1].inum == orphans->entries[index].inum)
      return EINVAL;
  return 0;
}

static error_t
stage_payloads (struct replay_state *state)
{
  if (!state->count)
    return 0;
  qsort (state->records, state->count, sizeof *state->records, compare_records);

  size_t selected = 0;
  for (size_t index = 0; index < state->count;)
    {
      const uint32_t target = state->records[index].target;
      const struct replay_record *write = NULL;
      const struct replay_record *revoke = NULL;
      do
	{
	  const struct replay_record *record = &state->records[index++];
	  if (record->data_block)
	    {
	      if (write && write->transaction == record->transaction)
		return EOPNOTSUPP;
	      write = record;
	    }
	  else
	    revoke = record;
	}
      while (index < state->count && state->records[index].target == target);
      if (write && (!revoke || write->transaction > revoke->transaction))
	state->records[selected++] = *write;
    }
  state->count = selected;
  if (!selected)
    return 0;
  state->payloads = malloc (selected * state->block_size);
  if (!state->payloads)
    return ENOMEM;

  for (size_t index = 0; index < selected; index++)
    {
      const struct replay_record *record = &state->records[index];
      unsigned char *data = state->payloads + index * state->block_size;
      error_t err = read_log_block (state, record->data_block, data);
      if (err)
	return err;
      uint32_t magic;
      memcpy (&magic, data, sizeof magic);
      if ((record->escaped && magic) || be32toh (magic) == JBD2_MAGIC_NUMBER)
	return EINVAL;
      if (record->escaped)
	{
	  magic = htobe32 (JBD2_MAGIC_NUMBER);
	  memcpy (data, &magic, sizeof magic);
	}
      err = check_payload (state, record->target, data);
      if (err)
	return err;
    }
  return check_journal_location (state);
}

static error_t
recover_free_counts (const struct replay_state *state, uint32_t *free_blocks,
		     uint32_t *free_inodes)
{
  uint64_t clusters = 0, inodes = 0;
  for (uint32_t group = 0; group < state->groups; group++)
    {
      const struct ext4_group_desc *desc = &state->descriptors[group];
      clusters += le16toh (desc->low.bg_free_blocks_count)
	| ((uint32_t) le16toh (desc->bg_free_blocks_count_hi) << 16);
      inodes += le16toh (desc->low.bg_free_inodes_count)
	| ((uint32_t) le16toh (desc->bg_free_inodes_count_hi) << 16);
    }
  uint64_t blocks = clusters << state->cluster_shift;
  if (blocks > state->blocks || inodes > le32toh (state->super.s_inodes_count))
    return EINVAL;
  *free_blocks = blocks;
  *free_inodes = inodes;
  return 0;
}

static error_t
apply_replay (struct replay_state *state, int keep_orphan_file)
{
  struct store *store = state->store;
  error_t err = store_sync (store);
  if (err)
    return err;
  if (state->log_store != store)
    {
      err = store_sync (state->log_store);
      if (err)
	return err;
    }

  uint32_t free_blocks = 0, free_inodes = 0;
  if (state->metadata_csum)
    {
      err = recover_free_counts (state, &free_blocks, &free_inodes);
      if (err)
	return err;
    }

  for (size_t index = 0; index < state->count; index++)
    {
      err = write_exact (store, (uint64_t) state->records[index].target * state->block_size,
			 state->payloads + index * state->block_size, state->block_size);
      if (err)
	return err;
    }
  if (state->journal.header.s_start)
    {
      err = store_sync (store);
      if (err)
	return err;
      state->journal.header.s_start = 0;
      state->journal.header.s_sequence = htobe32 (state->sequence + 1);
      if (state->checksummed)
	state->journal.header.s_checksum = jbd2_superblock_checksum (&state->journal.header);
      err = write_exact (state->log_store, log_offset (state, 0),
			 state->journal.bytes, state->block_size);
      if (err)
	return err;
      err = store_sync (state->log_store);
      if (err)
	return err;
    }

  struct ext2_super_block super;
  err = read_exact (store, SBLOCK_OFFS, &super, sizeof super);
  if (err)
    return err;
  super.s_feature_incompat &= ~htole32 (EXT3_FEATURE_INCOMPAT_RECOVER);
  super.s_state |= htole16 (EXT2_VALID_FS);
  if (state->metadata_csum)
    {
      if (!keep_orphan_file)
	super.s_feature_ro_compat &= ~htole32 (EXT4_FEATURE_RO_COMPAT_ORPHAN_PRESENT);
      super.s_free_blocks_count = htole32 (free_blocks);
      super.s_free_inodes_count = htole32 (free_inodes);
      super.s_checksum = ext4_superblock_checksum (&super);
    }
  size_t super_write_size = state->metadata_csum ? sizeof super : store->block_size;
  err = write_exact (store, SBLOCK_OFFS, &super, super_write_size);
  return err ? err : store_sync (store);
}

error_t
ext2fs_replay_journal (struct store *store, struct ext2_orphan_replay *orphans)
{
  if ((store->block_size != 512 && store->block_size != SBLOCK_SIZE)
      || store->size < (store_offset_t) (SBLOCK_OFFS + SBLOCK_SIZE)
      || store->num_runs != 1 || store->runs[0].start < 0
      || store->wrap_src < store->end || store->runs[0].length < store->end
      || sblock_block != SBLOCK_BLOCK)
    return EOPNOTSUPP;

  struct replay_state *state = calloc (1, sizeof *state);
  if (!state)
    return ENOMEM;
  state->store = store;
  state->log_store = external_journal_store ? external_journal_store : store;
  error_t err = read_filesystem (state);
  if (!err)
    err = read_descriptors (state);
  if (!err)
    err = read_journal (state);
  if (!err)
    {
      int dirty = le32toh (state->super.s_feature_incompat)
	& EXT3_FEATURE_INCOMPAT_RECOVER;
      int orphan_file = le32toh (state->super.s_feature_ro_compat)
	& EXT4_FEATURE_RO_COMPAT_ORPHAN_PRESENT;
      int needs_recovery = dirty || orphan_file || state->super.s_last_orphan;
      if (state->cursor && !dirty)
	err = EINVAL;
      else if (needs_recovery
	       && (diskfs_readonly || ((store->flags | state->log_store->flags)
				       & (STORE_READONLY | STORE_HARD_READONLY))))
	err = EROFS;

      if (!err && needs_recovery)
	{
	  if (state->cursor)
	    err = scan_journal (state);
	  if (!err)
	    err = stage_payloads (state);
	  if (!err)
	    err = check_orphan_file (state, orphans);
	  if (!err)
	    err = check_legacy_orphans (state, orphans);
	  if (!err && state->readonly_features && (orphans->legacy || orphans->count))
	    {
	      ext2_warning ("ext4 feature volume requires unsupported orphan cleanup");
	      err = EOPNOTSUPP;
	    }
	  if (!err && (dirty || orphan_file))
	    err = apply_replay (state, orphans->count != 0);
	  if (!err && dirty)
	    fprintf (stderr, "ext2fs: journal replay complete (%zu transactions, %zu blocks)\n",
		     state->commits, state->count);
	}
    }

  free (state->payloads);
  free (state->records);
  free (state->protected);
  free (state->map);
  free (state->metadata);
  free (state->descriptors);
  free (state);
  return err;
}
