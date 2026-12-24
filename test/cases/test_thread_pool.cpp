#include <functional>
#include <future>
#include <type_traits>

#include "gtest/gtest.h"
#include "src/thread_pool/thread_pool.h"


namespace ctar
{
    struct RefQualifiedCallable
    {
        int operator()() & { return 1; }
        long operator()() && { return 2; }
    };

    struct ArgumentOverloadCallable
    {
        int operator()(int&) { return 1; }
        long operator()(int&&) { return 2; }
    };

    struct ReferenceWrapperCallable
    {
        int operator()(std::reference_wrapper<int>) { return 1; }
        long operator()(int&) { return 2; }
    };

    TEST(ThreadPoolTest, ZeroThreads) { EXPECT_THROW(ctar::thread_pool pool(0), std::invalid_argument); }

    TEST(ThreadPoolTest, SubmitToStoppedPoolThrows)
    {
        ctar::thread_pool pool(2);
        pool.submit([] { return 1; });
        pool.stop();

        EXPECT_THROW(pool.submit([] { return 2; }), std::runtime_error);
    }


    TEST(ThreadPoolTest, TaskExceptionPropagates)
    {
        ctar::thread_pool pool(2);
        auto failed = pool.submit([]() -> int { throw std::runtime_error("boom"); });
        EXPECT_THROW(failed.get(), std::runtime_error);

        // The worker survives a throwing task and can run the next one.
        auto next = pool.submit([] { return 42; });
        EXPECT_EQ(next.get(), 42);
    }

    TEST(ThreadPoolTest, SingleTask)
    {
        ctar::thread_pool pool(2);

        auto future = pool.submit([](int x) { return x * 2; }, 42);

        EXPECT_EQ(future.get(), 84);
    }


    TEST(ThreadPoolTest, MultipleTasks)
    {
        constexpr int kNumThreads = 4;
        constexpr int kNumTasks = 10000;

        ctar::thread_pool pool(kNumThreads);
        std::atomic<int> counter(0);
        std::vector<std::future<void>> futures;

        futures.reserve(kNumTasks);
        for (int i = 0; i < kNumTasks; ++i)
        {
            futures.push_back(pool.submit([&counter] { counter.fetch_add(1); }));
        }

        for (auto& f : futures)
        {
            f.get();
        }

        EXPECT_EQ(counter.load(), kNumTasks);
    }

    TEST(ThreadPoolTest, TaskWithArguments)
    {
        ctar::thread_pool pool(2);

        auto future =
            pool.submit([](int a, int b, const std::string& s) { return std::to_string(a + b) + s; }, 10, 20, " Hello");

        EXPECT_EQ(future.get(), "30 Hello");
    }

    int sum(int a, int b) { return a + b; }

    TEST(ThreadPoolTest, TaskWithNamedFunc)
    {
        ctar::thread_pool pool(2);

        auto future = pool.submit(sum, 10, 20);

        EXPECT_EQ(future.get(), 30);
    }

    TEST(ThreadPoolTest, ReturnsResultTypeOfStoredRvalueCallable)
    {
        ctar::thread_pool pool(1);
        RefQualifiedCallable callable;

        auto future_result = pool.submit(callable);

        static_assert(std::is_same_v<decltype(future_result), std::future<long>>);
        EXPECT_EQ(future_result.get(), 2L);
    }

    TEST(ThreadPoolTest, ForwardsLvalueArgumentAsStoredRvalue)
    {
        ctar::thread_pool pool(1);
        int argument = 0;

        auto future_result = pool.submit(ArgumentOverloadCallable{}, argument);

        static_assert(std::is_same_v<decltype(future_result), std::future<long>>);
        EXPECT_EQ(future_result.get(), 2L);
        EXPECT_EQ(argument, 0);
    }

    TEST(ThreadPoolTest, StoresReferenceWrapperArgumentAsReferenceWrapper)
    {
        ctar::thread_pool pool(1);
        int argument = 0;

        auto future_result = pool.submit(ReferenceWrapperCallable{}, std::ref(argument));

        static_assert(std::is_same_v<decltype(future_result), std::future<int>>);
        EXPECT_EQ(future_result.get(), 1);
        EXPECT_EQ(argument, 0);
    }


    TEST(ThreadPoolTest, Size)
    {
        ctar::thread_pool pool(3);
        EXPECT_EQ(pool.size(), 3);
    }

    TEST(ThreadPoolTest, WaitCompletesAllTasks)
    {
        ctar::thread_pool pool(2);
        std::atomic<int> counter(0);

        for (int i = 0; i < 10; ++i)
        {
            pool.submit(
                [&counter]
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    counter.fetch_add(1);
                });
        }

        pool.wait();
        EXPECT_EQ(counter.load(), 10);
    }


    TEST(ThreadPoolTest, PendingTasks)
    {
        ctar::thread_pool pool(1);
        std::atomic<bool> is_first_task_done{false};

        auto f0 = pool.submit(
            [&is_first_task_done]
            {
                while (!is_first_task_done.load())
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
            });

        std::this_thread::sleep_for(std::chrono::milliseconds(50));

        auto f1 = pool.submit([] { return 1; });
        auto f2 = pool.submit([] { return 2; });

        EXPECT_EQ(pool.pending_tasks(), 2);

        is_first_task_done.store(true);

        f0.get();
        f1.get();
        f2.get();
    }
} // namespace ctar

int main(int argc, char** argv)
{
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
