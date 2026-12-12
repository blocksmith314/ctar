#include <chrono>
#include <future>
#include <optional>
#include <thread>

#include "gtest/gtest.h"
#include "src/core/unpack_budget.h"

namespace ctar
{
    namespace
    {
        class CancelBudgetOnExit
        {
        public:
            explicit CancelBudgetOnExit(UnpackBudget& budget) : budget_(budget) {}
            ~CancelBudgetOnExit() { budget_.Cancel(); }

            CancelBudgetOnExit(const CancelBudgetOnExit&) = delete;
            CancelBudgetOnExit& operator=(const CancelBudgetOnExit&) = delete;

        private:
            UnpackBudget& budget_;
        };
    } // namespace

    TEST(UnpackBudgetTest, UnlimitedAndZeroReservationsDoNotBlock)
    {
        UnpackBudget unlimited_budget(0);
        auto first_unlimited_lease = unlimited_budget.AcquireReservation(1ULL << 40);
        auto second_unlimited_lease = unlimited_budget.AcquireReservation(1ULL << 40);
        EXPECT_TRUE(first_unlimited_lease);
        EXPECT_TRUE(second_unlimited_lease);
        EXPECT_EQ(unlimited_budget.GetReservedBytesInFlight(), 0U);

        UnpackBudget limited_budget(100);
        auto zero_reservation_lease = limited_budget.AcquireReservation(0);
        EXPECT_TRUE(zero_reservation_lease);
        EXPECT_EQ(limited_budget.GetReservedBytesInFlight(), 0U);
    }

    TEST(UnpackBudgetTest, WaitsUntilReservationFits)
    {
        UnpackBudget budget(100);
        auto held_lease = budget.AcquireReservation(60);
        ASSERT_TRUE(held_lease);
        EXPECT_EQ(budget.GetReservedBytesInFlight(), 60U);

        std::promise<std::optional<UnpackBudget::Lease>> waiter_promise;
        auto waiter_future = waiter_promise.get_future();
        std::thread waiter_thread(
            [&budget, &waiter_promise] { waiter_promise.set_value(budget.AcquireReservation(60)); });
        CancelBudgetOnExit cancel_on_exit{budget};

        // 60 + 60 exceeds the budget, so the second reservation has to wait.
        EXPECT_EQ(waiter_future.wait_for(std::chrono::milliseconds(100)), std::future_status::timeout);

        held_lease.reset();
        EXPECT_EQ(waiter_future.wait_for(std::chrono::seconds(2)), std::future_status::ready);
        auto waiter_lease = waiter_future.get();
        EXPECT_TRUE(waiter_lease);
        EXPECT_EQ(budget.GetReservedBytesInFlight(), 60U);

        waiter_lease.reset();
        waiter_thread.join();
        EXPECT_EQ(budget.GetReservedBytesInFlight(), 0U);
    }

    TEST(UnpackBudgetTest, OversizedReservationRunsAlone)
    {
        UnpackBudget budget(100);
        auto normal_lease = budget.AcquireReservation(60);
        ASSERT_TRUE(normal_lease);

        std::promise<std::optional<UnpackBudget::Lease>> oversized_promise;
        auto oversized_future = oversized_promise.get_future();
        std::thread oversized_thread(
            [&budget, &oversized_promise] { oversized_promise.set_value(budget.AcquireReservation(150)); });
        CancelBudgetOnExit cancel_on_exit{budget};

        // A reservation larger than the whole budget must wait until nothing else runs.
        EXPECT_EQ(oversized_future.wait_for(std::chrono::milliseconds(100)), std::future_status::timeout);
        normal_lease.reset();

        EXPECT_EQ(oversized_future.wait_for(std::chrono::seconds(2)), std::future_status::ready);
        auto oversized_lease = oversized_future.get();
        EXPECT_TRUE(oversized_lease);
        EXPECT_EQ(budget.GetReservedBytesInFlight(), 150U);

        oversized_lease.reset();
        oversized_thread.join();
        EXPECT_EQ(budget.GetReservedBytesInFlight(), 0U);
    }

    TEST(UnpackBudgetTest, CancelWakesWaiters)
    {
        UnpackBudget budget(100);
        auto held_lease = budget.AcquireReservation(100);
        ASSERT_TRUE(held_lease);

        std::promise<std::optional<UnpackBudget::Lease>> waiter_promise;
        auto waiter_future = waiter_promise.get_future();
        std::thread waiter_thread(
            [&budget, &waiter_promise] { waiter_promise.set_value(budget.AcquireReservation(10)); });
        CancelBudgetOnExit cancel_on_exit{budget};

        EXPECT_EQ(waiter_future.wait_for(std::chrono::milliseconds(100)), std::future_status::timeout);
        budget.Cancel();

        EXPECT_EQ(waiter_future.wait_for(std::chrono::seconds(2)), std::future_status::ready);
        auto waiter_lease = waiter_future.get();
        EXPECT_FALSE(waiter_lease);
        waiter_thread.join();

        held_lease.reset();
        budget.Reset(100);
        auto new_lease = budget.AcquireReservation(10);
        EXPECT_TRUE(new_lease);
    }

    TEST(UnpackBudgetTest, OversizedWaiterBlocksNewNormalReservations)
    {
        UnpackBudget budget(100);
        auto held_lease = budget.AcquireReservation(50);
        ASSERT_TRUE(held_lease);

        std::promise<std::optional<UnpackBudget::Lease>> oversized_promise;
        auto oversized_future = oversized_promise.get_future();
        std::thread oversized_thread(
            [&budget, &oversized_promise] { oversized_promise.set_value(budget.AcquireReservation(150)); });

        const auto registration_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (budget.GetOversizedWaiterCount() == 0 && std::chrono::steady_clock::now() < registration_deadline)
        {
            std::this_thread::yield();
        }
        EXPECT_EQ(budget.GetOversizedWaiterCount(), 1U);

        // 50 + 10 fits the budget, but the oversized waiter has priority.
        std::promise<std::optional<UnpackBudget::Lease>> normal_promise;
        auto normal_future = normal_promise.get_future();
        std::thread normal_thread(
            [&budget, &normal_promise] { normal_promise.set_value(budget.AcquireReservation(10)); });
        CancelBudgetOnExit cancel_on_exit{budget};
        EXPECT_EQ(normal_future.wait_for(std::chrono::milliseconds(100)), std::future_status::timeout);

        held_lease.reset();
        EXPECT_EQ(oversized_future.wait_for(std::chrono::seconds(2)), std::future_status::ready);
        auto oversized_lease = oversized_future.get();
        EXPECT_TRUE(oversized_lease);
        EXPECT_EQ(normal_future.wait_for(std::chrono::milliseconds(100)), std::future_status::timeout);

        oversized_lease.reset();
        EXPECT_EQ(normal_future.wait_for(std::chrono::seconds(2)), std::future_status::ready);
        auto normal_lease = normal_future.get();
        EXPECT_TRUE(normal_lease);

        normal_lease.reset();
        normal_thread.join();
        oversized_thread.join();
    }
} // namespace ctar

int main(int argc, char** argv)
{
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
