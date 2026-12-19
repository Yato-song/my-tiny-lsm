#include "block/block.h"
#include "block/block_iterator.h"
#include "utils/crc32.h"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

namespace tiny_lsm {
Block::Block(size_t capacity) : capacity(capacity) {}

static void append_u16(std::vector<uint8_t> &bytes, uint16_t value) {
  bytes.push_back(static_cast<uint8_t>(value & 0xFF));
  bytes.push_back(static_cast<uint8_t>(value >> 8));
}

std::vector<uint8_t> Block::encode(bool with_hash) {
  if (offsets.size() > UINT16_MAX) {
    throw std::length_error("Block entry count exceeds uint16_t");
  }

  // [data][小端偏移表][条目数][可选 CRC32]
  std::vector<uint8_t> bytes;
  bytes.reserve(cur_size() + (with_hash ? sizeof(uint32_t) : 0));
  bytes.insert(bytes.end(), data.begin(), data.end());
  for (uint16_t offset : offsets) {
    append_u16(bytes, offset);
  }
  append_u16(bytes, static_cast<uint16_t>(offsets.size()));

  if (with_hash) {
    const uint32_t crc = crc32_compute(bytes.data(), bytes.size());
    for (int shift = 0; shift < 32; shift += 8) {
      bytes.push_back(static_cast<uint8_t>(crc >> shift));
    }
  }
  return bytes;
}

// 调用方先检查字段边界，再按 append_u16 的小端序还原整数。
static uint16_t read_u16(const std::vector<uint8_t> &bytes, size_t pos) {
  return bytes[pos] | (static_cast<uint16_t>(bytes[pos + 1]) << 8);
}

std::shared_ptr<Block> Block::decode(const std::vector<uint8_t> &encoded,
                                     bool with_hash) {
  // 空 Block 也包含条目数。先检查最小长度，避免从末尾倒推时下溢。
  const size_t crc_size = with_hash ? sizeof(uint32_t) : 0;
  if (encoded.size() < sizeof(uint16_t) + crc_size) {
    throw std::runtime_error("Block too short for entry count and checksum");
  }

  // check crc32
  const size_t payload_size = encoded.size() - crc_size;
  if (with_hash) {
    // CRC32 覆盖 data、偏移表和条目数，校验值本身不参与计算。
    uint32_t stored_crc = 0;
    for (size_t i = 0; i < crc_size; ++i) {
      stored_crc |= static_cast<uint32_t>(encoded[payload_size + i]) << (8 * i);
    }
    if (stored_crc != crc32_compute(encoded.data(), payload_size)) {
      throw std::runtime_error("Block CRC32 mismatch");
    }
  }

  // 偏移表紧挨着条目数，每项占 2 字节，表的起点也是 data 的终点。
  const size_t count_pos = payload_size - sizeof(uint16_t);
  const size_t count = read_u16(encoded, count_pos);
  const size_t offsets_size = count * sizeof(uint16_t);
  if (offsets_size > count_pos) {
    throw std::runtime_error("Block offset table exceeds payload");
  }
  const size_t data_size = count_pos - offsets_size;
  auto block = std::make_shared<Block>(payload_size);
  block->offsets.reserve(count);

  // Entry 连续存放，用长度字段推算下一条的起点，与偏移表逐项核对。
  constexpr size_t fixed_size = 2 * sizeof(uint16_t) + sizeof(uint64_t);
  size_t next_offset = 0;
  for (size_t i = 0; i < count; ++i) {
    const uint16_t offset = read_u16(encoded, data_size + i * sizeof(uint16_t));
    if (offset != next_offset || data_size - next_offset < fixed_size) {
      throw std::runtime_error("Invalid Block entry offset or truncated entry");
    }

    // 先为两个长度字段和 tranc_id 留出空间，再检查变长的 key 和 value。
    const size_t available = data_size - next_offset - fixed_size;
    const size_t key_len = read_u16(encoded, offset);
    if (key_len > available) {
      throw std::runtime_error("Block key exceeds data section");
    }
    const size_t value_len = read_u16(encoded, offset + sizeof(uint16_t) + key_len);
    if (value_len > available - key_len) {
      throw std::runtime_error("Block value exceeds data section");
    }
    next_offset += fixed_size + key_len + value_len;
    block->offsets.push_back(offset);
  }
  if (next_offset != data_size) {
    throw std::runtime_error("Unexpected bytes after Block entries");
  }

  // 保留原始字节，查询时再按偏移读取具体的 key 和 value。
  block->data.assign(encoded.begin(), encoded.begin() + data_size);
  return block;
}

std::string Block::get_first_key() {
  if (data.empty() || offsets.empty()) {
    return "";
  }

  return get_key_at(offsets.front());
}

size_t Block::get_offset_at(size_t idx) const {
  if (idx > offsets.size()) {
    throw std::runtime_error("idx out of offsets range");
  }
  return offsets[idx];
}

bool Block::add_entry(const std::string &key, const std::string &value,
                      uint64_t tranc_id, bool force_write) {
  // 强制写入可以突破容量限制，但长度、起始偏移和条目数都必须能用 16 位表示。
  if (key.size() > UINT16_MAX || value.size() > UINT16_MAX ||
      data.size() > UINT16_MAX || offsets.size() >= UINT16_MAX) {
    return false;
  }

  // cur_size() 已包含块末尾的条目数，每次写入还要给偏移表增加一项。
  const size_t entry_size = 2 * sizeof(uint16_t) + key.size() + value.size() +
                            sizeof(uint64_t);
  if (!force_write && cur_size() + entry_size + sizeof(uint16_t) > capacity) {
    return false;
  }

  // 先为完整 Entry 留出空间，避免分配失败时留下只有偏移、没有数据的记录。
  const size_t required = data.size() + entry_size;
  if (required > data.capacity()) {
    data.reserve(std::max(required, data.capacity() * 2));
  }
  offsets.push_back(static_cast<uint16_t>(data.size()));

  // [key_len][key][value_len][value][tranc_id]，所有整数按小端序写入。
  append_u16(data, static_cast<uint16_t>(key.size()));
  data.insert(data.end(), key.begin(), key.end());
  append_u16(data, static_cast<uint16_t>(value.size()));
  data.insert(data.end(), value.begin(), value.end());
  for (size_t i = 0; i < sizeof(tranc_id); ++i) {
    data.push_back(static_cast<uint8_t>(tranc_id >> (8 * i)));
  }
  return true;
}

// key 和 value 都按 [长度 2B][内容] 存放。读取后将 offset 移到下一字段，
// 用 string_view 跳过不需要的字段时无需复制内容。
static std::string_view read_field(const std::vector<uint8_t> &data,
                                   size_t &offset) {
  if (offset > data.size() || data.size() - offset < sizeof(uint16_t)) {
    throw std::runtime_error("Missing Block field length");
  }
  const size_t length = read_u16(data, offset);
  offset += sizeof(uint16_t);
  if (length > data.size() - offset) {
    throw std::runtime_error("Block field exceeds data section");
  }

  const char *start = reinterpret_cast<const char *>(data.data() + offset);
  offset += length;
  return std::string_view(start, length);
}

std::string Block::get_key_at(size_t offset) const {
  return std::string(read_field(data, offset));
}

std::string Block::get_value_at(size_t offset) const {
  read_field(data, offset); // 跳过 key，定位到 value_len
  return std::string(read_field(data, offset));
}

uint64_t Block::get_tranc_id_at(size_t offset) const {
  read_field(data, offset); // 跳过 key
  read_field(data, offset); // 跳过 value
  if (data.size() - offset < sizeof(uint64_t)) {
    throw std::runtime_error("Truncated Block transaction ID");
  }

  // 事务 ID 按小端序存放，移位前先扩展到 64 位，保留高位字节。
  uint64_t tranc_id = 0;
  for (size_t i = 0; i < sizeof(uint64_t); ++i) {
    tranc_id |= static_cast<uint64_t>(data[offset + i]) << (8 * i);
  }
  return tranc_id;
}

// 比较指定偏移量处的key与目标key
int Block::compare_key_at(size_t offset, const std::string &target) const {
  std::string key = get_key_at(offset);
  return key.compare(target);
}

// 二分查找传入同一 key 的最左侧索引，后续版本按事务 ID 降序排列。
int Block::adjust_idx_by_tranc_id(size_t idx, uint64_t tranc_id) {
  if (idx >= offsets.size()) {
    return -1;
  }

  // 事务 ID 为 0 表示读取最新版本。
  if (tranc_id == 0) {
    return static_cast<int>(idx);
  }

  // 向右跳过比查询事务更新的版本，遇到下一个 key 就停止。
  const auto key = get_key_at(offsets[idx]);
  do {
    if (get_tranc_id_at(offsets[idx]) <= tranc_id) {
      return static_cast<int>(idx);
    }
    ++idx;
  } while (is_same_key(idx, key));
  return -1;
}

bool Block::is_same_key(size_t idx, const std::string &target_key) const {
  if (idx >= offsets.size()) {
    return false; // 索引超出范围
  }
  return get_key_at(offsets[idx]) == target_key;
}

// 使用二分查找获取value
// 要求在插入数据时有序插入
std::optional<std::string> Block::get_value_binary(const std::string &key,
                                                   uint64_t tranc_id) {
  auto idx = get_idx_binary(key, tranc_id);
  if (!idx.has_value()) {
    return std::nullopt;
  }

  return get_value_at(offsets[*idx]);
}

std::optional<size_t> Block::get_idx_binary(const std::string &key,
                                            uint64_t tranc_id) {
  if (offsets.empty()) {
    return std::nullopt;
  }

  // 相等时继续向左收缩，确保找到该 key 的第一个版本。
  size_t l = 0;
  size_t r = offsets.size() - 1;
  while (l < r) {
    size_t mid = l + (r - l) / 2;
    if (compare_key_at(offsets[mid], key) < 0) {
      l = mid + 1;
    } else {
      r = mid;
    }
  }

  if (!is_same_key(l, key)) {
    return std::nullopt;
  }

  // 找到key的最左entry，继续校验tranc_id
  const int idx = adjust_idx_by_tranc_id(l, tranc_id);
  if (idx == -1) {
    return std::nullopt;
  }
  return static_cast<size_t>(idx);
}

std::optional<
    std::pair<std::shared_ptr<BlockIterator>, std::shared_ptr<BlockIterator>>>
Block::iters_preffix(uint64_t tranc_id, const std::string &preffix) {
  // 用目标前缀比较 key 的前几个字节，正值表示当前 key 太小。
  const std::string_view prefix = preffix;
  return get_monotony_predicate_iters(tranc_id, [prefix](std::string_view key) {
    return prefix.compare(key.substr(0, prefix.size()));
  });
}

// 按 key 升序，谓词结果依次为正、零、负。两次二分定位零值区间 [first, limit)。
std::optional<
    std::pair<std::shared_ptr<BlockIterator>, std::shared_ptr<BlockIterator>>>
Block::get_monotony_predicate_iters(
    uint64_t tranc_id, std::function<int(const std::string &)> predicate) {
  const auto first = std::partition_point(
      offsets.begin(), offsets.end(),
      [&](uint16_t offset) { return predicate(get_key_at(offset)) > 0; });
  const auto limit = std::partition_point(
      first, offsets.end(),
      [&](uint16_t offset) { return predicate(get_key_at(offset)) == 0; });
  if (first == limit) {
    return std::nullopt;
  }

  // 两端都跳过不可见版本，保证 ++ 能到达尾迭代器。重合时区间内没有可见记录。
  auto block = shared_from_this();
  auto begin_it = std::make_shared<BlockIterator>(
      block, first - offsets.begin(), tranc_id);
  auto end_it = std::make_shared<BlockIterator>(
      block, limit - offsets.begin(), tranc_id);
  if (*begin_it == *end_it) {
    return std::nullopt;
  }
  return std::make_pair(begin_it, end_it);
}

Block::Entry Block::get_entry_at(size_t offset) const {
  Entry entry;
  entry.key = get_key_at(offset);
  entry.value = get_value_at(offset);
  entry.tranc_id = get_tranc_id_at(offset);
  return entry;
}

size_t Block::size() const { return offsets.size(); }

size_t Block::cur_size() const {
  return data.size() + offsets.size() * sizeof(uint16_t) + sizeof(uint16_t);
}

bool Block::is_empty() const { return offsets.empty(); }

BlockIterator Block::begin(uint64_t tranc_id) {
  // 迭代器持有 Block 的共享所有权，构造时会跳过开头不可见的版本。
  return BlockIterator(shared_from_this(), 0, tranc_id);
}

BlockIterator Block::end() {
  // 尾后位置与 begin 属于同一个 Block，索引等于条目数。
  return BlockIterator(shared_from_this(), size(), 0);
}
} // namespace tiny_lsm
