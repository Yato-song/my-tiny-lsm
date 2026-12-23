#include "sst/sst.h"
#include "config/config.h"
#include "consts.h"
#include "sst/sst_iterator.h"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <stdexcept>

namespace tiny_lsm {

// Magic byte identifying a WiscKey SST footer
static constexpr uint8_t WISCKEY_MAGIC = 0x4B;
// Old footer size (24 bytes)
static constexpr size_t OLD_FOOTER_SIZE =
    sizeof(uint32_t) * 2 + sizeof(uint64_t) * 2;
// New WiscKey footer size (26 bytes)
static constexpr size_t WISCKEY_FOOTER_SIZE = OLD_FOOTER_SIZE + 2;

// **************************************************
// SST
// **************************************************

std::shared_ptr<SST> SST::open(size_t sst_id, FileObj file,
                               std::shared_ptr<BlockCache> block_cache,
                               std::shared_ptr<VLog> vlog) {
  // TODO: Lab 3.6 打开一个SST文件, 返回一个描述类
  // ? 步骤:
  // ?   0. 检测文件末尾 magic byte 判断是否为 WiscKey 格式 (WISCKEY_MAGIC = 0x4B)
  // ?      footer 共 24 字节 (老格式) 或 26 字节 (WiscKey, 末尾多 storage_mode + magic)
  // ?   1. 从文件末尾读取 footer: meta_block_offset, bloom_offset, min_tranc_id, max_tranc_id
  // ?      如为 WiscKey 格式, 还需读取 storage_mode_
  // ?   2. 读取并解码 Bloom Filter (bloom_offset ~ meta_block_offset 之间)
  // ?   3. 读取并解码元数据块 (meta_block_offset ~ bloom_offset 之间)
  // ?      调用 BlockMeta::decode_meta_from_slice
  // ?   4. 设置 first_key 和 last_key
  // ?   注: vlog 用于 WiscKey 模式下的 value 读取, 直接赋值给 sst->vlog_

  // 与 build() 的写入顺序一致，一次读出普通 SST 的 24 字节文件尾。
  const size_t file_size = file.size();
  if (file_size < OLD_FOOTER_SIZE) {
    throw std::runtime_error("SST file too short for footer");
  }
  const size_t footer_offset = file_size - OLD_FOOTER_SIZE;
  const auto footer = file.read_to_slice(footer_offset, OLD_FOOTER_SIZE);
  auto sst = std::make_shared<SST>();
  size_t pos = 0;
  const auto read_field = [&](auto &field) {
    std::memcpy(&field, footer.data() + pos, sizeof(field));
    pos += sizeof(field);
  };
  // 解析 Extra 信息
  read_field(sst->meta_block_offset);
  read_field(sst->bloom_offset);
  read_field(sst->min_tranc_id_);
  read_field(sst->max_tranc_id_);

  // 元数据区为 [meta_block_offset, bloom_offset)，先检查边界再计算长度。
  const size_t meta_start = sst->meta_block_offset;
  const size_t meta_end = sst->bloom_offset;
  if (meta_start == 0 || meta_start >= meta_end || meta_end > footer_offset) {
    throw std::runtime_error("Invalid SST metadata offsets");
  }
  const auto metadata = file.read_to_slice(meta_start, meta_end - meta_start);
  sst->meta_entries = BlockMeta::decode_meta_from_slice(metadata);

  // 第一块从文件开头开始，各块偏移必须递增，且全部位于元数据区之前。
  const auto &entries = sst->meta_entries;
  if (entries.empty() || entries.front().offset != 0) {
    throw std::runtime_error("Missing or invalid first SST block");
  }
  for (size_t i = 1; i < entries.size(); ++i) {
    if (entries[i].offset <= entries[i - 1].offset || entries[i].offset >= meta_start) {
      throw std::runtime_error("Invalid SST block offset");
    }
  }

  // 打开时只加载索引，保留文件句柄供后续按需读取 Block。
  sst->first_key = entries.front().first_key;
  sst->last_key = entries.back().last_key;
  sst->sst_id = sst_id;
  sst->file = std::move(file);
  sst->block_cache = std::move(block_cache);
  return sst;
}

void SST::del_sst() { file.del_file(); }

std::shared_ptr<Block> SST::read_block(int64_t block_idx) {
  // find_block_idx 未命中时返回 -1，先检查索引再访问偏移表。
  if (block_idx < 0 || static_cast<size_t>(block_idx) >= meta_entries.size()) {
    return nullptr;
  }

  // 旧缓存接口使用 int，超出范围时直接读盘，避免截断后误命中其他 SST。
  const bool cacheable = block_cache && sst_id <= std::numeric_limits<int>::max() &&
                         block_idx <= std::numeric_limits<int>::max();
  if (cacheable) {
    if (auto hit = block_cache->get(sst_id, block_idx)) {
      return hit;
    }
  }

  const size_t idx = static_cast<size_t>(block_idx);
  const size_t start = meta_entries[idx].offset;
  const size_t end = idx + 1 < meta_entries.size()
                         ? meta_entries[idx + 1].offset
                         : meta_block_offset;

  // [start, end) 包含块末尾的 CRC32，由 decode 校验后还原 Block。
  const auto bytes = file.read_to_slice(start, end - start);
  auto decoded = Block::decode(bytes, true);
  if (cacheable && decoded) {
    block_cache->put(sst_id, block_idx, decoded);
  }
  return decoded;
}

int64_t SST::find_block_idx(const std::string &key) {
  // TODO: Lab 3.6 二分查找
  // ? 先用布隆过滤器快速排除 (bloom_filter->possibly_contains(key))
  // ? 再在 meta_entries 上二分查找: first_key <= key <= last_key
  // ? 若未找到合适 block 返回 -1

  // 在左闭右开区间 [left, right) 中，按每个块的首尾 key 缩小查找范围。
  size_t left = 0;
  size_t right = meta_entries.size();
  while (left < right) {
    const size_t mid = left + (right - left) / 2;
    const auto &meta = meta_entries[mid];
    if (key < meta.first_key) {
      right = mid;
    } else if (key > meta.last_key) {
      left = mid + 1;
    } else {
      // 命中块的范围后，具体的 key 是否存在由块内查询确认。
      return static_cast<int64_t>(mid);
    }
  }
  return -1;
}

SstIterator SST::get(const std::string &key, uint64_t tranc_id) {
  // TODO: Lab 3.6 根据查询 key 返回一个迭代器
  // ? 先检查 key 是否在 [first_key, last_key] 范围内, 否则返回 end()
  // ? 再用 bloom_filter 快速排除
  // ? 返回 SstIterator(shared_from_this(), key, tranc_id)

  if (key < first_key || key > last_key) {
    return end();
  }
  // 由 seek 定位候选块，并在块内查找该 key 的可见版本。
  return SstIterator(shared_from_this(), key, tranc_id);
}

size_t SST::num_blocks() const { return meta_entries.size(); }

std::string SST::get_first_key() const { return first_key; }

std::string SST::get_last_key() const { return last_key; }

size_t SST::sst_size() const { return file.size(); }

size_t SST::get_sst_id() const { return sst_id; }

std::string SST::resolve_value(const std::string &raw_value) const {
  // WiscKey 模式下: raw_value 是 12 字节的 vlog 引用 [offset:8][size:4]
  // 普通模式下直接返回 raw_value
  if (storage_mode_ == 0 || raw_value.empty()) {
    return raw_value;
  }
  if (raw_value.size() < 12) {
    return raw_value;
  }
  uint64_t off = 0;
  uint32_t sz = 0;
  memcpy(&off, raw_value.data(), sizeof(uint64_t));
  memcpy(&sz, raw_value.data() + sizeof(uint64_t), sizeof(uint32_t));
  if (!vlog_) {
    throw std::runtime_error("SST::resolve_value: vlog is null for WiscKey SST");
  }
  return vlog_->read_value(off, sz);
}

bool SST::is_wisckey() const { return storage_mode_ == 1; }

SstIterator SST::begin(uint64_t tranc_id, bool keep_all_versions) {
  // TODO: Lab 3.6 返回起始位置迭代器
  // ? 返回 SstIterator(shared_from_this(), tranc_id, keep_all_versions)

  return SstIterator(shared_from_this(), tranc_id, keep_all_versions);
}

SstIterator SST::end() {
  // TODO: Lab 3.6 返回终止位置迭代器
  // ? 构造一个 SstIterator 并将 m_block_idx 设为 meta_entries.size(), m_block_it 设为 nullptr

  // 先构造空迭代器，避免每次调用 end() 都触发 seek_first() 读取首块。
  SstIterator it(nullptr, 0);
  it.m_sst = shared_from_this();
  it.m_block_idx = num_blocks();
  return it;
}

std::pair<uint64_t, uint64_t> SST::get_tranc_id_range() const {
  return std::make_pair(min_tranc_id_, max_tranc_id_);
}

// **************************************************
// SSTBuilder
// **************************************************

SSTBuilder::SSTBuilder(size_t block_size, bool has_bloom)
    : block(block_size), block_size(block_size) {
  // 初始化第一个block
  if (has_bloom) {
    bloom_filter = std::make_shared<BloomFilter>(
        TomlConfig::getInstance().getBloomFilterExpectedSize(),
        TomlConfig::getInstance().getBloomFilterExpectedErrorRate());
  }
  meta_entries.clear();
  data.clear();
  first_key.clear();
  last_key.clear();
}

void SSTBuilder::add(const std::string &key, const std::string &value,
                     uint64_t tranc_id) {
  if (key.size() > UINT16_MAX || value.size() > UINT16_MAX) {
    throw std::length_error("SST entry exceeds Block field size limit");
  }

  // 空块允许放入一条超出目标块大小的记录。同一 key 的版本必须留在同一块。
  const bool force_write = block.is_empty() || key == last_key;
  if (!block.add_entry(key, value, tranc_id, force_write)) {
    if (force_write) {
      throw std::length_error("SST entry cannot fit in the current Block format");
    }
    finish_block();
    // 旧块拒绝的记录是新块的第一条，必须重新写入。
    if (!block.add_entry(key, value, tranc_id, true)) {
      throw std::length_error("SST entry cannot fit in an empty Block");
    }
  }

  // 空字符串也是合法的 key，用条目数判断是否刚写入块首。
  if (block.size() == 1) {
    first_key = key;
  }
  last_key = key;
}

size_t SSTBuilder::real_size() const { return data.size() + block.cur_size(); }

size_t SSTBuilder::estimated_size() const { return data.size(); }

void SSTBuilder::finish_block() {
  if (block.is_empty()) {
    return;
  }

  // 追加前的 data 长度就是当前块在 SST 中的起始偏移，编码包含 CRC32。
  const auto encoded = block.encode(true);
  const size_t offset = data.size();
  if (encoded.size() > UINT32_MAX - offset) {
    throw std::length_error("SST block section exceeds 32-bit offset limit");
  }

  // 插入block元数据信息，并把block序列化插入data
  meta_entries.emplace_back(offset, first_key, last_key);
  try {
    data.insert(data.end(), encoded.begin(), encoded.end());
  } catch (...) {
    meta_entries.pop_back();
    throw;
  }

  block = Block(block_size);
  first_key.clear();
  last_key.clear();
}

std::shared_ptr<SST>
SSTBuilder::build(size_t sst_id, const std::string &path,
                  std::shared_ptr<BlockCache> block_cache) {
  // TODO: Lab 3.5 构建一个SST
  // ? 1. 若 block 非空则调用 finish_block()
  // ? 2. 若 meta_entries 为空则抛出异常
  // ? 3. 编码元数据块并追加到 data (BlockMeta::encode_meta_to_slice)
  // ? 4. 追加 Bloom Filter 编码
  // ? 5. 写入 24 字节的 footer:
  // ?    [meta_offset:uint32][bloom_offset:uint32][min_tranc_id:uint64][max_tranc_id:uint64]
  // ? 6. 调用 FileObj::create_and_write 写文件
  // ? 7. 构造并返回 SST 对象

  // 最后一个 Block 即使没满也要写入。finish_block 会跳过空块。
  finish_block();
  if (meta_entries.empty()) {
    throw std::runtime_error("Cannot build an empty SST");
  }

  std::vector<uint8_t> metadata;
  BlockMeta::encode_meta_to_slice(meta_entries, metadata);
  if (metadata.size() > UINT32_MAX - data.size()) {
    throw std::length_error("SST metadata exceeds 32-bit offset limit");
  }

  auto sst = std::make_shared<SST>();
  sst->sst_id = sst_id;
  sst->block_cache = std::move(block_cache);
  sst->meta_entries = meta_entries;
  // 文件的首尾 key 取自第一块和最后一块，当前块已在 finish_block 中重置。
  sst->first_key = meta_entries.front().first_key;
  sst->last_key = meta_entries.back().last_key;
  sst->meta_block_offset = static_cast<uint32_t>(data.size());
  sst->bloom_offset = static_cast<uint32_t>(data.size() + metadata.size());

  // 单独拼接文件，写入失败后重试时不会重复追加元数据和文件尾。
  std::vector<uint8_t> bytes;
  bytes.reserve(static_cast<size_t>(sst->bloom_offset) + OLD_FOOTER_SIZE);
  bytes.insert(bytes.end(), data.begin(), data.end());
  bytes.insert(bytes.end(), metadata.begin(), metadata.end());

  // 本节元数据后直接跟 24 字节文件尾，预留字段沿用默认值。
  const auto append_field = [&bytes](auto value) {
    const size_t pos = bytes.size();
    bytes.resize(pos + sizeof(value));
    std::memcpy(bytes.data() + pos, &value, sizeof(value));
  };
  append_field(sst->meta_block_offset);
  append_field(sst->bloom_offset);
  append_field(sst->min_tranc_id_);
  append_field(sst->max_tranc_id_);

  const size_t file_size = bytes.size();
  sst->file = FileObj::create_and_write(path, std::move(bytes));
  if (sst->file.size() != file_size) {
    throw std::runtime_error("Unexpected SST file size after writing: " + path);
  }
  return sst;
}
} // namespace tiny_lsm
