#include "ccore/c_target.h"
#include "ccore/c_arena.h"
#include "ccore/c_debug.h"
#include "ccore/c_math.h"
#include "ccore/c_memory.h"

#include "cecs/c_ecs1.h"

namespace ncore
{
    namespace necs
    {
        enum EConfiguration
        {
            INVALID_SLOT  = 0xFFFFu,
            MIN_PAGE_SIZE = 16384u, // 16 KiB
        };

#define NULL_ENTITY ((entity_t)0xffffffffu)
#define INDEX_MASK 0x0000FFFFu
#define GEN_SHIFT 16u

        struct cp_bin_t
        {
            u16* m_sparse;                        // Reserved 128 KiB; committed lazily on first add
            u16* m_dense_entities;                // Reserved 128 KiB; committed in 16 KiB pages
            u8*  m_dense_data;                    // Reserved 65536 * element_size; committed in 16 KiB pages
            u32  m_sparse_committed_size;         // Committed number of bytes for m_sparse
            u32  m_dense_data_committed_size;     // Committed number of bytes for m_dense_data
            u32  m_dense_entities_committed_size; // Committed number of bytes for m_dense_entities
            u32  m_element_size;                  // sizeof(ComponentStruct)
            u16  m_count;                         // Active + tombstone count
            u16  m_last_entity;                   // Tracks monotonic order to skip sorting if already sorted
            u16  m_reserved_pages;                // Number of reserved pages for this component bin
            bool m_dirty;                         // True if tombstones exist or out-of-order insert occurred
        };

        template <typename T> static T* s_cursor_advance(byte*& cursor, uint_t count)
        {
            T* result = (T*)cursor;
            cursor += sizeof(T) * count;
            return result;
        }

        static bool s_cursor_commit(byte* base, byte* cursor, u32& committed, u32 page_size)
        {
            const u32 end      = (u32)(cursor - base);
            const u32 required = (end + page_size - 1) & ~(page_size - 1);
            if (required > committed)
            {
                v_alloc_commit(base + committed, (uint_t)(required - committed));
                committed = required;
            }
            return true;
        }

        template <typename T>
        static void s_ensure_committed(T* base, u32& committed_bytes, u32 required_bytes, u32 maximum_bytes, u32 page_size, bool initialize_new = false, u8 initial_value = 0)
        {
            ASSERT(base != nullptr);
            ASSERT(page_size != 0);
            ASSERT((page_size & (page_size - 1u)) == 0);
            ASSERT(required_bytes <= maximum_bytes);
            ASSERT(maximum_bytes <= 0xFFFFFFFFu - (page_size - 1u));
            ASSERT(((uptr_t)base % page_size) == 0);
            ASSERT((committed_bytes % page_size) == 0);

            const u32 reserved_bytes = math::alignUp(maximum_bytes, page_size);
            const u32 target_bytes   = math::alignUp(required_bytes, page_size);
            ASSERT(committed_bytes <= reserved_bytes);
            ASSERT(target_bytes <= reserved_bytes);
            if (target_bytes <= committed_bytes)
                return;

            byte* region = (byte*)base;
            v_alloc_commit(region + committed_bytes, target_bytes - committed_bytes);
            if (initialize_new)
                g_memset(region + committed_bytes, initial_value, target_bytes - committed_bytes);
            committed_bytes = target_bytes;
        }

        /* -------------------------------------------------------------------------
         * 3. Entity & Bitmask Helpers
         * ------------------------------------------------------------------------- */
        static inline u16      entity_index(entity_t e) { return (u16)(e & INDEX_MASK); }
        static inline u16      entity_gen(entity_t e) { return (u16)(e >> GEN_SHIFT); }
        static inline entity_t make_entity(u16 index, u16 gen) { return ((entity_t)gen << GEN_SHIFT) | (entity_t)index; }
        static inline bool     entity_is_null(entity_t e) { return e == NULL_ENTITY; }
        static inline bool     entity_is_alive(const world_t* w, entity_t e)
        {
            const u16 index = entity_index(e);
            const u16 gen   = entity_gen(e);
            return index < w->m_max_entities && gen != 0u && w->m_generations[index] == gen;
        }

        static inline void mask_set(mask_t* m, u8 comp_id) { m[comp_id >> 6] |= (1ULL << (comp_id & 63u)); }
        static inline void mask_clear(mask_t* m, u8 comp_id) { m[comp_id >> 6] &= ~(1ULL << (comp_id & 63u)); }
        static inline bool mask_has(const mask_t* m, u8 comp_id) { return (m[comp_id >> 6] & (1ULL << (comp_id & 63u))) != 0; }

