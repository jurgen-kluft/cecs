#include "ccore/c_target.h"
#include "ccore/c_arena.h"
#include "ccore/c_debug.h"
#include "ccore/c_math.h"
#include "ccore/c_memory.h"

#include "cecs/c_ecs.h"

namespace ncore
{
    namespace necs
    {
        enum EConfiguration
        {
            MAX_ENTITIES   = 65536u,
            MAX_COMPONENTS = 256u,
            INVALID_SLOT   = 0xFFFFu,
            MIN_PAGE_SIZE  = 16384u, // 16 KiB
        };

#define NULL_ENTITY ((entity_t)0u)
#define INDEX_MASK 0x0000FFFFu
#define GEN_SHIFT 16u

        static inline u16      entity_index(entity_t e) { return (u16)(e & INDEX_MASK); }
        static inline u16      entity_gen(entity_t e) { return (u16)(e >> GEN_SHIFT); }
        static inline entity_t make_entity(u16 index, u16 gen) { return ((entity_t)gen << GEN_SHIFT) | (entity_t)index; }

        struct mask_t
        {
            u64 words[4]; // 256 bits = 32 bytes (2 entities per 64B cache line)
        };

        struct component_bin_t
        {
            u16* sparse;         // Reserved 128 KiB; committed lazily on first add
            u16* dense_entities; // Reserved 128 KiB; committed in 16 KiB pages
            u8*  dense_data;     // Reserved 65536 * element_size; committed in 16 KiB pages

            u32 dense_ent_committed; // Committed bytes in dense_entities
            u32 dense_dat_committed; // Committed bytes in dense_data
            u32 dense_dat_reserved;  // Total reserved bytes in dense_data

            u32  element_size;     // sizeof(ComponentStruct)
            u16  count;            // Active + tombstone count
            u16  last_entity;      // Tracks monotonic order to skip sorting if already sorted
            bool sparse_committed; // False until first component of this type is added
            bool dirty;            // True if tombstones exist or out-of-order insert occurred
        };

        template <typename T> static T* s_cursor_advance(byte*& cursor, uint_t count)
        {
            T* result = (T*)cursor;
            cursor += sizeof(T) * count;
            return result;
        }

        static bool s_cursor_commit(byte* base, byte* cursor, u64& committed, u32 page_size)
        {
            const u64 end      = (u64)(cursor - base);
            const u64 required = (end + page_size - 1) & ~((u64)page_size - 1);
            if (required > committed)
            {
                v_alloc_commit(base + committed, (uint_t)(required - committed));
                committed = required;
            }
            return true;
        }

        /* -------------------------------------------------------------------------
         * 3. Bitmask Helpers
         * ------------------------------------------------------------------------- */
        static inline void mask_set(mask_t* m, u8 comp_id) { m[comp_id >> 6] |= (1ULL << (comp_id & 63u)); }
        static inline void mask_clear(mask_t* m, u8 comp_id) { m[comp_id >> 6] &= ~(1ULL << (comp_id & 63u)); }
        static inline bool mask_has(const mask_t* m, u8 comp_id) { return (m[comp_id >> 6] & (1ULL << (comp_id & 63u))) != 0; }

        /* -------------------------------------------------------------------------
         * 4. World & Component Bin Lifecycle
         * ------------------------------------------------------------------------- */
        static void entity_allocator_init(world_t* w)
        {
            // Slot 0 is reserved for NULL_ENTITY; valid indices start at 1
            w->high_water_entity = 1u;
            w->free_head         = INVALID_SLOT;
            w->alive_count       = 0u;
            g_memset(w->generations, 0, MAX_ENTITIES * sizeof(u16));
        }

