#include "block/blockmeta.h"
#include <cstring>
#include <functional>
#include <stdexcept>
#include <string_view>

namespace tiny_lsm {
BlockMeta::BlockMeta() : offset(0), first_key(""), last_key("") {}

BlockMeta::BlockMeta(size_t offset, const std::string &first_key,
                     const std::string &last_key)
    : offset(offset), first_key(first_key), last_key(last_key) {}

namespace {
constexpr size_t header_and_hash_size = 2 * sizeof(uint32_t);
constexpr size_t fixed_entry_size = sizeof(uint32_t) + 2 * sizeof(uint16_t);

// 沿用 SST 的校验格式：只计算 MetaEntry 数组的哈希，取低 32 位。
uint32_t metadata_hash(const std::vector<uint8_t> &metadata) {
  const auto *start = reinterpret_cast<const char *>(metadata.data() + sizeof(uint32_t));
  const std::string_view entries(start, metadata.size() - header_and_hash_size);
  return static_cast<uint32_t>(std::hash<std::string_view>{}(entries));
}
} // namespace

void BlockMeta::encode_meta_to_slice(std::vector<BlockMeta> &meta_entries,
                                     std::vector<uint8_t> &metadata) {
  // 写入前检查所有字段，避免窄化转换截断长度或偏移，也避免留下半段编码。
  if (meta_entries.size() > UINT32_MAX) {
    throw std::length_error("Too many BlockMeta entries");
  }
  size_t total_size = header_and_hash_size;
  for (const auto &meta : meta_entries) {
    if (meta.offset > UINT32_MAX || meta.first_key.size() > UINT16_MAX ||
        meta.last_key.size() > UINT16_MAX) {
      throw std::length_error("BlockMeta offset or key length exceeds format limit");
    }
    const size_t entry_size =
        fixed_entry_size + meta.first_key.size() + meta.last_key.size();
    if (entry_size > metadata.max_size() - total_size) {
      throw std::length_error("Metadata section too large");
    }
    total_size += entry_size;
  }

  metadata.resize(total_size);
  uint8_t *ptr = metadata.data();
  const auto write_key = [&ptr](const std::string &key) {
    const auto length = static_cast<uint16_t>(key.size());
    std::memcpy(ptr, &length, sizeof(length));
    ptr += sizeof(length);
    std::memcpy(ptr, key.data(), length);
    ptr += length;
  };

  // [条目数][偏移量、首 key、尾 key] ... [哈希值]
  const auto count = static_cast<uint32_t>(meta_entries.size());
  std::memcpy(ptr, &count, sizeof(count));
  ptr += sizeof(count);
  for (const auto &meta : meta_entries) {
    const auto offset = static_cast<uint32_t>(meta.offset);
    std::memcpy(ptr, &offset, sizeof(offset));
    ptr += sizeof(offset);
    write_key(meta.first_key);
    write_key(meta.last_key);
  }
  const uint32_t hash = metadata_hash(metadata);
  std::memcpy(ptr, &hash, sizeof(hash));
}

std::vector<BlockMeta>
BlockMeta::decode_meta_from_slice(const std::vector<uint8_t> &metadata) {
  if (metadata.size() < header_and_hash_size) {
    throw std::runtime_error("Invalid metadata size");
  }

  // 直接从末尾取校验值，先验证数据，再解析变长字段。
  const uint8_t *end = metadata.data() + metadata.size() - sizeof(uint32_t);
  uint32_t stored_hash;
  std::memcpy(&stored_hash, end, sizeof(stored_hash));
  if (stored_hash != metadata_hash(metadata)) {
    throw std::runtime_error("Metadata hash mismatch");
  }

  const uint8_t *ptr = metadata.data();
  uint32_t count;
  std::memcpy(&count, ptr, sizeof(count));
  ptr += sizeof(count);
  // 条目数不在哈希覆盖范围内。即使两个 key 都为空，每条也至少需要 8 字节。
  if (count > (metadata.size() - header_and_hash_size) / fixed_entry_size) {
    throw std::runtime_error("Invalid BlockMeta entry count");
  }

  // end 指向哈希起点，任何字段都不能读入校验区。
  const auto read_key = [&ptr, end](std::string &key) {
    uint16_t length;
    if (static_cast<size_t>(end - ptr) < sizeof(length)) {
      throw std::runtime_error("Missing BlockMeta key length");
    }
    std::memcpy(&length, ptr, sizeof(length));
    ptr += sizeof(length);
    if (length > end - ptr) {
      throw std::runtime_error("Truncated BlockMeta key");
    }
    key.assign(reinterpret_cast<const char *>(ptr), length);
    ptr += length;
  };

  std::vector<BlockMeta> entries;
  entries.reserve(count);
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t offset;
    if (static_cast<size_t>(end - ptr) < sizeof(offset)) {
      throw std::runtime_error("Truncated BlockMeta offset");
    }
    std::memcpy(&offset, ptr, sizeof(offset));
    ptr += sizeof(offset);
    auto &meta = entries.emplace_back();
    meta.offset = offset;
    read_key(meta.first_key);
    read_key(meta.last_key);
  }
  if (ptr != end) {
    throw std::runtime_error("Unexpected bytes after BlockMeta entries");
  }
  return entries;
}
} // namespace tiny_lsm
