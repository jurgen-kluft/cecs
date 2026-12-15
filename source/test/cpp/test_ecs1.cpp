#include "ccore/c_target.h"
#include "ccore/c_allocator.h"
#include "ccore/c_random.h"
#include "cecs/c_ecs1.h"

#include "cunittest/cunittest.h"

using namespace ncore;
using namespace ncore::necs;

namespace ncore
{
    struct position_t
    {
        u32 x, y, z;
    };

    struct velocity_t
    {
        u32 x, y, z;
        u32 speed;
    };

    struct physics_state_t
    {
        s32 rest;
    };

    struct u8_t
    {
        u8 value;
    };

} // namespace ncore

UNITTEST_SUITE_BEGIN(ecs1)
{
    UNITTEST_FIXTURE(main)
    {
        // UNITTEST_ALLOCATOR;

        UNITTEST_FIXTURE_SETUP() {}
        UNITTEST_FIXTURE_TEARDOWN() {}

        UNITTEST_TEST(create_destroy_ecs)
        {
            world_t* world = world_init(128, 65);
            CHECK_NOT_NULL(world);
            if (world == nullptr)
                return;

            CHECK_EQUAL((u16)8192, world->m_max_entities);
            CHECK_EQUAL((u16)128, world->m_max_components);
            CHECK_NOT_NULL(world->m_masks);
            CHECK_NOT_NULL(world->m_bins);
            CHECK_NOT_NULL(world->m_generations);

            world_destroy(world);
        }

        UNITTEST_TEST(entity_capacity_is_enforced)
        {
            world_t* world = world_init(1, 64);
            CHECK_NOT_NULL(world);
            if (world == nullptr)
                return;

            u32 created = 0;
            while (created < world->m_max_entities && create_entity(world) != 0xFFFFFFFFu)
                ++created;

            CHECK_EQUAL((u32)world->m_max_entities, created);
            CHECK_EQUAL((entity_t)0xFFFFFFFFu, create_entity(world));
            world_destroy(world);
        }

        UNITTEST_TEST(stale_entity_handles_are_rejected)
        {
            world_t* world = world_init(128, 64);
            CHECK_NOT_NULL(world);
            if (world == nullptr)
                return;

            REGISTER_COMPONENT(world, position_t, 0);
            const entity_t stale = create_entity(world);
            destroy_entity(world, stale);

            const entity_t current = create_entity(world);
            CHECK_NOT_EQUAL(stale, current);
            destroy_entity(world, stale);

            const position_t initial = { 11, 22, 33 };
            CHECK_NULL(ADD_COMPONENT(world, stale, position_t, 0, &initial));
            CHECK_NULL(GET_COMPONENT(world, stale, position_t, 0));
            REMOVE_COMPONENT(world, stale, 0);

            position_t* component = ADD_COMPONENT(world, current, position_t, 0, &initial);
            CHECK_NOT_NULL(component);
            CHECK_EQUAL((u32)11, component->x);
            CHECK_EQUAL((u32)22, component->y);
            CHECK_EQUAL((u32)33, component->z);
            CHECK_EQUAL(component, GET_COMPONENT(world, current, position_t, 0));

            world_destroy(world);
        }

        UNITTEST_TEST(tags_are_independent_and_respect_boundaries)
        {
            world_t* world = world_init(128, 64);
            CHECK_NOT_NULL(world);
            if (world == nullptr)
                return;

            const entity_t first  = create_entity(world);
            const entity_t second = create_entity(world);
            CHECK_FALSE(HAS_TAG(world, first, 0));
            CHECK_FALSE(HAS_TAG(world, first, 15));

            ADD_TAG(world, first, 0);
            ADD_TAG(world, first, 7);
            ADD_TAG(world, first, 8);
            ADD_TAG(world, first, 15);
            ADD_TAG(world, first, 8);
            ADD_TAG(world, second, 0);
            CHECK_TRUE(HAS_TAG(world, first, 0));
            CHECK_TRUE(HAS_TAG(world, first, 7));
            CHECK_TRUE(HAS_TAG(world, first, 8));
            CHECK_TRUE(HAS_TAG(world, first, 15));
            CHECK_FALSE(HAS_TAG(world, second, 8));

            REMOVE_TAG(world, first, 7);
            REMOVE_TAG(world, first, 7);
            CHECK_FALSE(HAS_TAG(world, first, 7));
            CHECK_TRUE(HAS_TAG(world, first, 0));
            CHECK_TRUE(HAS_TAG(world, first, 8));
            CHECK_TRUE(HAS_TAG(world, first, 15));

            ADD_TAG(world, first, 16);
            REMOVE_TAG(world, first, 16);
            ADD_TAG(world, first, 255);
            CHECK_FALSE(HAS_TAG(world, first, 16));
            CHECK_FALSE(HAS_TAG(world, first, 255));
            CHECK_TRUE(HAS_TAG(world, second, 0));

            world_destroy(world);
        }

        UNITTEST_TEST(recycled_entities_start_without_tags)
        {
            world_t* world = world_init(128, 64);
            CHECK_NOT_NULL(world);
            if (world == nullptr)
                return;

            const entity_t stale = create_entity(world);
            const entity_t other = create_entity(world);
            ADD_TAG(world, stale, 0);
            ADD_TAG(world, stale, 8);
            ADD_TAG(world, other, 8);
            destroy_entity(world, stale);
            CHECK_FALSE(HAS_TAG(world, stale, 0));

            const entity_t replacement = create_entity(world);
            CHECK_NOT_EQUAL(stale, replacement);
            CHECK_EQUAL(stale & 0xFFFFu, replacement & 0xFFFFu);
            CHECK_FALSE(HAS_TAG(world, replacement, 0));
            CHECK_FALSE(HAS_TAG(world, replacement, 8));
            CHECK_TRUE(HAS_TAG(world, other, 8));

            ADD_TAG(world, replacement, 7);
            ADD_TAG(world, stale, 15);
            REMOVE_TAG(world, stale, 7);
            CHECK_FALSE(HAS_TAG(world, stale, 7));
            CHECK_TRUE(HAS_TAG(world, replacement, 7));
            CHECK_FALSE(HAS_TAG(world, replacement, 15));

            world_destroy(world);
        }

        UNITTEST_TEST(tags_work_across_storage_pages)
        {
            world_t* world = world_init(0xFFFFu, 64);
            CHECK_NOT_NULL(world);
            if (world == nullptr)
                return;

            const u32 boundary = world->m_page_size / world->m_tag_bytes_per_entity;
            CHECK_TRUE(boundary < world->m_max_entities);
            if (boundary >= world->m_max_entities)
            {
                world_destroy(world);
                return;
            }

            entity_t before = 0;
            entity_t after  = 0;
            for (u32 i = 0; i <= boundary; ++i)
            {
                const entity_t entity = create_entity(world);
                if (i + 1u == boundary)
                    before = entity;
                else if (i == boundary)
                    after = entity;
            }

            CHECK_FALSE(HAS_TAG(world, before, 15));
            CHECK_FALSE(HAS_TAG(world, after, 0));
            ADD_TAG(world, before, 15);
            ADD_TAG(world, after, 0);
            CHECK_TRUE(HAS_TAG(world, before, 15));
            CHECK_TRUE(HAS_TAG(world, after, 0));
            REMOVE_TAG(world, before, 15);
            CHECK_FALSE(HAS_TAG(world, before, 15));
            CHECK_TRUE(HAS_TAG(world, after, 0));

            world_destroy(world);
        }

        UNITTEST_TEST(component_add_get_remove_and_destroy)
        {
            world_t* world = world_init(128, 64);
            CHECK_NOT_NULL(world);
            if (world == nullptr)
                return;

            REGISTER_COMPONENT(world, position_t, 0);
            REGISTER_COMPONENT(world, velocity_t, 1);

            const entity_t entity = create_entity(world);
            const position_t initial_position = { 1, 2, 3 };
            position_t* position = ADD_COMPONENT(world, entity, position_t, 0, &initial_position);
            CHECK_NOT_NULL(position);
            CHECK_EQUAL((u32)1, position->x);
            CHECK_EQUAL((u32)2, position->y);
            CHECK_EQUAL((u32)3, position->z);

            const position_t replacement = { 4, 5, 6 };
            CHECK_EQUAL(position, ADD_COMPONENT(world, entity, position_t, 0, &replacement));
            position = GET_COMPONENT(world, entity, position_t, 0);
            CHECK_NOT_NULL(position);
            CHECK_EQUAL((u32)4, position->x);
            CHECK_EQUAL((u32)5, position->y);
            CHECK_EQUAL((u32)6, position->z);

            velocity_t* velocity = ADD_COMPONENT(world, entity, velocity_t, 1, nullptr);
            CHECK_NOT_NULL(velocity);
            CHECK_EQUAL((u32)0, velocity->x);
            CHECK_EQUAL((u32)0, velocity->y);
            CHECK_EQUAL((u32)0, velocity->z);
            CHECK_EQUAL((u32)0, velocity->speed);

            REMOVE_COMPONENT(world, entity, 0);
            CHECK_NULL(GET_COMPONENT(world, entity, position_t, 0));
            REMOVE_COMPONENT(world, entity, 0);

            const entity_t destroyed = create_entity(world);
            CHECK_NOT_NULL(ADD_COMPONENT(world, destroyed, position_t, 0, &initial_position));
            destroy_entity(world, destroyed);
            CHECK_NULL(GET_COMPONENT(world, destroyed, position_t, 0));

            world_destroy(world);
        }

        UNITTEST_TEST(component_ids_cross_mask_word_boundary)
        {
            world_t* world = world_init(128, 65);
            CHECK_NOT_NULL(world);
            if (world == nullptr)
                return;

            REGISTER_COMPONENT(world, position_t, 64);
            const entity_t entity = create_entity(world);
            const position_t initial = { 17, 29, 43 };
            CHECK_NOT_NULL(ADD_COMPONENT(world, entity, position_t, 64, &initial));

            position_t* component = GET_COMPONENT(world, entity, position_t, 64);
            CHECK_NOT_NULL(component);
            CHECK_EQUAL((u32)17, component->x);
            CHECK_EQUAL((u32)29, component->y);
            CHECK_EQUAL((u32)43, component->z);

            world_destroy(world);
        }

        UNITTEST_TEST(component_storage_grows_across_pages)
        {
            world_t* world = world_init(2048, 64);
            CHECK_NOT_NULL(world);
            if (world == nullptr)
                return;

            REGISTER_COMPONENT(world, position_t, 0);
            const u32 boundary_index = world->m_page_size / sizeof(position_t);
            const u32 element_count  = boundary_index + 1u;
            entity_t  before_boundary = 0;
            entity_t  after_boundary  = 0;

            for (u32 i = 0; i < element_count; ++i)
            {
                const entity_t entity = create_entity(world);
                const position_t initial = { i, i + 1u, ~i };
                CHECK_NOT_NULL(ADD_COMPONENT(world, entity, position_t, 0, &initial));
                if (i + 1u == boundary_index)
                    before_boundary = entity;
                else if (i == boundary_index)
                    after_boundary = entity;
            }

            position_t* before = GET_COMPONENT(world, before_boundary, position_t, 0);
            position_t* after  = GET_COMPONENT(world, after_boundary, position_t, 0);
            CHECK_NOT_NULL(before);
            CHECK_NOT_NULL(after);
            CHECK_EQUAL(boundary_index - 1u, before->x);
            CHECK_EQUAL(boundary_index, after->x);
            CHECK_EQUAL(~boundary_index, after->z);

            world_destroy(world);
        }

        UNITTEST_TEST(sparse_lookup_grows_for_high_entity_indices)
        {
            world_t* world = world_init(8193, 64);
            CHECK_NOT_NULL(world);
            if (world == nullptr)
                return;

            REGISTER_COMPONENT(world, position_t, 0);
            const u32 high_index = world->m_page_size / sizeof(u16);
            entity_t  high_entity = 0;
            for (u32 i = 0; i <= high_index; ++i)
                high_entity = create_entity(world);

            const position_t initial = { 101, 202, 303 };
            CHECK_NOT_NULL(ADD_COMPONENT(world, high_entity, position_t, 0, &initial));
            position_t* component = GET_COMPONENT(world, high_entity, position_t, 0);
            CHECK_NOT_NULL(component);
            CHECK_EQUAL((u32)101, component->x);
            CHECK_EQUAL((u32)202, component->y);
            CHECK_EQUAL((u32)303, component->z);

            world_destroy(world);
        }

        UNITTEST_TEST(dense_entity_storage_grows_across_pages)
        {
            world_t* world = world_init(8193, 64);
            CHECK_NOT_NULL(world);
            if (world == nullptr)
                return;

            REGISTER_COMPONENT(world, position_t, 0);
            const u32 boundary_index = world->m_page_size / sizeof(u16);
            entity_t  boundary_entity = 0;
            for (u32 i = 0; i <= boundary_index; ++i)
            {
                const entity_t entity = create_entity(world);
                const position_t initial = { i, i + 1u, i + 2u };
                CHECK_NOT_NULL(ADD_COMPONENT(world, entity, position_t, 0, &initial));
                if (i == boundary_index)
                    boundary_entity = entity;
            }

            position_t* component = GET_COMPONENT(world, boundary_entity, position_t, 0);
            CHECK_NOT_NULL(component);
            CHECK_EQUAL(boundary_index, component->x);
            CHECK_EQUAL(boundary_index + 1u, component->y);
            CHECK_EQUAL(boundary_index + 2u, component->z);

            world_destroy(world);
        }

        UNITTEST_TEST(component_bin_capacity_is_enforced)
        {
            world_t* world = world_init(1, 64);
            CHECK_NOT_NULL(world);
            if (world == nullptr)
                return;

            REGISTER_COMPONENT(world, position_t, 0);
            entity_t first_entity = 0;
            entity_t other_entity = 0;
            const position_t initial = { 7, 8, 9 };
            for (u32 i = 0; i < world->m_max_entities; ++i)
            {
                const entity_t entity = create_entity(world);
                CHECK_NOT_EQUAL((entity_t)0xFFFFFFFFu, entity);
                CHECK_NOT_NULL(ADD_COMPONENT(world, entity, position_t, 0, &initial));
                if (i == 0)
                    first_entity = entity;
                else if (i == 1)
                    other_entity = entity;
            }

            destroy_entity(world, first_entity);
            const entity_t replacement = create_entity(world);
            CHECK_NOT_EQUAL(first_entity, replacement);
            CHECK_NULL(ADD_COMPONENT(world, replacement, position_t, 0, &initial));
            CHECK_NULL(GET_COMPONENT(world, replacement, position_t, 0));

            position_t* other_component = GET_COMPONENT(world, other_entity, position_t, 0);
            CHECK_NOT_NULL(other_component);
            CHECK_EQUAL((u32)7, other_component->x);
            CHECK_EQUAL((u32)8, other_component->y);
            CHECK_EQUAL((u32)9, other_component->z);

            world_destroy(world);
        }
    }
}
UNITTEST_SUITE_END
