// 工作线程完成与原线程恢复：真实线程，靠信号量与完成通知同步，不依赖等待时长
#include "script_host.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <latch>
#include <mutex>
#include <thread>
#include <vector>

using namespace yk::test;

namespace {

struct Payload {
    int32_t value;
};

std::atomic<int> g_livePayloads{0};
std::atomic<int> g_releasedPayloads{0};

Payload* makePayload(int32_t value) {
    g_livePayloads.fetch_add(1);
    return new Payload{value};
}

void releasePayload(void* data) {
    delete static_cast<Payload*>(data);
    g_livePayloads.fetch_sub(1);
    g_releasedPayloads.fetch_add(1);
}

int post(YkCompletion* c, int32_t value) {
    return ykrt_completion_post(c, makePayload(value), releasePayload);
}

// 宿主循环的唤醒端：wake 由工作线程调用，只置位并通知
struct Wakeup {
    std::mutex mutex;
    std::condition_variable cv;
    int signals = 0;
    std::atomic<int> released{0};

    YkWakeSink sink() {
        return {this,
                [](void* ctx) {
                    auto& w = *static_cast<Wakeup*>(ctx);
                    std::lock_guard<std::mutex> lock(w.mutex);
                    ++w.signals;
                    w.cv.notify_one();
                },
                [](void* ctx) { static_cast<Wakeup*>(ctx)->released.fetch_add(1); }};
    }
    void wait() {
        std::unique_lock<std::mutex> lock(mutex);
        cv.wait(lock, [this] { return signals > 0; });
        signals = 0;
    }
};

struct StringIntArgs {
    YkString* name;
    int32_t value;
};

YkCompletion* newCompletion(ScriptHost& host) {
    YkCompletion* c = ykrt_completion_create(ykrt_sched_mailbox(host.scheduler()));
    ykrt_completion_retain(c);
    return c;
}

YkClosure* awaitEntry(ScriptHost& host, const char* name, YkCompletion* c) {
    const int token = host.addToken(c);
    return host.makeEntry("coro_flow", "awaitValue", {"String", "Int"}, StringIntArgs{yk_string_from_cstr(host.space(), name), token});
}

} // namespace

YK_TEST(completion_from_worker_resumes_on_creating_thread) {
    Wakeup wakeup;
    const YkWakeSink sink = wakeup.sink();
    {
        ScriptHost host(kVmLayout, &sink);
        YkCompletion* c = newCompletion(host);
        YkTask* waiting = host.spawn(awaitEntry(host, "job", c));
        host.runReady();
        YK_ASSERT_EQ(ykrt_task_state(waiting), YKRT_CORO_SUSPENDED);

        std::latch othersDone(1);
        std::thread::id postedFrom;
        std::thread worker([&] {
            postedFrom = std::this_thread::get_id();
            othersDone.wait();
            post(c, 41);
            ykrt_completion_release(c);
        });
        // 等待期间原线程照常执行其他任务
        YkTask* other = host.spawn(host.makeEntry("coro_flow", "spin", {"Int"}, int32_t{5}));
        YK_ASSERT_EQ(host.runReady(), 6u);
        YK_ASSERT_EQ(ykrt_task_state(other), YKRT_CORO_FINISHED);
        YK_ASSERT_EQ(host.takeLog(), "");
        othersDone.count_down();
        wakeup.wait();
        YK_ASSERT_EQ(host.runReady(), 1u);
        worker.join();
        YK_ASSERT_TRUE(postedFrom != std::this_thread::get_id());
        YK_ASSERT_EQ(host.takeLog(), "job got 41|leave job");
        YK_ASSERT_EQ(ykrt_task_state(waiting), YKRT_CORO_FINISHED);
        ykrt_task_release(waiting);
        ykrt_task_release(other);
        YK_ASSERT_EQ(g_livePayloads.load(), 0);
        YK_ASSERT_EQ(host.shutdown(), YK_OK);
    }
    YK_ASSERT_EQ(wakeup.released.load(), 1);
}

YK_TEST(completion_before_wait_does_not_suspend) {
    ScriptHost host(kAotLayout);
    YkCompletion* c = newCompletion(host);
    std::thread([&] { YK_ASSERT_EQ(post(c, 7), 1); }).join();
    YkTask* task = host.spawn(awaitEntry(host, "early", c));
    YK_ASSERT_EQ(host.runReady(), 1u);
    YK_ASSERT_EQ(host.takeLog(), "early got 7|leave early");
    ykrt_completion_release(c);
    ykrt_task_release(task);
    YK_ASSERT_EQ(g_livePayloads.load(), 0);
}

