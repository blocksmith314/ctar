#ifndef CTAR_FILE_HANDLE_H
#define CTAR_FILE_HANDLE_H

#include <cstdint>
#include <memory>
#include <string>
#include <unistd.h>
#include <vector>

#include "src/utils/status.h"

namespace ctar
{

#if defined(__linux__) || defined(__APPLE__)
#include <sys/uio.h>
#else
    struct iovec
    {
        void* iov_base;
        size_t iov_len;
    };
#endif

    /// @brief Size and type information for an opened read file.
    struct ReadFileInfo
    {
        uint64_t size = 0;
        bool is_regular = false;
    };

    class ReadFile
    {
    public:
        ReadFile() = default;
        virtual ~ReadFile() noexcept = default;

        ReadFile(const ReadFile&) = delete;
        ReadFile& operator=(const ReadFile&) = delete;
        ReadFile(ReadFile&&) noexcept = default;
        ReadFile& operator=(ReadFile&&) noexcept = default;

        virtual ResultStatus<size_t> Read(size_t read_size, char* read_buffer) = 0;
        virtual ResultStatus<size_t> RandomRead(uint64_t offset, size_t read_size, char* read_buffer) = 0;
        virtual ResultStatus<size_t> RandomReadV(const struct iovec* iov, int iov_cnt, uint64_t offset) = 0;
        virtual ResultStatus<size_t> GetFileSize() = 0;
        /// @brief Return the opened file's size and whether it is a regular file.
        virtual ResultStatus<ReadFileInfo> GetFileInfo() = 0;
    };

    class WriteFile
    {
    public:
        WriteFile() = default;
        virtual ~WriteFile() noexcept = default;

        WriteFile(const WriteFile&) = delete;
        WriteFile& operator=(const WriteFile&) = delete;
        WriteFile(WriteFile&&) noexcept = default;
        WriteFile& operator=(WriteFile&&) noexcept = default;

        virtual Status Write(size_t write_size, const char* write_buffer) = 0;
        virtual Status RandomWrite(uint64_t offset, size_t write_size, const char* write_buffer) = 0;
        virtual Status RandomWriteV(const struct iovec* iov, int iov_cnt, uint64_t offset) = 0;
        virtual Status Sync() = 0;
        virtual Status TruncFile(size_t target_file_size) = 0;

        /// Reserve space for @p target_file_size bytes and make the file that large,
        /// so the write path does not allocate blocks during writeback. Falls back to
        /// ftruncate() when the filesystem does not support preallocation.
        virtual Status Preallocate(size_t target_file_size) = 0;
    };

    /// @brief Identity of an opened file on its filesystem.
    struct FileIdentity
    {
        uint64_t device = 0;
        uint64_t inode = 0;
    };

    /// @brief How NewPosixWriteFile opens or creates the target file.
    enum class WriteFileOpenMode
    {
        kCreateOrOpen,
        kTruncate,
        kExclusive
    };

    /// @brief Open @p file_name for reading.
    /// @param non_blocking add O_NONBLOCK so opening a FIFO or device cannot block.
    ResultStatus<std::unique_ptr<ReadFile>> NewPosixReadFile(const std::string& file_name, bool non_blocking = false);
    /// @brief Open or create @p file_name for writing.
    /// @param mode controls truncation and whether an existing path is rejected.
    ResultStatus<std::unique_ptr<WriteFile>>
    NewPosixWriteFile(const std::string& file_name, WriteFileOpenMode mode = WriteFileOpenMode::kCreateOrOpen);
    /// @brief Create or open @p name relative to @p dir_fd, never following a symlink.
    /// @param dir_fd directory handle the caller already opened; @p name is one component
    /// @param name single path component (no separators, not "." or "..")
    /// @param display_name full path used in diagnostics
    /// @param overwrite open an existing regular file; otherwise fail if it exists
    /// @param file_identity when non-null, receives the opened file's device and inode.
    ///        The file is not truncated in that case; the caller can close the probe
    ///        after checking the identity, or truncate before writing.
    /// @param created_new when non-null with overwrite=true, receives true when this
    ///        call created a new file and false when it opened an existing one
    ResultStatus<std::unique_ptr<WriteFile>> NewPosixWriteFileAt(int dir_fd, const std::string& name,
                                                                  const std::string& display_name, bool overwrite,
                                                                  FileIdentity* file_identity = nullptr,
                                                                  bool* created_new = nullptr);