        /* -------------------------------------------------------------------------
         * 4. World & Component Bin Lifecycle
         * ------------------------------------------------------------------------- */
        world_t* world_init(u16 max_entities, u16 max_components)
        {
            // align max_components up to the nearest multiple of 64 (mask word size)
            const u32 aligned_max_components = ((u32)max_components + 63u) & ~63u;
            if (aligned_max_components == 0u || aligned_max_components > 256u)
                return nullptr;
            max_components = (u16)aligned_max_components;

            // align max entities up to the nearest multiple of 8192
            const u32 aligned_max_entities = ((u32)max_entities + 8191u) & ~8191u;
            max_entities                   = aligned_max_entities > 0xFFFFu ? 0xFFFFu : (u16)aligned_max_entities;

            // Use virtual memory to allocate the world structure and arrays
            u32 reserve_size = sizeof(world_t);
            reserve_size += (u32)(sizeof(mask_t) * (max_components >> 6) * max_entities);
            reserve_size += (u32)(sizeof(cp_bin_t) * max_components);
            reserve_size += (u32)(sizeof(u16) * max_entities); // generations
            reserve_size += (u32)(sizeof(u16) * max_entities); // free_next

            // Align reserve size to num pages
            const u32 page_size = v_alloc_get_page_size();
            reserve_size        = (reserve_size + page_size - 1u) & ~(page_size - 1u);

            byte* base = (byte*)v_alloc_reserve((uint_t)reserve_size);
            if (base == nullptr)
                return nullptr;
                
            byte* cursor    = base;
            u32   committed = 0;

            world_t* w = s_cursor_advance<world_t>(cursor, 1);
            s_cursor_commit(base, cursor, committed, page_size);
            w->m_page_size     = page_size;
            w->m_reserved_size = reserve_size;

            w->m_max_components = max_components;
            w->m_max_entities   = max_entities;
            w->m_max_components = max_components;
            w->m_masks          = s_cursor_advance<mask_t>(cursor, (w->m_max_components >> 6) * w->m_max_entities);
            w->m_bins           = s_cursor_advance<cp_bin_t>(cursor, max_components);
            w->m_generations    = s_cursor_advance<u16>(cursor, w->m_max_entities);
            w->m_free_next      = s_cursor_advance<u16>(cursor, w->m_max_entities);

            s_cursor_commit(base, cursor, committed, page_size);

            w->m_high_water_entity = 0u;
            w->m_free_head         = INVALID_SLOT;
            w->m_alive_count       = 0u;
            g_memset(w->m_generations, 0, w->m_max_entities * sizeof(u16));

            return w;
        }

        void world_destroy(world_t* w)
        {
            const u32 page_size      = w->m_page_size;
            const u32 max_components = w->m_max_components;
            for (u32 i = 0; i < max_components; ++i)
            {
                cp_bin_t* bin = &w->m_bins[i];
                if (bin->m_reserved_pages == 0)
                    continue;
                const u32 reserved_size = bin->m_reserved_pages * page_size;
                v_alloc_release(bin->m_sparse, reserved_size);
            }

            v_alloc_release(w, w->m_reserved_size);
        }

        void register_component(world_t* w, u8 comp_id, u32 element_size)
        {
            // A component must have a size greater than 4 bytes and less or equal than 4KiB
            ASSERT(element_size > 4 && element_size < (w->m_page_size >> 2));

            cp_bin_t* bin = &w->m_bins[comp_id];
            g_memset(bin, 0, sizeof(*bin));
            bin->m_element_size = element_size;

            const u32 sparse_max_bytes         = w->m_max_entities * sizeof(u16);
            const u32 dense_data_max_bytes     = w->m_max_entities * bin->m_element_size;
            const u32 dense_entities_max_bytes = w->m_max_entities * sizeof(u16);
            const u32 sparse_reserved_bytes         = math::alignUp(sparse_max_bytes, w->m_page_size);
            const u32 dense_data_reserved_bytes     = math::alignUp(dense_data_max_bytes, w->m_page_size);
            const u32 dense_entities_reserved_bytes = math::alignUp(dense_entities_max_bytes, w->m_page_size);
            const u32 reserve_size                  = sparse_reserved_bytes + dense_data_reserved_bytes + dense_entities_reserved_bytes;

            byte* base = (byte*)v_alloc_reserve(reserve_size);
            if (base == nullptr)
            {
                bin->m_element_size = 0;
                return;
            }

            bin->m_reserved_pages = (u16)(reserve_size / w->m_page_size);
            bin->m_sparse         = (u16*)base;
            bin->m_dense_data     = base + sparse_reserved_bytes;
            bin->m_dense_entities = (u16*)(base + sparse_reserved_bytes + dense_data_reserved_bytes);
        }

