#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

struct Entry {
    int key;
    int val;
};

// 编写一个简单的动态数组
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
};

// memtable，作为最上层负责读写的内容，有两个需求，一个是处理写入，然后当写入满了的时候
// 改为只读然后flush下去，然后再重新分配一个新的memtable
struct MemTable {
    Entry* arr;   // 底层数组
    int size;     // 当前元素数量
    int cap;      // 容量
    bool readonly; // 是否只读（好像目前看来没什么必要？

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

    // 二分查找定位。返回 >=0 表示找到下标；
    // 返回 <0 表示插入位置为 -(ret+1)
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

    // 二分查找查询
    bool get(int key, int &out) const {
        int pos = bsearch_pos(key);
        if (pos >= 0) { out = arr[pos].val; return true; }
        return false;
    }

    // 设置只读（如 flush 时）
    void set_readonly() { readonly = true; }

    // 获取底层数组，重置自己为新的空数组用于后续写入
    // 返回旧数组指针与旧元素数量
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

// SSTable： 有序且 key 唯一的数组
struct SSTable {
    Entry* arr;
    int size;
    int cap;

    // 从已有已排序、key 唯一的数组构造，直接接管数组（目前实现的时候memtable插入已经有序）
    SSTable(Entry* src_arr, int src_size, int src_cap) {
        arr = src_arr;
        size = src_size;
        cap = src_cap;
    }

    // 从多个 SSTable 合并成一个新的 SSTable
    // 用k路归并的方式完成合并
    static SSTable* merge_many_tier(DynArray<SSTable*>& ssts) {
        // 总大小上界
        int total_cap = 0;
        for (int i = 0; i < ssts.size; i++) {
            total_cap += ssts.data[i]->size;
        }
        Entry* out = (Entry*)malloc(sizeof(Entry) * total_cap);

        int* idx = (int*)malloc(sizeof(int) * ssts.size);
        for (int i = 0; i < ssts.size; i++) idx[i] = 0;

        int out_size = 0;
        while (true) {
            int min_key = INT_MAX;
            int min_src = -1;
            // 找到当前最小 key 的来源
            for (int i = 0; i < ssts.size; i++) {
                if (idx[i] < ssts.data[i]->size) {
                    int k = ssts.data[i]->arr[idx[i]].key;
                    if (k < min_key) {
                        min_key = k;
                        min_src = i;
                    } else if (k == min_key) {
                        // newer 优先：索引大的覆盖索引小的
                        if (i > min_src) {
                            min_src = i;
                        }
                    }
                }
            }
            if (min_src == -1) break; // 全部用完

            // 取这个 key，并跳过其他 SST 中的相同 key
            Entry chosen = ssts.data[min_src]->arr[idx[min_src]];
            idx[min_src]++;

            for (int j = 0; j < ssts.size; j++) {
                if (j != min_src && idx[j] < ssts.data[j]->size) {
                    if (ssts.data[j]->arr[idx[j]].key == chosen.key) {
                        idx[j]++; // 跳过旧的
                    }
                }
            }

            out[out_size++] = chosen;
        }

        // 收缩结果数组
        Entry* final_arr = (Entry*)malloc(sizeof(Entry) * out_size);
        for (int i = 0; i < out_size; i++) final_arr[i] = out[i];
        free(out);
        free(idx);

        SSTable* s = (SSTable*)malloc(sizeof(SSTable));
        new (s) SSTable(final_arr, out_size, out_size);
        return s;
    }

    // 二分查找查询SST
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

    void free_self() {
        if (arr) free(arr);
        arr = nullptr;
        size = 0;
        cap = 0;
    }
};

//tier compaction，层级中每一个层目前没有引入partition，只有一个sst
struct Level {
    DynArray<SSTable*> ssts; // 本层的sst，由于使用tier compaction，所以每层有很多sst
    int capacity;  // 本层允许的最大key数量
    int max_size;  // 本层允许的最大SST数量
    Level(int cap = 0, int max_sst = 0) {
        ssts = DynArray<SSTable*>();  // 初始化空的动态数组
        capacity = cap;
        max_size = max_sst;
    }
};

// -------------------- LSM 主体 --------------------
struct LSM {
    MemTable* mem;         // 当前写入的 MemTable
    DynArray<Level*> levels; // 多层
    int mem_cap;           // mem 容量（M）
    // int max_size;         // 每层允许的最大SST数量(好像也不是很需要？)
    int level_multiplier;  // 每层放大因子（T）
    int max_levels;        // levels 初始数量

    LSM(int mem_capacity = 10, int level_mult = 10, int initial_levels = 4)
        : levels(4)
    {
        mem_cap = mem_capacity;
        level_multiplier = level_mult;
        max_levels = initial_levels;

        // 初始化 mem
        mem = new MemTable(mem_cap);
        
        // 初始化若干层，每层的空间容量都比上一层放大T倍
        int cur_cap = mem_cap;
        for (int i = 0; i < initial_levels; ++i) {
            Level* lv = (Level*)malloc(sizeof(Level));
            new (lv) Level(cur_cap, 4);
            levels.push_back(lv);
            if (cur_cap > INT_MAX / level_multiplier) cur_cap = INT_MAX;
            else cur_cap *= level_multiplier;
        }
    }

