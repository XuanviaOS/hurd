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
  struct ext2_super_block super;
  unsigned int block_size;
  unsigned int inode_size;
  uint32_t blocks;
  uint32_t first;
  uint32_t groups;
  uint32_t blocks_per_group;
  uint32_t inode_table_blocks;
  uint32_t descriptor_blocks;
  uint32_t journal_inode_block;
  unsigned int journal_inode_offset;
  unsigned char inode_block[REPLAY_MAX_BLOCK_SIZE];
  struct ext2_group_desc first_group;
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
  struct ext2_group_desc group;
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

static error_t
read_filesystem (struct replay_state *state)
{
  struct ext2_super_block *super = &state->super;
  error_t err = read_exact (state->store, SBLOCK_OFFS, super, SBLOCK_SIZE);
  if (err)
    return err;

  const uint32_t recovery = EXT3_FEATURE_INCOMPAT_RECOVER;
  const uint32_t incompat = le32toh (super->s_feature_incompat);
  const uint32_t compat = le32toh (super->s_feature_compat);
  const uint32_t inode_group = le32toh (super->s_inodes_per_group);
  const uint32_t block_log = le32toh (super->s_log_block_size);
  if (super->s_magic != htole16 (EXT2_SUPER_MAGIC)
      || super->s_rev_level != htole32 (EXT2_DYNAMIC_REV)
      || (super->s_creator_os != htole32 (EXT2_OS_LINUX)
	  && super->s_creator_os != htole32 (EXT2_OS_HURD))
      || !(compat & EXT3_FEATURE_COMPAT_HAS_JOURNAL)
      || (compat & ~EXT2_FEATURE_COMPAT_SUPP)
      || (incompat & ~(EXT2_FEATURE_INCOMPAT_FILETYPE | recovery
		       | EXT4_FEATURE_INCOMPAT_EXTENTS))
      || (le32toh (super->s_feature_ro_compat) & ~EXT2_FEATURE_RO_COMPAT_SUPP)
      || super->s_journal_inum != htole32 (EXT2_JOURNAL_INO)
      || super->s_journal_dev || super->s_block_group_nr
      || super->s_blocks_count_hi || super->s_last_orphan
      || (le16toh (super->s_state) & ~EXT2_VALID_FS)
      || block_log > 2 || le32toh (super->s_log_frag_size) != block_log)
    return EOPNOTSUPP;

  state->block_size = 1024U << block_log;
  state->inode_size = le16toh (super->s_inode_size);
  state->first = le32toh (super->s_first_data_block);
  state->blocks = le32toh (super->s_blocks_count);
  state->blocks_per_group = le32toh (super->s_blocks_per_group);
  if (state->first != (block_log == 0)
      || state->blocks <= state->first + 1
      || (uint64_t) state->blocks * state->block_size > (uint64_t) state->store->size
      || !state->blocks_per_group
      || state->blocks_per_group > 8 * state->block_size
      || state->blocks_per_group != le32toh (super->s_frags_per_group)
      || inode_group < EXT2_JOURNAL_INO || inode_group > 8 * state->block_size
      || state->inode_size < EXT2_GOOD_OLD_INODE_SIZE
      || state->inode_size > state->block_size
      || (state->inode_size & (state->inode_size - 1))
      || inode_group % (state->block_size / state->inode_size))
    return EINVAL;

  state->groups = (state->blocks - state->first - 1)
    / state->blocks_per_group + 1;
  if ((uint64_t) state->groups * inode_group != le32toh (super->s_inodes_count))
    return EINVAL;
  state->inode_table_blocks = inode_group / (state->block_size / state->inode_size);
  state->descriptor_blocks = (state->groups - 1)
    / (state->block_size / sizeof (struct ext2_group_desc)) + 1;
  if (state->descriptor_blocks >= state->blocks_per_group)
    return EINVAL;
  return 0;
}

