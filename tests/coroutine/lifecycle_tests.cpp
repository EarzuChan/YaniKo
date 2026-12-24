// 协程对象自身的生命周期：真实空间、原生 C 入口，不经过调度器与脚本
#include "coro/coroutine.h"
#include "core/space_internal.h"
#include "test_framework.hpp"
#include "yaniko/runtime.h"

#include <cstdint>
#include <string>
#include <thread>
#include <vector>

namespace {

struct SpaceGuard {
    YkSpace* space = yk_space_create();
    ~SpaceGuard() {
        yk_space_destroy(space);
    }
};

struct Worker {
    int id;
    int yields;
    std::vector<int>* order;
    int64_t result = 0;
};

[[gnu::noinline]] int64_t descend(YkSpace* space, Worker& w, int depth) {
    volatile int64_t local = w.id * 1000 + depth;
    const int64_t below = depth > 0 ? descend(space, w, depth - 1) : 0;
    if (depth % 7 == 0) {
        w.order->push_back(w.id);
        ykrt_coro_suspend(space);
    }
    return below + local;
}

void deepEntry(YkSpace* space, void* arg, void*) {
    Worker& w = *static_cast<Worker*>(arg);
    w.result = descend(space, w, w.yields * 7);
}

void yieldEntry(YkSpace* space, void* arg, void*) {
    for (int i = 0; i < *static_cast<int*>(arg); ++i) {
        ykrt_coro_suspend(space);
    }
}

YkCoroutine* create(YkSpace* space, YkCoroEntryFn entry, void* arg, size_t stackBytes = 0u) {
    YkCoroutine* co = nullptr;
    const YkCoroOptions options{stackBytes, nullptr};
    YK_ASSERT_EQ(ykrt_coro_create(space, entry, arg, &options, &co), YK_OK);
    return co;
}

} // namespace

YK_TEST(coroutine_deep_c_calls_alternate_on_one_thread) {
    SpaceGuard g;
    std::vector<int> order;
    Worker a{1, 6, &order};
    Worker b{2, 3, &order};
    YkCoroutine* ca = create(g.space, deepEntry, &a);
    YkCoroutine* cb = create(g.space, deepEntry, &b);
    int resumes[2] = {};
    while (ykrt_coro_state(ca) != YKRT_CORO_FINISHED || ykrt_coro_state(cb) != YKRT_CORO_FINISHED) {
        if (ykrt_coro_state(ca) != YKRT_CORO_FINISHED) {
            YK_ASSERT_EQ(ykrt_coro_resume(ca), YK_OK);
            ++resumes[0];
        }
        if (ykrt_coro_state(cb) != YKRT_CORO_FINISHED) {
            YK_ASSERT_EQ(ykrt_coro_resume(cb), YK_OK);
            ++resumes[1];
        }
        YK_ASSERT_TRUE(ykrt_coro_current(g.space) == nullptr);
    }
    YK_ASSERT_EQ(resumes[0], 8);
    YK_ASSERT_EQ(resumes[1], 5);
    YK_ASSERT_TRUE(order == (std::vector<int>{1, 2, 1, 2, 1, 2, 1, 2, 1, 1, 1}));
    YK_ASSERT_EQ(a.result, 43 * 1000 + 42 * 43 / 2);
    YK_ASSERT_EQ(b.result, 22 * 2000 + 21 * 22 / 2);
    YK_ASSERT_EQ(ykrt_coro_destroy(ca), YK_OK);
    YK_ASSERT_EQ(ykrt_coro_destroy(cb), YK_OK);
}

