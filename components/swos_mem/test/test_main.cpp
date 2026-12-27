// SPDX-License-Identifier: MIT
/*
 * test_main.cpp — host unit tests for the SWOS MEM module
 * (Pool<T,N>: allocation, RAII, policy; heap_info stub).
 *
 * Links against the swos_rtos fake kernel (real OS threads).
 */

#include "swos/mem/mem.hpp"
#include "swos/rtos/task.hpp"
#include "test_harness.hpp"

#include <atomic>
#include <cstdint>
#include <vector>

namespace {

// Non-trivial-ctor message type (still trivially copyable — the
// flat-message rule constrains copying, not construction).
struct Msg {
    std::uint32_t seq;
    float        temp_c;
    Msg(std::uint32_t s, float t) : seq(s), temp_c(t) {}
};

// -----------------------------------------------------------------------
void test_pool_slots()
{
    std::printf("[mem: pool slots]\n");
    swos::mem::Pool<int, 4> pool;
    CHECK(pool.capacity() == 4);
    CHECK(pool.free_count() == 4);
    CHECK(pool.used_count() == 0);

    int *a = pool.try_create(11);
    CHECK(a != nullptr && *a == 11);
    CHECK(pool.used_count() == 1);
    CHECK(pool.free_count() == 3);

    int *b = pool.try_create(22);
    int *c = pool.try_create(33);
    int *e = pool.try_create(44);
    CHECK(b != nullptr && c != nullptr && e != nullptr);
    CHECK(pool.used_count() == 4);
    CHECK(pool.peak_used() == 4);
    CHECK(pool.free_count() == 0);

    CHECK(pool.try_allocate() == nullptr); // exhausted: policy, not panic
    CHECK(pool.try_create(99) == nullptr);

    pool.destroy(b);
    CHECK(pool.used_count() == 3);
    int *again = pool.try_create(99);
    CHECK(again == b);   // LIFO freelist: same slot comes back
    CHECK(*again == 99); // constructed with the new value

    pool.destroy(a);
    pool.destroy(c);
    pool.destroy(again);
    pool.destroy(e); // the last of the five allocations
    CHECK(pool.used_count() == 0);
    CHECK(pool.free_count() == 4);
    CHECK(pool.peak_used() == 4); // high-water mark survives

    CHECK(pool.is_from(a));   // pointer arithmetic still identifies slots
    pool.destroy(nullptr);   // documented no-op
    CHECK(pool.used_count() == 0);
}

void test_pool_make_raii()
{
    std::printf("[mem: pool RAII]\n");
    swos::mem::Pool<Msg, 2> pool;

    {
        auto p1 = pool.make(1u, 36.5f);
        CHECK(p1 != nullptr);
        CHECK(p1->seq == 1);
        CHECK(p1->temp_c == 36.5f);
        {
            auto p2 = pool.make(2u, 0.0f);
            CHECK(p2 != nullptr);
            CHECK(pool.used_count() == 2);
        } // p2 out of scope: slot returned
        CHECK(pool.used_count() == 1);
    } // p1 out of scope
    CHECK(pool.used_count() == 0);
    CHECK(pool.free_count() == 2);

    // Exhaustion through make(): empty handle, no panic.
    auto a = pool.make(1u, 0.0f);
    auto b = pool.make(2u, 0.0f);
    CHECK(a != nullptr);
    CHECK(b != nullptr);
    auto none = pool.make(3u, 0.0f);
    CHECK(none == nullptr);
    CHECK(pool.peak_used() == 2);

    a.reset(); // explicit early return
    CHECK(pool.used_count() == 1);
}

void test_pool_policy()
{
    std::printf("[mem: pool policy]\n");
    swos::mem::Pool<int, 2> pool;
    int *zero = pool.try_create(0);
    CHECK(zero != nullptr);

    int foreign = 0;
    harness::expect_panic([&] { pool.deallocate(&foreign); });

    // After the recorded panic the pool must stay usable and healthy.
    CHECK(pool.used_count() == 1);
    int *one = pool.try_create(1);
    CHECK(one != nullptr);
    CHECK(pool.used_count() == 2);
    pool.destroy(one);
    pool.destroy(zero);
    CHECK(pool.used_count() == 0);

    // Foreign-but-in-bounds: misaligned interior pointer is rejected too.
    swos::mem::Pool<std::uint64_t, 2> wide;
    std::uint64_t *p = wide.try_allocate();
    CHECK(p != nullptr);
    const void *interior = static_cast<const std::uint8_t *>(
                              static_cast<const void *>(p)) + 1;
    CHECK(!wide.is_from(static_cast<const std::uint64_t *>(interior)));
    harness::expect_panic([&] {
        wide.deallocate(static_cast<std::uint64_t *>(
            const_cast<void *>(interior)));
    });
}

void test_pool_concurrent()
{
    std::printf("[mem: pool stress]\n");
    swos::mem::Pool<std::uint32_t, 8> pool;
    std::atomic<int> nulls{0};

    auto body = [&](int tag) {
        for (int i = 0; i < 2000; ++i) {
            auto *p = pool.try_allocate();
            if (p == nullptr) {
                nulls.fetch_add(1); // bounded pool under contention
                continue;
            }
            *p = static_cast<std::uint32_t>(tag);
            CHECK(*p == static_cast<std::uint32_t>(tag));
            pool.deallocate(p);
        }
    };
    auto a = swos::rtos::Task::spawn("memA", 2048, swos::rtos::Task::Prio::Normal,
                                    [&] { body(1); });
    auto b = swos::rtos::Task::spawn("memB", 2048, swos::rtos::Task::Prio::Normal,
                                    [&] { body(2); });
    a.join();
    b.join();

    CHECK(pool.used_count() == 0);
    CHECK(pool.free_count() == 8);
    CHECK(pool.peak_used() <= 8);
    CHECK(nulls.load() >= 0); // contention is allowed, leaks are not
}

void test_heap_info()
{
    std::printf("[mem: heap info]\n");
    const auto hi = swos::mem::heap_info();
    // Host stub: zeros. On the target this queries heap_caps.
    CHECK(hi.free_bytes == 0);
    CHECK(hi.largest_free_block == 0);
    CHECK(hi.min_free_ever == 0);
}

} // namespace

// ---------------------------------------------------------------------------
int main()
{
    std::printf("SWOS MEM module — host tests (fake kernel)\n\n");

    test_pool_slots();
    test_pool_make_raii();
    test_pool_policy();
    test_pool_concurrent();
    test_heap_info();

    // No policy panic outside the expected ones in this suite.
    CHECK(::swos::rtos::fake::panic_count.load() == 2);

    // Spawned tasks all reaped.
    CHECK(fake_kernel::tasks_created() == fake_kernel::tasks_deleted());

    return harness::summary("SWOS MEM");
}