        world_t* world_init(u16 max_components)
        {
            // align max_components up to the nearest multiple of 64 (mask word size)
            max_components = (u16)((max_components + 63) & ~63);

            // Use virtual memory to allocate the world structure and arrays
            u32 reserve_size = sizeof(world_t);
            reserve_size += (u32)(sizeof(u64) * max_components * MAX_ENTITIES);
            reserve_size += (u32)(sizeof(component_bin_t) * MAX_COMPONENTS);
            reserve_size += (u32)(sizeof(u16) * MAX_ENTITIES); // generations
            reserve_size += (u32)(sizeof(u16) * MAX_ENTITIES); // free_next

            // Align reserve size to num pages
            u32 page_size = v_alloc_get_page_size();
            reserve_size  = math::alignUp(reserve_size, page_size);

            byte* base      = (byte*)v_alloc_reserve(reserve_size);
            byte* cursor    = base;
            u64   committed = 0;

            world_t* w = s_cursor_advance<world_t>(cursor, (uint_t)sizeof(world_t));
            s_cursor_commit(base, cursor, committed, page_size);
            w->page_size = page_size;

            w->mask_words_per_entity = max_components >> 6;
            w->masks                 = s_cursor_advance<mask_t>(cursor, (uint_t)sizeof(mask_t) * w->mask_words_per_entity * MAX_ENTITIES);
            w->bins                  = s_cursor_advance<component_bin_t>(cursor, (uint_t)sizeof(component_bin_t) * MAX_COMPONENTS);
            w->generations           = s_cursor_advance<u16>(cursor, (uint_t)sizeof(u16) * MAX_ENTITIES);
            w->free_next             = s_cursor_advance<u16>(cursor, (uint_t)sizeof(u16) * MAX_ENTITIES);

            s_cursor_commit(base, cursor, committed, page_size);

            entity_allocator_init(w);

            return w;
        }

        void register_component(world_t* w, u8 comp_id, u32 element_size)
        {
            component_bin_t* bin = &w->bins[comp_id];
            g_memset(bin, 0, sizeof(*bin));

            bin->element_size       = element_size;
            bin->dense_dat_reserved = math::alignUp((u32)(MAX_ENTITIES * element_size), w->page_size);

            // Reserve virtual address space ONLY — 0 KiB physical RAM committed yet
        }

        void world_destroy(world_t* w)
        {
            for (u32 i = 0; i < MAX_COMPONENTS; ++i)
            {
                component_bin_t* bin = &w->bins[i];
                if (bin->element_size == 0)
                    continue;
                v_alloc_release(bin->sparse, MAX_ENTITIES * sizeof(u16));
                v_alloc_release(bin->dense_entities, MAX_ENTITIES * sizeof(u16));
                v_alloc_release(bin->dense_data, bin->dense_dat_reserved);
            }
        }

