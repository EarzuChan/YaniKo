#include "host_groups.h"
#include "host_support.hpp"
#include "core/coro.h"

#include <array>
#include <atomic>
#include <thread>
#include <vector>

#ifdef YK_CORO_TEST_ALLOCATIONS
#include "coroutine_allocation.h"

namespace {
struct AllocationProbe {
    unsigned failAt = 0;
    unsigned attempts = 0;
    int live = 0;
};
thread_local AllocationProbe* probe;
} // namespace

extern "C" void* ykrt_test_coro_calloc(size_t count, size_t size) {
    if (probe && probe->failAt && ++probe->attempts == probe->failAt)
        return nullptr;
    void* ptr = std::calloc(count, size);
    if (probe && ptr)
        ++probe->live;
    return ptr;
}

extern "C" void ykrt_test_coro_free(void* ptr) {
    if (probe && ptr)
        --probe->live;
    std::free(ptr);
}
#endif

namespace {

struct ReleaseLog {
    DWORD owner = GetCurrentThreadId();
    std::atomic<int> calls{0};
    std::atomic<int> wrongThread{0};
};

void recordRelease(void* payload) {
    auto& log = *static_cast<ReleaseLog*>(payload);
    if (GetCurrentThreadId() != log.owner)
        ++log.wrongThread;
    ++log.calls;
}

#ifdef YK_CORO_TEST_ALLOCATIONS
void checkAllocationFailures() {
    // 逐项覆盖首次建立中心、沿用和扩容。每次都从相同的旧登记状态开始，直到首次不再命中故障
    unsigned injected = 0;
    for (unsigned prior : {0u, 1u, 16u, 32u}) {
        for (unsigned failAt = 1;; ++failAt) {
            AllocationProbe allocation;
            probe = &allocation;
            YkSpace* space = yk_space_create();
            HOST_REQUIRE(space);
            ReleaseLog registration, result, next;
            std::vector<YkAsyncToken*> tokens(prior);
            for (unsigned i = 0; i < prior; ++i) {
                HOST_REQUIRE(ykrt_coro_token_create(space, recordRelease, &registration, &tokens[i]) == YK_OK);
                if (i % 3 == 0)
                    HOST_REQUIRE(ykrt_coro_post(tokens[i], i, recordRelease, &result) == YK_OK);
            }
            uint32_t steps;
            HOST_REQUIRE(ykrt_coro_pump(space, 0, &steps) == YK_OK && !steps);
            for (unsigned i = 1; i < prior; i += 3)
                HOST_REQUIRE(ykrt_coro_post(tokens[i], i, recordRelease, &result) == YK_OK);

            // 只让这一次创建失败，登记表里可能已有未投递、已排队和已签收三种凭据
            YkAsyncToken* attempt = prior ? tokens.front() : nullptr;
            allocation.attempts = 0;
            allocation.failAt = failAt;
            auto status = ykrt_coro_token_create(space, recordRelease, &next, &attempt);
            allocation.failAt = 0;
            const bool failed = allocation.attempts >= failAt;
            if (failed) {
                ++injected;
                HOST_REQUIRE(status == YK_ERR_OOM && !attempt && !next.calls && !result.calls && !registration.calls);
                YkCoroStats stats;
                HOST_REQUIRE(ykrt_coro_stats(space, &stats) == YK_OK && stats.tickets == prior);
                status = ykrt_coro_token_create(space, recordRelease, &next, &attempt);
            }

            HOST_REQUIRE(status == YK_OK && attempt && !next.calls);
            HOST_REQUIRE(ykrt_coro_token_abandon(space, ykrt_coro_token_id(attempt)) == YK_OK);
            ykrt_coro_token_release(attempt);
            for (unsigned i = 2; i < prior; i += 3)
                HOST_REQUIRE(ykrt_coro_post(tokens[i], i, recordRelease, &result) == YK_OK);
            HOST_REQUIRE(ykrt_coro_pump(space, 0, &steps) == YK_OK && !steps);
            for (unsigned i = 0; i < prior; i += 2)
                HOST_REQUIRE(ykrt_coro_token_abandon(space, ykrt_coro_token_id(tokens[i])) == YK_OK);
            HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
            for (auto* token : tokens)
                ykrt_coro_token_release(token);
            probe = nullptr;
            HOST_REQUIRE(next.calls == 1 && registration.calls == static_cast<int>(prior) && result.calls == static_cast<int>(prior) && allocation.live == 0);
            if (!failed) {
                HOST_REQUIRE(failAt > 1);
                break;
            }
        }
    }
    std::cout << "[coroutine] completion registration allocation failures checked: " << injected << "\n";
}
#endif

void checkOwnership() {
    YkSpace* space = yk_space_create();
    HOST_REQUIRE(space);
    ReleaseLog registration, result, rejected;
    YkAsyncToken* token = nullptr;
    HOST_REQUIRE(ykrt_coro_token_create(space, recordRelease, &registration, &token) == YK_OK);
    auto id = ykrt_coro_token_id(token);
    HOST_EXPECT(id != 0, "valid independent token");
    ykrt_coro_token_retain(token);
    YkStatus accepted = YK_ERR_INVALID_ARG;
    YkStatus duplicate = YK_OK;
    std::thread producer([&] {
        accepted = ykrt_coro_post(token, 0, recordRelease, &result);
        duplicate = ykrt_coro_post(token, 1, recordRelease, &rejected);
        ykrt_coro_token_release(token);
    });
    producer.join();
    HOST_EXPECT(accepted == YK_OK && duplicate == YK_ERR_DENIED, "only one value enters the inbox");
    HOST_EXPECT(!registration.calls && !result.calls && !rejected.calls, "post does not invoke cleanup");
    uint32_t steps = 1;
    HOST_EXPECT(ykrt_coro_pump(space, 0, &steps) == YK_OK && !steps, "accept before registration");
    HOST_EXPECT(ykrt_coro_token_abandon(space, id) == YK_OK, "retire accepted token");
    HOST_EXPECT(ykrt_coro_token_abandon(space, id) == YK_ERR_NOT_FOUND, "cannot release a token twice");
    HOST_EXPECT(ykrt_coro_post(token, 2, recordRelease, &rejected) == YK_ERR_DENIED, "late notification");
    HOST_EXPECT(registration.calls == 1 && result.calls == 1 && !result.wrongThread && !rejected.calls, "caller retains rejected payload");
    YkAsyncToken* other = nullptr;
    HOST_REQUIRE(ykrt_coro_token_create(space, recordRelease, &registration, &other) == YK_OK);
    HOST_EXPECT(ykrt_coro_token_id(other) != id, "retired ids are not recycled");
    HOST_EXPECT(ykrt_coro_post(other, 3, recordRelease, &result) == YK_OK, "second notification");
    HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
    HOST_EXPECT(registration.calls == 2 && result.calls == 2 && !result.wrongThread, "destroy owns queued result");
    HOST_EXPECT(ykrt_coro_post(other, 4, recordRelease, &rejected) == YK_ERR_DENIED && !rejected.calls, "post to closed inbox");
    ykrt_coro_token_release(other);
    ykrt_coro_token_release(token);
}

void checkRace() {
    constexpr size_t count = 1024;
    YkSpace* space = yk_space_create();
    HOST_REQUIRE(space);
    ReleaseLog registrations, results;
    std::array<YkAsyncToken*, count> tokens{};
    for (auto& token : tokens)
        HOST_REQUIRE(ykrt_coro_token_create(space, recordRelease, &registrations, &token) == YK_OK);
    std::atomic<int> accepted{0}, denied{0}, late{0};
    HANDLE start = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE closed = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HOST_REQUIRE(start && closed);
    std::array<std::thread, 4> workers;
    for (size_t n = 0; n < workers.size(); ++n) {
        workers[n] = std::thread([&, n] {
            WaitForSingleObject(start, INFINITE);
            for (size_t i = n; i < count; i += workers.size()) {
                auto status = ykrt_coro_post(tokens[i], i, recordRelease, &results);
                if (status == YK_OK)
                    ++accepted;
                else if (status == YK_ERR_DENIED)
                    ++denied;
            }
            WaitForSingleObject(closed, INFINITE);
            for (size_t i = n; i < count; i += workers.size()) {
                if (ykrt_coro_post(tokens[i], -1, recordRelease, &results) == YK_ERR_DENIED)
                    ++late;
                ykrt_coro_token_release(tokens[i]);
            }
        });
    }
    SetEvent(start);
    for (size_t i = 0; i < count / 4; ++i)
        HOST_REQUIRE(ykrt_coro_token_abandon(space, ykrt_coro_token_id(tokens[i])) == YK_OK);
    HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
    SetEvent(closed);
    for (auto& worker : workers)
        worker.join();
    CloseHandle(start);
    CloseHandle(closed);
    HOST_EXPECT(accepted + denied == count && late == count, "every producer receives an ownership decision");
    HOST_EXPECT(registrations.calls == count && !registrations.wrongThread, "one registration release per token");
    HOST_EXPECT(results.calls == accepted && !results.wrongThread, "accepted payloads released once by original thread");
}

} // namespace

int runCoroutineCompletionTests() {
    int before = hosttest::failures();
#ifdef YK_CORO_TEST_ALLOCATIONS
    checkAllocationFailures();
#endif
    checkOwnership();
    checkRace();
    return hosttest::failures() - before;
}
