#include "unpack_budget.h"

namespace ctar
{
    void UnpackBudget::Reset(const std::uint64_t unpack_memory_budget_bytes)
    {
        std::lock_guard<std::mutex> budget_lock(budget_mutex_);
        unpack_memory_budget_bytes_ = unpack_memory_budget_bytes;
        reserved_bytes_in_flight_ = 0;
        oversized_waiter_count_ = 0;
        waiting_acquirer_count_ = 0;
        cancelled_ = false;
    }

    std::optional<UnpackBudget::Lease> UnpackBudget::AcquireReservation(
        const std::uint64_t block_reservation_bytes)
    {
        std::unique_lock<std::mutex> budget_lock(budget_mutex_);

        if (cancelled_)
        {
            return std::nullopt;
        }

        // Unlimited, or a block that needs no budgeted buffers: nothing to account.
        if (unpack_memory_budget_bytes_ == 0 || block_reservation_bytes == 0)
        {
            return Lease();
        }

        const bool is_oversized = block_reservation_bytes > unpack_memory_budget_bytes_;
        if (is_oversized)
        {
            ++oversized_waiter_count_;
        }

        const auto can_start_block = [&]() -> bool
        {
            if (cancelled_)
            {
                return true;
            }
            if (is_oversized)
            {
                return reserved_bytes_in_flight_ == 0;
            }
            return oversized_waiter_count_ == 0 &&
                   reserved_bytes_in_flight_ <= unpack_memory_budget_bytes_ &&
                   block_reservation_bytes <= unpack_memory_budget_bytes_ - reserved_bytes_in_flight_;
        };

        ++waiting_acquirer_count_;
        budget_condition_variable_.wait(budget_lock, can_start_block);
        --waiting_acquirer_count_;

        if (is_oversized)
        {
            --oversized_waiter_count_;
        }
        if (cancelled_)
        {
            // Wake the remaining waiters so they observe the cancellation too.
            budget_condition_variable_.notify_all();
            return std::nullopt;
        }

        reserved_bytes_in_flight_ += block_reservation_bytes;
        return Lease(this, block_reservation_bytes);
    }

    void UnpackBudget::Cancel()
    {
        {
            std::lock_guard<std::mutex> budget_lock(budget_mutex_);
            cancelled_ = true;
        }
        budget_condition_variable_.notify_all();
    }

    std::uint64_t UnpackBudget::GetReservedBytesInFlight() const
    {
        std::lock_guard<std::mutex> budget_lock(budget_mutex_);
        return reserved_bytes_in_flight_;
    }

    std::uint64_t UnpackBudget::GetOversizedWaiterCount() const
    {
        std::lock_guard<std::mutex> budget_lock(budget_mutex_);
        return oversized_waiter_count_;
    }

    void UnpackBudget::ReleaseReservation(const std::uint64_t reservation_bytes)
    {
        bool has_waiters = false;
        {
            std::lock_guard<std::mutex> budget_lock(budget_mutex_);
            reserved_bytes_in_flight_ -= reservation_bytes;
            has_waiters = waiting_acquirer_count_ > 0;
        }
        if (has_waiters)
        {
            budget_condition_variable_.notify_all();
        }
    }
} // namespace ctar