        /* -------------------------------------------------------------------------
         * 5. Add / Get / Remove Operations
         * ------------------------------------------------------------------------- */
        void* add_raw(world_t* w, entity_t entity, u8 comp_id, const void* initial_data)
        {
            if (!entity_is_alive(w, entity) || comp_id >= w->m_max_components)
                return nullptr;

            const u16 index = entity_index(entity);
            cp_bin_t* bin   = &w->m_bins[comp_id];
            if (bin->m_element_size == 0)
                return nullptr;

            const u32 sparse_required_bytes = ((u32)index + 1u) * sizeof(u16);
            const u32 sparse_max_bytes      = w->m_max_entities * sizeof(u16);
            s_ensure_committed(bin->m_sparse, bin->m_sparse_committed_size, sparse_required_bytes, sparse_max_bytes, w->m_page_size, true, 0xFFu);

            // If entity already has this component, overwrite and return existing slot
            u16 existing = bin->m_sparse[index];
            if (existing != INVALID_SLOT)
            {
                void* dst = bin->m_dense_data + ((u32)existing * bin->m_element_size);
                if (initial_data)
                    g_memcpy(dst, initial_data, bin->m_element_size);
                return dst;
            }

            const u32 slot = bin->m_count;
            if (slot >= w->m_max_entities)
                return nullptr;

            const u32 dense_entities_required_bytes = (slot + 1u) * sizeof(u16);
            const u32 dense_entities_max_bytes      = w->m_max_entities * sizeof(u16);
            s_ensure_committed(bin->m_dense_entities, bin->m_dense_entities_committed_size, dense_entities_required_bytes, dense_entities_max_bytes, w->m_page_size);

            const u32 dense_data_required_bytes = (slot + 1u) * bin->m_element_size;
            const u32 dense_data_max_bytes      = w->m_max_entities * bin->m_element_size;
            s_ensure_committed(bin->m_dense_data, bin->m_dense_data_committed_size, dense_data_required_bytes, dense_data_max_bytes, w->m_page_size);

            bin->m_sparse[index]        = slot;
            bin->m_dense_entities[slot] = index;
            bin->m_count                = slot + 1u;

            if (slot > 0 && index < bin->m_last_entity)
            {
                bin->m_dirty = true; // Out-of-order insertion; maintenance pass will sort
            }
            bin->m_last_entity = index;

            const u32 mask_idx = index * (w->m_max_components >> 6);
            mask_set(&w->m_masks[mask_idx], comp_id);
            if (index >= w->m_high_water_entity)
            {
                w->m_high_water_entity = index + 1u;
            }

            void* dst = bin->m_dense_data + ((u32)slot * bin->m_element_size);
            if (initial_data)
            {
                g_memcpy(dst, initial_data, bin->m_element_size);
            }
            else
            {
                g_memset(dst, 0, bin->m_element_size);
            }
            return dst;
        }

        void* get_raw(const world_t* w, entity_t entity, u8 comp_id)
        {
            if (!entity_is_alive(w, entity) || comp_id >= w->m_max_components)
                return nullptr;

            const u32 index    = entity_index(entity);
            const u32 mask_idx = index * (w->m_max_components >> 6);
            if (!mask_has(&w->m_masks[mask_idx], comp_id))
                return NULL;
            const cp_bin_t* bin = &w->m_bins[comp_id];
            if (bin->m_element_size == 0)
                return nullptr;
            u16 slot = bin->m_sparse[index];
            return (void*)(bin->m_dense_data + ((u32)slot * bin->m_element_size));
        }

        void* get_raw_unchecked(const world_t* w, entity_t entity, u8 comp_id)
        {
            const u32       index = entity_index(entity);
            const cp_bin_t* bin   = &w->m_bins[comp_id];
            u16             slot  = bin->m_sparse[index];
            return (void*)(bin->m_dense_data + ((u32)slot * bin->m_element_size));
        }

        void remove_component(world_t* w, entity_t entity, u8 comp_id)
        {
            if (!entity_is_alive(w, entity) || comp_id >= w->m_max_components)
                return;

            const u32 index    = entity_index(entity);
            const u32 mask_idx = index * (w->m_max_components >> 6);
            if (!mask_has(&w->m_masks[mask_idx], comp_id))
                return;
            cp_bin_t* bin = &w->m_bins[comp_id];
            if (bin->m_element_size == 0)
                return;

            // Leave tombstone in dense_data until end-of-frame maintenance so pointers stay valid
            bin->m_sparse[index] = INVALID_SLOT;
            bin->m_dirty         = true;
            mask_clear(&w->m_masks[mask_idx], comp_id);
        }

