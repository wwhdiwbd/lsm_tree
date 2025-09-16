// lsm_level_compaction_simple.cpp
// g++ -std=c++17 lsm_level_compaction_simple.cpp -O2 -o lsm
//
// 纯内存 LSM-Tree（无 STL），实现 level compaction（每层只保留一个 SSTable）
// - MemTable：可写、有序数组（插入时覆盖已有 key）
// - SSTable：有序数组（只读）
// - Levels：每层只保存一个 SSTable*，每层容量按 multiplier 指数增长
// - 合并规则：当把一个新的 SSTable 放到 level i，如果 level i 已有 SSTable，则合并（newer 优先覆盖 older）并把合并结果推入 level i+1（递归）
// - 没有 WAL、没有时间戳，写的规则是“新写一定覆盖旧写”
//

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

// -------------------- 基础类型 --------------------
struct Entry {
    int key;
    int val;
};

// -------------------- 简单动态数组（仅用于 levels 容器） --------------------
template<typename T>
struct DynArray {
    T* data;
    int size;
    int cap;
    DynArray(int init_cap = 4) {
        cap = init_cap > 0 ? init_cap : 4;
        data = (T*)malloc(sizeof(T) * cap);
        size = 0;
    }
    void push_back(const T& v) {
        if (size >= cap) {
            cap *= 2;
            data = (T*)realloc(data, sizeof(T) * cap);
        }
        data[size++] = v;
    }
    void clear() { size = 0; }
    // 注意：没有自动 free data 的逻辑，调用者负责
};

// -------------------- MemTable（可写、有序数组） --------------------
struct MemTable {
    Entry* arr;   // 底层数组
    int size;     // 当前元素数量
    int cap;      // 容量
    bool readonly;

    MemTable(int c = 16) {
        cap = c > 0 ? c : 16;
        arr = (Entry*)malloc(sizeof(Entry) * cap);
        size = 0;
        readonly = false;
    }

    ~MemTable() {
        if (arr) free(arr);
        arr = nullptr;
        size = 0; cap = 0;
    }

    bool is_full() const { return size >= cap; }
    bool is_readonly() const { return readonly; }

    // 二分查找定位。返回 >=0 表示找到下标；返回 <0 表示插入位置为 -(ret+1)
    int bsearch_pos(int key) const {
        int l = 0, r = size - 1;
        while (l <= r) {
            int m = (l + r) >> 1;
            if (arr[m].key == key) return m;
            if (arr[m].key < key) l = m + 1;
            else r = m - 1;
        }
        return -(l + 1);
    }

    // 插入或覆盖已有 key（保持数组按 key 升序）
    // 返回 true 表示写入成功；若 readonly 或 已满则返回 false
    bool put(int key, int val) {
        if (readonly || is_full()) return false;
        int pos = bsearch_pos(key);
        if (pos >= 0) {
            // 覆盖
            arr[pos].val = val;
            return true;
        }
        int ins = -(pos + 1);
        // 右移腾出位置
        for (int i = size; i > ins; --i) arr[i] = arr[i-1];
        arr[ins].key = key;
        arr[ins].val = val;
        ++size;
        return true;
    }

    // 查询（binary search）
    bool get(int key, int &out) const {
        int pos = bsearch_pos(key);
        if (pos >= 0) { out = arr[pos].val; return true; }
        return false;
    }

    // 设置只读（如 flush 时）
    void set_readonly() { readonly = true; }

    // steal 底层数组，重置自己为新的空数组（保留同样 capacity）
    // 返回旧数组指针与旧元素数量（caller 负责 free 旧数组或交给 SSTable 接管）
    Entry* steal_array_and_reset(int &out_size, int &out_cap) {
        Entry* old = arr;
        out_size = size;
        out_cap = cap;
        // 分配新的数组作为新的可写 mem
        arr = (Entry*)malloc(sizeof(Entry) * cap);
        size = 0;
        readonly = false;
        return old;
    }
};

// -------------------- SSTable（只读、不可变） --------------------
// 这里我们让 SSTable 拥有一个有序且 key 唯一的 Entry 数组（arr），并保存 size。
// 构造时会复制/接管数组内容，析构时释放。
struct SSTable {
    Entry* arr;
    int size;
    int cap;

    // 从已有已排序、key 唯一的数组构造，直接接管数组（避免拷贝）
    // 说明：这里我们假定 src_arr 中 key 已经是唯一且已排序（来自 MemTable steal），
    // 因此可以直接接管而无需再做 dedup。
    SSTable(Entry* src_arr, int src_size, int src_cap) {
        arr = src_arr;
        size = src_size;
        cap = src_cap;
    }