        /* -------------------------------------------------------------------------
         * 5. Add / Get / Remove Operations
         * ------------------------------------------------------------------------- */
        void* add_raw(world_t* w, u16 entity, u8 comp_id, const void* initial_data)
        {
            component_bin_t* bin = &w->bins[comp_id];

            // Lazy-commit the 128 KiB sparse lookup table on first ever component insertion
            if (!bin->sparse_committed)
            {
                u32 sparse_bytes = MAX_ENTITIES * sizeof(u16); // 128 KiB (8 x 16 KiB pages)
                v_alloc_commit(bin->sparse, sparse_bytes);
                g_memset(bin->sparse, 0xFF, sparse_bytes);
                bin->sparse_committed = true;
            }

            // If entity already has this component, overwrite and return existing slot
            u16 existing = bin->sparse[entity];
            if (existing != INVALID_SLOT)
            {
                void* dst = bin->dense_data + ((u32)existing * bin->element_size);
                if (initial_data)
                    g_memcpy(dst, initial_data, bin->element_size);
                return dst;
            }

            u16 slot = bin->count;

            // Commit next 16 KiB page of dense_entities if needed (every 8,192 instances)
            u32 req_ent_bytes = (u32)(slot + 1u) * sizeof(u16);
            if (req_ent_bytes > bin->dense_ent_committed)
            {
                u32 new_commit = math::alignUp(req_ent_bytes, w->page_size);
                v_alloc_commit((u8*)bin->dense_entities + bin->dense_ent_committed, new_commit - bin->dense_ent_committed);
                bin->dense_ent_committed = new_commit;
            }

            // Commit next 16 KiB page of dense_data if needed
            u32 req_dat_bytes = (u32)(slot + 1u) * bin->element_size;
            if (req_dat_bytes > bin->dense_dat_committed)
            {
                u32 new_commit = math::alignUp(req_dat_bytes, w->page_size);
                v_alloc_commit(bin->dense_data + bin->dense_dat_committed, new_commit - bin->dense_dat_committed);
                bin->dense_dat_committed = new_commit;
            }

            bin->sparse[entity]       = slot;
            bin->dense_entities[slot] = entity;
            bin->count                = slot + 1u;

            if (slot > 0 && entity < bin->last_entity)
            {
                bin->dirty = true; // Out-of-order insertion; maintenance pass will sort
            }
            bin->last_entity = entity;

            const u32 mask_idx = entity * w->mask_words_per_entity;
            mask_set(&w->masks[mask_idx], comp_id);
            if (entity >= w->high_water_entity)
            {
                w->high_water_entity = entity + 1u;
            }

            void* dst = bin->dense_data + ((u32)slot * bin->element_size);
            if (initial_data)
            {
                g_memcpy(dst, initial_data, bin->element_size);
            }
            else
            {
                g_memset(dst, 0, bin->element_size);
            }
            return dst;
        }

        void* get_raw(const world_t* w, u16 entity, u8 comp_id)
        {
            const u32 mask_idx = entity * w->mask_words_per_entity;
            if (!mask_has(&w->masks[mask_idx], comp_id))
                return NULL;
            const component_bin_t* bin  = &w->bins[comp_id];
            u16                    slot = bin->sparse[entity];
            return (void*)(bin->dense_data + ((u32)slot * bin->element_size));
        }

        void remove_component(world_t* w, u16 entity, u8 comp_id)
        {
            const u32 mask_idx = entity * w->mask_words_per_entity;
            if (!mask_has(&w->masks[mask_idx], comp_id))
                return;
            component_bin_t* bin = &w->bins[comp_id];

            // Leave tombstone in dense_data until end-of-frame maintenance so pointers stay valid
            bin->sparse[entity] = INVALID_SLOT;
            bin->dirty          = true;
            mask_clear(&w->masks[mask_idx], comp_id);
        }

        static inline bool is_alive(const world_t* w, entity_t e)
        {
            u16 idx = entity_index(e);
            u16 gen = entity_gen(e);
            return (gen != 0u) && (w->generations[idx] == gen);
        }

        entity_t create_entity(world_t* w)
        {
            u16 idx;

            if (w->free_head != INVALID_SLOT)
            {
                // Pop recycled index from free list
                idx          = w->free_head;
                w->free_head = w->free_next[idx];
            }
            else
            {
                // Bump allocate next fresh index (max 65,535 entities: indices 1..65535)
                if (w->high_water_entity == 0u)
                {
                    return NULL_ENTITY; // Wrapped past 65535: world is full
                }
                idx = w->high_water_entity++;
            }

            // Increment generation, skipping 0 so live handles are never null
            u16 gen = (u16)(w->generations[idx] + 1u);
            if (gen == 0u)
                gen = 1u;
            w->generations[idx] = gen;

            const u32 mask_index = (u32)idx * w->mask_words_per_entity;
            g_memset(&w->masks[mask_index], 0, sizeof(mask_t) * w->mask_words_per_entity);
            w->alive_count++;

            return make_entity(idx, gen);
        }