YK_TEST(completion_duplicate_and_late_posts_release_their_payload_once) {
    ScriptHost host(kVmLayout);
    const int releasedBefore = g_releasedPayloads.load();
    YkCompletion* c = newCompletion(host);
    YkTask* task = host.spawn(awaitEntry(host, "dup", c));
    host.runReady();
    int accepted = 0;
    std::thread([&] {
        accepted += post(c, 1);
        accepted += post(c, 2);
    }).join();
    host.runReady();
    std::thread([&] { accepted += post(c, 3); }).join();
    YK_ASSERT_EQ(accepted, 1);
    YK_ASSERT_EQ(host.takeLog(), "dup got 1|leave dup");
    YK_ASSERT_EQ(host.runReady(), 0u);
    YK_ASSERT_EQ(g_releasedPayloads.load() - releasedBefore, 3);
    YK_ASSERT_EQ(g_livePayloads.load(), 0);
    ykrt_completion_release(c);
    ykrt_task_release(task);
}

YK_TEST(completion_after_cancellation_never_wakes_a_newer_wait) {
    ScriptHost host(kVmLayout);
    YkCompletion* stale = newCompletion(host);
    YkTask* first = host.spawn(awaitEntry(host, "first", stale));
    host.runReady();
    YK_ASSERT_EQ(ykrt_task_cancel(first), YK_OK);
    host.runReady();
    // 取消不等待外部操作完成
    YK_ASSERT_EQ(ykrt_task_state(first), YKRT_CORO_CANCELLED);
    YK_ASSERT_EQ(host.takeLog(), "leave first");
    ykrt_task_release(first);

    // 新等待极可能复用刚释放的任务与栈地址
    YkCompletion* fresh = newCompletion(host);
    YkTask* second = host.spawn(awaitEntry(host, "second", fresh));
    host.runReady();
    int accepted = -1;
    std::thread([&] { accepted = post(stale, 13); }).join();
    YK_ASSERT_EQ(accepted, 0);
    YK_ASSERT_EQ(host.runReady(), 0u);
    YK_ASSERT_EQ(ykrt_task_state(second), YKRT_CORO_SUSPENDED);
    std::thread([&] { accepted = post(fresh, 14); }).join();
    YK_ASSERT_EQ(accepted, 1);
    host.runReady();
    YK_ASSERT_EQ(host.takeLog(), "second got 14|leave second");
    ykrt_task_release(second);
    ykrt_completion_release(stale);
    ykrt_completion_release(fresh);
    YK_ASSERT_EQ(g_livePayloads.load(), 0);
}

YK_TEST(completion_arrived_together_with_cancellation_prefers_cancellation) {
    ScriptHost host(kVmLayout);
    const int releasedBefore = g_releasedPayloads.load();
    YkCompletion* c = newCompletion(host);
    YkTask* task = host.spawn(awaitEntry(host, "both", c));
    host.runReady();
    std::thread([&] { YK_ASSERT_EQ(post(c, 9), 1); }).join();
    YK_ASSERT_EQ(ykrt_task_cancel(task), YK_OK);
    host.runReady();
    YK_ASSERT_EQ(ykrt_task_state(task), YKRT_CORO_CANCELLED);
    YK_ASSERT_EQ(host.takeLog(), "leave both");
    YK_ASSERT_EQ(g_releasedPayloads.load() - releasedBefore, 1);
    YK_ASSERT_EQ(g_livePayloads.load(), 0);
    ykrt_task_release(task);
    ykrt_completion_release(c);
}

YK_TEST(completion_races_cancellation_with_exactly_one_outcome) {
    ScriptHost host(kVmLayout);
    constexpr int kRounds = 3000;
    const int releasedBefore = g_releasedPayloads.load();
    int completed = 0;
    int cancelled = 0;
    std::atomic<YkCompletion*> slot{nullptr};
    std::atomic<int> accepted{0};
    std::thread worker([&] {
        for (int i = 0; i < kRounds; ++i) {
            YkCompletion* c = nullptr;
            while ((c = slot.exchange(nullptr)) == nullptr) {
                std::this_thread::yield();
            }
            accepted.fetch_add(post(c, i));
            ykrt_completion_release(c);
        }
    });
    for (int i = 0; i < kRounds; ++i) {
        YkCompletion* c = newCompletion(host);
        YkTask* task = host.spawn(awaitEntry(host, "r", c));
        host.runReady();
        // 上一份凭据被取走后才交出新的一份，取走与投递之间不同步，正是要竞争的窗口
        while (slot.load() != nullptr) {
            std::this_thread::yield();
        }
        slot.store(c);
        for (int spin = 0; spin < i % 97; ++spin) {
            ykrt_sched_pump(host.scheduler(), nullptr);
        }
        ykrt_task_cancel(task);
        host.runReady();
        const YkCoroState state = ykrt_task_state(task);
        YK_ASSERT_TRUE(state == YKRT_CORO_FINISHED || state == YKRT_CORO_CANCELLED);
        (state == YKRT_CORO_FINISHED ? completed : cancelled) += 1;
        const std::string log = host.takeLog();
        YK_ASSERT_TRUE(state == YKRT_CORO_CANCELLED ? log == "leave r" : log.find("got") != std::string::npos);
        ykrt_task_release(task);
    }
    worker.join();
    host.runReady();
    YK_ASSERT_EQ(completed + cancelled, kRounds);
    YK_ASSERT_TRUE(accepted.load() >= completed);
    YK_ASSERT_EQ(g_releasedPayloads.load() - releasedBefore, kRounds);
    YK_ASSERT_EQ(g_livePayloads.load(), 0);
}