    // 从两个已排序数组合并构造新的 SSTable（newer 优先覆盖 older）
    // newer_arr/newer_size : 来自较新的表（当 key 冲突时使用 newer 的值）
    // older_arr/older_size : 来自较旧的表
    // 返回新的 SSTable*（其内部 arr 为新分配的数组）
    static SSTable* merge_newer_over_old(Entry* newer_arr, int newer_size, Entry* older_arr, int older_size) {
        // 分配最大可能的空间
        int max_cap = newer_size + older_size;
        Entry* out = (Entry*)malloc(sizeof(Entry) * max_cap);
        int in = 0, io = 0;
        while (in < newer_size && io < older_size) {
            if (newer_arr[in].key < older_arr[io].key) {
                out[in+io] = newer_arr[in];
                ++in;
            } else if (newer_arr[in].key > older_arr[io].key) {
                out[in+io] = older_arr[io];
                ++io;
            } else {
                // equal keys -> choose newer's entry (overwrite older)
                out[in+io] = newer_arr[in];
                ++in; ++io;
            }
        }
        while (in < newer_size) { out[in+io] = newer_arr[in]; ++in; }
        while (io < older_size) { out[in+io] = older_arr[io]; ++io; }
        int out_size = in + io;

        // Now out[] may contain duplicates only if input arrays had duplicates (they shouldn't).
        // But to be safe, we deduplicate adjacent equal keys keeping the rightmost occurrence
        // However, given construction, duplicates between newer and older handled above; duplicates within same array shouldn't exist.
        // We'll still do a simple dedup pass to produce a compact array.
        int k = 0;
        for (int i = 0; i < out_size; ++i) {
            if (k > 0 && out[k-1].key == out[i].key) {
                // overwrite previous with current (keep later)
                out[k-1] = out[i];
            } else {
                out[k++] = out[i];
            }
        }
        // shrink to k
        Entry* final_arr = (Entry*)malloc(sizeof(Entry) * k);
        for (int i = 0; i < k; ++i) final_arr[i] = out[i];
        free(out);
        // construct SSTable with final_arr
        SSTable* s = (SSTable*)malloc(sizeof(SSTable));
        new (s) SSTable(final_arr, k, k);
        return s;
    }

    // 查询（binary search）
    bool get(int key, int &outv) const {
        int l = 0, r = size - 1;
        while (l <= r) {
            int m = (l + r) >> 1;
            if (arr[m].key == key) { outv = arr[m].val; return true; }
            if (arr[m].key < key) l = m + 1;
            else r = m - 1;
        }
        return false;
    }

    // 释放内部资源
    void free_self() {
        if (arr) free(arr);
        arr = nullptr;
        size = 0;
        cap = 0;
    }
};

// -------------------- Level（每层只保留一个 SSTable* 或为空） --------------------
struct Level {
    SSTable* sst;  // 当前层的唯一 SSTable（可为 nullptr 表示空）
    int capacity;  // 本层允许的最大 key 数量（不是文件数）——即当 sst->size > capacity 时需要向更深层推进
    Level(int cap = 0) {
        sst = nullptr;
        capacity = cap;
    }
};

// -------------------- LSM 主体 --------------------
struct LSM {
    MemTable* mem;         // 当前写入的 MemTable
    DynArray<Level*> levels; // 多层
    int mem_cap;           // mem 容量（M）
    int level_multiplier;  // 每层放大因子（T）
    int max_levels;        // levels 初始数量（可以动态增长）

    LSM(int mem_capacity = 8, int level_mult = 10, int initial_levels = 4)
        : levels(4)
    {
        mem_cap = mem_capacity;
        level_multiplier = level_mult;
        max_levels = initial_levels;

        // 初始化 mem
        mem = new MemTable(mem_cap);

        // 初始化若干层，每层 capacity = mem_cap * (level_multiplier ^ i)
        int cur_cap = mem_cap;
        for (int i = 0; i < initial_levels; ++i) {
            Level* lv = (Level*)malloc(sizeof(Level));
            new (lv) Level(cur_cap);
            levels.push_back(lv);
            // 注意：可能 overflow，但在演示中参数较小
            if (cur_cap > INT_MAX / level_multiplier) cur_cap = INT_MAX;
            else cur_cap *= level_multiplier;
        }
    }

    ~LSM() {
        // 释放 mem
        if (mem) { delete mem; mem = nullptr; }
        // 释放各层 SSTable 和 Level struct
        for (int i = 0; i < levels.size; ++i) {
            Level* lv = levels.data[i];
            if (lv->sst) {
                lv->sst->free_self();
                free(lv->sst);
            }
            lv->~Level();
            free(lv);
        }
        if (levels.data) free(levels.data);
    }

    // put：写入 mem；若 mem 满则 flush（steal）到 level0 并触发 level compaction
    void put(int key, int val) {
        printf("LSM::put %d, %d\n", key, val);
        if (!mem->put(key, val)) {
            // mem 满或只读：flush 并再写
            flush_mem_to_level0();
            bool ok = mem->put(key, val);
            if (!ok) {
                // 如果仍写不进来，说明 mem_cap 设置为 0 或异常，打印错误
                printf("ERROR: put failed after flush\n");
            }
        }
    }