static int
group_has_super (const struct replay_state *state, uint32_t group)
{
  if (!(le32toh (state->super.s_feature_ro_compat) & EXT2_FEATURE_RO_COMPAT_SPARSE_SUPER)
      || group <= 1)
    return 1;
  static const unsigned int bases[] = {3, 5, 7};
  for (size_t index = 0; index < sizeof bases / sizeof *bases; index++)
    {
      uint32_t number = group;
      while (number % bases[index] == 0)
	number /= bases[index];
      if (number == 1)
	return 1;
    }
  return 0;
}

static uint32_t
group_reserved_blocks (const struct replay_state *state, uint32_t group)
{
  if (!group_has_super (state, group))
    return 0;
  return 1 + state->descriptor_blocks + le16toh (state->super.s_padding1);
}

static error_t
read_group (struct replay_state *state, uint32_t group)
{
  unsigned char data[REPLAY_MAX_BLOCK_SIZE];
  const unsigned int per_block = state->block_size / sizeof state->group;
  error_t err = read_block (state, state->first + 1 + group / per_block, data);
  if (err)
    return err;

  memcpy (&state->group, data + group % per_block * sizeof state->group,
	  sizeof state->group);
  const uint32_t first = state->first + group * state->blocks_per_group;
  const uint32_t length = state->blocks - first < state->blocks_per_group
    ? state->blocks - first : state->blocks_per_group;
  const uint32_t bitmap = le32toh (state->group.bg_block_bitmap);
  const uint32_t inode_bitmap = le32toh (state->group.bg_inode_bitmap);
  const uint32_t table = le32toh (state->group.bg_inode_table);
  const uint32_t reserved = group_reserved_blocks (state, group);
  if (state->inode_table_blocks >= length
      || table < first || table - first > length - state->inode_table_blocks
      || bitmap < first || bitmap - first >= length
      || inode_bitmap < first || inode_bitmap - first >= length
      || bitmap == inode_bitmap
      || (bitmap >= table && bitmap - table < state->inode_table_blocks)
      || (inode_bitmap >= table && inode_bitmap - table < state->inode_table_blocks)
      || table - first < reserved || bitmap - first < reserved
      || inode_bitmap - first < reserved)
    return EINVAL;

  err = read_block (state, bitmap, state->bitmap);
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
  if (block <= state->first || block >= state->blocks
      || state->protected_count >= 2 * state->journal_blocks)
    return EINVAL;

  const uint32_t group = (block - state->first) / state->blocks_per_group;
  const uint32_t index = (block - state->first) % state->blocks_per_group;
  error_t err;
  if (group != state->cached_group && (err = read_group (state, group)))
    return err;
  const uint32_t table = le32toh (state->group.bg_inode_table);
  if (!(state->bitmap[index / 8] & (1U << (index % 8)))
      || block == le32toh (state->group.bg_block_bitmap)
      || block == le32toh (state->group.bg_inode_bitmap)
      || (block >= table && block - table < state->inode_table_blocks)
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

static error_t
map_journal_extents (struct replay_state *state, const void *node, size_t size,
		     unsigned int depth, uint32_t end)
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
	  if (le32toh (branch.logical) != state->mapped
	      || limit <= state->mapped || limit > end || branch.child_high)
	    return EINVAL;
	  const uint32_t block = le32toh (branch.child_low);
	  error_t err = protect_journal_block (state, block);
	  if (err)
	    return err;
	  unsigned char child[REPLAY_MAX_BLOCK_SIZE];
	  err = read_block (state, block, child);
	  if (!err)
	    err = map_journal_extents (state, child, state->block_size, depth - 1,
			       limit);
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
	  if (le32toh (extent.logical) != state->mapped || extent.physical_high
	      || !length || length > 32768 || length > end - state->mapped
	      || first >= state->blocks || length > state->blocks - first)
	    return EINVAL;
	  for (unsigned int offset = 0; offset < length; offset++)
	    {
	      error_t err = map_journal_branch (state, first + offset, 0);
	      if (err)
		return err;
	    }
	}
    }
  return state->mapped == end ? 0 : EINVAL;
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

