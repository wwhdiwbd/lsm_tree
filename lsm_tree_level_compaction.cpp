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

    // 从两个已排序数组合并构造新的 SSTable（newer 优先覆盖 older）
    // 返回新的 SSTable*（其内部 arr 为新分配的数组）
    static SSTable* merge_newer_over_old(Entry* newer_arr, int newer_size, Entry* older_arr, int older_size) {
        // 分配最大可能的空间
        int max_cap = newer_size + older_size;
        Entry* out = (Entry*)malloc(sizeof(Entry) * max_cap);
        int in = 0, io = 0, pos = 0;
        while (in < newer_size && io < older_size) {
            if (newer_arr[in].key < older_arr[io].key) {
                out[pos++] = newer_arr[in];
                ++in;
            } else if (newer_arr[in].key > older_arr[io].key) {
                out[pos++] = older_arr[io];
                ++io;
            } else {
                // equal keys -> choose newer's entry (overwrite older)
                out[pos++] = newer_arr[in];
                ++in; ++io;
            }
        }
        while (in < newer_size) { out[pos++] = newer_arr[in]; ++in; }
        while (io < older_size) { out[pos++] = older_arr[io]; ++io; }
        // 这里还可以优化一下，把out后面的那些内容缩减回去
        SSTable* s = (SSTable*)malloc(sizeof(SSTable));
        new (s) SSTable(out, pos, pos);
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

//level compaction，层级中每一个层目前没有引入partition，只有一个sst
struct Level {
    SSTable* sst;
    int capacity;  // 本层允许的最大key数量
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
            new (lv) Level(cur_cap);
            levels.push_back(lv);
            if (cur_cap > INT_MAX / level_multiplier) cur_cap = INT_MAX;
            else cur_cap *= level_multiplier;
        }
    }

    ~LSM() {
        if (mem) { delete mem; mem = nullptr; }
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
            Level* lv = levels.data[i];
            if (lv->sst) {
                if (lv->sst->get(key, outv)) return true;
            }
        }
        return false;
    }

    // flush mem：创建一个新的SST并尝试放入第一层，如果第一层有东西就直接合并，合并过后如果太大就继续下放合并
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
            // 该层已有旧表，需要合并
            SSTable* older = lv->sst;
            lv->sst = nullptr;
            SSTable* merged = SSTable::merge_newer_over_old(newcomer->arr, newcomer->size, older->arr, older->size);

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
            if (lv->sst) {
                printf("Level %d: sst_size=%d cap=%d keys=", 
                    i, lv->sst->size, lv->capacity);
                for (int j = 0; j < lv->sst->size; ++j) {
                    printf("%d ", lv->sst->arr[j].key);
                }
                printf("\n");
            } else {
                printf("Level %d: empty cap=%d\n", i, lv->capacity);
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