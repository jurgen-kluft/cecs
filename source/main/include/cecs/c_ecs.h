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

        struct world_t
        {
            mask_t*          masks;                 // 2 MiB flat array
            component_bin_t* bins;                  // ~16 KiB metadata
            u16*             generations;           // 128 KiB: 0 = dead, >= 1 = alive
            u16*             free_next;             // 128 KiB: intrusive free-list next index
            u16              mask_words_per_entity; // Number of 64-bit words per entity in the mask array
            u32              page_size;             // >= 16384
            u32              high_water_entity;     // Highest allocated entity ID + 1
            u16              free_head;             // Head of recycled slots (0xFFFF = empty)
            u16              alive_count;           // Total currently active entities
        };

        typedef u32 entity_t;

        world_t* world_init(u16 max_components = 64);
        void     world_destroy(world_t* w);

        entity_t create_entity(world_t* w);
        void     destroy_entity(world_t* w, entity_t e);

        void  register_component(world_t* w, u8 comp_id, u32 element_size);
        void  remove_component(world_t* w, u16 entity, u8 comp_id);
        void* add_raw(world_t* w, u16 entity, u8 comp_id, const void* initial_data);
        void* get_raw(const world_t* w, u16 entity, u8 comp_id);

    } // namespace necs

#define REGISTER_COMPONENT(w, Type, ID) necs::register_component((w), (ID), (u32)sizeof(Type))
#define ADD_COMPONENT(w, ent, Type, ID, init_ptr) ((Type*)necs::add_raw((w), (ent), (ID), (init_ptr)))
#define GET_COMPONENT(w, ent, Type, ID) ((Type*)necs::get_raw((w), (ent), (ID)))
#define REMOVE_COMPONENT(w, ent, ID) necs::remove_component((w), (ent), (ID))

// Fast unchecked fetch inside a query loop where the bitmask already matched
#define GET_COMPONENT_UNCHECKED(w, ent, Type, ID) ((Type*)((w)->bins[(ID)].dense_data + ((uint_t)(w)->bins[(ID)].sparse[(ent)] * sizeof(Type))))

} // namespace ncore

#endif
