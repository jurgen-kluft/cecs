#ifndef __CH__
#define __CH__
#include "ccore/c_target.h"
#ifdef USE_PRAGMA_ONCE
#    pragma once
#endif

#include "ccore/c_debug.h"

namespace ncore
{
    class alloc_t;

    namespace necs
    {
        // ECS Version 1 (new), an Entity-Component-System (ECS) implementation.
        // Entity identifier {generation(16) + index(16)}
        typedef u64 mask_t;

        struct cp_bin_t;

        struct world_t
        {
            mask_t*   m_masks;             // 2 MiB flat array
            cp_bin_t* m_bins;              // Array of component bins
            u16*      m_generations;       // 128 KiB: 0 = dead, >= 1 = alive
            u16*      m_free_next;         // 128 KiB: intrusive free-list next index
            u32       m_page_size;         // >= 16384
            u32       m_high_water_entity; // Highest allocated entity ID + 1
            u32       m_max_entities;      // Maximum number of entities supported (must be < 65536)
            u16       m_max_components;    // Maximum number of components supported (multiple of 64)
            u16       m_free_head;         // Head of recycled slots (0xFFFF = empty)
            u16       m_alive_count;       // Total currently active entities
            u32       m_reserved_size;     // Size of the world reservation
        };

        typedef u32 entity_t;

        world_t* world_init(u16 max_entities = 8192, u16 max_components = 64);
        void     world_destroy(world_t* w);

        entity_t create_entity(world_t* w);
        void     destroy_entity(world_t* w, entity_t e);

        void  register_component(world_t* w, u8 comp_id, u32 element_size);
        void  remove_component(world_t* w, entity_t entity, u8 comp_id);
        void* add_raw(world_t* w, entity_t entity, u8 comp_id, const void* initial_data);
        void* get_raw(const world_t* w, entity_t entity, u8 comp_id);
        void* get_raw_unchecked(const world_t* w, entity_t entity, u8 comp_id);

    } // namespace necs

#define REGISTER_COMPONENT(w, Type, ID) necs::register_component((w), (ID), (u32)sizeof(Type))
#define ADD_COMPONENT(w, ent, Type, ID, init_ptr) ((Type*)necs::add_raw((w), (ent), (ID), (init_ptr)))
#define GET_COMPONENT(w, ent, Type, ID) ((Type*)necs::get_raw((w), (ent), (ID)))
#define REMOVE_COMPONENT(w, ent, ID) necs::remove_component((w), (ent), (ID))

// Fast unchecked fetch inside a query loop where the bitmask already matched
#define GET_COMPONENT_UNCHECKED(w, ent, Type, ID) ((Type*)necs::get_raw_unchecked((w), (ent), (ID)))

} // namespace ncore

#endif
