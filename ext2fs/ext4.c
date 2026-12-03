#include <inttypes.h>
#include <string.h>
#include "ext2fs.h"
#include "jbd2_format.h"

uint16_t
ext4_get_le16 (const void *data)
{
  uint16_t value;
  memcpy (&value, data, sizeof value);
  return le16toh (value);
}

uint32_t
ext4_get_le32 (const void *data)
{
  uint32_t value;
  memcpy (&value, data, sizeof value);
  return le32toh (value);
}

uint32_t
ext4_crc32c (uint32_t crc, const void *data, size_t length)
{
  static const uint32_t table[] = {
    0x00000000, 0x105ec76f, 0x20bd8ede, 0x30e349b1,
    0x417b1dbc, 0x5125dad3, 0x61c69362, 0x7198540d,
    0x82f63b78, 0x92a8fc17, 0xa24bb5a6, 0xb21572c9,
    0xc38d26c4, 0xd3d3e1ab, 0xe330a81a, 0xf36e6f75,
  };
  const unsigned char *bytes = data;
  while (length--)
    {
      crc ^= *bytes++;
      crc = table[crc & 15] ^ (crc >> 4);
      crc = table[crc & 15] ^ (crc >> 4);
    }
  return crc;
}

uint32_t
ext4_crc32c_zero (uint32_t crc, const void *data, size_t length,
		 size_t offset, size_t field_size)
{
  const uint32_t zero = 0;
  const char *bytes = data;
  crc = ext4_crc32c (crc, bytes, offset);
  crc = ext4_crc32c (crc, &zero, field_size);
  offset += field_size;
  return ext4_crc32c (crc, bytes + offset, length - offset);
}

uint32_t
ext4_superblock_checksum (const struct ext2_super_block *super)
{
  return htole32 (ext4_crc32c (UINT32_MAX, super,
			      offsetof (struct ext2_super_block, s_checksum)));
}

uint16_t
ext4_group_checksum (uint32_t seed, uint32_t group, size_t stride,
		     const struct ext2_group_desc *desc)
{
  uint32_t number = htole32 (group);
  uint32_t crc = ext4_crc32c (seed, &number, sizeof number);
  return ext4_crc32c_zero (crc, desc, stride,
			  offsetof (struct ext2_group_desc, bg_checksum), 2);
}

uint32_t
ext4_bitmap_checksum (const struct ext2_group_desc *desc, size_t stride,
		      int inode)
{
  uint32_t crc = le16toh (inode ? desc->bg_inode_bitmap_csum
			       : desc->bg_block_bitmap_csum);
  if (stride == sizeof (struct ext4_group_desc))
    {
      const struct ext4_group_desc *wide = (const void *) desc;
      crc |= (uint32_t) le16toh (inode ? wide->bg_inode_bitmap_csum_hi
				: wide->bg_block_bitmap_csum_hi) << 16;
    }
  return crc;
}

