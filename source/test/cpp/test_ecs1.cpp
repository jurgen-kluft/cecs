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
        UNITTEST_ALLOCATOR;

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
            CHECK_NOT_NULL(world->m_free_next);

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
    }
}
UNITTEST_SUITE_END
