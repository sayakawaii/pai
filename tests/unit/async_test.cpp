#include <coroutine>
#include <expected>
#include <optional>
#include <string>
#include <variant>
#include <cstdint>
#include <chrono>
#include <stdexcept>
#include <thread>
#include <vector>

#include <gtest/gtest.h>
#include <pai/drv/pai_drv.h>

import pai;

using namespace std::chrono_literals;

namespace {

pai::Task<int> answer() { co_return 42; }

pai::Task<int> add_after(pai::RunLoop& loop, int a, std::chrono::milliseconds d) {
    co_await loop.sleep_for(d);
    co_return a + co_await answer();
}

TEST(RunLoop, BlockOnReturnsValue) {
    pai::RunLoop loop;
    EXPECT_EQ(loop.block_on(answer()), 42);
}

TEST(RunLoop, SleepAndNestedAwait) {
    pai::RunLoop loop;
    const auto t0 = pai::Clock::now();
    EXPECT_EQ(loop.block_on(add_after(loop, 1, 20ms)), 43);
    EXPECT_GE(pai::Clock::now() - t0, 20ms);
}

TEST(RunLoop, PropagatesExceptions) {
    pai::RunLoop loop;
    auto thrower = []() -> pai::Task<int> {
        throw std::runtime_error("boom");
        co_return 0;
    };
    EXPECT_THROW(loop.block_on(thrower()), std::runtime_error);
}

TEST(RunLoop, WhenAllRunsConcurrently) {
    pai::RunLoop loop;
    std::vector<pai::Task<int>> tasks;
    for (int i = 0; i < 50; ++i) tasks.push_back(add_after(loop, i, 30ms));
    const auto t0 = pai::Clock::now();
    auto results = loop.block_on(pai::when_all(loop, std::move(tasks)));
    const auto elapsed = pai::Clock::now() - t0;
    ASSERT_EQ(results.size(), 50u);
    for (int i = 0; i < 50; ++i) EXPECT_EQ(results[i], i + 42);
    EXPECT_LT(elapsed, 1s);
}

TEST(RunLoop, CrossThreadPostAndCancel) {
    pai::RunLoop loop;
    bool fired = false;
    auto id = loop.schedule_after(10ms, [&] { fired = true; });
    loop.cancel(id);
    auto body = [](pai::RunLoop& l) -> pai::Task<int> {
        int got = 0;
        std::jthread t([&] { l.post([&] { got = 7; }); });
        while (got == 0) co_await l.sleep_for(1ms);
        co_await l.sleep_for(20ms);
        co_return got;
    };
    EXPECT_EQ(loop.block_on(body(loop)), 7);
    EXPECT_FALSE(fired);
}

TEST(RunLoop, Reusable) {
    pai::RunLoop loop;
    EXPECT_EQ(loop.block_on(answer()), 42);
    EXPECT_EQ(loop.block_on(add_after(loop, 0, 1ms)), 42);
}

}  // namespace