        entity_t create_entity(world_t* w)
        {
            u16 idx;

            if (w->m_free_head != INVALID_SLOT)
            {
                // Pop recycled index from free list
                idx            = w->m_free_head;
                w->m_free_head = w->m_free_next[idx];
            }
            else
            {
                if (w->m_high_water_entity >= w->m_max_entities)
                    return NULL_ENTITY;
                idx = (u16)w->m_high_water_entity++;
            }

            // Increment generation, skipping 0 so live handles are never null
            u16 gen = (u16)(w->m_generations[idx] + 1u);
            if (gen == 0u)
                gen = 1u;
            w->m_generations[idx] = gen;

            const u32 mask_index = (u32)idx * (w->m_max_components >> 6);
            g_memset(&w->m_masks[mask_index], 0, sizeof(mask_t) * (w->m_max_components >> 6));
            w->m_alive_count++;

            return make_entity(idx, gen);
        }

        void destroy_entity(world_t* w, entity_t e)
        {
            u32 idx = entity_index(e);
            u32 gen = entity_gen(e);

            // Ignore null or already-destroyed handles safely
            if (!entity_is_alive(w, e))
                return;

            // Strip all active components by walking set bits in this entity's 256-bit mask
            const u32 mask_index = idx * (w->m_max_components >> 6);
            mask_t*   mask       = &w->m_masks[mask_index];
            for (u16 word_idx = 0; word_idx < (w->m_max_components >> 6); ++word_idx)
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
                    remove_component(w, e, comp_id);

                    bits &= (bits - 1ULL); // Clear lowest set bit
                }
            }

            // Invalidate handle immediately: bump generation so stale handles fail is_alive()
            u16 next_gen = (u16)(gen + 1u);
            if (next_gen == 0u)
                next_gen = 1u;
            w->m_generations[idx] = next_gen;

            // Push onto intrusive free list
            w->m_free_next[idx] = w->m_free_head;
            w->m_free_head      = idx;
            w->m_alive_count--;
        }

        /* -------------------------------------------------------------------------
         * 6. End-of-Frame Maintenance: Compact Tombstones + Sort by Entity ID
         * ------------------------------------------------------------------------- */
        void bin_maintain(cp_bin_t* bin, void* scratch_elem)
        {
            // Pass 1: Slide live elements down over 0xFFFF tombstones (preserves existing order)
            u16 write = 0;
            for (u16 read = 0; read < bin->m_count; ++read)
            {
                u16 ent = bin->m_dense_entities[read];
                if (bin->m_sparse[ent] == INVALID_SLOT)
                {
                    continue; // Skip deleted tombstone
                }
                if (write != read)
                {
                    g_memcpy(bin->m_dense_data + ((u32)write * bin->m_element_size), bin->m_dense_data + ((u32)read * bin->m_element_size), bin->m_element_size);
                    bin->m_dense_entities[write] = ent;
                    bin->m_sparse[ent]           = write;
                }
                ++write;
            }
            bin->m_count = write;

            // Pass 2: Insertion sort by ascending entity_id (O(N) on nearly-sorted arrays)
            for (u16 i = 1; i < bin->m_count; ++i)
            {
                u16 key_ent = bin->m_dense_entities[i];
                u16 j       = i;
                if (bin->m_dense_entities[j - 1u] <= key_ent)
                    continue;
                g_memcpy(scratch_elem, bin->m_dense_data + ((u32)i * bin->m_element_size), bin->m_element_size);
                while (j > 0 && bin->m_dense_entities[j - 1u] > key_ent)
                {
                    u16 prev_ent = bin->m_dense_entities[j - 1u];
                    g_memcpy(bin->m_dense_data + ((u32)j * bin->m_element_size), bin->m_dense_data + ((u32)(j - 1u) * bin->m_element_size), bin->m_element_size);
                    bin->m_dense_entities[j] = prev_ent;
                    bin->m_sparse[prev_ent]  = j;
                    --j;
                }
                g_memcpy(bin->m_dense_data + ((u32)j * bin->m_element_size), scratch_elem, bin->m_element_size);
                bin->m_dense_entities[j] = key_ent;
                bin->m_sparse[key_ent]   = j;
            }
            bin->m_last_entity = (bin->m_count > 0) ? bin->m_dense_entities[bin->m_count - 1u] : 0;
            bin->m_dirty       = false;
        }

        void maintain_all(world_t* w)
        {
            u8 scratch[1024]; // Stack buffer for components <= 1 KiB

            const u32 max_components = w->m_max_components; // Convert mask words back to component count
            for (u32 i = 0; i < max_components; ++i)
            {
                cp_bin_t* bin = &w->m_bins[i];

                if (bin->m_element_size == 0 || bin->m_count == 0)
                    continue;

                if (bin->m_dirty)
                {
                    bin_maintain(bin, scratch);
                }
            }
        }

    } // namespace necs
} // namespace ncore