    // ~LSM() {
    //     if (mem) { delete mem; mem = nullptr; }
    //     for (int i = 0; i < levels.size; ++i) {
    //         Level* lv = levels.data[i];
    //         if (lv->sst) {
    //             lv->sst->free_self();
    //             free(lv->sst);
    //         }
    //         lv->~Level();
    //         free(lv);
    //     }
    //     if (levels.data) free(levels.data);
    // }

    // put：写入mem；若mem满则flush，如果还有内容就level compaction
    void put(int key, int val) {
        printf("LSM::put %d, %d\n", key, val);
        if (!mem->put(key, val)) {
            // mem满了或只读的话就先flush然后再写
            flush_mem_to_level0();
            bool ok = mem->put(key, val);
            if (!ok) {
                printf("ERROR: put failed after flush\n");
            }
        }
    }

    // get：先查mem中有没有结果，如果没有再在level中从低到高一点点查
    bool get(int key, int &outv) {
        if (mem->get(key, outv)) return true;
        for (int i = 0; i < levels.size; ++i) {
            for( int j = levels.data[i]->ssts.size - 1 ; j >= 0 ; --j) {
                if (levels.data[i]->ssts.data[j]->get(key, outv)) return true;
            }
        }
        return false;
    }

    // flush mem：创建一个新的SST并尝试放入第一层
    void flush_mem_to_level0() {
        if (mem->size == 0) return;
        int stolen_size = 0, stolen_cap = 0;
        Entry* stolen = mem->steal_array_and_reset(stolen_size, stolen_cap);
        SSTable* new_sst = (SSTable*)malloc(sizeof(SSTable));
        new (new_sst) SSTable(stolen, stolen_size, stolen_cap);
        place_sstable_at_level(new_sst, 0);
    }

    // 将一个sstable放在level idx；若该层已有sstable，则合并
    // 合并过后如果放得下就不动了，如果放不下就继续往下层合并
    void place_sstable_at_level(SSTable* newcomer, int level_idx) {
        if (level_idx >= levels.size) {
            // 如果层数不够了的话就动态扩展一层
            int prev_cap = levels.data[levels.size - 1]->capacity;
            int new_cap = (prev_cap > INT_MAX / level_multiplier) ? INT_MAX : prev_cap * level_multiplier;
            Level* nl = (Level*)malloc(sizeof(Level));
            new (nl) Level(new_cap);
            levels.push_back(nl);
        }

        Level* lv = levels.data[level_idx];
        // 这里现在直接判断当前层的SST数量是否等于最大值
        // 如果没有超过，就直接把这个SST放进来就行
        // 如果超过了，那么就需要合并然后下放到下一层中
        if (lv->ssts.size < lv->max_size) {
            // 该层为空或能够放得下就直接放入
            lv->ssts.push_back(newcomer);
            return;
        } else {
            // 该层都已经满了，那就需要合并
            lv->ssts.push_back(newcomer);
            SSTable* merged = SSTable::merge_many_tier(lv->ssts);

            // newcomer->free_self();
            // free(newcomer);
            // lv->ssts->free_self();
            // free(older);
            lv->ssts.clear();
            // 在tier compaction中，直接推进到下一层
            place_sstable_at_level(merged, level_idx + 1);
        }
    }

    // 打印当前mem和sst的状态，如果有内容的话顺便打印中间的key
    void debug_print() {
        printf("=== LSM State ===\n");
        printf("Mem size=%d (cap=%d): ", mem->size, mem->cap);
        for (int i = 0; i < mem->size; ++i) {
            printf("%d ", mem->arr[i].key);
        }
        printf("\n");

        for (int i = 0; i < levels.size; ++i) {
            Level* lv = levels.data[i];
            if(lv->ssts.size == 0) {
                printf("Level %d: empty cap=%d\n", i, lv->capacity);
            }else{
                for(int j = lv->ssts.size - 1; j >= 0; --j) {
                    printf("Level %d: sst_size=%d cap=%d\n", i, lv->ssts.data[j]->size, lv->ssts.data[j]->cap);
                    for(int k = lv->ssts.data[j]->size - 1; k >= 0; --k) {
                        printf("%d ", lv->ssts.data[j]->arr[k]);
                    }
                    printf("\n");
                }
                
            }
        }
        printf("=================\n");
    }
};

int main() {
    LSM db(4, 4, 4);

    for (int round = 0; round < 8; ++round) {
        for (int i = 1; i < 5; ++i) {
            int key = round * 10 + i;
            db.put(key, key * 10);
            // printf("After put %d:\n");
            // db.debug_print();
        }
    }

    db.debug_print();

    for (int round = 1; round < 8; ++round) {
        for (int i = 1; i < 5; ++i) {
            int key = round * 10 + i;
            db.put(key, key);
            // printf("After put %d:\n");
            // db.debug_print();
        }
    }

    db.debug_print();

    // 测试查询
    int v;
    if (db.get(4, v)) printf("Found key=4 val=%d\n", v); else printf("key=4 not found\n");
    if (db.get(14, v)) printf("Found key=14 val=%d\n", v); else printf("key=14 not found\n");
    if (db.get(74, v)) printf("Found key=74 val=%d\n", v); else printf("key=74 not found\n");
    if (db.get(104, v)) printf("Found key=104 val=%d\n", v); else printf("key=104 not found\n");

    return 0;
}