        void destroy_entity(world_t* w, entity_t e)
        {
            u32 idx = entity_index(e);
            u32 gen = entity_gen(e);

            // Ignore null or already-destroyed handles safely
            if (gen == 0u || w->generations[idx] != gen)
                return;

            // Strip all active components by walking set bits in this entity's 256-bit mask
            const u32 mask_index = idx * w->mask_words_per_entity;
            mask_t*   mask       = &w->masks[mask_index];
            for (u32 word_idx = 0; word_idx < w->mask_words_per_entity; ++word_idx)
            {
                u64 bits = mask[word_idx];
                while (bits != 0ULL)
                {
                    // Find lowest set bit (portable GCC/Clang/MSVC builtin)
#if defined(_MSC_VER)
                    unsigned long bit;
                    _BitScanForward64(&bit, bits);
#else
                    u32 bit = (u32)__builtin_ctzll(bits);
#endif
                    u8 comp_id = (u8)((word_idx << 6u) + bit);
                    remove_component(w, idx, comp_id);

                    bits &= (bits - 1ULL); // Clear lowest set bit
                }
            }

            // Invalidate handle immediately: bump generation so stale handles fail is_alive()
            u16 next_gen = (u16)(gen + 1u);
            if (next_gen == 0u)
                next_gen = 1u;
            w->generations[idx] = next_gen;

            // Push onto intrusive free list
            w->free_next[idx] = w->free_head;
            w->free_head      = idx;
            w->alive_count--;
        }

        /* -------------------------------------------------------------------------
         * 6. End-of-Frame Maintenance: Compact Tombstones + Sort by Entity ID
         * ------------------------------------------------------------------------- */
        void bin_maintain(component_bin_t* bin, void* scratch_elem)
        {
            if (!bin->dirty || bin->count == 0)
                return;

            // Pass 1: Slide live elements down over 0xFFFF tombstones (preserves existing order)
            u16 write = 0;
            for (u16 read = 0; read < bin->count; ++read)
            {
                u16 ent = bin->dense_entities[read];
                if (bin->sparse[ent] == INVALID_SLOT)
                {
                    continue; // Skip deleted tombstone
                }
                if (write != read)
                {
                    g_memcpy(bin->dense_data + ((u32)write * bin->element_size), bin->dense_data + ((u32)read * bin->element_size), bin->element_size);
                    bin->dense_entities[write] = ent;
                    bin->sparse[ent]           = write;
                }
                ++write;
            }
            bin->count = write;
            // Pass 2: Insertion sort by ascending entity_id (O(N) on nearly-sorted arrays)
            for (u16 i = 1; i < bin->count; ++i)
            {
                u16 key_ent = bin->dense_entities[i];
                u16 j       = i;
                if (bin->dense_entities[j - 1u] <= key_ent)
                    continue;
                g_memcpy(scratch_elem, bin->dense_data + ((u32)i * bin->element_size), bin->element_size);
                while (j > 0 && bin->dense_entities[j - 1u] > key_ent)
                {
                    u16 prev_ent = bin->dense_entities[j - 1u];
                    g_memcpy(bin->dense_data + ((u32)j * bin->element_size), bin->dense_data + ((u32)(j - 1u) * bin->element_size), bin->element_size);
                    bin->dense_entities[j] = prev_ent;
                    bin->sparse[prev_ent]  = j;
                    --j;
                }
                g_memcpy(bin->dense_data + ((u32)j * bin->element_size), scratch_elem, bin->element_size);
                bin->dense_entities[j] = key_ent;
                bin->sparse[key_ent]   = j;
            }
            bin->last_entity = (bin->count > 0) ? bin->dense_entities[bin->count - 1u] : 0;
            bin->dirty       = false;
        }
        void maintain_all(world_t* w)
        {
            u8 scratch[1024]; // Stack buffer for components <= 1 KiB
            for (u32 i = 0; i < MAX_COMPONENTS; ++i)
            {
                if (w->bins[i].dirty)
                {
                    bin_maintain(&w->bins[i], scratch);
                }
            }
        }

    } // namespace necs
} // namespace ncore