static uint32_t
journal_super_checksum (const journal_superblock_t *journal)
{
  return htobe32 (ext4_crc32c_zero (UINT32_MAX, journal, sizeof *journal,
				  offsetof (journal_superblock_t, s_checksum),
				  sizeof journal->s_checksum));
}

static error_t
read_journal (struct replay_state *state)
{
  static const unsigned char zero_uuid[16];
  error_t err = read_group (state, 0);
  if (err)
    return err;
  state->first_group = state->group;
  unsigned char inode_bitmap[REPLAY_MAX_BLOCK_SIZE];
  err = read_block (state, le32toh (state->group.bg_inode_bitmap), inode_bitmap);
  if (err)
    return err;
  if (!(inode_bitmap[(EXT2_JOURNAL_INO - 1) / 8]
	& (1U << ((EXT2_JOURNAL_INO - 1) % 8))))
    return EINVAL;
  const unsigned int offset = (EXT2_JOURNAL_INO - 1) * state->inode_size;
  state->journal_inode_block = le32toh (state->group.bg_inode_table)
    + offset / state->block_size;
  state->journal_inode_offset = offset % state->block_size;
  err = read_block (state, state->journal_inode_block, state->inode_block);
  if (err)
    return err;

  struct ext2_inode inode;
  memcpy (&inode, state->inode_block + state->journal_inode_offset, sizeof inode);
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
      memcpy (&header, inode.i_block, sizeof header);
      err = map_journal_extents (state, inode.i_block, sizeof inode.i_block,
				 le16toh (header.depth), state->journal_blocks);
      if (err)
	return err;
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

  err = read_block (state, state->map[0], state->journal.bytes);
  if (err)
    return err;
  const journal_superblock_t *journal = &state->journal.header;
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
      || memcmp (journal->s_uuid, state->super.s_uuid, sizeof journal->s_uuid)
      || (memcmp (state->super.s_journal_uuid, zero_uuid, sizeof zero_uuid)
	  && memcmp (state->super.s_journal_uuid, journal->s_uuid, sizeof zero_uuid)))
    return EOPNOTSUPP;

  state->checksummed = (incompat & JBD2_FEATURE_INCOMPAT_CSUM_V3) != 0;
  state->wide_blocks = (incompat & JBD2_FEATURE_INCOMPAT_64BIT) != 0;
  if (state->wide_blocks && !state->checksummed)
    return EOPNOTSUPP;
  if (state->checksummed)
    {
      if (journal->s_checksum_type != JBD2_CRC32C_CHKSUM)
	return EOPNOTSUPP;
      if (journal->s_checksum != journal_super_checksum (journal))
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
  if (target < state->first || target >= state->blocks)
    return EINVAL;
  const uint32_t block = target;
  if (bsearch (&block, state->protected, state->protected_count,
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
  const size_t tag_size = state->checksummed ? sizeof (journal_block_tag3_t)
    : sizeof (journal_block_tag_t);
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
      error_t err = read_block (state, state->map[record->data_block], data);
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
      error_t err = read_block (state, state->map[next_log_block (state)], data);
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
  if (target == state->journal_inode_block
      && memcmp (data + state->journal_inode_offset,
		 state->inode_block + state->journal_inode_offset, state->inode_size))
    return EOPNOTSUPP;
  if (target == state->first)
    {
      struct ext2_super_block updated;
      size_t offset = SBLOCK_OFFS % state->block_size;
      memcpy (&updated, data + offset, sizeof updated);
      updated.s_feature_incompat |= htole32 (EXT3_FEATURE_INCOMPAT_RECOVER);
      struct ext2_super_block expected = state->super;
      expected.s_free_blocks_count = updated.s_free_blocks_count;
      expected.s_free_inodes_count = updated.s_free_inodes_count;
      expected.s_wtime = updated.s_wtime;
      if (memcmp (&expected, &updated, sizeof expected))
	return EOPNOTSUPP;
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
check_journal_location (struct replay_state *state)
{
  const unsigned int per_block = state->block_size / sizeof state->group;
  const unsigned char *data = staged_block (state, le32toh (state->first_group.bg_inode_bitmap));
  if (data && !(data[(EXT2_JOURNAL_INO - 1) / 8] & (1U << ((EXT2_JOURNAL_INO - 1) % 8))))
    return EOPNOTSUPP;

  uint32_t group = 0;
  size_t index = 0;
  do
    {
      error_t err = read_group (state, group);
      if (err)
	return err;
      data = staged_block (state, state->first + 1 + group / per_block);
      if (data)
	{
	  struct ext2_group_desc updated;
	  memcpy (&updated, data + group % per_block * sizeof updated, sizeof updated);
	  if (updated.bg_inode_table != state->group.bg_inode_table
	      || updated.bg_block_bitmap != state->group.bg_block_bitmap
	      || updated.bg_inode_bitmap != state->group.bg_inode_bitmap)
	    return EOPNOTSUPP;
	}
      data = staged_block (state, le32toh (state->group.bg_block_bitmap));
      while (index < state->protected_count)
	{
	  const uint32_t relative = state->protected[index] - state->first;
	  if (relative / state->blocks_per_group != group)
	    break;
	  const uint32_t bit = relative % state->blocks_per_group;
	  if (data && !(data[bit / 8] & (1U << (bit % 8))))
	    return EOPNOTSUPP;
	  index++;
	}
      if (index == state->protected_count)
	break;
      group = (state->protected[index] - state->first) / state->blocks_per_group;
    }
  while (1);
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
      error_t err = read_block (state, state->map[record->data_block], data);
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
apply_replay (struct replay_state *state)
{
  struct store *store = state->store;
  error_t err = store_sync (store);
  if (err)
    return err;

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
	state->journal.header.s_checksum = journal_super_checksum (&state->journal.header);
      err = write_exact (store, (uint64_t) state->map[0] * state->block_size,
			 state->journal.bytes, store->block_size);
      if (err)
	return err;
      err = store_sync (store);
      if (err)
	return err;
    }

  const unsigned int sector_size = store->block_size;
  const unsigned int field = offsetof (struct ext2_super_block, s_feature_incompat);
  const uint64_t offset = SBLOCK_OFFS + field / sector_size * sector_size;
  unsigned char sector[SBLOCK_SIZE];
  err = read_exact (store, offset, sector, sector_size);
  if (err)
    return err;
  uint32_t incompat = state->super.s_feature_incompat
    & ~htole32 (EXT3_FEATURE_INCOMPAT_RECOVER);
  memcpy (sector + field % sector_size, &incompat, sizeof incompat);
  err = write_exact (store, offset, sector, sector_size);
  return err ? err : store_sync (store);
}

error_t
ext2fs_replay_journal (struct store *store)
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
  error_t err = read_filesystem (state);
  if (!err)
    err = read_journal (state);
  if (!err)
    {
      int dirty = le32toh (state->super.s_feature_incompat)
	& EXT3_FEATURE_INCOMPAT_RECOVER;
      if (state->cursor && !dirty)
	err = EINVAL;
      else if (dirty && (diskfs_readonly
			 || (store->flags & (STORE_READONLY | STORE_HARD_READONLY))))
	err = EROFS;
      else if (dirty)
	{
	  if (state->cursor)
	    err = scan_journal (state);
	  if (!err)
	    err = stage_payloads (state);
	  if (!err)
	    err = apply_replay (state);
	  if (!err)
	    fprintf (stderr, "ext2fs: journal replay complete (%zu transactions, %zu blocks)\n",
		     state->commits, state->count);
	}
    }

  free (state->payloads);
  free (state->records);
  free (state->protected);
  free (state->map);
  free (state);
  return err;
}