YK_TEST(coroutine_rejects_resume_after_completion_and_from_other_threads) {
    SpaceGuard g;
    int yields = 1;
    YkCoroutine* co = create(g.space, yieldEntry, &yields);
    YkStatus foreign[3] = {};
    std::thread([&] {
        foreign[0] = ykrt_coro_resume(co);
        foreign[1] = ykrt_coro_request_cancel(co);
        foreign[2] = ykrt_coro_destroy(co);
    }).join();
    for (const YkStatus st : foreign) {
        YK_ASSERT_EQ(st, YK_ERR_DENIED);
    }
    YK_ASSERT_EQ(ykrt_coro_state(co), YKRT_CORO_CREATED);
    YK_ASSERT_EQ(ykrt_coro_resume(co), YK_OK);
    YK_ASSERT_EQ(ykrt_coro_destroy(co), YK_ERR_DENIED);
    YK_ASSERT_EQ(yk_space_destroy(g.space), YK_ERR_DENIED);
    YK_ASSERT_EQ(ykrt_coro_resume(co), YK_OK);
    YK_ASSERT_EQ(ykrt_coro_state(co), YKRT_CORO_FINISHED);
    YK_ASSERT_EQ(ykrt_coro_resume(co), YK_ERR_DENIED);
    YK_ASSERT_EQ(ykrt_coro_request_cancel(co), YK_OK);
    YK_ASSERT_EQ(ykrt_coro_state(co), YKRT_CORO_FINISHED);
    YK_ASSERT_EQ(ykrt_coro_destroy(co), YK_OK);
}

YK_TEST(coroutine_rejects_reentrant_resume_and_allows_nesting) {
    struct Nest {
        YkCoroutine* self = nullptr;
        YkCoroutine* inner = nullptr;
        YkStatus reentrant = YK_OK;
        std::string log;
    } nest;
    SpaceGuard g;
    nest.inner = create(
        g.space,
        [](YkSpace* space, void* arg, void*) {
            Nest& n = *static_cast<Nest*>(arg);
            n.log += "i1 ";
            YK_ASSERT_EQ(ykrt_coro_resume(n.self), YK_ERR_DENIED);
            ykrt_coro_suspend(space);
            n.log += "i2 ";
        },
        &nest);
    nest.self = create(
        g.space,
        [](YkSpace* space, void* arg, void*) {
            Nest& n = *static_cast<Nest*>(arg);
            n.log += "o1 ";
            n.reentrant = ykrt_coro_resume(n.self);
            YK_ASSERT_EQ(ykrt_coro_resume(n.inner), YK_OK);
            YK_ASSERT_TRUE(ykrt_coro_current(space) == n.self);
            ykrt_coro_suspend(space);
            n.log += "o2 ";
        },
        &nest);
    YK_ASSERT_EQ(ykrt_coro_resume(nest.self), YK_OK);
    YK_ASSERT_EQ(nest.reentrant, YK_ERR_DENIED);
    // 内层由外层首次恢复，之后可直接由线程主执行恢复
    YK_ASSERT_EQ(ykrt_coro_resume(nest.inner), YK_OK);
    YK_ASSERT_EQ(ykrt_coro_resume(nest.self), YK_OK);
    YK_ASSERT_EQ(nest.log, "o1 i1 i2 o2 ");
    YK_ASSERT_EQ(ykrt_coro_destroy(nest.self), YK_OK);
    YK_ASSERT_EQ(ykrt_coro_destroy(nest.inner), YK_OK);
}

YK_TEST(coroutine_creation_failure_leaves_no_partial_state) {
    SpaceGuard g;
    int yields = 0;
    YkCoroutine* co = reinterpret_cast<YkCoroutine*>(1);
    YkCoroOptions options{YKRT_CORO_MIN_STACK_BYTES - 1u, nullptr};
    YK_ASSERT_EQ(ykrt_coro_create(g.space, yieldEntry, &yields, &options, &co), YK_ERR_INVALID_ARG);
    YK_ASSERT_TRUE(co == nullptr);
    options.stack_bytes = size_t{1} << 60u;
    YK_ASSERT_EQ(ykrt_coro_create(g.space, yieldEntry, &yields, &options, &co), YK_ERR_OOM);
    YK_ASSERT_TRUE(co == nullptr);
    options.stack_bytes = 0u;
    options.entry_ref = &options;
    YK_ASSERT_EQ(ykrt_coro_create(g.space, yieldEntry, &yields, &options, &co), YK_ERR_INVALID_ARG);
    YK_ASSERT_TRUE(g.space->parked_execs == nullptr);
}

