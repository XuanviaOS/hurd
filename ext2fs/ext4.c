#include <inttypes.h>
#include <string.h>
#include "ext2fs.h"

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

error_t
ext4_check_inode (struct node *node, const struct ext2_inode *inode)
{
  const size_t low_offset = offsetof (struct ext2_inode, osd2.linux2.l_i_checksum_lo);
  const size_t old_size = EXT2_GOOD_OLD_INODE_SIZE;
  const struct ext2_inode_extra *extra = (const void *) inode + old_size;
  unsigned int extra_size = global_inode_size > old_size
    ? le16toh (extra->i_extra_isize) : 0;
  if (extra_size > global_inode_size - old_size || extra_size % 4)
    {
      ext2_warning ("invalid ext4 extra inode size at inode %" PRIu64, node->cache_id);
      return EIO;
    }

  uint32_t number = htole32 (node->cache_id);
  uint32_t seed = ext4_crc32c (ext4_checksum_seed, &number, sizeof number);
  seed = ext4_crc32c (seed, &inode->i_generation, sizeof inode->i_generation);
  uint32_t crc = ext4_crc32c_zero (seed, inode, old_size, low_offset, 2);
  uint32_t expected = le16toh (inode->osd2.linux2.l_i_checksum_lo);
  if (extra_size >= offsetof (struct ext2_inode_extra, i_ctime_extra))
    {
      crc = ext4_crc32c_zero (crc, extra, global_inode_size - old_size,
			     offsetof (struct ext2_inode_extra, i_checksum_hi), 2);
      expected |= (uint32_t) le16toh (extra->i_checksum_hi) << 16;
    }
  else
    crc = (uint16_t) ext4_crc32c (crc, extra, global_inode_size - old_size);
  if (crc != expected)
    {
      ext2_warning ("ext4 inode %" PRIu64 " checksum mismatch", node->cache_id);
      return EIO;
    }

  uint32_t flags = le32toh (inode->i_flags);
  const uint32_t supported = EXT2_SYNC_FL | EXT2_IMMUTABLE_FL | EXT2_APPEND_FL
    | EXT2_NODUMP_FL | EXT2_NOATIME_FL | EXT2_BTREE_FL | EXT2_JOURNAL_DATA_FL
    | EXT2_DIRSYNC_FL | EXT2_TOPDIR_FL | EXT4_HUGE_FILE_FL | EXT4_EXTENTS_FL;
  if ((flags & ~supported)
      || ((flags & EXT4_HUGE_FILE_FL)
	  && !EXT2_HAS_RO_COMPAT_FEATURE (sblock, EXT4_FEATURE_RO_COMPAT_HUGE_FILE))
      || ((flags & EXT2_BTREE_FL) && !S_ISDIR (le16toh (inode->i_mode))))
    {
      ext2_warning ("unsupported ext4 flags %#x at inode %" PRIu64,
		    flags, node->cache_id);
      return EOPNOTSUPP;
    }
  if (!inode->i_links_count || inode->i_dtime || inode->i_faddr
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
  size_t tail_offset = block_size - 12;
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
  else if (!ext4_get_le32 (tail) && ext4_get_le16 (tail + 4) == 12
	   && tail[6] == 0 && tail[7] == 0xde
	   && ext4_crc32c (seed, block, tail_offset) == ext4_get_le32 (tail + 8)
	   && directory_records_valid (block, tail_offset))
    return 0;

  ext2_warning ("ext4 directory block checksum or structure invalid at inode %"
		PRIu64 " offset %lu", node->cache_id, (unsigned long) position);
  return EIO;
}