    // Bounds for a single read/write syscall. The kernel limits how much one call may
    // carry, and the two platforms react differently when the request is too large:
    //   Linux clamps the count to MAX_RW_COUNT (0x7ffff000) and returns a short count.
    //   macOS rejects anything above INT_MAX with EINVAL and transfers nothing
    // 1 GiB stays below both limits; the extra syscalls are negligible next to the I/O.
    inline constexpr size_t kMaxSingleIoBytes = 1ULL << 30;

    // IOV_MAX is 1024 on Linux and macOS; preadv/pwritev reject more entries with EINVAL.
    inline constexpr int kMaxIovPerCall = 1024;

    namespace detail
    {
        /// Own a POSIX file descriptor and close it when it goes out of scope.
        /// Move-only so it can be returned through ResultStatus.
        class FdGuard
        {
        public:
            FdGuard() noexcept = default;
            explicit FdGuard(const int descriptor) noexcept : descriptor_(descriptor) {}
            ~FdGuard() noexcept { Reset(); }

            FdGuard(const FdGuard&) = delete;
            FdGuard& operator=(const FdGuard&) = delete;

            FdGuard(FdGuard&& other) noexcept : descriptor_(other.Release()) {}

            FdGuard& operator=(FdGuard&& other) noexcept
            {
                if (this != &other)
                {
                    Reset(other.Release());
                }
                return *this;
            }

            [[nodiscard]] int Get() const noexcept { return descriptor_; }
            [[nodiscard]] bool IsValid() const noexcept { return descriptor_ >= 0; }

            /// @brief Give up ownership of the descriptor and return it.
            [[nodiscard]] int Release() noexcept
            {
                const int descriptor = descriptor_;
                descriptor_ = -1;
                return descriptor;
            }

            /// @brief Close the current descriptor and take ownership of @p new_descriptor.
            void Reset(const int new_descriptor = -1) noexcept
            {
                if (new_descriptor == descriptor_)
                {
                    return;
                }
                if (descriptor_ >= 0)
                {
                    ::close(descriptor_);
                }
                descriptor_ = new_descriptor;
            }

        private:
            int descriptor_ = -1;
        };

        /// Write every byte described by @p iovs at @p offset, splitting the request into
        /// syscalls of at most @p max_iov entries and @p max_bytes bytes. The limits are
        /// parameters so tests can drive the splitting loop with small buffers instead of
        /// allocating gigabytes. A zero-length total is a successful no-op, as for writev().
        Status PwritevAll(int fd, const std::string& file_name, std::vector<struct iovec>& iovs, uint64_t offset,
                          size_t max_bytes = kMaxSingleIoBytes, int max_iov = kMaxIovPerCall);

        /// Read counterpart of PwritevAll. The returned size is smaller than the requested
        /// total only when EOF is reached.
        ResultStatus<size_t> PreadvAll(int fd, const std::string& file_name, std::vector<struct iovec>& iovs,
                                       uint64_t offset, size_t max_bytes = kMaxSingleIoBytes,
                                       int max_iov = kMaxIovPerCall);

        /// Read up to @p read_size bytes into @p read_buffer, stopping early only at EOF.
        /// When @p positioned is true the read starts at @p offset and leaves the file
        /// offset untouched; otherwise the file offset advances as usual.
        ResultStatus<size_t> ReadAll(int fd, const std::string& file_name, uint64_t offset, bool positioned,
                                     size_t read_size, char* read_buffer, size_t max_bytes = kMaxSingleIoBytes);
    } // namespace detail


#if defined(HAVE_O_CLOEXEC)
    constexpr int kOpenBaseFlags = O_CLOEXEC;
#else
    constexpr int kOpenBaseFlags = 0;
#endif

} // namespace ctar
#endif
