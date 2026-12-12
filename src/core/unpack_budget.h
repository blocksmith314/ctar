#ifndef CTAR_UNPACK_BUDGET_H
#define CTAR_UNPACK_BUDGET_H

#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>

namespace ctar
{
    /// @brief Aggregate memory budget shared by concurrent unpack tasks.
    ///
    /// Each task reserves the peak transient buffers of one block before allocating
    /// them, and releases the reservation when the block is done. A reservation larger
    /// than the whole budget may start only when nothing else is reserved, so one large
    /// file can still be unpacked without letting several of them run at once.
    class UnpackBudget
    {
    public:
        /// @brief RAII reservation; the budget is released when this object dies.
        class Lease
        {
        public:
            Lease() = default;
            ~Lease() { Release(); }

            Lease(const Lease&) = delete;
            Lease& operator=(const Lease&) = delete;

            Lease(Lease&& other) noexcept :
                owner_budget_(other.owner_budget_), reservation_bytes_(other.reservation_bytes_)
            {
                other.owner_budget_ = nullptr;
            }

            Lease& operator=(Lease&& other) noexcept
            {
                if (this != &other)
                {
                    Release();
                    owner_budget_ = other.owner_budget_;
                    reservation_bytes_ = other.reservation_bytes_;
                    other.owner_budget_ = nullptr;
                }
                return *this;
            }

        private:
            friend class UnpackBudget;

            Lease(UnpackBudget* owner_budget, const std::uint64_t reservation_bytes) noexcept :
                owner_budget_(owner_budget), reservation_bytes_(reservation_bytes)
            {
            }

            void Release() noexcept
            {
                if (owner_budget_ != nullptr)
                {
                    owner_budget_->ReleaseReservation(reservation_bytes_);
                    owner_budget_ = nullptr;
                }
            }

            UnpackBudget* owner_budget_ = nullptr;
            std::uint64_t reservation_bytes_ = 0;
        };

        UnpackBudget() = default;
        explicit UnpackBudget(const std::uint64_t unpack_memory_budget_bytes) :
            unpack_memory_budget_bytes_(unpack_memory_budget_bytes)
        {
        }

        /// @brief Start a new run. No lease may be outstanding.
        void Reset(std::uint64_t unpack_memory_budget_bytes);

        /// @brief Wait until @p block_reservation_bytes fits in the budget.
        /// @return a lease owning the reservation, or std::nullopt after Cancel().
        [[nodiscard]] std::optional<Lease> AcquireReservation(std::uint64_t block_reservation_bytes);

        /// @brief Wake every waiter; pending and future acquisitions fail until Reset().
        void Cancel();

        /// @brief Bytes currently reserved by live leases.
        [[nodiscard]] std::uint64_t GetReservedBytesInFlight() const;

        /// @brief Number of oversized acquisitions waiting for exclusive access.
        [[nodiscard]] std::uint64_t GetOversizedWaiterCount() const;

    private:
        void ReleaseReservation(std::uint64_t reservation_bytes);

        mutable std::mutex budget_mutex_;
        std::condition_variable budget_condition_variable_;
        std::uint64_t unpack_memory_budget_bytes_ = 0;
        std::uint64_t reserved_bytes_in_flight_ = 0;
        std::uint64_t oversized_waiter_count_ = 0;
        std::uint64_t waiting_acquirer_count_ = 0;
        bool cancelled_ = false;
    };
} // namespace ctar

#endif // CTAR_UNPACK_BUDGET_H
