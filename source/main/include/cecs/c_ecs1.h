#ifndef __CECS_C_ECS1_H__
#define __CECS_C_ECS1_H__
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
            mask_t*   m_masks;                      // 2 MiB flat array
            cp_bin_t* m_bins;                       // Array of component bins
            u16*      m_generations;                // 128 KiB: 0 = dead, >= 1 = alive
            u8*       m_tags;                       // Array of entity tags (N bytes per entity)
            u64       m_entity_bin0;                // u64, hierarchical bitmap to identify free entities
            u64*      m_entity_bin1;                // u64[64]
            u64*      m_entity_bin2;                // u64[64*16]
            u32       m_high_water_entity;          // Highest allocated entity ID + 1
            u32       m_alive_count;                // Total currently active entities
            u32       m_max_entities;               // Maximum number of entities supported (must be < 65536)
            u32       m_masks_committed_size;       // Size of the committed masks array in bytes
            u32       m_generations_committed_size; // Size of the committed generations array in bytes
            u32       m_tags_committed_size;        // Size of the committed tags array in bytes
            u32       m_page_size;                  // >= 16384
            u16       m_tag_bytes_per_entity;       // Number of tag bytes per entity
            u16       m_max_components;             // Maximum number of components supported (multiple of 64)
            u16       m_reserved_pages;             // Number of reserved pages for world_t
        };

        typedef u32 entity_t;

        world_t* world_init(u16 max_entities = 8192, u16 max_components = 64);
        void     world_destroy(world_t* w);

        entity_t create_entity(world_t* w);
        void     destroy_entity(world_t* w, entity_t e);

        void  register_component(world_t* w, u8 comp_id, u32 element_size);
        void  remove_component(world_t* w, entity_t entity, u8 comp_id);
        void* add_raw_component(world_t* w, entity_t entity, u8 comp_id, const void* initial_data);
        void* get_raw_component(const world_t* w, entity_t entity, u8 comp_id);
        void* get_raw_component_unchecked(const world_t* w, entity_t entity, u8 comp_id);

        bool has_tag(const world_t* w, entity_t entity, u8 tag_id);
        void set_tag(world_t* w, entity_t entity, u8 tag_id);
        void clr_tag(world_t* w, entity_t entity, u8 tag_id);

    } // namespace necs

#define REGISTER_COMPONENT(w, Type, ID) necs::register_component((w), (ID), (u32)sizeof(Type))
#define ADD_COMPONENT(w, ent, Type, ID, init_ptr) ((Type*)necs::add_raw_component((w), (ent), (ID), (init_ptr)))
#define GET_COMPONENT(w, ent, Type, ID) ((Type*)necs::get_raw_component((w), (ent), (ID)))
#define REMOVE_COMPONENT(w, ent, ID) necs::remove_component((w), (ent), (ID))

#define HAS_TAG(w, ent, ID) necs::has_tag((w), (ent), (ID))
#define ADD_TAG(w, ent, ID) necs::set_tag((w), (ent), (ID))
#define REMOVE_TAG(w, ent, ID) necs::clr_tag((w), (ent), (ID))

// Fast unchecked fetch inside a query loop where the bitmask already matched
#define GET_COMPONENT_UNCHECKED(w, ent, Type, ID) ((Type*)necs::get_raw_component_unchecked((w), (ent), (ID)))

} // namespace ncore

#endif // __CECS_C_ECS1_H__