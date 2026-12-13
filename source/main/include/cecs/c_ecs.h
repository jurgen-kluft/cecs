#ifndef __CECS_ECS_H__
#define __CECS_ECS_H__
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
        // ECS Version 1, an Entity-Component-System (ECS) implementation.
        // Entity identifier {generation(8) + index(16)}

        struct ecs_world_t
        {
            ecs_mask_t*      masks;             // 2 MiB flat array
            component_bin_t* bins;              // ~16 KiB metadata
            u16*             generations;       // 128 KiB: 0 = dead, >= 1 = alive
            u16*             free_next;         // 128 KiB: intrusive free-list next index
            u32              page_size;         // >= 16384
            u32              high_water_entity; // Highest allocated entity ID + 1
            u16              free_head;         // Head of recycled slots (0xFFFF = empty)
            u16              alive_count;       // Total currently active entities
        };

        typedef u32 ecs_entity_t;

        ecs_world_t* ecs_world_init();
        void         ecs_world_destroy(ecs_world_t* w);

        ecs_entity_t ecs_create_entity(ecs_world_t* w);
        void         ecs_destroy_entity(ecs_world_t* w, ecs_entity_t e);

        void  ecs_register_component(ecs_world_t* w, u8 comp_id, u32 element_size);
        void  ecs_remove_component(ecs_world_t* w, u16 entity, u8 comp_id);
        void* ecs_add_raw(ecs_world_t* w, u16 entity, u8 comp_id, const void* initial_data);
        void* ecs_get_raw(const ecs_world_t* w, u16 entity, u8 comp_id);

#define ECS_REGISTER(w, Type, ID) ecs_register_component((w), (ID), (u32)sizeof(Type))
#define ECS_ADD(w, ent, Type, ID, init_ptr) ((Type*)ecs_add_raw((w), (ent), (ID), (init_ptr)))
#define ECS_GET(w, ent, Type, ID) ((Type*)ecs_get_raw((w), (ent), (ID)))
#define ECS_REMOVE(w, ent, ID) ecs_remove_component((w), (ent), (ID))

// Fast unchecked fetch inside a query loop where the bitmask already matched
#define ECS_GET_UNCHECKED(w, ent, Type, ID) ((Type*)((w)->bins[(ID)].dense_data + ((size_t)(w)->bins[(ID)].sparse[(ent)] * sizeof(Type))))

    } // namespace necs
} // namespace ncore

#endif