    // get：先查 mem，再查每层（从低层到高层，level0 是最新 -> 所以从 0 到 N 搜索并在每层里直接查唯一 sst）
    bool get(int key, int &outv) {
        if (mem->get(key, outv)) return true;
        for (int i = 0; i < levels.size; ++i) {
            Level* lv = levels.data[i];
            if (lv->sst) {
                if (lv->sst->get(key, outv)) return true;
            }
        }
        return false;
    }

    // flush mem -> 创建一个新的 SSTable（直接接管 mem 的数组）并尝试放入 level 0（触发合并）
    void flush_mem_to_level0() {
        if (mem->size == 0) return;
        // steal mem 数组
        int stolen_size = 0, stolen_cap = 0;
        Entry* stolen = mem->steal_array_and_reset(stolen_size, stolen_cap);
        // stolen 已排序且 key 在数组中唯一（由 MemTable 保证）
        // 直接用 stolen 构造新的 SSTable（接管数组）
        SSTable* new_sst = (SSTable*)malloc(sizeof(SSTable));
        new (new_sst) SSTable(stolen, stolen_size, stolen_cap);

        // 将 new_sst 放入 level 0（如果 level0 为空则直接放置；否则合并并推进）
        place_sstable_at_level(new_sst, 0);
    }

    // 将一个 sstable 放在 level idx；若该层已有 sstable，则合并（newer 优先覆盖 older），并将合并结果推进到下一层（递归）
    void place_sstable_at_level(SSTable* newcomer, int level_idx) {
        // 确保有足够层数
        while (level_idx >= levels.size) {
            // 动态扩展一层，按上层 capacity * level_multiplier
            int prev_cap = levels.data[levels.size - 1]->capacity;
            int new_cap = (prev_cap > INT_MAX / level_multiplier) ? INT_MAX : prev_cap * level_multiplier;
            Level* nl = (Level*)malloc(sizeof(Level));
            new (nl) Level(new_cap);
            levels.push_back(nl);
        }

        Level* lv = levels.data[level_idx];
        if (lv->sst == nullptr) {
            // 该层为空，直接放入；若该 sst 的大小超过本层 capacity，则需要推进到下一层
            lv->sst = newcomer;
            if (lv->sst->size > lv->capacity) {
                // 需要推进到下一层
                SSTable* to_move = lv->sst;
                lv->sst = nullptr;
                place_sstable_at_level(to_move, level_idx + 1);
            }
            return;
        } else {
            // 该层已有旧表，需要把 newcomer（newer）和旧表（older）合并，合并结果放到下一层
            SSTable* older = lv->sst;
            lv->sst = nullptr; // 清空当前层

            // 合并 newer over older（newer 优先）
            SSTable* merged = SSTable::merge_newer_over_old(newcomer->arr, newcomer->size, older->arr, older->size);

            // 释放内存：newcomer、older 的内部数组和对象都要释放（merged 已复制结果）
            newcomer->free_self();
            free(newcomer);
            older->free_self();
            free(older);
            
            // 如果放得下，就不需要再推进
            if( merged->size <= lv->capacity) {
                lv->sst = merged;
            }else{
                // 放不下，需要推进到下一层
                place_sstable_at_level(merged, level_idx + 1);
            }
        }
    }

    // debug 打印当前状态（简单）
    void debug_print() {
        printf("=== LSM State ===\n");
        printf("Mem size=%d (cap=%d): ", mem->size, mem->cap);
        for (int i = 0; i < mem->size; ++i) {
            printf("%d ", mem->arr[i].key);  // 假设 mem->data 里有 key
        }
        printf("\n");

        for (int i = 0; i < levels.size; ++i) {
            Level* lv = levels.data[i];
            if (lv->sst) {
                printf("Level %d: sst_size=%d cap=%d keys=", 
                    i, lv->sst->size, lv->capacity);
                for (int j = 0; j < lv->sst->size; ++j) {
                    printf("%d ", lv->sst->arr[j].key); // 打印 SST 中的 key
                }
                printf("\n");
            } else {
                printf("Level %d: empty cap=%d\n", i, lv->capacity);
            }
        }
        printf("=================\n");
    }

};

// -------------------- 简单演示 --------------------
int main() {
    // 配置：mem_cap = 4，level_multiplier = 3（每层容量放大 3 倍），初始层数 3
    LSM db(4, 4, 4);

    // 插入若干 key。我们用分段 key 使得每次 flush 生成的 SSTable 有不同 key 区间，以便看到合并效果
    for (int round = 0; round < 8; ++round) {
        for (int i = 1; i < 5; ++i) {
            int key = round * 10 + i; // 每个 round 产生 4 个连续 key
            db.put(key, key * 10);
            printf("After put %d:\n");
            db.debug_print();
        }
        // 每次 mem 满自动 flush -> 放到 level0，并可能触发合并推进
    }

    // db.debug_print();

    // 测试查询
    int v;
    if (db.get(4, v)) printf("Found key=4 val=%d\n", v); else printf("key=4 not found\n");
    if (db.get(14, v)) printf("Found key=14 val=%d\n", v); else printf("key=14 not found\n");
    if (db.get(104, v)) printf("Found key=104 val=%d\n", v); else printf("key=104 not found\n");

    return 0;
}