int
ext4_group_has_super (const struct ext2_super_block *super, uint32_t group)
{
  if (!(le32toh (super->s_feature_ro_compat) & EXT2_FEATURE_RO_COMPAT_SPARSE_SUPER)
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

static size_t
allocation_bitmap_csum_size (int inode)
{
  return le32toh (inode ? sblock->s_inodes_per_group
		  : sblock->s_blocks_per_group) / 8;
}

void
ext4_update_allocation_bitmap (uint32_t group, struct ext2_group_desc *desc,
			       const unsigned char *bitmap, int inode)
{
  if (!ext4_metadata_csum)
    return;

  uint32_t crc = ext4_crc32c (ext4_checksum_seed, bitmap,
			    allocation_bitmap_csum_size (inode));
  uint16_t *low = inode ? &desc->bg_inode_bitmap_csum : &desc->bg_block_bitmap_csum;
  *low = htole16 (crc);
  if (group_desc_stride == sizeof (struct ext4_group_desc))
    {
      struct ext4_group_desc *wide = (void *) desc;
      uint16_t *high = inode ? &wide->bg_inode_bitmap_csum_hi
		: &wide->bg_block_bitmap_csum_hi;
      *high = htole16 (crc >> 16);
    }
  desc->bg_checksum = htole16 (ext4_group_checksum (ext4_checksum_seed, group,
						  group_desc_stride, desc));
}

static void
mark_group_blocks (unsigned char *bitmap, uint64_t first, uint64_t last,
		   uint64_t block, uint32_t count)
{
  uint64_t end = block + count;
  if (block < first)
    block = first;
  if (end > last)
    end = last;
  for (; block < end; block++)
    {
      uint32_t bit = block - first;
      bitmap[bit / 8] |= 1U << (bit % 8);
    }
}

static int
initialize_allocation_bitmap (uint32_t group, const struct ext2_group_desc *desc,
			      unsigned char *bitmap, int inode)
{
  uint32_t useful = le32toh (sblock->s_inodes_per_group);
  uint32_t expected = le16toh (desc->bg_free_inodes_count);
  memset (bitmap, 0, block_size);
  if (!inode)
    {
      uint32_t per_group = le32toh (sblock->s_blocks_per_group);
      uint64_t first = le32toh (sblock->s_first_data_block) + (uint64_t) group * per_group;
      uint64_t last = first + per_group;
      uint32_t blocks = le32toh (sblock->s_blocks_count);
      if (last > blocks)
	last = blocks;
      useful = last - first;
      expected = le16toh (desc->bg_free_blocks_count);
      if (ext4_group_has_super (sblock, group))
	{
	  uint32_t reserved = 1 + db_per_group + le16toh (sblock->s_padding1);
	  if (reserved > useful)
	    return 0;
	  mark_group_blocks (bitmap, first, last, first, reserved);
	}

      for (uint32_t number = 0; number < groups_count; number++)
	{
	  const struct ext2_group_desc *owner = group_desc (number);
	  mark_group_blocks (bitmap, first, last, le32toh (owner->bg_block_bitmap), 1);
	  mark_group_blocks (bitmap, first, last, le32toh (owner->bg_inode_bitmap), 1);
	  mark_group_blocks (bitmap, first, last, le32toh (owner->bg_inode_table), itb_per_group);
	}
    }

  mark_group_blocks (bitmap, 0, block_size * 8, useful, block_size * 8 - useful);
  uint32_t free = 0;
  for (size_t index = 0; index < block_size; index++)
    free += 8 - __builtin_popcount (bitmap[index]);
  return free == expected;
}

unsigned char *
ext2_allocation_bitmap (uint32_t group, struct ext2_group_desc *desc,
			int inode, int allocate)
{
  block_t block = le32toh (inode ? desc->bg_inode_bitmap : desc->bg_block_bitmap);
  unsigned char *bitmap = disk_cache_block_ref (block);
  if (!ext4_metadata_csum)
    return bitmap;

  uint16_t uninit = inode ? EXT4_BG_INODE_UNINIT : EXT4_BG_BLOCK_UNINIT;
  if (!(le16toh (desc->bg_flags) & uninit))
    {
      uint32_t crc = ext4_crc32c (ext4_checksum_seed, bitmap,
				allocation_bitmap_csum_size (inode));
      if (group_desc_stride == sizeof (struct ext2_group_desc))
	crc &= UINT16_MAX;
      if (crc == ext4_bitmap_checksum (desc, group_desc_stride, inode))
	return bitmap;
    }
  else if (allocate && group != 0)
    {
      unsigned char initial[block_size];
      if (initialize_allocation_bitmap (group, desc, initial, inode))
	{
	  diskfs_transaction_t *txn = journal_thread_transaction ();
	  if (journal_get_write_access (txn, block)
	      || journal_get_write_access (txn, bptr_block (desc)))
	    {
	      disk_cache_block_deref (bitmap);
	      return NULL;
	    }
	  memcpy (bitmap, initial, block_size);
	  desc->bg_flags &= htole16 (~uninit);
	  ext4_update_allocation_bitmap (group, desc, bitmap, inode);
	  disk_cache_block_ref_ptr (bitmap);
	  record_global_poke (bitmap);
	  disk_cache_block_ref_ptr (desc);
	  record_global_poke (desc);
	  return bitmap;
	}
    }

  disk_cache_block_deref (bitmap);
  ext2_error ("invalid ext4 %s bitmap for group %u", inode ? "inode" : "block", group);
  return NULL;
}

uint32_t
jbd2_superblock_checksum (const journal_superblock_t *journal)
{
  return htobe32 (ext4_crc32c_zero (UINT32_MAX, journal, sizeof *journal,
				   offsetof (journal_superblock_t, s_checksum),
				   sizeof journal->s_checksum));
}

uint32_t
ext4_inode_checksum_seed (uint32_t filesystem_seed, uint32_t inum,
			 uint32_t disk_generation)
{
  uint32_t number = htole32 (inum);
  uint32_t seed = ext4_crc32c (filesystem_seed, &number, sizeof number);
  return ext4_crc32c (seed, &disk_generation, sizeof disk_generation);
}

static error_t
ext4_calculate_inode_checksum (const struct ext2_inode *inode, size_t inode_size,
			       uint32_t seed, uint32_t *checksum, int *has_high)
{
  const size_t low_offset = offsetof (struct ext2_inode, osd2.linux2.l_i_checksum_lo);
  const size_t old_size = EXT2_GOOD_OLD_INODE_SIZE;
  if (inode_size < old_size || (inode_size > old_size && inode_size - old_size < 2))
    return EIO;
  const struct ext2_inode_extra *extra = (const void *) inode + old_size;
  unsigned int extra_size = inode_size > old_size
    ? le16toh (extra->i_extra_isize) : 0;
  if (extra_size > inode_size - old_size || extra_size % 4)
    return EIO;

  uint32_t crc = ext4_crc32c_zero (seed, inode, old_size, low_offset, 2);
  *has_high = extra_size >= offsetof (struct ext2_inode_extra, i_ctime_extra);
  if (*has_high)
    crc = ext4_crc32c_zero (crc, extra, inode_size - old_size,
			   offsetof (struct ext2_inode_extra, i_checksum_hi), 2);
  else
    crc = (uint16_t) ext4_crc32c (crc, extra, inode_size - old_size);
  *checksum = crc;
  return 0;
}

error_t
ext4_check_inode_checksum (const struct ext2_inode *inode, size_t inode_size,
			   uint32_t filesystem_seed, uint32_t inum,
			   uint32_t *inode_seed)
{
  uint32_t seed = ext4_inode_checksum_seed (filesystem_seed, inum,
					  inode->i_generation);
  uint32_t crc;
  int has_high;
  error_t err = ext4_calculate_inode_checksum (inode, inode_size, seed, &crc,
					      &has_high);
  if (err)
    return err;
  uint32_t expected = le16toh (inode->osd2.linux2.l_i_checksum_lo);
  if (has_high)
    {
      const struct ext2_inode_extra *extra =
	(const void *) inode + EXT2_GOOD_OLD_INODE_SIZE;
      expected |= (uint32_t) le16toh (extra->i_checksum_hi) << 16;
    }
  if (crc != expected)
    return EBADMSG;
  *inode_seed = seed;
  return 0;
}

uint32_t
ext4_update_inode_checksum (struct ext2_inode *inode, uint32_t inum)
{
  uint32_t seed = ext4_inode_checksum_seed (ext4_checksum_seed, inum,
					  inode->i_generation);
  uint32_t crc;
  int has_high;
  error_t err = ext4_calculate_inode_checksum (inode, global_inode_size, seed,
					      &crc, &has_high);
  assert_perror_backtrace (err);
  inode->osd2.linux2.l_i_checksum_lo = htole16 (crc);
  if (has_high)
    {
      struct ext2_inode_extra *extra =
	(void *) inode + EXT2_GOOD_OLD_INODE_SIZE;
      extra->i_checksum_hi = htole16 (crc >> 16);
    }
  return seed;
}

error_t
ext4_check_inode (struct node *node, const struct ext2_inode *inode,
		 const struct lookup_context *context)
{
  uint32_t seed;
  if (ext4_check_inode_checksum (inode, global_inode_size, ext4_checksum_seed,
				node->cache_id, &seed))
    {
      ext2_warning ("ext4 inode %" PRIu64 " checksum mismatch", node->cache_id);
      return EIO;
    }

  uint32_t flags = le32toh (inode->i_flags);
  const uint32_t supported = EXT2_SYNC_FL | EXT2_IMMUTABLE_FL | EXT2_APPEND_FL
    | EXT2_NODUMP_FL | EXT2_NOATIME_FL | EXT2_BTREE_FL | EXT2_JOURNAL_DATA_FL
    | EXT2_DIRSYNC_FL | EXT2_TOPDIR_FL | EXT4_HUGE_FILE_FL | EXT4_EXTENTS_FL
    | EXT4_INLINE_DATA_FL;
  if ((flags & ~supported)
      || ((flags & EXT4_HUGE_FILE_FL)
	  && !EXT2_HAS_RO_COMPAT_FEATURE (sblock, EXT4_FEATURE_RO_COMPAT_HUGE_FILE))
      || ((flags & EXT4_INLINE_DATA_FL)
	  && (!EXT2_HAS_INCOMPAT_FEATURE (sblock, EXT4_FEATURE_INCOMPAT_INLINE_DATA)
	      || !diskfs_hard_readonly
	      || (flags & (EXT4_EXTENTS_FL | EXT2_BTREE_FL | EXT4_HUGE_FILE_FL))))
      || ((flags & EXT2_BTREE_FL) && !S_ISDIR (le16toh (inode->i_mode))))
    {
      ext2_warning ("unsupported ext4 flags %#x at inode %" PRIu64,
		    flags, node->cache_id);
      return EOPNOTSUPP;
    }
  int newly_allocated = context && context->newly_allocated;
  int recovering_orphan = context && context->recovering_orphan;
  if ((newly_allocated ? (inode->i_mode || inode->i_links_count)
		       : !inode->i_mode)
      || (!recovering_orphan && (inode->i_dtime
				 || (!newly_allocated && !inode->i_links_count)))
      || inode->i_faddr
      || inode->osd2.linux2.l_i_file_acl_high)
    return EIO;

  diskfs_node_disknode (node)->info.i_checksum_seed = seed;
  return 0;
}

static int
directory_records_valid (const unsigned char *block, size_t size)
{
  for (size_t offset = 0; offset < size;)
    {
      if (size - offset < 8)
	return 0;
      const unsigned char *record = block + offset;
      uint32_t inum = ext4_get_le32 (record);
      unsigned int length = ext4_get_le16 (record + 4);
      unsigned int name_length = record[6];
      if (length < EXT2_DIR_REC_LEN (name_length) || length % 4
	  || length > size - offset || inum > le32toh (sblock->s_inodes_count)
	  || (inum && (!name_length || record[7] >= EXT2_FT_MAX
		       || memchr (record + 8, 0, name_length)
		       || memchr (record + 8, '/', name_length))))
	return 0;
      offset += length;
    }
  return 1;
}

error_t
ext4_inline_directory (struct node *node, const unsigned char *head,
		       size_t head_size, const unsigned char *tail,
		       size_t tail_size, unsigned char *block)
{
  if (head_size < 4)
    return EIO;
  uint32_t parent = ext4_get_le32 (head);
  if (!parent || parent > le32toh (sblock->s_inodes_count)
      || !directory_records_valid (head + 4, head_size - 4)
      || !directory_records_valid (tail, tail_size))
    return EIO;

  struct ext2_dir_entry_2 *dot = (void *) block;
  dot->inode = htole32 (node->cache_id);
  dot->rec_len = htole16 (EXT2_DIR_REC_LEN (1));
  dot->name_len = 1;
  dot->file_type = EXT2_FT_DIR;
  dot->name[0] = '.';
  struct ext2_dir_entry_2 *dotdot = (void *) (block + EXT2_DIR_REC_LEN (1));
  dotdot->inode = htole32 (parent);
  dotdot->rec_len = htole16 (EXT2_DIR_REC_LEN (2));
  dotdot->name_len = 2;
  dotdot->file_type = EXT2_FT_DIR;
  memcpy (dotdot->name, "..", 2);

  const unsigned char *parts[] = { head + 4, tail };
  const size_t sizes[] = { head_size - 4, tail_size };
  size_t limit = block_size - EXT4_DIR_TAIL_SIZE;
  size_t used = EXT2_DIR_REC_LEN (1) + EXT2_DIR_REC_LEN (2);
  struct ext2_dir_entry_2 *last = dotdot;
  for (size_t part = 0; part < 2; part++)
    for (size_t offset = 0; offset < sizes[part];)
      {
	const unsigned char *record = parts[part] + offset;
	if (ext4_get_le32 (record))
	  {
	    size_t length = EXT2_DIR_REC_LEN (record[6]);
	    if (length > limit - used
		|| (record[8] == '.' && (record[6] == 1
		    || (record[6] == 2 && record[9] == '.'))))
	      return EIO;
	    last = (void *) (block + used);
	    memcpy (last, record, 8 + record[6]);
	    last->rec_len = htole16 (length);
	    used += length;
	  }
	offset += ext4_get_le16 (record + 4);
      }
  last->rec_len = htole16 (le16toh (last->rec_len) + limit - used);
  ext4_update_directory_block (node, block);
  return 0;
}

static int
directory_index_valid (const unsigned char *block, size_t offset, uint32_t seed)
{
  unsigned int limit = ext4_get_le16 (block + offset);
  unsigned int count = ext4_get_le16 (block + offset + 2);
  if (!count || count > limit || limit != (block_size - offset - 8) / 8)
    return 0;
  const unsigned char *tail = block + offset + limit * 8;
  uint32_t crc = ext4_crc32c (seed, block, offset + count * 8);
  return !ext4_get_le32 (tail)
    && ext4_crc32c_zero (crc, tail, 8, 4, 4) == ext4_get_le32 (tail + 4);
}

error_t
ext4_check_directory_block (struct node *node, const void *data,
			    vm_offset_t position)
{
  const unsigned char *block = data;
  const struct ext2_inode_info *info = &diskfs_node_disknode (node)->info;
  size_t tail_offset = block_size - EXT4_DIR_TAIL_SIZE;
  const unsigned char *tail = block + tail_offset;
  uint32_t seed = info->i_checksum_seed;

  if ((info->i_flags & EXT2_BTREE_FL) && position == 0)
    {
      if (ext4_get_le16 (block + 4) == 12
	  && ext4_get_le16 (block + 16) == block_size - 12
	  && !ext4_get_le32 (block + 24) && block[29] == 8
	  && directory_index_valid (block, 32, seed)
	  && directory_records_valid (block, block_size))
	return 0;
    }
  else if ((info->i_flags & EXT2_BTREE_FL)
	   && !ext4_get_le32 (block) && ext4_get_le16 (block + 4) == block_size)
    {
      if (directory_index_valid (block, 8, seed)
	  && directory_records_valid (block, block_size))
	return 0;
    }
  else if (!ext4_get_le32 (tail) && ext4_get_le16 (tail + 4) == EXT4_DIR_TAIL_SIZE
	   && tail[6] == 0 && tail[7] == 0xde
	   && ext4_crc32c (seed, block, tail_offset) == ext4_get_le32 (tail + 8)
	   && directory_records_valid (block, tail_offset))
    return 0;

  ext2_warning ("ext4 directory block checksum or structure invalid at inode %"
		PRIu64 " offset %lu", node->cache_id, (unsigned long) position);
  return EIO;
}

void
ext4_update_directory_block (struct node *node, void *data)
{
  size_t tail_offset = block_size - EXT4_DIR_TAIL_SIZE;
  unsigned char *tail = (unsigned char *) data + tail_offset;
  uint32_t seed = diskfs_node_disknode (node)->info.i_checksum_seed;
  uint32_t checksum = htole32 (ext4_crc32c (seed, data, tail_offset));
  memset (tail, 0, EXT4_DIR_TAIL_SIZE);
  tail[4] = EXT4_DIR_TAIL_SIZE;
  tail[7] = 0xde;
  memcpy (tail + 8, &checksum, sizeof (checksum));
}