YK_TEST(coroutine_cancel_before_start_never_runs_entry) {
    SpaceGuard g;
    bool entered = false;
    YkCoroutine* co = create(g.space, [](YkSpace*, void* arg, void*) { *static_cast<bool*>(arg) = true; }, &entered);
    YK_ASSERT_EQ(ykrt_coro_request_cancel(co), YK_OK);
    YK_ASSERT_EQ(ykrt_coro_resume(co), YK_OK);
    YK_ASSERT_EQ(ykrt_coro_state(co), YKRT_CORO_CANCELLED);
    YK_ASSERT_TRUE(!entered);
    YK_ASSERT_EQ(ykrt_coro_destroy(co), YK_OK);
    YkCoroutine* unused = create(g.space, yieldEntry, &entered);
    YK_ASSERT_EQ(ykrt_coro_destroy(unused), YK_OK);
    YK_ASSERT_TRUE(g.space->parked_execs == nullptr);
}

YK_TEST(coroutine_batches_return_all_resources) {
    SpaceGuard g;
    int yields = 2;
    for (int round = 0; round < 20; ++round) {
        std::vector<YkCoroutine*> batch;
        for (int i = 0; i < 100; ++i) {
            batch.push_back(create(g.space, yieldEntry, &yields, YKRT_CORO_MIN_STACK_BYTES));
        }
        for (size_t i = 0u; i < batch.size(); ++i) {
            // 各停在不同阶段：未开始、已挂起、取消、自然结束
            for (size_t step = 0u; step < i % 4u; ++step) {
                YK_ASSERT_EQ(ykrt_coro_resume(batch[i]), YK_OK);
            }
        }
        for (YkCoroutine* co : batch) {
            YK_ASSERT_EQ(ykrt_coro_request_cancel(co), YK_OK);
            if (ykrt_coro_state(co) == YKRT_CORO_SUSPENDED) {
                YK_ASSERT_EQ(ykrt_coro_resume(co), YK_OK);
                YK_ASSERT_EQ(ykrt_coro_state(co), YKRT_CORO_CANCELLED);
            }
            YK_ASSERT_EQ(ykrt_coro_destroy(co), YK_OK);
        }
        YK_ASSERT_TRUE(g.space->parked_execs == nullptr);
    }
}

YK_TEST(coroutine_long_alternation_keeps_state) {
    SpaceGuard g;
    struct Counter {
        uint64_t value = 0;
    } counters[3];
    std::vector<YkCoroutine*> cos;
    for (auto& c : counters) {
        cos.push_back(create(
            g.space,
            [](YkSpace* space, void* arg, void*) {
                uint64_t local = 1u;
                for (int i = 0; i < 100000; ++i) {
                    local = local * 6364136223846793005u + 1u;
                    ykrt_coro_suspend(space);
                }
                static_cast<Counter*>(arg)->value = local;
            },
            &c));
    }
    for (int i = 0; i <= 100000; ++i) {
        for (YkCoroutine* co : cos) {
            YK_ASSERT_EQ(ykrt_coro_resume(co), YK_OK);
        }
    }
    uint64_t expected = 1u;
    for (int i = 0; i < 100000; ++i) {
        expected = expected * 6364136223846793005u + 1u;
    }
    for (size_t i = 0u; i < cos.size(); ++i) {
        YK_ASSERT_EQ(ykrt_coro_state(cos[i]), YKRT_CORO_FINISHED);
        YK_ASSERT_EQ(counters[i].value, expected);
        YK_ASSERT_EQ(ykrt_coro_destroy(cos[i]), YK_OK);
    }
}
