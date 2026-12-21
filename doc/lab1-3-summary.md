# Tiny-LSM · Lab 1–3 阶段总结

**从一条内存记录到一个可以按需读取的 SST 文件**

写入时，`SkipList` 让记录保持有序，`MemTable` 管理多张处于不同阶段的跳表。刷盘时，`SSTBuilder` 沿着一张冻结跳表的顺序，把记录分批编码成 `Block`，再把所有块和索引写成一个 SST 文件。读取时，`SST` 对象持有文件句柄和索引，查询哪个块才加载哪个块。

[总览](#overview) · [跳表](#skiplist) · [内存表](#memtable) · [块与文件](#sst) · [字节实例](#example) · [查询与迭代器](#read) · [设计复盘](#review)

**按类查内部结构**　[SkipListNode、SkipList、SkipListIterator](#node-fields) · [MemTable](#table-fields) · [SearchItem、HeapIterator](#heap-fields) · [Block、Entry、BlockMeta](#block-fields) · [SSTBuilder、SST、FileObj、StdFile](#file-fields) · [BaseIterator 和各迭代器的位置](#iterator-fields)

读图时，`vector<T>` 表示按下标访问的一段连续元素，`shared_ptr<T>` 表示共同持有对象，`weak_ptr<T>` 只引用对象而不延长它的生命周期。区分这几种成员，就能判断一次操作是复制了记录，还是只多了一个指向原对象的指针。

<a id="overview"></a>

## 1. 一张图看清谁管理谁

图中的树枝表示对象持有的成员，箭头表示调用或数据流。“冻结表”是进入只读阶段的 `SkipList`，在代码中沿用同一个类。

```text
// 内存：接收写入                         磁盘：保存有序记录
//
// MemTable
// ├── current_table ──> SkipList          put / remove 写到这里
// └── frozen_tables
//     ├── front ──────> SkipList          最新冻结，点查优先
//     ├── ...
//     └── back ───────> SkipList          最早冻结，优先刷盘
//                          │
//                    flush() 按底层链表顺序导出
//                          ▼
//                     SSTBuilder
//                     ├── block           正在接收 Entry 的一个块
//                     ├── data            已完成的多个块的编码字节
//                     └── meta_entries    每个已完成块对应一条 BlockMeta
//                          │
//                       build()
//                          ├── 写文件 ──> [Block 0]...[Block N-1][Meta][Footer]
//                          └── 返回 ────> shared_ptr<SST>
//                                         ├── file ──> FileObj ──> 同一文件
//                                         └── meta_entries ──> 内存中的块索引
```

| 常见问题 | 本项目中的对应关系 |
|---|---|
| 一张 MemTable 等于一张跳表吗？ | 一个 `MemTable` 管理 1 张活跃跳表和 0 到多张冻结跳表。 |
| 一次刷盘写多少张表？ | 成功调用一次 `flush_last()`，取一张表，交给一个构建器生成一个 SST。 |
| 一个 SST 有多少个 Block？ | 非空 SST 至少有一个块。块数取决于记录长度、分块阈值和版本分布。 |
| 一个 Block 里有什么？ | 多条有序 Entry、每条记录的起始偏移、条目数。写入 SST 时再附上 CRC32。 |
| SST 对象管理所有文件吗？ | 一个 `SST` 对象描述一个文件。管理各层文件清单、决定先查哪个文件，属于上层引擎的职责。 |

默认配置中，单张跳表的冻结阈值为 **4 MiB**，内存表总量阈值为 **64 MiB**，目标块大小为 **32 KiB**。直接相除得到约 128 块，只能估数量级。跳表的 `size_bytes` 统计 key、value 和事务 ID，块还需要长度、偏移表等字节，文件还要保存校验和索引。[配置](../config.toml)

<a id="skiplist"></a>

## 2. Lab 1 · SkipList 怎样让写入天然有序

### 2.1 节点、链表和迭代器

以下用 `b@5` 表示 key 为 `b`、`tranc_id` 为 5 的记录。示意图中的层高只是一种可能的随机结果。

```text
// level 2   head -------------------------------> d@2
// level 1   head ---------> b@5 ----------------> d@2
// level 0   head --> a@1 -> b@5 -> b@3 -> c@4 -> d@2 -> null
//                    ^
//                    SkipListIterator::current
```

**最底层存放完整顺序，高层提供跳跃路径。** 同一节点的 `forward_[i]` 指向第 i 层的后继。查找从高层向右跳，遇到可能越过目标的位置就下降一层。顺序遍历只沿 `forward_[0]` 前进。跳表的层服务于一张表内部的查找，与磁盘 SST 的 L0、L1 分层是两个概念。

| 类型 | 持有的数据或关系 | 常用接口与用途 |
|---|---|---|
| `SkipListNode` | `key_`、`value_`、`tranc_id_` 和多层前后指针 | 比较运算确定顺序，`set_backward()` 设置前驱 |
| `SkipList` | 哨兵 `head`、当前层数、最大层数、字节计数 | `put/get/remove`，`begin/end`，`get_size/clear/flush` |
| `SkipListIterator` | 继承 `BaseIterator`，持有当前节点 | `++`、`*`、`get_key/get_value/get_tranc_id`、`is_end` |
| 范围入口 | 在一张跳表内寻找边界 | `begin_preffix/end_preffix`、`iters_monotony_predicate` |

<a id="node-fields"></a>

#### SkipListNode 里怎样装下多层双向链接？

把上图的箭头补全。**横着看，每层都是一条双向链表。竖着看，同一列的记录只分配了一个节点，各层共用它的 key、value 和版本号。** 高层跳过了许多节点，所以同一个节点在不同层的邻居可以不同。

```text
// level 2   head <------------------------------------> d@2
// level 1   head <----------> b@5 <-------------------> d@2
// level 0   head <-> a@1 <--> b@5 <-> b@3 <-> c@4 <---> d@2
//                              │
//                      展开这一个节点
//                              ▼
// SkipListNode
// ├── key_       = "b"       string
// ├── value_     = "B5"      string
// ├── tranc_id_  = 5         uint64_t
// ├── backward_  = [a@1, head]    vector<weak_ptr<SkipListNode>>
// └── forward_   = [b@3, d@2]     vector<shared_ptr<SkipListNode>>
```

例如从 `b@5` 出发，`forward_[0]` 到达同一个 key 的旧版本 `b@3`，`forward_[1]` 一步跳到 `d@2`。两个数组的长度都是 2，这个节点就只参加第 0、1 层。查找时从第 1 层降到第 0 层，只需把数组下标从 1 改成 0，无须额外的向下指针。

为什么前后指针类型不同？看相邻的两个节点：

```text
// a@1  ── forward_[0]  (shared_ptr) ──> b@5
// a@1  <─ backward_[0] (weak_ptr)   ─── b@5
```

前驱持有后继，后继只记住前驱的位置。这样移除外部引用后，相邻节点不会因为彼此持有而无法释放。向前驱回溯时用 `backward_[0].lock()` 取得临时的共享指针；如果前驱已经释放，就会得到空指针。这里的 `lock()` 用于检查对象生命周期，与互斥锁无关。

#### SkipList 怎样管理所有节点？

| 成员 | 内部类型 | 在上图中的含义 |
|---|---|---|
| `head` | `shared_ptr<SkipListNode>` | 一个哨兵节点，两组指针数组都按最大层数分配。从它的 `forward_[0]` 出发就能访问所有记录。 |
| `max_level`、`current_level` | `int` | 分别是允许的最大层数和当前层数。图中当前有 3 层，查找从下标 2 开始。 |
| `size_bytes` | `size_t` | 累计记录的 key、value、版本号字节数。例如 `b@5` 贡献 `1 + 2 + 8 = 11 B`，指针数组另占内存。 |
| `gen`、`dis_01`、`dis_level` | 随机数引擎和两个整数分布 | 当前 `random_level()` 使用 `dis_01(gen)` 反复抛硬币决定新节点高度，未使用 `dis_level`。 |

**插入如何改变结构？** 假设先有 `a@1` 和 `b@3`，再插入两层高的 `b@5`。底层要把 `a@1 ↔ b@3` 改成 `a@1 ↔ b@5 ↔ b@3`，第 1 层则把 `head ↔ d@2` 改成 `head ↔ b@5 ↔ d@2`。第 2 层保持原样。每一层都要分别更新前后两个方向的链接。

#### SkipListIterator 保存什么？

核心成员 `current` 是一个 `shared_ptr<SkipListNode>`。指向 `b@5` 时，解引用读取这个节点的键值，执行一次 `++` 就将 `current` 换成 `b@3`，到达空指针时遍历结束。类中还保留了读锁成员 `lock`，当前构造函数只接收节点，没有获取读锁。持有节点可以延长其生命周期，不能保证并发修改时读取安全。

[查看节点、跳表和迭代器的声明](../include/skiplist/skiplist.h)

### 2.2 写入时维护的三个约定

1. **key 升序，同 key 的版本号降序。** 插入时记录每层的前驱 `pres[i]`，再把新节点接进它参与的各层。同一个 `(key, tranc_id)` 再次写入只更新 value，其他版本另建节点。
2. **随机高度决定索引密度。** 新节点从一层开始，每次以约一半概率继续升层，默认最多 16 层。常规随机分布下查找和插入期望为 `O(log N)`，完整遍历为 `O(N)`。
3. **前向强引用，反向弱引用。** `forward_` 用 `shared_ptr` 维持后继生命周期，`backward_` 用 `weak_ptr` 避免双向强引用成环。析构时逐个断开前向链，避免长链递归释放占满调用栈。

`SkipList::flush()` 的返回值是有序的 `vector<tuple<string, string, uint64_t>>`。它沿底层链表收集所有版本，实际文件写入发生在后面的 `SSTBuilder::build()`。

[类声明](../include/skiplist/skiplist.h) · [插入、查找和导出](../src/skiplist/skipList.cpp) · [Lab 1 教程](https://vanilla-beauty.github.io/tiny-lsm/book/lab1/lab1-skiplist.html)

<a id="memtable"></a>

## 3. Lab 2 · MemTable 怎样协调多张表

<a id="table-fields"></a>

**MemTable 的两种链表分别串起什么？**

```text
// MemTable
// ├── current_table ───────────> SkipList C ──> head ↔ b@5 ↔ d@4
// ├── frozen_tables
// │   front [指向 B] ↔ [指向 A] back
// │            │          └───> SkipList A ──> head ↔ a@1
// │            └──────────────> SkipList B ──> head ↔ b@3 ↔ c@2
// ├── frozen_bytes = B.get_size() + A.get_size()
// ├── cur_mtx
// └── frozen_mtx
```

| 成员 | 内部类型 | 存储内容与用途 |
|---|---|---|
| `current_table` | `shared_ptr<SkipList>` | 指向唯一接收新写入的跳表 C。 |
| `frozen_tables` | `list<shared_ptr<SkipList>>` | 双向链表的每一项指向一整张跳表，按冻结时间从新到旧排列。两端插入、移除都是常数时间。 |
| `frozen_bytes` | `size_t` | 冻结表的累计字节数，冻结时加上整张表的计数，取出刷盘时减去。 |
| `cur_mtx`、`frozen_mtx` | 两把 `shared_mutex` | 分别用于协调活跃表和冻结表集合的访问。冻结操作同时改变两边。 |

外层链表按**时间**串起整张表，内层跳表按 **key 和版本**串起单条记录。冻结 C 只需把指向 C 的共享指针放到外层链表头部。C 里面的所有节点和各层链接都保留原状。

### 3.1 冻结与刷盘是两个时刻

```text
// 写入前          current = C       frozen = [B, A]       新 -> 旧
// C 超过阈值      current = D       frozen = [C, B, A]    push_front(C)
// 刷出最旧表      current = D       frozen = [C, B]       A -> SST
//
// 点查顺序        D -> C -> B       每张表内按版本条件查找
```

冻结时将原有跳表的共享指针放入链表头部，并创建新的活跃跳表。旧表仍可供读请求访问。刷盘时才取出链表尾部的表。若没有冻结表而活跃表非空，`flush_last()` 会先把活跃表转为待刷出的表。两边都空时返回 `nullptr`。

| 操作 | 对外接口 | 内部协作与返回结果 |
|---|---|---|
| 写入 | `put`、`put_batch` | 写活跃表，超过单表阈值后冻结。批量接口在一批写完后检查大小。 |
| 点查 | `get(key, tranc_id)` | 先查活跃表，再从新到旧查冻结表。返回 `SkipListIterator`，未命中用 `is_end()` 判断。 |
| 批量查询 | `get_batch` | 先查活跃表，再补查缺失项。按输入顺序返回 key 和可选的 `(value, tranc_id)`。 |
| 删除 | `remove`、`remove_batch` | 在活跃表写入空 value，形成删除标记。 |
| 生命周期 | `frozen_cur_table`、`flush_last`、`clear` | 主动冻结、刷出最旧表、清空内存状态。 |
| 统计 | `get_cur_size`、`get_frozen_size`、`get_total_size` | 分别查看活跃表、冻结表和总字节计数。 |
| 扫描 | `begin/end`、`iters_preffix`、`iters_monotony_predicate` | 从多张表收集候选项，由 `HeapIterator` 合并。 |

### 3.2 为什么删除也要写入一条记录

假设冻结表里有 `b@3 = "B3"`，现在执行 `remove("b", 5)`。只在活跃表里物理删除节点，下一次查询就可能沿着冻结表找到旧值。写下 `b@5 = ""` 后，查询方有了明确的停止信号。

| 查询结果 | 含义 | 上层应如何处理 |
|---|---|---|
| 迭代器到尾 | 这个来源没有可见记录 | 还可以查更旧的来源 |
| 命中且 value 为空 | 命中删除标记 | 对外返回不存在，停止追查旧值 |
| 命中且 value 非空 | 找到了可见值 | 返回 value |

在这套约定下，空字符串承担删除语义。底层 `SkipList::remove()` 可以物理摘除节点，`MemTable::remove()` 选择写一条新记录。默认的 `HeapIterator` 会把删除标记和被它盖住的旧版本一起跳过。

### 3.3 为什么点查返回跳表迭代器，扫描却返回堆迭代器

点查命中后只需要一个节点。扫描必须处理多张表中交错的 key，以及同一 key 在不同表中的多个版本。

```text
// current  (idx=0)   [b@5 = ""]    [d@4 = "D"]
// frozen   (idx=1)   [a@1 = "A"]   [b@3 = "B3"]
//                         │
//             过滤不可见版本，收集 SearchItem
//                         v
// HeapIterator       a@1 -> b@5 -> b@3 -> d@4
// 默认输出            a=A                  d=D
```

`SearchItem` 携带 key、value、来源编号 `idx_`、层级和版本号。当前比较规则依次为 key 升序、版本号降序、来源编号升序。相同 key 和版本下，活跃表编号 0 优先。上图若指定查询版本 3，候选项会先排除 `b@5` 和 `d@4`，结果为 `a=A, b=B3`。

<a id="heap-fields"></a>

#### SearchItem 和 HeapIterator 如何保存扫描结果？

`SearchItem` 是一条自带来源信息的记录。以上图冻结表中的 b 为例：

```text
// SearchItem
// ├── key_      = "b"     string
// ├── value_    = "B3"    string
// ├── tranc_id_ = 3       uint64_t
// ├── idx_      = 1       int，来源表编号
// └── level_              int，来源层级，当前比较不使用它
```

它直接保存字符串副本，不带跳表节点的前后指针。收集完成后，`HeapIterator` 自己持有这些记录。

| 成员 | 数据结构 | 作用 |
|---|---|---|
| `items` | `priority_queue<SearchItem, vector<SearchItem>, greater<SearchItem>>` | 底层用连续数组维护二叉堆，堆顶是下一条候选记录。上图的箭头表示依次弹出的顺序，数组本身只保证堆序。 |
| `current` | `shared_ptr<pair<string, string>>` | 缓存堆顶的键值副本，弹出后更新，空堆时为空指针。 |
| `max_tranc_id_` | `uint64_t` | 本次扫描的可见版本上限。 |
| `skip_delete_`、`keep_all_versions_` | 两个 `bool` | 分别控制是否跳过删除标记、是否保留同一 key 的多个版本。 |

对比两种 `current` 就能看出差异。跳表迭代器指向原始节点，堆迭代器缓存的是从候选记录中取出的键值副本。

[查看 SearchItem 和 HeapIterator 的声明](../include/iterator/iterator.h)

当前实现先把符合条件的 **M 条记录全部收集**，再逐条压入优先队列。构建迭代器需要 `O(M)` 额外记录空间，逐条入堆最坏为 `O(M log M)`。因此即使只取第一项，创建迭代器也有成本。

[内存表声明](../include/memtable/memtable.h) · [读写、冻结和刷盘](../src/memtable/memtable.cpp) · [堆排序与去重](../src/iterator/iterator.cpp) · [Lab 2 教程](https://vanilla-beauty.github.io/tiny-lsm/book/lab2/lab2-memtable.html)

<a id="sst"></a>

## 4. Lab 3 · 从有序记录到 SST 文件

### 4.1 哪些类一起完成刷盘

```text
// MemTable::flush_last(builder, path, id, ...)
//   ├── SkipList::flush()                  得到按序排列的 (key, value, tranc_id)
//   ├── 对每条记录调用 SSTBuilder::add()
//   │     ├── Block::add_entry()           记录起点，写入各字段
//   │     └── 新 key 放不下时
//   │           ├── finish_block()         编码旧块，记录 BlockMeta，换空块
//   │           └── add_entry(..., true)   重试刚才被拒绝的记录
//   └── SSTBuilder::build()
//         ├── finish_block()               收尾，最后一个块可能没满
//         ├── BlockMeta::encode_meta_to_slice()
//         ├── FileObj::create_and_write()  写入块、元数据和文件尾
//         └── shared_ptr<SST>              交给调用方
```

| 类型 | 最重要的状态 | 常用接口与协作 |
|---|---|---|
| `Block` | `data` 是当前块的 Entry 字节，`offsets` 是块内起点数组，`capacity` 是目标大小 | `add_entry` 追加，`encode/decode` 打包和还原，`size/cur_size` 分别返回条数和编码字节数（不含 CRC）。 |
| `Block::Entry` | 私有结构，包含 key、value 和 `tranc_id` | `get_entry_at` 可按需组装一条记录。平时块内直接保存字节和偏移。 |
| `BlockMeta` | 文件偏移 `offset`、块首 `first_key`、块尾 `last_key` | `encode_meta_to_slice/decode_meta_from_slice` 一次处理整个 SST 的元数据数组。 |
| `SSTBuilder` | 一个活跃块、当前块的首尾 key、已编码块字节及元数据数组 | `add/finish_block/build` 完成构建。`estimated_size()` 统计已结束的块，`real_size()` 再计入当前块的 `cur_size()`。 |
| `FileObj` | 管理底层文件句柄 | `create_and_write/open/size/read_to_slice` 提供文件创建、打开、测长和按偏移读取。 |
| `SST` | `file`、`sst_id`、`meta_entries`、元数据偏移、整文件首尾 key | `open` 恢复索引，`find_block_idx/read_block/get` 点查，`begin/end` 遍历，`num_blocks/sst_size` 查看实际块数及文件大小。 |

**两个同名字段最容易混淆。** `Block::data` 只装本块的 Entry 字节，`SSTBuilder::data` 装多个完整块，已经包含各块的偏移表、条目数和 CRC。构建器的 `first_key/last_key` 跟随当前块重置，最终 `SST` 的首尾 key 来自第一条和最后一条 `BlockMeta`。

<a id="block-fields"></a>

#### Block、Entry、BlockMeta 各保存哪一部分？

沿用第 2 节的五个节点。假设前三条记录写入第一个块，后两条写入第二个块。先把第一个块在内存中展开。

```text
// Block 0
// ├── capacity = 36             size_t，目标块大小，单位为字节
// ├── data                      vector<uint8_t>，共 44 B
// │   字节位置    0             14             29             44
// │              | a@1 的编码  | b@5 的编码   | b@3 的编码   |
// └── offsets                   vector<uint16_t>
//                 [0,            14,            29]
//                  ↑             ↑              ↑
//                 第 0 条        第 1 条         第 2 条
```

`data` 连续存放变长记录，`offsets` 用固定宽度的整数记下每条记录的起点。找下标 1 时，先取 `offsets[1] = 14`，再从 `data[14]` 开始读长度和内容。由此可以直接跳到第 1 条，省去解析前一条的步骤。

- **一条记录**用私有结构 `Block::Entry` 表示。调用 `get_entry_at(14)` 解码得到 `{key: "b", value: "B5", tranc_id: 5}`，类型依次是两个 `string` 和一个 `uint64_t`。块内不会再长期维护一份 `vector<Entry>`。
- **一个块**用一条 `BlockMeta` 描述。它只有 `offset`（内存中为 `size_t`，落盘占 4 B）、`first_key` 和 `last_key`（两个 `string`）。第一个块对应 `{0, "a", "b"}`。它没有记录每条 KV，也没有单独存块长。
- **一个文件**用 `vector<BlockMeta>` 索引所有块。相邻两个块的起点相减就是前一个块的长度，最后一个块的终点取 `meta_block_offset`。这里的起点相对于文件开头，`Block::offsets` 中的起点相对于块内 `data` 开头。

[Block 与 Entry 声明](../include/block/block.h) · [BlockMeta 声明](../include/block/blockmeta.h)

<a id="file-fields"></a>

#### SSTBuilder 在构建中途保存什么？

把时间停在五条记录都已调用 `add()`、还没有调用 `build()` 的时刻。第一个块已经封好，第二个块仍可追加。

```text
// SSTBuilder
// ├── block_size = 36                 size_t，每次创建新块时使用
// ├── block                           Block，直接持有当前块对象
// │   ├── capacity = 36
// │   ├── data = [c@4][d@2]           27 B，仅有两条 Entry 的字节
// │   └── offsets = [0, 13]
// ├── first_key = "c"                 string，当前块首键
// ├── last_key  = "d"                 string，当前块尾键
// ├── data = [完整的 Block 0]         vector<uint8_t>，56 B，含 CRC
// └── meta_entries = [{0, "a", "b"}]  vector<BlockMeta>，只有已完成的块
```

此时若问“第二个块存在哪里”，答案是 `builder.block`。调用 `finish_block()` 时，先记下 `builder.data.size() = 56` 作为第二个块的文件偏移，增加一条 `{56, "c", "d"}`，将编码好的 37 B 追加到 `builder.data`，再重置当前块。这样构建器只保留一个可追加的 `Block` 对象，同时仍需在内存中积累所有已完成块的字节。

#### SST、FileObj 和 StdFile 在打开文件后保存什么？

同一个文件可以由 `SSTBuilder::build()` 创建，也可以在进程重启后经 `SST::open()` 重新打开。两条路径都返回 `shared_ptr<SST>`。以文件编号 7 为例，重新打开后的主要成员如下。

```text
// SST
// ├── sst_id = 7                         size_t，由调用方提供
// ├── first_key = "a", last_key = "d"    string，整个文件的范围
// ├── meta_entries                       vector<BlockMeta>
// │   ├── [0] = { 0, "a", "b"}
// │   └── [1] = {56, "c", "d"}
// ├── meta_block_offset = 93             uint32_t，元数据起点
// ├── bloom_offset = 121                 uint32_t，当前格式下也是元数据终点
// ├── file                               FileObj
// │   └── m_file                         unique_ptr<StdFile>
// │       ├── filename_                  filesystem::path，文件路径
// │       └── file_                      fstream，打开的文件流
// └── block_cache                        shared_ptr<BlockCache>，可为空
```

`FileObj` 独占一个 `StdFile`，`SST::open()` 通过 `std::move(file)` 接管文件对象。打开后常驻内存的主要内容是块索引和文件访问状态。查询 d 时才通过 `file.read_to_slice(56, 37)` 取出第二个块的字节，解码成可供迭代器持有的 `Block`。

**注意区分声明与实际使用。** `SSTBuilder` 和 `SST` 中还有 `min_tranc_id_`、`max_tranc_id_` 两个 `uint64_t` 字段以及 `bloom_filter` 指针。当前构造函数可按参数创建空过滤器，但追加记录时没有统计版本范围或向过滤器写入 key，查询也没有使用这些字段做排除判断。图中只展开本阶段读写所需的主要成员。

[构建器和 SST 声明](../include/sst/sst.h) · [FileObj 声明](../include/utils/files.h) · [StdFile 声明](../include/utils/std_file.h)

#### 补充阅读 · SST 中两个可选指针指向什么？

这里只看已有声明，前面的 145 B 示例不依赖这两个组件。

| 类型 | 核心数据结构 | 能回答的问题 |
|---|---|---|
| [BlockCache](../include/block/block_cache.h) | `cache_map_` 用 `(sst_id, block_id)` 作键，值是指向链表节点的迭代器。两条 `list<CacheItem>` 按访问次数与 `k_` 的关系管理缓存项。另有容量、互斥锁和请求、命中计数。 | 文件 7 的第 1 块是否已经在缓存里？ |
| `CacheItem` | `sst_id`、`block_id` 标识来源，`cache_block` 是指向已解码块的 `shared_ptr<Block>`，`access_count` 记录访问次数。 | 命中后可以直接复用哪个块？ |
| [BloomFilter](../include/utils/bloom_filter.h) | `bits_` 是 `vector<bool>` 位数组，`num_bits_` 和 `num_hashes_` 记录位数和哈希函数个数。它不保存原始 KV。 | 某个 key 是否可能存在？ |

### 4.2 文件布局与解码顺序

```text
// 文件偏移 0                                                文件末尾
// | Block 0 | Block 1 | ... | Block N-1 | Meta Section | Footer |
//                                       ^              ^
//                              meta_block_offset    bloom_offset
//
// Entry    | key_len:2 | key:K | value_len:2 | value:V | tranc_id:8 |
// Block    | Entry ... | offsets:2*N | count:2 | CRC32:4 |
// Meta     | offset:4 | first_len:2 | first_key | last_len:2 | last_key |
// Meta 区  | count:4 | Meta ... | hash:4 |
// Footer   | meta_offset:4 | bloom_offset:4 | min_tranc_id:8 | max_tranc_id:8 |
```

图中数字均为字节数，Block 行的 N 表示该块的 Entry 数量。当前普通 SST 的 Footer 固定 **24 B**，Meta 区紧接 Footer，`bloom_offset` 同时是 Meta 区的结束位置。事务范围字段沿用默认值，逐条记录的 `tranc_id` 已实际写入 Entry。

| 读哪部分 | 从哪里开始 | 为什么这样组织 |
|---|---|---|
| SST | 从文件尾往前读 24 B | 先获得 Meta 区边界，即使文件很大也能直接读索引。 |
| Meta 区 | 从头读取 4 B 条目数，再依次读各条 Meta | 整体解码后得到 `vector<BlockMeta>`，可按下标随机访问。 |
| Block | 校验末尾 CRC32，再向前读 2 B 条目数 | 由条数算出偏移表总长，剩余部分就是 Entry 数据。 |
| Entry | 从 `offsets[i]` 开始读长度字段 | key 和 value 都是变长字节串，可以含有 `\0`，无需分隔符。 |

`Block::decode()` 会核对条数、偏移和字段长度，保留字节数组供查询时取值。CRC32 覆盖块内除自身外的字节。Meta 区使用 `std::hash<string_view>` 的低 32 位，只覆盖 Meta 记录，因此条目数和边界还要独立检查。Block 的整数显式按小端序写入，Meta 和 Footer 使用本机字节序的 `memcpy`。当前机器上两者一致，跨平台读写还需统一格式约定。

[Block 实现](../src/block/block.cpp) · [BlockMeta 实现](../src/block/blockmeta.cpp) · [SSTBuilder 与 SST](../src/sst/sst.cpp) · [文件接口](../include/utils/files.h) · [Lab 3 教程](https://vanilla-beauty.github.io/tiny-lsm/book/lab3/lab3-SST.html)

<a id="example"></a>

## 5. 算一遍 · 5 条记录如何变成 145 字节

把目标块大小临时设为 **36 B**，用 `SSTBuilder(36, false)` 顺序写入下表。以下偏移、文件长度和查询结果已用本仓库的构建器写盘并重新打开验证。为方便手算，所有字符均为 ASCII。

| 写入顺序 | key | value | 版本 | Entry 字节数 | 所在块 | 块内偏移 |
|---|---|---|---:|---:|---:|---:|
| 1 | a | A | 1 | 14 | 0 | 0 |
| 2 | b | B5 | 5 | 15 | 0 | 14 |
| 3 | b | B3 | 3 | 15 | 0 | 29 |
| 4 | c | 空串，删除标记 | 4 | 13 | 1 | 0 |
| 5 | d | D | 2 | 14 | 1 | 13 |

如果从空的活跃表开始，按时间写入 `a@1`、`d@2`、`b@3`、删除 `c@4`、更新 `b@5`，跳表底层就会排成上表的顺序。刷盘必须保留两条 b 和 c 的删除标记，因此走 `SkipList::flush()`。若改用默认的 `MemTable::begin(0)` 导出，旧版本和删除标记都会被过滤掉。

单条记录占 `12 + key.size() + value.size()` 字节，其中 12 来自两个 2 B 长度字段和 8 B 事务 ID。每条还要在块的偏移表里占 2 B。

**为什么 Block 0 会超过 36 B？** 前两条共占 `14 + 15 + 2×2 + 2 = 35 B`。第三条也是 b，构建器用 `force_write` 将它留在原块，块大小增至 52 B。下一条 c 到来时触发切块，c 随后写入新块。每个块编码到 SST 时另加 4 B CRC32。

```text
// 文件字节区间       内容                                     大小
// [  0,  56)       Block 0   44 + 6 + 2 + 4                  56 B
// [ 56,  93)       Block 1   27 + 4 + 2 + 4                  37 B
// [ 93, 121)       Meta      4 + 2×(4 + 2 + 1 + 2 + 1) + 4   28 B
// [121, 145)       Footer    4 + 4 + 8 + 8                   24 B
//
// meta_entries[0] = { offset =  0, first_key = "a", last_key = "b" }
// meta_entries[1] = { offset = 56, first_key = "c", last_key = "d" }
// Block 0.offsets = [0, 14, 29]       Block 1.offsets = [0, 13]
```

**反过来查询 `sst->get("b", 4)`**，先由文件大小算出 Footer 起点 `145 - 24 = 121`。打开文件时读出 `[93, 121)` 的元数据，之后查询复用内存中的索引。

1. `find_block_idx("b")` 找到范围 `[a, b]`，候选块编号为 0。
2. `read_block(0)` 从文件偏移 0 读取 `56 - 0 = 56` 字节并解码。
3. 块内二分找到最左侧的 b，索引为 1。版本 5 对查询版本 4 不可见，向右找到版本 3，索引变为 2。
4. `offsets[2] = 29`，按该起点解析出 `B3`。同样的查询，版本参数换成 0 得到 `B5`，换成 2 得到 `end()`。

再看 d，块编号为 **1**，块内记录索引为 **1**，块内字节偏移为 **13**，所以它在文件中的起点是 **56 + 13 = 69**。这四个数分别回答“第几块、块内第几条、块内第几个字节、文件第几个字节”。

<a id="read"></a>

## 6. 查询与迭代器 · 怎样把两级索引连接起来

### 6.1 点查的调用链

```text
// SST::get(key, t)                          文件首尾 key 快速排除
//   └── SstIterator::seek(key)
//         ├── SST::find_block_idx(key)      二分 meta_entries，未命中返回 -1
//         ├── SST::read_block(idx)          按文件区间读取，Block::decode(..., true)
//         └── BlockIterator(block, key, t)
//               └── Block::get_idx_binary(key, t)
//                     ├── 二分 offsets，定位同 key 的最左项
//                     └── adjust_idx_by_tranc_id() 选择可见版本
//                           │
//                 解引用时按偏移读取 key 和 value
```

`find_block_idx()` 只需要 key，因为有序输入和同 key 不跨块的约束保证了各版本位于同一个候选块。假设块内只有 a 和 d，查询 b 仍会命中块范围，精确查找最终返回空。对最后一块，读取长度由 `meta_block_offset - 当前块起点` 计算。

设 SST 有 B 个块，候选块有 E 条记录，同 key 扫描了 K 个版本。两次定位需要约 `O(log B + log E + K)` 次比较或版本检查。另有整块读取、CRC 和格式检查成本。当前打开 SST 时读取 Footer 和元数据，点查命中候选范围后读取一个数据块。这里的“一次读块”指文件接口的一次区间读取，实际物理 I/O 由系统缓存等因素决定。

### 6.2 四种迭代器的关系

```text
// BaseIterator                         公共多态接口
// ├── SkipListIterator                 current -> SkipListNode
// ├── HeapIterator                     items   -> priority_queue<SearchItem>
// └── SstIterator
//     ├── m_sst        -> SST          文件与块索引
//     ├── m_block_idx                 所处块的编号
//     └── m_block_it   -> BlockIterator
//                         ├── block -> Block
//                         └── current_index -> offsets[i]
```

`BaseIterator` 定义 `++`、`*`、比较、`is_valid/is_end`、类型及事务 ID 等公共接口。`BlockIterator` 是独立类型，由 `SstIterator` 持有。它负责块内定位，外层负责切换块。

<a id="iterator-fields"></a>

#### 迭代器把“读到哪里了”存在哪里？

`BaseIterator` 自身没有保存记录或游标的数据成员。它用 `value_type` 统一表示 `pair<string, string>`，把位置的表示方式留给具体类型。跳表用一个节点指针定位，堆用堆顶确定当前记录，文件则需要同时记住块号和块内下标。

对第 5 节的文件执行 `sst->get("b", 4)`，定位成功后，展开两层迭代器就可以直接读出“第 0 块的第 2 条”。

```text
// SstIterator
// ├── m_sst           shared_ptr<SST> ─────────> 文件 7 和它的块索引
// ├── m_block_idx     int64_t = 0
// ├── max_tranc_id_   uint64_t = 4
// ├── keep_all_versions_ = false
// ├── cached_value    optional<pair<string, string>>
// └── m_block_it      shared_ptr<BlockIterator>
//     ├── block         shared_ptr<Block> ─────> Block 0
//     ├── current_index size_t = 2 ────────────> offsets[2] = 29
//     ├── tranc_id_     uint64_t = 4
//     ├── keep_all_versions_ = false
//     └── cached_value  optional<pair<string, string>>
```

这里有三个容易混淆的数字。两层迭代器中的 **4** 都是查询版本上限，当前记录本身的版本 **3** 存在块的字节里，**29** 是这条记录的块内起点。两层 `cached_value` 各自可以为空，按需缓存当前位置的键值对 `("b", "B3")`。执行 `++` 时，内层先走到块尾，外层再进入下一个有可见记录的块，旧位置的缓存随之失效。

[公共接口与堆迭代器](../include/iterator/iterator.h) · [块迭代器](../include/block/block_iterator.h) · [文件迭代器](../include/sst/sst_iterator.h)

| 迭代器 | 从哪里获得 | 前进一步发生什么 |
|---|---|---|
| `SkipListIterator` | `SkipList::begin/get`、`MemTable::get` | 沿底层链后移一个节点，可以遇到同 key 的不同版本。 |
| `HeapIterator` | `MemTable::begin` 或范围接口 | 弹出堆顶，默认跳过同 key 旧版本和删除记录。 |
| `BlockIterator` | `Block::begin/end` 或按 key、索引构造 | 移动块内索引，按可见性和版本保留选项跳过记录。 |
| `SstIterator` | `SST::get/begin/end` | 先移动内部迭代器，到块尾后按需读下一块，跳过整块不可见的数据。 |

`SstIterator::seek_first()` 可回到第一条可见记录，`seek(key)` 精确定位，未命中进入尾后状态。`key()`、`value()`、`*`、`->` 读取当前位置。普通遍历可写成：

```cpp
for (auto it = sst->begin(0); it != sst->end(); ++it) {
  const auto &[key, value] = *it;
  // 当前 SST 中每个 key 的最新版本，value 可能是删除标记。
}
```

### 6.3 范围查找怎样跨过块边界

四个组件都利用了**按 key 排序后，匹配项落在一个连续区间内**的性质。以查询 `[b, d)` 为例，谓词各分支的符号约定如下。

```cpp
auto range = sst_iters_monotony_predicate(sst, 0, [](const std::string &key) {
  if (key < "b") return 1;   // 左侧，向右找
  if (key >= "d") return -1; // 右侧，向左找
  return 0;                  // 区间内
});
if (range) {
  auto [it, limit] = *range;
  for (; it != limit; ++it) {
    // 处理当前记录。limit 指向区间外的第一条可见记录或 SST 末尾。
  }
}
```

| 层次 | 接口 | 边界如何得到 |
|---|---|---|
| 跳表 | `iters_monotony_predicate` | 先找命中节点，再利用前驱、后继扩展到边界。 |
| 内存表 | `iters_monotony_predicate` | 各跳表分别取区间，过滤版本后交给堆归并。 |
| 块 | `get_monotony_predicate_iters` | 在偏移表上两次二分，得到一对 `shared_ptr<BlockIterator>`。`iters_preffix` 将前缀比较转为同一套谓词。 |
| SST | 自由函数 `sst_iters_monotony_predicate` | 先用各块首尾 key 二分出候选区间，再从两端找可见项，中间的块留到遍历时读取。 |

范围接口用 `std::optional` 表示有无匹配，成功时提供左闭右开的迭代器区间。沿用上一节文件，如果只查询 b，块内右端点恰好是 Block 0 的尾后位置。此时 `++` 会跨到 Block 1，因此 SST 的右端点也必须落在下一条可见记录上。查询版本为 0 时那条记录是 c 的删除标记；若后面再无可见记录，右端点就是 `sst->end()`。

[公共迭代器接口](../include/iterator/iterator.h) · [块内遍历](../src/block/block_iterator.cpp) · [跨块与范围查询](../src/sst/sst_iterator.cpp) · [Lab 3.7 教程](https://vanilla-beauty.github.io/tiny-lsm/book/lab3/lab3.7-SST-Query.html)

<a id="review"></a>

## 7. 设计复盘 · 再读代码时值得停下来的地方

### 有序性由谁保证

`SkipList::put()` 维护排序，`flush()` 按底层顺序导出，`SSTBuilder::add()` 和 `Block::add_entry()` 按来序追加。直接调用构建器时，调用方也要保证顺序。字符串按字典序比较，例如 `key10` 小于 `key2`，数字后缀需要按数值顺序排列时可统一补零。

### 哪些限制可以突破

`capacity` 是块的目标字节数，`cur_size()` 随写入增长。空块的首条大记录和同 key 的连续版本可以突破目标大小。16 位长度字段和 16 位起始偏移各自最多表示 65535。最后一条记录可以跨过这个位置，但后续 Entry 的起点若已超限，就无法继续在该块内追加。热点 key 会带来更大的读块开销和更长的版本扫描，极端情况下构建器会拒绝写入。

### 读到的版本由谁决定

查询参数 `tranc_id == 0` 表示读取最新版本。非零时，目标是取版本号不超过它的最新记录。`SstIterator::max_tranc_id_` 保存查询上限，跨块时继续传给 `BlockIterator`。记录自身的版本可由 `get_cur_tranc_id()` 查看。SST 文件尾中的版本范围字段描述的是文件级信息，当前构建器尚未统计实际范围。

### 迭代器为什么有两层指针和缓存

- **生命周期。** `SST` 和 `Block` 通过 `enable_shared_from_this` 向迭代器传递共享所有权。调用依赖 `shared_from_this()` 的接口前，对象必须已由 `shared_ptr` 管理。
- **复制语义。** 两个 `SstIterator` 副本可以共享同一个 Block。移动其中一个前，如果内部迭代器仍被共享，就先复制它，避免另一个副本也跟着移动。
- **位置相等。** 独立读取同一个块会产生不同的 Block 对象。SST 迭代器按所属 SST 对象、块编号和块内索引确定位置，保证两个独立构造的迭代器能正确比较。
- **缓存粒度。** `cached_value` 保存当前位置的 KV，移动或重新定位时失效。共享 `BlockCache` 缓存整个块，`BloomFilter` 用于快速排除一定不存在的 key。当前 `read_block()` 直接读文件，点查路径尚未接入这两个组件。

### 当前实现中值得进一步验证的边界

这些是根据当前代码整理的复盘问题，区分了设计意图和代码已经保证的行为。

| 位置 | 值得追问的问题 |
|---|---|
| [SkipList::get](../src/skiplist/skipList.cpp) | 当前实现在高层遇到同 key 的可见节点就提前退出。若较新的可见版本只出现在低层，可能读到旧值。可用不同随机层高重复验证多版本点查。 |
| [MemTable::flush_last](../src/memtable/memtable.cpp) | 当前先从冻结队列移除旧表，再调用构建器。若写文件抛异常，如何把它恢复到可查询状态？这一点决定刷盘失败后能否安全重试。 |
| [MemTable 的锁](../src/memtable/memtable.cpp) | `cur_mtx` 与 `frozen_mtx` 分别保护活跃表和冻结队列。`flush_last()` 在队列空时还会切换活跃表，此路径只持有冻结表锁，并发调用时需要核对上层同步条件。 |

## 8. 源码复习路线

| 想回答的问题 | 建议顺序 | 对照测试 |
|---|---|---|
| 为什么能按序导出？ | `random_level → put → SkipListIterator::operator++ → flush` | [test_skiplist.cpp](../test/test_skiplist.cpp) |
| 同一个 key 在多张表里时读哪条？ | `MemTable::get → frozen_get_`，再比较 `begin → SearchItem → HeapIterator` | [test_memtable.cpp](../test/test_memtable.cpp) |
| 从一个下标怎样读出变长记录？ | `add_entry → encode → decode → get_idx_binary → get_value_at` | [test_block.cpp](../test/test_block.cpp) |
| 文件重新打开后怎样恢复索引？ | `finish_block → build → SST::open → decode_meta_from_slice` | [test_blockmeta.cpp](../test/test_blockmeta.cpp) |
| 范围遍历为什么能恰好停住？ | `sst_iters_monotony_predicate → Block::get_monotony_predicate_iters → SstIterator::operator++` | [test_sst.cpp](../test/test_sst.cpp) |

复习时可以遮住第 5 节的结果，自己从 5 条记录推导两个块的偏移，再试着回答下面三个问题。为什么 `b@3` 留在第一块？为什么 `get("b", 4)` 能读到 `B3`？为什么查 d 时先读文件偏移 56，再跳到块内偏移 13？
