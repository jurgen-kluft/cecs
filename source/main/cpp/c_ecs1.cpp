#include "ccore/c_target.h"
#include "ccore/c_debug.h"
#include "ccore/c_math.h"
#include "ccore/c_memory.h"
#include "ccore/c_bitvec.h"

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

        static inline u32 s_align_to_pagesize(u32 size, u32 page_size) { return math::alignUp(size, page_size); }
        static inline u32 s_num_pages(u32 size, u32 page_size) { return (s_align_to_pagesize(size, page_size) + page_size - 1u) / page_size; }

        template <typename T> static T* s_cursor_advance(byte* base, u32& cursor, uint_t count)
        {
            T* result = (T*)(base + cursor);
            cursor += sizeof(T) * count;
            return result;
        }

        template <typename T> static void s_ensure_committed(T* base, u32& committed_bytes, u32 required_bytes, u32 maximum_bytes, u32 page_size, bool initialize_new = false, u8 initial_value = 0)
        {
            ASSERT(base != nullptr);
            ASSERT(page_size != 0);
            ASSERT((page_size & (page_size - 1u)) == 0);
            ASSERT(required_bytes <= maximum_bytes);
            ASSERT(maximum_bytes <= 0xFFFFFFFFu - (page_size - 1u));
            ASSERT(((uptr_t)base % page_size) == 0);
            ASSERT((committed_bytes % page_size) == 0);

            const u32 reserved_bytes = s_align_to_pagesize(maximum_bytes, page_size);
            const u32 target_bytes   = s_align_to_pagesize(required_bytes, page_size);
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
            return index < w->m_high_water_entity && gen != 0u && w->m_generations[index] == gen;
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
            reserve_size += (u32)(sizeof(cp_bin_t) * max_components);
            reserve_size += (u32)(sizeof(u64) * 16 + sizeof(u64) * 1024); // entity bins (m_entity_bin0, m_entity_bin1, m_entity_bin2)

            // Align reserve size to num pages
            const u32 page_size = v_alloc_get_page_size();
            reserve_size        = s_align_to_pagesize(reserve_size, page_size);

            byte* base = (byte*)v_alloc_reserve((uint_t)reserve_size);
            if (base == nullptr)
                return nullptr;

            u32       cursor             = 0;
            u32       committed          = 0;
            const u32 max_reserved_bytes = page_size * 256;

            world_t* w = s_cursor_advance<world_t>(base, cursor, 1);

            // Ensure we have at least committed memory for the world structure
            s_ensure_committed(base, committed, cursor, max_reserved_bytes, page_size);

            w->m_page_size      = page_size;
            w->m_reserved_pages = reserve_size / page_size;

            w->m_tag_bytes_per_entity = 2; // TODO needs a function parameter to determine tag bytes per entity
            w->m_max_components       = max_components;
            w->m_max_entities         = max_entities;
            w->m_max_components       = max_components;
            w->m_bins                 = s_cursor_advance<cp_bin_t>(base, cursor, max_components);

            w->m_entity_bin0 = 0u;
            w->m_entity_bin1 = s_cursor_advance<u64>(base, cursor, 16);
            w->m_entity_bin2 = s_cursor_advance<u64>(base, cursor, 1024);

            s_ensure_committed(base, committed, cursor, max_reserved_bytes, page_size);

            // const u32 masks_data_num_pages = ((u32)(sizeof(mask_t) * max_components * max_entities) + (page_size - 1u)) / page_size;
            const u32 masks_data_num_pages = s_num_pages(sizeof(mask_t) * (max_components >> 6) * max_entities, page_size);
            w->m_masks                     = (mask_t*)v_alloc_reserve(masks_data_num_pages * page_size);
            if (w->m_masks == nullptr)
            {
                v_alloc_release(base, reserve_size);
                return nullptr;
            }

            const u32 generations_data_num_pages = s_num_pages(sizeof(u16) * max_entities, page_size);
            w->m_generations                     = (u16*)v_alloc_reserve(generations_data_num_pages * page_size);
            if (w->m_generations == nullptr)
            {
                v_alloc_release(w->m_masks, masks_data_num_pages * page_size);
                v_alloc_release(base, reserve_size);
                return nullptr;
            }

            const u32 tags_data_num_pages = s_num_pages(w->m_tag_bytes_per_entity * max_entities, page_size);
            w->m_tags                     = (u8*)v_alloc_reserve(tags_data_num_pages * page_size);
            if (w->m_tags == nullptr)
            {
                v_alloc_release(w->m_generations, generations_data_num_pages * page_size);
                v_alloc_release(w->m_masks, masks_data_num_pages * page_size);
                v_alloc_release(base, reserve_size);
                return nullptr;
            }

            w->m_high_water_entity = 0u;
            w->m_alive_count       = 0u;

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
                const u32 bin_reserved_size = bin->m_reserved_pages * page_size;
                v_alloc_release(bin->m_sparse, bin_reserved_size);
            }

            const u64 world_reserved_size        = w->m_reserved_pages * w->m_page_size;
            const u32 masks_data_num_pages       = s_num_pages(sizeof(mask_t) * (max_components >> 6) * w->m_max_entities, page_size);
            const u32 generations_data_num_pages = s_num_pages(sizeof(u16) * w->m_max_entities, page_size);
            const u32 tags_data_num_pages        = s_num_pages(w->m_tag_bytes_per_entity * w->m_max_entities, page_size);

            v_alloc_release(w->m_masks, masks_data_num_pages * page_size);
            v_alloc_release(w->m_generations, generations_data_num_pages * page_size);
            v_alloc_release(w->m_tags, tags_data_num_pages * page_size);
            v_alloc_release(w, world_reserved_size);
        }

        void register_component(world_t* w, u8 comp_id, u32 element_size)
        {
            // A component must have a size greater than 4 bytes and less or equal than 4KiB
            ASSERT(element_size > 4 && element_size < (w->m_page_size >> 2));

            cp_bin_t* bin = &w->m_bins[comp_id];
            g_memset(bin, 0, sizeof(*bin));
            bin->m_element_size = element_size;

            const u32 sparse_max_bytes              = w->m_max_entities * sizeof(u16);
            const u32 dense_data_max_bytes          = w->m_max_entities * bin->m_element_size;
            const u32 dense_entities_max_bytes      = w->m_max_entities * sizeof(u16);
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
        void* add_raw_component(world_t* w, entity_t entity, u8 comp_id, const void* initial_data)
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

        void* get_raw_component(const world_t* w, entity_t entity, u8 comp_id)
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

        void* get_raw_component_unchecked(const world_t* w, entity_t entity, u8 comp_id)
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

        bool has_tag(const world_t* w, entity_t entity, u8 tag_id)
        {
            if (!entity_is_alive(w, entity) || (tag_id >> 3) >= w->m_tag_bytes_per_entity)
                return false;
            const u32 index   = entity_index(entity);
            const u8* tag_ptr = &w->m_tags[index * w->m_tag_bytes_per_entity + (tag_id >> 3)];
            return (*tag_ptr & (1u << (tag_id & 7))) != 0;
        }

        void set_tag(world_t* w, entity_t entity, u8 tag_id)
        {
            if (!entity_is_alive(w, entity) || (tag_id >> 3) >= w->m_tag_bytes_per_entity)
                return;
            const u32 index   = entity_index(entity);
            u8*       tag_ptr = &w->m_tags[index * w->m_tag_bytes_per_entity + (tag_id >> 3)];
            *tag_ptr |= (1u << (tag_id & 7));
        }

        void clr_tag(world_t* w, entity_t entity, u8 tag_id)
        {
            if (!entity_is_alive(w, entity) || (tag_id >> 3) >= w->m_tag_bytes_per_entity)
                return;
            const u32 index   = entity_index(entity);
            u8*       tag_ptr = &w->m_tags[index * w->m_tag_bytes_per_entity + (tag_id >> 3)];
            *tag_ptr &= ~(1u << (tag_id & 7));
        }

        entity_t create_entity(world_t* w)
        {
            if (w->m_alive_count == w->m_max_entities)
                return NULL_ENTITY;

            s32 index = nbitvec18::find_free_and_remove(&w->m_entity_bin0, w->m_entity_bin1, w->m_entity_bin2, w->m_high_water_entity);
            if (index < 0)
            {
                index = w->m_high_water_entity++;

                // Ensure masks, generation and tags have committed enough pages for this entity
                const u32 high_water_index = w->m_high_water_entity;

                const u32 masks_high_water    = high_water_index * (w->m_max_components >> 6) * sizeof(u64);
                const u32 masks_reserved_size = w->m_max_entities * (w->m_max_components >> 6) * sizeof(u64);
                s_ensure_committed(w->m_masks, w->m_masks_committed_size, masks_high_water, masks_reserved_size, w->m_page_size);

                const u32 gens_high_water    = high_water_index * sizeof(u16);
                const u32 gens_reserved_size = w->m_max_entities * sizeof(u16);
                s_ensure_committed(w->m_generations, w->m_generations_committed_size, gens_high_water, gens_reserved_size, w->m_page_size);

                const u32 tags_high_water    = high_water_index * w->m_tag_bytes_per_entity * sizeof(u8);
                const u32 tags_reserved_size = w->m_max_entities * w->m_tag_bytes_per_entity * sizeof(u8);
                s_ensure_committed(w->m_tags, w->m_tags_committed_size, tags_high_water, tags_reserved_size, w->m_page_size);
            }

            // Increment generation, skipping 0 so live handles are never null
            const u16 idx = (u16)index;
            const u16 gen = (w->m_generations[idx] == 0xffff) ? 1u : (w->m_generations[idx] + 1u);

            const u32 num_mask_words = (w->m_max_components >> 6);
            const u32 mask_index     = (u32)idx * num_mask_words;
            for (u32 i = 0; i < num_mask_words; ++i)
                w->m_masks[mask_index + i] = 0;
            g_memset(&w->m_tags[(u32)idx * w->m_tag_bytes_per_entity], 0, w->m_tag_bytes_per_entity);

            w->m_generations[idx] = gen;
            w->m_alive_count++;

            return make_entity(idx, gen);
        }

        void destroy_entity(world_t* w, entity_t e)
        {
            const u32 idx = entity_index(e);
            const u32 gen = entity_gen(e);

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
            w->m_generations[idx] = (gen == 0xFFFF) ? 1 : (gen + 1);

            // Mark this entity slot as free in the bitvector
            nbitvec18::set_free(&w->m_entity_bin0, w->m_entity_bin1, w->m_entity_bin2, w->m_high_water_entity, idx);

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