YK_TEST(completion_after_scheduler_and_space_are_gone_is_rejected) {
    Wakeup wakeup;
    const YkWakeSink sink = wakeup.sink();
    std::vector<YkCompletion*> held;
    {
        ScriptHost host(kVmLayout, &sink);
        YkTask* task = nullptr;
        for (int i = 0; i < 3; ++i) {
            held.push_back(newCompletion(host));
        }
        task = host.spawn(awaitEntry(host, "orphan", held[0]));
        host.addToken(held[1]);
        host.addToken(held[2]);
        host.runReady();
        // 已投递但没有任何等待者签收
        YK_ASSERT_EQ(post(held[1], 5), 1);
        YK_ASSERT_EQ(host.shutdown(), YK_OK);
        YK_ASSERT_EQ(host.takeLog(), "leave orphan");
        YK_ASSERT_EQ(ykrt_task_state(task), YKRT_CORO_CANCELLED);
        ykrt_task_release(task);
    }
    YK_ASSERT_EQ(g_livePayloads.load(), 0);
    YK_ASSERT_EQ(wakeup.released.load(), 0);
    int accepted = 0;
    std::thread([&] {
        for (YkCompletion* c : held) {
            accepted += post(c, 1);
            ykrt_completion_release(c);
        }
    }).join();
    YK_ASSERT_EQ(accepted, 0);
    YK_ASSERT_EQ(g_livePayloads.load(), 0);
    // 信箱随最后一份凭据释放
    YK_ASSERT_EQ(wakeup.released.load(), 1);
}

YK_TEST(completion_posts_racing_shutdown_release_every_payload) {
    constexpr int kRounds = 40;
    constexpr int kThreads = 3;
    constexpr int kEach = 40;
    const int releasedBefore = g_releasedPayloads.load();
    for (int round = 0; round < kRounds; ++round) {
        YkSpace* space = yk_space_create();
        YkScheduler* sched = nullptr;
        YK_ASSERT_EQ(ykrt_sched_create(space, nullptr, &sched), YK_OK);
        std::vector<YkCompletion*> owned;
        std::latch start(kThreads + 1);
        std::vector<std::thread> workers;
        for (int t = 0; t < kThreads; ++t) {
            std::vector<YkCompletion*> mine;
            for (int i = 0; i < kEach; ++i) {
                YkCompletion* c = ykrt_completion_create(ykrt_sched_mailbox(sched));
                ykrt_completion_retain(c);
                owned.push_back(c);
                mine.push_back(c);
            }
            workers.emplace_back([&start, mine] {
                start.arrive_and_wait();
                for (YkCompletion* c : mine) {
                    post(c, 0);
                    ykrt_completion_release(c);
                }
            });
        }
        start.arrive_and_wait();
        for (size_t i = 0u; i < owned.size(); ++i) {
            if (i == owned.size() / 2u) {
                YK_ASSERT_EQ(ykrt_sched_close(sched), YK_OK);
                YK_ASSERT_EQ(yk_space_destroy(space), YK_OK);
            }
            ykrt_completion_discard(owned[i]);
        }
        for (auto& w : workers) {
            w.join();
        }
    }
    YK_ASSERT_EQ(g_releasedPayloads.load() - releasedBefore, kRounds * kThreads * kEach);
    YK_ASSERT_EQ(g_livePayloads.load(), 0);
}

YK_TEST(completion_wrong_thread_and_nested_driving_are_rejected) {
    ScriptHost host(kVmLayout);
    YkTask* task = host.spawn(host.makeEntry("coro_flow", "queryThroughHost"));
    YkStatus foreign[2] = {};
    std::thread([&] {
        foreign[0] = ykrt_sched_pump(host.scheduler(), nullptr);
        foreign[1] = ykrt_sched_close(host.scheduler());
    }).join();
    YK_ASSERT_EQ(foreign[0], YK_ERR_DENIED);
    YK_ASSERT_EQ(foreign[1], YK_ERR_DENIED);
    YkStatus nested[2] = {};
    host.hostHook = [&] {
        nested[0] = ykrt_sched_pump(host.scheduler(), nullptr);
        nested[1] = ykrt_sched_close(host.scheduler());
    };
    host.runReady();
    YK_ASSERT_EQ(nested[0], YK_ERR_DENIED);
    YK_ASSERT_EQ(nested[1], YK_ERR_DENIED);
    YK_ASSERT_EQ(ykrt_task_state(task), YKRT_CORO_FINISHED);
    ykrt_task_release(task);
}
