#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <dirent.h>
#include <expected>
#include <fcntl.h>
#include <fstream>
#include <grp.h>
#include <iostream>
#include <limits>
#include <map>
#include <ranges>
#include <sys/stat.h>
#include <sys/uio.h>
#include <thread>
#include <unordered_set>
#include <unistd.h>
#include <xxhash.h>

#include "block_store.h"
#include "compress.h"
#include "file_handle.h"
#include "src/utils/serialize_helper.h"
#include "src/utils/coding.h"
#include "src/utils/logger.h"
#include "src/utils/status.h"

namespace ctar
{
#ifndef O_BINARY
#define O_BINARY 0
#endif

    namespace
    {
        uint64_t CurrentTimeMillis()
        {
            return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                             std::chrono::system_clock::now().time_since_epoch())
                                             .count());
        }

        bool IsValidCompressionType(const uint64_t type)
        {
            return type == static_cast<uint64_t>(CompressionType::kNone) ||
                type == static_cast<uint64_t>(CompressionType::kLZ4) ||
                type == static_cast<uint64_t>(CompressionType::kLZ4HC);
        }

        /// Read the final 4 bytes of the archive and verify the trailing magic number.
        Status ValidateTrailingMagic(ReadFile& read_file, const uint64_t file_size, const std::string& pack_file_path)
        {
            char magic_bytes[sizeof(uint32_t)]{};
            const uint64_t magic_offset = file_size - sizeof(kMagicNumber);
            auto read_status = read_file.RandomRead(magic_offset, sizeof(magic_bytes), magic_bytes);
            if (!read_status)
            {
                return error_io("fail to read trailing magic from {}", pack_file_path);
            }
            if (read_status.value() != sizeof(magic_bytes))
            {
                return error_corruption("corrupt archive '{}': trailing magic is truncated", pack_file_path);
            }
            if (DecodeFixed32(magic_bytes) != kMagicNumber)
            {
                return error_corruption("corrupt archive '{}': invalid trailing magic number", pack_file_path);
            }
            return {};
        }
    } // namespace


    ResultStatus<uint64_t> Hash(const std::string& file_path)
    {
        auto read_file_status = NewPosixReadFile(file_path);
        if (!read_file_status)
        {
            return std::unexpected(read_file_status.error());
        }
        auto& read_file = read_file_status.value();
        auto size_status = read_file->GetFileSize();
        if (!size_status)
        {
            return std::unexpected(size_status.error());
        }
        const uint64_t file_size = size_status.value();
        std::vector<char> buf(file_size);
        auto read_status = read_file->Read(file_size, buf.data());
        if (!read_status || read_status.value() != file_size)
        {
            return error_io("failed to read data from {}", file_path);
        }
        return XXH64(buf.data(), buf.size(), kHashSeed);
    }

    MetadataStoragePlan PlanMetadataStorage(const uint64_t raw_size, const uint64_t compressed_size,
                                            const uint64_t compressed_type)
    {
        if (compressed_size > 0 && compressed_size < raw_size)
        {
            return {.use_compressed = true,
                    .stored_size = compressed_size,
                    .header_size = compressed_size,
                    .header_type = compressed_type};
        }
        return {.use_compressed = false,
                .stored_size = raw_size,
                .header_size = raw_size,
                .header_type = static_cast<uint64_t>(CompressionType::kNone)};
    }


    namespace
    {
        /// Owns a file descriptor and makes it move-only so it can be returned
        /// through ResultStatus.
        class UniqueFd
        {
        public:
            UniqueFd() = default;
            explicit UniqueFd(const int fd) noexcept : fd_(fd) {}
            ~UniqueFd() { Reset(); }

            UniqueFd(const UniqueFd&) = delete;
            UniqueFd& operator=(const UniqueFd&) = delete;
            UniqueFd(UniqueFd&& other) noexcept : fd_(other.fd_) { other.fd_ = -1; }
            UniqueFd& operator=(UniqueFd&& other) noexcept
            {
                if (this != &other)
                {
                    Reset();
                    fd_ = other.fd_;
                    other.fd_ = -1;
                }
                return *this;
            }

            [[nodiscard]] int Get() const noexcept { return fd_; }
            [[nodiscard]] bool IsValid() const noexcept { return fd_ >= 0; }

            void Reset(const int fd = -1) noexcept
            {
                if (fd_ >= 0)
                {
                    ::close(fd_);
                }
                fd_ = fd;
            }

        private:
            int fd_ = -1;
        };

        /// Validate an archive-stored path and split it into single components.
        /// relative_path() drops a leading root, so an absolute path recorded by the
        /// archive still lands inside the output directory.
        ResultStatus<std::vector<std::string>> SplitArchivePath(const fs::path& stored)
        {
            fs::path relative = stored.relative_path().lexically_normal();
            // lexically_normal() keeps a trailing separator ("dir/"); drop it so the
            // final empty component is not mistaken for an invalid one.
            if (!relative.empty() && relative.filename().empty())
            {
                relative = relative.parent_path();
            }
            if (relative.empty())
            {
                return error_corruption("archive entry '{}' has an empty path", stored.string());
            }
            if (relative == ".")
            {
                // `ctar pack . archive` records the root as "."; it maps to the
                // output root and has no components of its own.
                return std::vector<std::string>{};
            }
            std::vector<std::string> components;
            for (const fs::path& part : relative)
            {
                const std::string name = part.string();
                if (name == "..")
                {
                    return error_corruption("archive entry '{}' escapes the output directory", stored.string());
                }
                if (name.empty() || name == "." || name.find('/') != std::string::npos ||
                    name.find('\0') != std::string::npos)
                {
                    return error_corruption("archive entry '{}' has an invalid path component", stored.string());
                }
                components.push_back(name);
            }
            return components;
        }

        /// Join an archive-stored path under @p root and reject anything that would
        /// escape it. Used for display paths and by the archive-path tests; the
        /// extraction path itself is opened component by component below.
        ResultStatus<fs::path> ResolveUnderRoot(const fs::path& root, const fs::path& stored)
        {
            auto components = SplitArchivePath(stored);
            if (!components)
            {
                return std::unexpected(components.error());
            }
            if (components.value().empty())
            {
                return root.lexically_normal();
            }
            fs::path relative;
            for (const std::string& component : components.value())
            {
                relative /= component;
            }
            return (root / relative).lexically_normal();
        }

        /// Open the output root. This path comes from the user, not from the archive,
        /// so it may be reached through a symlink (for example /tmp on macOS).
        ResultStatus<UniqueFd> OpenOutputRoot(const fs::path& root)
        {
            UniqueFd fd(::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
            if (!fd.IsValid())
            {
                return error_io("failed to open output directory '{}': {}", root.string(), strerror(errno));
            }
            return {std::move(fd)};
        }

        /// Split the user-supplied output path into a parent directory and a final
        /// component, ignoring trailing separators. The root is created with mkdirat()
        /// through the parent when it does not exist yet.
        struct RootPathParts
        {
            fs::path parent;
            std::string name;
        };

        ResultStatus<RootPathParts> SplitRootPath(const fs::path& root)
        {
            fs::path path = root;
            while (path.filename().empty() && !path.parent_path().empty() && path.parent_path() != path)
            {
                path = path.parent_path();
            }
            const std::string name = path.filename().string();
            if (name.empty() || name == "." || name == "..")
            {
                return error_io("invalid output directory '{}'", root.string());
            }
            const fs::path parent = path.parent_path().empty() ? fs::path(".") : path.parent_path();
            return RootPathParts{parent, name};
        }

        // A directory descriptor used only as a dirfd needs search permission, not
        // read permission. macOS has O_SEARCH for exactly this; elsewhere O_RDONLY is
        // the portable form.
#if defined(O_SEARCH)
        constexpr int kDirectoryOpenFlags = O_SEARCH | O_DIRECTORY;
#else
        constexpr int kDirectoryOpenFlags = O_RDONLY | O_DIRECTORY;
#endif

        /// Open one directory component without following symlinks. When
        /// @p create_missing is true, ENOENT creates it with mkdirat() and records
        /// @p display in @p created.
        ResultStatus<UniqueFd> OpenDirectoryComponent(const int parent_fd, const std::string& name,
                                                      const bool create_missing, const fs::path& display,
                                                      std::vector<fs::path>* created)
        {
            int fd = ::openat(parent_fd, name.c_str(), kDirectoryOpenFlags | O_NOFOLLOW | O_CLOEXEC);
            if (fd < 0 && errno == ENOENT && create_missing)
            {
                if (::mkdirat(parent_fd, name.c_str(), 0777) == 0)
                {
                    if (created != nullptr)
                    {
                        created->push_back(display);
                    }
                }
                else if (errno != EEXIST)
                {
                    return error_io("failed to create directory '{}': {}", display.string(), strerror(errno));
                }
                fd = ::openat(parent_fd, name.c_str(), kDirectoryOpenFlags | O_NOFOLLOW | O_CLOEXEC);
            }
            if (fd < 0)
            {
                const int open_errno = errno;
                if (open_errno == ELOOP)
                {
                    return error_io("refusing to extract through symlink '{}'", display.string());
                }
                return error_io("failed to open directory '{}': {}", display.string(), strerror(open_errno));
            }
            return {UniqueFd(fd)};
        }

        /// Open @p components below @p root_fd without following symlinks. When
        /// @p create_missing is true, missing components are created with mkdirat()
        /// and their full display paths are appended to @p created.
        ResultStatus<UniqueFd> OpenDirectoryNoFollow(const int root_fd, const std::vector<std::string>& components,
                                                     const bool create_missing, std::vector<fs::path>* created,
                                                     const fs::path& display_root)
        {
            UniqueFd current(::fcntl(root_fd, F_DUPFD_CLOEXEC, 0));
            if (!current.IsValid())
            {
                return error_io("failed to duplicate output directory handle: {}", strerror(errno));
            }
            fs::path display = display_root;
            for (const std::string& name : components)
            {
                display /= name;
                auto next = OpenDirectoryComponent(current.Get(), name, create_missing, display, created);
                if (!next)
                {
                    return std::unexpected(next.error());
                }
                current = std::move(next.value());
            }
            return {std::move(current)};
        }
    } // namespace

    ResultStatus<fs::path> ResolveArchiveDirectory(const fs::path& root, const fs::path& stored_dir)
    {
        return ResolveUnderRoot(root, stored_dir);
    }

    ResultStatus<fs::path> ResolveArchiveFile(const fs::path& root, const fs::path& stored_dir,
                                              const std::string_view file_name)
    {
        const fs::path name(file_name);
        // A file entry names exactly one component: a crafted archive could otherwise
        // put separators or ".." here and place the file somewhere else.
        if (name.empty() || name.has_parent_path() || name == "." || name == ".." ||
            file_name.find('\0') != std::string_view::npos)
        {
            return error_corruption("archive entry has an invalid file name '{}'", file_name);
        }
        auto dir = ResolveUnderRoot(root, stored_dir);
        if (!dir)
        {
            return std::unexpected(dir.error());
        }
        return dir.value() / name;
    }

    Status RecordInodeIdentity(std::map<InodeIdentity, std::string>& identities, const InodeIdentity identity,
                               const std::string& display_path)
    {
        auto [iterator, inserted] = identities.try_emplace(identity, display_path);
        if (!inserted && iterator->second != display_path)
        {
            return error_io("output path '{}' collides with '{}' on this filesystem", display_path,
                            iterator->second);
        }
        return {};
    }

    Status BlockStore::Scan(const std::string& root_path, bool recursive, bool filter_junk)
    {
        return pack_file_handle_.ScanDirectory(root_path, recursive, filter_junk);
    }

    Status BlockStore::RenderDirectoryTree(const std::string& target_dir, bool has_header) const
    {
        entry_id_t dir_file_id = kRootDirId;
        if (!target_dir.empty())
        {
            if (auto s = pack_file_handle_.GetDirIdByDirPath(target_dir))
            {
                dir_file_id = s.value();
            }
            else
            {
                return std::unexpected(s.error());
            }
        }
        auto s = pack_file_handle_.RenderDirListing(std::cout, dir_file_id, "", OutputMode::TREE, false, has_header);
        return s;
    }


    Status BlockStore::DumpDirectoryTree(std::ostream& out, const std::string& target_dir, bool human_readable,
                                         OutputMode output_mode, bool has_title) const
    {
        entry_id_t dir_file_id = kRootDirId;
        if (!target_dir.empty())
        {
            if (auto s = pack_file_handle_.GetDirIdByDirPath(target_dir))
            {
                dir_file_id = s.value();
            }
            else
            {
                return std::unexpected(s.error());
            }
        }
        auto s = pack_file_handle_.RenderDirListing(out, dir_file_id, "", output_mode, human_readable, has_title);
        return s;
    }


    Status BlockStore::RenderDirectoryTree(std::ostream& out) const
    {
        auto s = pack_file_handle_.RenderDirListing(out);
        return s;
    }

    void BlockStore::CancelPipeline(const ErrorStatus& error)
    {
        {
            std::lock_guard lock(pack_queue_mutex_);
            if (!writer_error_)
            {
                writer_error_ = error;
            }
            pack_cancelled_.store(true, std::memory_order_relaxed);
        }
        block_buffer_available_.notify_all();
        write_ready_.notify_all();
        // Wake unpack tasks waiting for the aggregate memory budget.
        unpack_budget_.Cancel();
    }

    std::unique_ptr<BlockStore::BlockBuffer> BlockStore::AcquireBlockBuffer()
    {
        std::unique_lock lock(pack_queue_mutex_);
        block_buffer_available_.wait(
            lock,
            [this]
            { return !available_block_buffers_.empty() || writer_error_.has_value() || IsPipelineCancelled(); });
        if (writer_error_ || IsPipelineCancelled())
        {
            return {};
        }
        auto buffer = std::move(available_block_buffers_.front());
        available_block_buffers_.pop_front();
        return buffer;
    }

    void BlockStore::ReturnBlockBuffer(std::unique_ptr<BlockBuffer> buffer)
    {
        if (!buffer)
        {
            return;
        }
        // Blocks larger than the normal ceiling are not worth keeping in the pool.
        if (buffer->Capacity() > kMaxFileSizePerBlock)
        {
            buffer->Release();
        }
        {
            std::lock_guard lock(pack_queue_mutex_);
            available_block_buffers_.push_back(std::move(buffer));
        }
        // Only one buffer was released, so at most one waiter can proceed.
        block_buffer_available_.notify_one();
    }

    void BlockStore::ReturnBlockBuffers(std::vector<std::unique_ptr<BlockBuffer>> buffers)
    {
        if (buffers.empty())
            return;
        {
            std::lock_guard lock(pack_queue_mutex_);
            for (auto& buffer : buffers)
            {
                if (!buffer)
                {
                    continue;
                }
                // Blocks larger than the normal ceiling are not worth keeping in the pool.
                if (buffer->Capacity() > kMaxFileSizePerBlock)
                {
                    buffer->Release();
                }
                available_block_buffers_.push_back(std::move(buffer));
            }
        }
        // Up to buffers.size() waiters can proceed
        block_buffer_available_.notify_all();
    }

    bool BlockStore::EnqueueBlockBuffer(const uint64_t block_id, std::unique_ptr<BlockBuffer>& buffer)
    {
        {
            std::lock_guard lock(pack_queue_mutex_);
            if (writer_error_ || pack_write_done_ || IsPipelineCancelled())
            {
                return false;
            }
            pending_write_items_.push_back({block_id, std::move(buffer)});
        }
        write_ready_.notify_one();
        return true;
    }

    void BlockStore::WriterLoop(WriteFile* write_file)
    {
        if (write_file == nullptr)
        {
            CancelPipeline(error_run_time("writer thread has no output file").error());
            return;
        }
        while (true)
        {
            std::vector<PendingWriteItem> all_write_tasks;
            {
                std::unique_lock lock(pack_queue_mutex_);
                write_ready_.wait(lock,
                                  [this]
                                  {
                                      return !pending_write_items_.empty() || pack_write_done_ ||
                                          writer_error_.has_value() || IsPipelineCancelled();
                                  });

                if (writer_error_.has_value() || IsPipelineCancelled() ||
                    (pending_write_items_.empty() && pack_write_done_))
                {
                    break;
                }
                all_write_tasks.reserve(pending_write_items_.size());
                while (!pending_write_items_.empty())
                {
                    all_write_tasks.push_back(std::move(pending_write_items_.front()));
                    pending_write_items_.pop_front();
                }
            }
            size_t pos = 0;
            const size_t total = all_write_tasks.size();
            while (pos < total)
            {
                std::vector<std::unique_ptr<BlockBuffer>> return_buffers;
                // Batch by entry count and payload bytes: many small blocks share one
                // pwritev, while one large block stays on its own.
                size_t batch_end = pos;
                size_t batch_bytes = 0;
                while (batch_end < total && batch_end - pos < kMaxBatchWriteEntries)
                {
                    const uint64_t block_len = data_block_metas_[all_write_tasks[batch_end].block_id].block_size;
                    if (batch_end > pos && batch_bytes + block_len > kMaxBatchWriteBytes)
                    {
                        break;
                    }
                    batch_bytes += block_len;
                    ++batch_end;
                }
                const size_t batch_cnt = batch_end - pos;
                std::vector<iovec> iovs;
                iovs.reserve(batch_cnt);
                uint64_t batch_start = block_region_size_;
                for (size_t i = pos; i < batch_end; ++i)
                {
                    auto& pending = all_write_tasks[i];
                    last_write_block_id_ = pending.block_id;
                    auto& task = data_block_metas_[pending.block_id];
                    task.block_file_offset = block_region_size_;
                    file_data_compressed_size_ += std::accumulate(task.file_compressed_sizes.begin(),
                                                              task.file_compressed_sizes.end(), size_t{0});
                    // A block whose files are all empty has no payload at all; writing a
                    // zero-length iovec for it would only waste a syscall.
                    if (task.block_size > 0)
                    {
                        iovs.push_back({.iov_base = pending.buffer->Data(), .iov_len = task.block_size});
                    }
                    block_region_size_ += task.block_size;
                }
                Status write_status;
                if (!iovs.empty())
                {
                    write_status = write_file->RandomWriteV(iovs.data(), static_cast<int>(iovs.size()),
                                                        file_data_offset_ + batch_start);
                }
                const bool write_failed = !write_status;
                if (write_failed)
                {
                    batch_end = total;
                }
                for (size_t i = pos; i < batch_end; ++i)
                {
                    return_buffers.push_back(std::move(all_write_tasks[i].buffer));
                }
                ReturnBlockBuffers(std::move(return_buffers));
                if (write_failed)
                {
                    CancelPipeline(
                        error_io("failed to write block to file: {}", write_status.error().err_message).error());
                    return;
                }
                pos = batch_end;
            }
        }
    }

    Status BlockStore::PackTask(DataBlockMeta& block_meta)
    {
        thread_local RawBuffer tls_read_buf;
        tls_read_buf.EnsureCapacity(block_meta.dir_stats.max_file_size);
        struct TrimReadBufferOnExit
        {
            RawBuffer& buffer;
            ~TrimReadBufferOnExit() { buffer.TrimTo(kMaxRetainedBufferBytes); }
        } trim_read_buffer{tls_read_buf};
        BufferLease compress_buffer(this, AcquireBlockBuffer());
        if (!compress_buffer.Get())
        {
            std::lock_guard lock(pack_queue_mutex_);
            if (writer_error_)
            {
                return std::unexpected(*writer_error_);
            }
            return error_run_time("pack buffer unavailable");
        }
        auto compress_buffer_size =
            compress::MaxCompressBufferSize(compression_config_.compression_type, block_meta.block_size);
        compress_buffer->EnsureCapacity(static_cast<size_t>(compress_buffer_size));

        uint64_t payload_offset = 0;
        size_t file_count = block_meta.file_ids.size();
        CompressionType compression_type;
        for (size_t i = 0; i < file_count; ++i)
        {
            entry_id_t fid = block_meta.file_ids[i];
            bool has_compressed = false;
            uint64_t compressed_size = 0;
            compression_type = compression_config_.compression_type;
            auto file_name_status = pack_file_handle_.GetFileNameByFileId(fid);
            if (!file_name_status)
            {
                return error_not_found("can't find file name of file id {}", fid);
            }
            std::string file_path = fs::path(block_meta.dir_stats.dir_path) / std::string(file_name_status.value());
            const uint64_t original_size = block_meta.file_orig_sizes[i];
            if (original_size == 0)
            {
                // Nothing to read or compress, but the reader still verifies the hash of
                // every entry, so it has to be recorded here as well.
                block_meta.file_hashes[i] = kZeroXXHash;
                compression_type = CompressionType::kNone;
            }
            else
            {
                if (auto read_file_status = NewPosixReadFile(file_path))
                {
                    auto& rf = read_file_status.value();
                    auto read_status = rf->Read(original_size, tls_read_buf.Data());
                    if (!read_status || read_status.value() != original_size)
                    {
                        return error_io("fail to read data from {}", file_path);
                    }
                }
                else
                {
                    return error_not_found("read file fail: {}", file_path);
                }
            }
            bool skip_compression = ShouldSkipCompression(file_name_status.value());

            const bool can_compress = !skip_compression && original_size <= kMaxInputSize && original_size > 0;
            block_meta.file_hashes[i] = XXH64(tls_read_buf.Data(), original_size, kHashSeed);
            if (can_compress)
            {
                compressed_size = compress::Compress(compression_type, tls_read_buf.Data(),
                                                     compress_buffer->Data() + payload_offset, original_size,
                                                     compression_config_.compression_param);
                if (compressed_size > 0 && compressed_size < original_size)
                {
                    has_compressed = true;
                }
                else if (compressed_size == 0)
                {
                        return error_run_time("file id {} produced an empty payload", block_meta.file_ids[i]);
                }
            }
            // 1. skip_compression = true
            // 2. compressed_size >= original_size
            // 3. compress failed
            if (!has_compressed && original_size > 0)
            {
                compressed_size = compress::Compress(CompressionType::kNone, tls_read_buf.Data(),
                                                     compress_buffer->Data() + payload_offset, original_size);
                compression_type = CompressionType::kNone;
            }
            block_meta.file_offsets[i] = payload_offset;
            block_meta.file_compressed_sizes[i] = compressed_size;
            block_meta.file_compressed_types[i] = compression_type;
            payload_offset += compressed_size;
        }

        block_meta.payload_size = payload_offset;
        // Blocks are written back to back; only the start of the block region is
        // 4K-aligned. Padding every block to 4K wasted up to 4 KiB per block and made
        // the writer submit bytes that were never part of the payload.
        block_meta.block_size = payload_offset;
        if (!EnqueueBlockBuffer(block_meta.block_id, compress_buffer.Get()))
        {
            return error_run_time("pack writer stopped before task {} was queued", block_meta.block_id);
        }
        return {};
    }

    Status BlockStore::UnPackTask(const DataBlockMeta& block_meta)
    {
        thread_local std::unique_ptr<ReadFile> read_file_ptr;
        thread_local RawBuffer tls_block_buf;
        if (!read_file_ptr)
        {
            auto read_file_status = NewPosixReadFile(packed_file_);
            if (!read_file_status)
            {
                return error_io("fail to open target file {}", packed_file_);
            }
            read_file_ptr = std::move(read_file_status.value());
        }
        // The archive is untrusted: resolve the block's directory once and open it
        // without following any symlink, then create the files relative to that fd.
        const fs::path out_root(target_path_);
        const fs::path archive_dir(std::string(block_meta.dir_stats.dir_path));
        auto archive_components = SplitArchivePath(archive_dir);
        if (!archive_components)
        {
            return std::unexpected(archive_components.error());
        }
        // Display path for diagnostics; built once per block instead of resolving
        // the full archive path for every file.
        fs::path display_dir = out_root;
        for (const std::string& component : archive_components.value())
        {
            display_dir /= component;
        }
        const std::string display_dir_str = display_dir.string();
        if (unpack_root_fd_ < 0)
        {
            return error_run_time("unpack output directory is not open");
        }
        auto dir_fd_status =
            OpenDirectoryNoFollow(unpack_root_fd_, archive_components.value(), false, nullptr, out_root);
        if (!dir_fd_status)
        {
            return std::unexpected(dir_fd_status.error());
        }
        const int dir_fd = dir_fd_status.value().Get();

        if (block_meta.file_orig_sizes.empty())
        {
            return error_corruption("block {} has no files", block_meta.block_id);
        }
        // Reserve the transient buffers this block will allocate before touching
        // them. The reservation covers the compressed block buffer (or the buffer
        // retained by this thread, whichever is larger) and the decompression buffer
        // for the largest file in the block.
        const uint64_t largest_file_size_bytes = std::ranges::max(block_meta.file_orig_sizes);
        const uint64_t block_buffer_capacity_bytes = tls_block_buf.Capacity();
        const uint64_t block_buffer_reservation_bytes =
            std::max<uint64_t>(block_buffer_capacity_bytes, block_meta.block_size);
        const uint64_t max_representable_bytes = std::numeric_limits<uint64_t>::max();
        const uint64_t block_reservation_bytes =
            largest_file_size_bytes > max_representable_bytes - block_buffer_reservation_bytes
                ? max_representable_bytes
                : block_buffer_reservation_bytes + largest_file_size_bytes;
        auto budget_lease = unpack_budget_.AcquireReservation(block_reservation_bytes);
        if (!budget_lease)
        {
            return error_run_time("unpack cancelled while waiting for the memory budget");
        }

        if (tls_block_buf.Capacity() < block_meta.block_size)
        {
            // The previous block's contents are dead; release before growing so the
            // reservation covers the true peak instead of old and new buffers.
            tls_block_buf.Release();
        }
        uint64_t block_beg_pos = file_data_offset_ + block_meta.block_file_offset;
        tls_block_buf.EnsureCapacity(block_meta.block_size);
        struct TrimBlockBufferOnExit
        {
            RawBuffer& buffer;
            ~TrimBlockBufferOnExit() { buffer.TrimTo(kMaxRetainedBufferBytes); }
        } trim_block_buffer{tls_block_buf};

        ResultStatus<size_t> read_status =
            read_file_ptr->RandomRead(block_beg_pos, block_meta.block_size, tls_block_buf.Data());

        if (!read_status || read_status.value() != block_meta.block_size)
        {
            return error_io("failed to read data from {}", packed_file_);
        }

        size_t file_count = block_meta.file_ids.size();
        RawBuffer decompress_buffer;
        decompress_buffer.EnsureCapacity(largest_file_size_bytes);
        uint64_t hash_value;
        for (size_t i = 0; i < file_count; ++i)
        {
            entry_id_t fid = block_meta.file_ids[i];
            auto file_name_status = pack_file_handle_.GetFileNameByFileId(fid);
            if (!file_name_status)
            {
                return error_not_found("failed to find file name in block_{}", block_meta.block_id);
            }
            const uint64_t file_offset = block_meta.file_offsets[i];
            const std::string file_name(file_name_status.value());
            const std::string output_file_name = display_dir_str + "/" + file_name;
            if (block_meta.file_orig_sizes[i] > 0)
            {
                if (max_decompressed_file_size_ > 0 &&
                    block_meta.file_orig_sizes[i] > max_decompressed_file_size_)
                {
                    return error_corruption("file '{}' exceeds the decompression budget of {} bytes",
                                            output_file_name, max_decompressed_file_size_);
                }
                decompress_buffer.EnsureCapacity(block_meta.file_orig_sizes[i]);
                auto decompress_size = compress::Decompress(
                    block_meta.file_compressed_types[i], tls_block_buf.Data() + file_offset, decompress_buffer.Data(),
                    block_meta.file_compressed_sizes[i], block_meta.file_orig_sizes[i]);
                if (decompress_size != block_meta.file_orig_sizes[i])
                {
                    return error_corruption("failed to decompress file: {}", output_file_name);
                }
                hash_value = XXH64(decompress_buffer.Data(), block_meta.file_orig_sizes[i], kHashSeed);
            }
            else
            {
                hash_value = kZeroXXHash;
            }
            if (hash_value != block_meta.file_hashes[i])
            {
                return error_corruption("the hash value of decompressed data is not equal to the original file: {}",
                                        output_file_name);
            }

            auto w_file_status = NewPosixWriteFileAt(dir_fd, file_name, output_file_name, overwrite_existing_files_);
            if (!w_file_status)
            {
                return std::unexpected(w_file_status.error());
            }
            auto& w_file = w_file_status.value();
            Status write_status = w_file->Write(block_meta.file_orig_sizes[i], decompress_buffer.Data());
            if (!write_status)
            {
                return write_status;
            }
        }
        return {};
    }

    Status BlockStore::BuildBlocksFromFileStats()
    {
        uint32_t task_id = 0;
        const uint64_t total_file_cnt = pack_file_handle_.TotalFileCnt();
        if (total_file_cnt == 0)
        {
            return error_run_time("there are no files to pack, something may be wrong");
        }
        data_block_metas_.reserve(total_file_cnt / kMaxFileCountPerBlock + 1);
        for (const auto& dir_to_file_id : pack_file_handle_.GetDirIdToChildFileIds())
        {
            const auto& file_ids = dir_to_file_id.second;
            const size_t file_count = file_ids.size();
            if (file_count == 0)
                continue;
            const auto& file_sizes = pack_file_handle_.GetFileSizeByDirId(dir_to_file_id.first);
            auto dir_path_status = pack_file_handle_.GetDirPathByDirId(dir_to_file_id.first);
            if (!dir_path_status)
                return error_io("not found the path in pack file");
            size_t pos = 0;
            while (pos < file_count)
            {
                data_block_metas_.emplace_back();
                DataBlockMeta& block_meta = data_block_metas_.back();
                block_meta.dir_id = dir_to_file_id.first;
                block_meta.block_id = task_id++;
                block_meta.dir_stats.dir_path = dir_path_status.value();
                block_meta.file_ids.reserve(kMaxFileCountPerBlock);
                block_meta.file_orig_sizes.reserve(kMaxFileCountPerBlock);
                uint64_t accumulated_bytes = 0;
                size_t end_pos = pos;
                for (; end_pos < file_count; ++end_pos)
                {
                    const uint64_t sz = file_sizes[end_pos];
                    if (!block_meta.file_ids.empty() && accumulated_bytes + sz > kMaxFileSizePerBlock)
                    {
                        break;
                    }
                    if (block_meta.file_ids.size() >= kMaxFileCountPerBlock)
                    {
                        break;
                    }
                    block_meta.dir_stats.max_file_size = std::max(block_meta.dir_stats.max_file_size, sz);
                    block_meta.file_ids.push_back(file_ids[end_pos]);
                    block_meta.file_orig_sizes.push_back(sz);
                    accumulated_bytes += sz;
                }
                block_meta.file_compressed_sizes.resize(block_meta.file_ids.size());
                block_meta.file_compressed_types.resize(block_meta.file_ids.size());
                block_meta.file_hashes.resize(block_meta.file_ids.size());
                block_meta.file_offsets.resize(block_meta.file_ids.size());
                block_meta.block_size = accumulated_bytes;
                block_meta.block_file_offset = 0;
                // Upper bound of the block region: compression never expands a block,
                // so the uncompressed size is the worst case.
                max_block_region_size_ += block_meta.block_size;
                pos = end_pos;
            }
        }
        return {};
    }

    Status BlockStore::SubmitAndAwaitTasks(TaskOperation op)
    {
        try
        {
            thread_pool pool(thread_cnt_);
            std::vector<std::future<Status>> futures;
            futures.reserve(data_block_metas_.size());
            switch (op)
            {
            case TaskOperation::Pack:
                // NOLINTNEXTLINE(modernize-loop-convert): avoid reference‑capture use‑after‑scope UB
                for (size_t i = 0; i < data_block_metas_.size(); ++i)
                {
                    futures.push_back(pool.submit([this, i] { return this->PackTask(data_block_metas_[i]); }));
                }
                break;
            case TaskOperation::Extract:
                {
                    // NOLINTNEXTLINE(modernize-loop-convert): avoid reference‑capture use‑after‑scope UB
                    for (size_t i = 0; i < data_block_metas_.size(); ++i)
                    {
                        futures.push_back(pool.submit([this, i] { return this->UnPackTask(data_block_metas_[i]); }));
                    }
                }
                break;
            default:
                return error_run_time("unknown task operation");
            }
            std::optional<ErrorStatus> first_err;
            for (size_t i = 0; i < futures.size(); ++i)
            {
                try
                {
                    auto result = futures[i].get();
                    if (!result && !first_err.has_value())
                    {
                        std::println(std::cerr, "Task {} failed: {}", i, result.error().message());
                        first_err = result.error();
                        CancelPipeline(result.error());
                        pool.stop();
                        break;
                    }
                }
                catch (const std::exception& e)
                {
                    std::println(std::cerr, "Task {} unexpected exception: {}", i, e.what());
                    if (!first_err)
                    {
                        auto err_st = error_run_time("Task {} unexpected exception: {}", i, e.what());
                        first_err = err_st.error();
                        CancelPipeline(err_st.error());
                        pool.stop();
                        break;
                    }
                }
                catch (...)
                {
                    std::println(std::cerr, "Task {} unknown exception", i);
                    if (!first_err)
                    {
                        auto err_st = error_run_time("Task {} unknown exception", i);
                        first_err = err_st.error();
                        CancelPipeline(err_st.error());
                        pool.stop();
                        break;
                    }
                }
            }
            pool.wait();
            if (first_err)
            {
                return std::unexpected(*first_err);
            }
            return {};
        }
        catch (...)
        {
            CancelPipeline(error_run_time("pack task submission failed").error());
            throw;
        }
    }

    namespace
    {
        /// A hidden, unique name in the destination directory. The final rename
        /// must stay on the same filesystem to be atomic.
        std::string MakeTempPackPath(const std::string& output_file, const uint64_t sequence)
        {
            const fs::path output_path(output_file);
            const std::string file_name = std::format(".{}.tmp.{}.{}", output_path.filename().string(),
                                                      static_cast<long>(::getpid()), sequence);
            if (output_path.has_parent_path())
            {
                return (output_path.parent_path() / file_name).string();
            }
            return file_name;
        }

        void RemoveTemporaryArchive(const std::string& path)
        {
            std::error_code ec;
            fs::remove(path, ec);
            if (ec)
            {
                std::println(std::cerr, "warning: failed to remove temporary archive '{}': {}", path, ec.message());
            }
        }

        /// Removes the temporary archive on scope exit unless released. Keeps the
        /// destination directory clean when an exception escapes (thread
        /// creation, allocations) after the temporary file was created.
        class TempArchiveGuard
        {
        public:
            explicit TempArchiveGuard(std::string path) : path_(std::move(path)) {}
            ~TempArchiveGuard()
            {
                if (!released_)
                {
                    RemoveTemporaryArchive(path_);
                }
            }
            TempArchiveGuard(const TempArchiveGuard&) = delete;
            TempArchiveGuard& operator=(const TempArchiveGuard&) = delete;
            void Release() noexcept { released_ = true; }

        private:
            std::string path_;
            bool released_ = false;
        };

        /// Best-effort fsync of the destination directory so the rename/link
        /// survives a crash on filesystems that need it. Failures are ignored:
        /// the archive itself is already synced and the name is visible.
        void SyncArchiveDirectory(const std::string& output_file)
        {
            const fs::path parent = fs::path(output_file).parent_path();
            const std::string dir = parent.empty() ? "." : parent.string();
            const int fd = ::open(dir.c_str(), O_RDONLY | O_CLOEXEC);
            if (fd < 0)
            {
                return;
            }
            (void)::fsync(fd);
            (void)::close(fd);
        }
    } // namespace

    Status BlockStore::CheckPackDestination(const std::string& output_file, const bool force)
    {
        if (force)
        {
            return {};
        }
        std::error_code exists_ec;
        const auto existing = fs::symlink_status(output_file, exists_ec);
        if (exists_ec && exists_ec != std::errc::no_such_file_or_directory)
        {
            return error_io("cannot inspect output archive '{}': {}", output_file, exists_ec.message());
        }
        // symlink_status also sees broken symlinks, which fs::exists reports as
        // missing; replacing one without --force would be surprising.
        if (!exists_ec && existing.type() != fs::file_type::not_found)
        {
            return error_io("output archive '{}' already exists; pass --force to overwrite it", output_file);
        }
        return {};
    }

    Status BlockStore::PackPipeline(const std::string& output_pack_file, bool force)
    {
        if (auto destination = CheckPackDestination(output_pack_file, force); !destination)
        {
            return destination;
        }

        block_region_size_ = 0;
        max_block_region_size_ = 0;
        file_data_compressed_size_ = 0;
        last_write_block_id_ = 0;
        data_block_metas_.clear();
        Status status = BuildBlocksFromFileStats();
        if (!status)
        {
            return status;
        }

        // Pack into a temporary file next to the destination and rename it into
        // place only once the archive is complete and synced, so a failure or a
        // crash never leaves a partial archive under the final name.
        static std::atomic<uint64_t> temp_sequence{0};
        std::string temp_pack_file;
        std::unique_ptr<WriteFile> write_file;
        ErrorStatus create_error{};
        for (int attempt = 0; attempt < 16 && !write_file; ++attempt)
        {
            const std::string candidate = MakeTempPackPath(output_pack_file, temp_sequence.fetch_add(1));
            auto write_file_status = NewPosixWriteFileExclusive(candidate);
            if (write_file_status)
            {
                temp_pack_file = candidate;
                write_file = std::move(write_file_status.value());
            }
            else
            {
                create_error = write_file_status.error();
            }
        }
        if (!write_file)
        {
            return error_io("fail to create a temporary archive next to '{}': {}", output_pack_file,
                            create_error.err_message);
        }
        TempArchiveGuard temp_guard(temp_pack_file);
        const auto cleanup_temp = [&temp_pack_file] { RemoveTemporaryArchive(temp_pack_file); };

        packed_file_ = temp_pack_file;
        const uint64_t pack_begin_time = CurrentTimeMillis();
        const uint64_t raw_meta_size = GetRawMetaSize();
        const CompressionType file_data_type = compression_config_.compression_type;
        const int compression_param = compression_config_.compression_param;

        // metadata follows the file-data compression strategy, except that it is only
        // compressed when it reaches the threshold.
        const bool compress_metadata =
            file_data_type != CompressionType::kNone && raw_meta_size >= kMetadataCompressionThreshold;
        const CompressionType metadata_type = compress_metadata ? file_data_type : CompressionType::kNone;
        const uint64_t max_metadata_size =
            compress_metadata ? compress::MaxCompressBufferSize(metadata_type, raw_meta_size) : raw_meta_size;

        legacy_layout_ = false;
        file_data_offset_ = PackFileHeader::kSerializedSize;
        metadata_original_size_ = raw_meta_size;
        metadata_compressed_size_ = raw_meta_size;
        metadata_compressed_type_ = static_cast<uint64_t>(CompressionType::kNone);
        metadata_checksum_ = 0;
        const uint64_t max_file_size =
            file_data_offset_ + max_block_region_size_ + max_metadata_size + sizeof(kMagicNumber);
        if (!write_file->Preallocate(static_cast<size_t>(max_file_size)))
        {
            return error_io("fail to preallocate compressed file {}: {}", output_pack_file, strerror(errno));
        }
        {
            available_block_buffers_.clear();
            pending_write_items_.clear();
            writer_error_.reset();
            pack_write_done_ = false;
            pack_cancelled_.store(false, std::memory_order_relaxed);
            for (size_t i = 0; i < kBlockBufferCount; ++i)
            {
                available_block_buffers_.push_back(std::make_unique<BlockBuffer>());
            }
        }
        std::thread writer(
            [this, output = write_file.get()]
            {
                try
                {
                    WriterLoop(output);
                }
                catch (const std::exception& e)
                {
                    CancelPipeline(error_run_time("writer thread failed: {}", e.what()).error());
                }
                catch (...)
                {
                    CancelPipeline(error_run_time("writer thread failed").error());
                }
            });

        // Will block here until all tasks (pack or unpack, not include the task that write data to disk) complete or
        // any task fails.
        try
        {
            status = SubmitAndAwaitTasks(TaskOperation::Pack);
        }
        catch (...)
        {
            {
                std::lock_guard lock(pack_queue_mutex_);
                pack_write_done_ = true;
            }
            write_ready_.notify_one();
            if (writer.joinable())
            {
                writer.join();
            }
            throw;
        }

        {
            std::lock_guard lock(pack_queue_mutex_);
            pack_write_done_ = true;
        }
        //  only one writer thread need to notify
        write_ready_.notify_one();
        writer.join();

        if (!status)
        {
            cleanup_temp();
            return status;
        }
        if (writer_error_)
        {
            cleanup_temp();
            return std::unexpected(*writer_error_);
        }

        for (auto& task : data_block_metas_)
        {
            uint64_t index = 0;
            auto beg_pos = static_cast<off_t>(file_data_offset_ + task.block_file_offset);
            for (const entry_id_t& file_id : task.file_ids)
            {
                pack_file_handle_.SetFileEntryMeta(file_id, task.block_id, beg_pos + task.file_offsets[index],
                                                   task.file_compressed_sizes[index]);
                index += 1;
            }
        }
        pack_file_handle_.SetCompressedAndPaddingBytes(file_data_compressed_size_, block_region_size_);

        // Serialize the metadata (without a header; the header is fixed-size at the front).
        std::string meta_buffer;
        meta_buffer.reserve(static_cast<size_t>(raw_meta_size));
        pack_file_handle_.SerializePackFileMeta(&meta_buffer);
        PutFixed64(&meta_buffer, data_block_metas_.size());
        for (const auto& meta : data_block_metas_)
        {
            meta.Serialize(&meta_buffer);
        }
        if (meta_buffer.size() != raw_meta_size)
        {
            cleanup_temp();
            return error_run_time("internal error: metadata size {} does not match the precomputed {}", meta_buffer.size(),
                                  raw_meta_size);
        }
        metadata_checksum_ = XXH64(meta_buffer.data(), meta_buffer.size(), kHashSeed);

        // The uncompressed bytes are written directly when metadata compression is
        // disabled or does not shrink. The compression destination is raw memory:
        // zero-filling a std::string of the worst-case size committed ~29 MiB of
        // metadata to RSS even though the compressed output was only ~7 MiB (#93).
        std::unique_ptr<char[]> compressed_meta;
        uint64_t compressed_size = 0;
        if (compress_metadata)
        {
            compressed_meta = std::make_unique_for_overwrite<char[]>(static_cast<size_t>(max_metadata_size));
            compressed_size =
                compress::Compress(metadata_type, meta_buffer.data(), compressed_meta.get(), raw_meta_size,
                                   compression_param);
        }
        const MetadataStoragePlan metadata_plan =
            PlanMetadataStorage(raw_meta_size, compressed_size, static_cast<uint64_t>(metadata_type));
        const char* stored_metadata = meta_buffer.data();
        if (metadata_plan.use_compressed)
        {
            stored_metadata = compressed_meta.get();
        }
        else
        {
            // Compression was not used or did not help; write the raw bytes.
            compressed_meta.reset();
        }
        const uint64_t stored_metadata_size = metadata_plan.stored_size;
        metadata_compressed_size_ = metadata_plan.header_size;
        metadata_compressed_type_ = metadata_plan.header_type;

        const uint64_t metadata_offset = file_data_offset_ + block_region_size_;
        const uint64_t pack_file_size = metadata_offset + metadata_compressed_size_ + sizeof(kMagicNumber);
        archive_size_ = pack_file_size;

        const auto file_stats = pack_file_handle_.GetFileStats();
        PackFileHeader header;
        header.magic_number = kMagicNumber;
        header.file_format_version = kFileFormatVersion;
        header.ctar_version = kToolVersion.Encode();
        header.compressed_param = static_cast<uint32_t>(compression_param);
        header.pack_begin_time = pack_begin_time;
        header.pack_end_time = CurrentTimeMillis();
        header.pack_file_size = pack_file_size;
        header.file_count = file_stats.file_count;
        header.directory_count = pack_file_handle_.GetDirectoryCount();
        header.block_count = data_block_metas_.size();
        header.file_data_offset = file_data_offset_;
        header.file_data_original_size = file_stats.file_data_original_size;
        header.file_data_compressed_size = file_data_compressed_size_;
        header.file_data_compressed_type = static_cast<uint64_t>(file_data_type);
        header.metadata_offset = metadata_offset;
        header.metadata_original_size = metadata_original_size_;
        header.metadata_compressed_size = metadata_compressed_size_;
        header.metadata_compressed_type = metadata_compressed_type_;
        header.metadata_checksum = metadata_checksum_;
        pack_file_header_ = header;

        std::string header_bytes;
        header.Serialize(&header_bytes);
        status = write_file->RandomWrite(0, header_bytes.size(), header_bytes.data());
        if (!status)
        {
            cleanup_temp();
            return status;
        }
        if (stored_metadata_size > 0)
        {
            status = write_file->RandomWrite(static_cast<off_t>(metadata_offset),
                                              static_cast<size_t>(stored_metadata_size), stored_metadata);
            if (!status)
            {
                cleanup_temp();
                return status;
            }
        }
        std::string magic_number;
        PutFixed32(&magic_number, kMagicNumber);
        status = write_file->RandomWrite(static_cast<off_t>(metadata_offset + metadata_compressed_size_),
                                         sizeof(kMagicNumber), magic_number.data());
        if (!status)
        {
            cleanup_temp();
            return status;
        }
        if (!write_file->TruncFile(static_cast<off_t>(pack_file_size)))
        {
            cleanup_temp();
            return error_io("fail to truncate compressed file {}: {}", output_pack_file, strerror(errno));
        }
        if (!write_file->Sync())
        {
            cleanup_temp();
            return error_io("durable sync failed for archive {}: {}", output_pack_file, strerror(errno));
        }
        write_file.reset();

        if (force)
        {
            std::error_code rename_ec;
            fs::rename(temp_pack_file, output_pack_file, rename_ec);
            if (rename_ec)
            {
                cleanup_temp();
                return error_io("fail to move the temporary archive into place '{}': {}", output_pack_file,
                                rename_ec.message());
            }
        }
        else
        {
            // link() is atomic: it fails with EEXIST if the destination appeared
            // after the early check, so a concurrent writer is never overwritten.
            // Never fall back to rename() here: it would replace that destination
            // without --force.
            if (::link(temp_pack_file.c_str(), output_pack_file.c_str()) != 0)
            {
                const int link_errno = errno;
                cleanup_temp();
                if (link_errno == EEXIST)
                {
                    return error_io("output archive '{}' already exists; pass --force to overwrite it",
                                    output_pack_file);
                }
                return error_io(
                    "cannot publish '{}' without --force: the filesystem refused an atomic no-replace move ({})",
                    output_pack_file, strerror(link_errno));
            }
            // The archive is already reachable under the final name; only the
            // temporary link remains to be dropped.
            RemoveTemporaryArchive(temp_pack_file);
        }
        SyncArchiveDirectory(output_pack_file);
        temp_guard.Release();
        packed_file_ = output_pack_file;
        return {};
    }

    namespace
    {
        /// True when the directory tree contains at least one entry that is not a
        /// directory (regular file, symlink, ...). A destination holding only empty
        /// directories counts as empty.
        ResultStatus<bool> DirectoryContainsFiles(const fs::path& root)
        {
            std::error_code ec;
            fs::recursive_directory_iterator it(root, ec);
            if (ec)
            {
                return error_io("failed to read '{}': {}", root.string(), ec.message());
            }
            const fs::recursive_directory_iterator end;
            while (it != end)
            {
                std::error_code status_ec;
                const fs::file_status status = it->symlink_status(status_ec);
                if (status_ec)
                {
                    return error_io("failed to stat '{}': {}", it->path().string(), status_ec.message());
                }
                if (!fs::is_directory(status))
                {
                    return true;
                }
                it.increment(ec);
                if (ec)
                {
                    return error_io("failed to enumerate '{}': {}", root.string(), ec.message());
                }
            }
            return false;
        }

        /// Remove every non-directory entry below @p owned_dir_fd without following
        /// symlinks. Real directories are descended into but not removed here:
        /// directories created by this run are removed separately, and directories that
        /// existed before the run must survive. Takes ownership of the descriptor.
        void RemoveFilesNoFollow(const int owned_dir_fd)
        {
            DIR* dir = ::fdopendir(owned_dir_fd);
            if (dir == nullptr)
            {
                ::close(owned_dir_fd);
                return;
            }
            const int dir_fd = ::dirfd(dir);
            while (const dirent* entry = ::readdir(dir))
            {
                if (std::strcmp(entry->d_name, ".") == 0 || std::strcmp(entry->d_name, "..") == 0)
                {
                    continue;
                }
                struct stat st{};
                if (::fstatat(dir_fd, entry->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0)
                {
                    continue;
                }
                if (S_ISDIR(st.st_mode))
                {
                    const int child = ::openat(dir_fd, entry->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
                    if (child >= 0)
                    {
                        // If the entry was swapped to a symlink after fstatat(), the
                        // open fails and we leave it alone rather than follow it.
                        RemoveFilesNoFollow(child);
                    }
                }
                else
                {
                    ::unlinkat(dir_fd, entry->d_name, 0);
                }
            }
            ::closedir(dir);
        }

        /// Remove every entry below @p owned_dir_fd, including real subdirectories,
        /// without following symlinks. The directory itself is not removed. Takes
        /// ownership of the descriptor.
        void RemoveTreeNoFollow(const int owned_dir_fd)
        {
            DIR* dir = ::fdopendir(owned_dir_fd);
            if (dir == nullptr)
            {
                ::close(owned_dir_fd);
                return;
            }
            const int dir_fd = ::dirfd(dir);
            while (const dirent* entry = ::readdir(dir))
            {
                if (std::strcmp(entry->d_name, ".") == 0 || std::strcmp(entry->d_name, "..") == 0)
                {
                    continue;
                }
                struct stat st{};
                if (::fstatat(dir_fd, entry->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0)
                {
                    continue;
                }
                if (S_ISDIR(st.st_mode))
                {
                    const int child = ::openat(dir_fd, entry->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
                    if (child >= 0)
                    {
                        struct stat child_st{};
                        if (::fstat(child, &child_st) == 0)
                        {
                            RemoveTreeNoFollow(child);
                            // Only remove the directory if the name still refers to
                            // the inode that was emptied; a concurrent replacement is
                            // left alone.
                            struct stat current{};
                            if (::fstatat(dir_fd, entry->d_name, &current, AT_SYMLINK_NOFOLLOW) == 0 &&
                                S_ISDIR(current.st_mode) && current.st_dev == child_st.st_dev &&
                                current.st_ino == child_st.st_ino)
                            {
                                ::unlinkat(dir_fd, entry->d_name, AT_REMOVEDIR);
                            }
                        }
                        else
                        {
                            ::close(child);
                        }
                    }
                }
                else
                {
                    ::unlinkat(dir_fd, entry->d_name, 0);
                }
            }
            ::closedir(dir);
        }

        /// Unlink the root created by this run, but only when the entry at @p name in
        /// @p parent_fd still refers to the inode pinned by @p root_fd. A concurrent
        /// rename or replacement therefore cannot redirect the rollback.
        void RemoveRootNoFollow(const int root_fd, const int parent_fd, const std::string& name)
        {
            if (parent_fd < 0 || name.empty())
            {
                return;
            }
            struct stat open_st{};
            struct stat path_st{};
            if (::fstat(root_fd, &open_st) == 0 &&
                ::fstatat(parent_fd, name.c_str(), &path_st, AT_SYMLINK_NOFOLLOW) == 0 &&
                S_ISDIR(path_st.st_mode) && path_st.st_dev == open_st.st_dev && path_st.st_ino == open_st.st_ino)
            {
                ::unlinkat(parent_fd, name.c_str(), AT_REMOVEDIR);
            }
        }

        /// Remove the directories created by this run (deepest first), opening their
        /// parents without following symlinks. Best effort: an unsafe path is skipped
        /// instead of risking a delete outside the output root.
        void RemoveCreatedDirsNoFollow(const int root_fd, const fs::path& root,
                                       const std::vector<fs::path>& created_dirs)
        {
            for (auto it = created_dirs.rbegin(); it != created_dirs.rend(); ++it)
            {
                auto components = SplitArchivePath(it->lexically_relative(root));
                if (!components || components.value().empty())
                {
                    continue;
                }
                const std::string leaf = components.value().back();
                components.value().pop_back();
                auto parent = OpenDirectoryNoFollow(root_fd, components.value(), false, nullptr, root);
                if (!parent)
                {
                    continue;
                }
                ::unlinkat(parent.value().Get(), leaf.c_str(), AT_REMOVEDIR);
            }
        }

        /// Undo the files and directories created by a failed extraction. Only valid
        /// when the destination had no files before the run.
        void CleanupExtraction(const int unpack_root_fd, const int root_parent_fd, const std::string& root_name,
                               const fs::path& root, const std::vector<fs::path>& created_dirs, bool remove_root)
        {
            if (remove_root)
            {
                // The root was created by this run. Remove its contents through the
                // pinned descriptor, then unlink the same inode through the pinned
                // parent; a renamed or replaced root path cannot redirect the rollback.
                const int tree_fd = ::fcntl(unpack_root_fd, F_DUPFD_CLOEXEC, 0);
                if (tree_fd >= 0)
                {
                    RemoveTreeNoFollow(tree_fd);
                }
                RemoveRootNoFollow(unpack_root_fd, root_parent_fd, root_name);
                return;
            }
            // Every file inside belongs to this attempt; remove them, then the
            // directories this run created (deepest first). Directories that existed
            // before the run stay where they are. Both passes are relative to
            // descriptors and never follow a symlink.
            const int files_fd = ::fcntl(unpack_root_fd, F_DUPFD_CLOEXEC, 0);
            if (files_fd < 0)
            {
                return;
            }
            RemoveFilesNoFollow(files_fd);
            RemoveCreatedDirsNoFollow(unpack_root_fd, root, created_dirs);
        }
    } // namespace

    Status BlockStore::CreateUnpackDir()
    {
        const fs::path out_root(target_path_);
        if (unpack_root_fd_ < 0)
        {
            return error_run_time("unpack output directory is not open");
        }
        // Validate every path once, then create them in lexicographic order so a
        // parent is opened once and its descriptor is reused for every child.
        std::vector<std::vector<std::string>> dir_paths;
        const auto& dir_records = pack_file_handle_.GetDirEntryRecords();
        dir_paths.reserve(dir_records.size());
        for (const auto& dir_map : dir_records)
        {
            auto dir_name_opt = pack_file_handle_.GetDirPathByDirId(dir_map.first);
            if (!dir_name_opt)
            {
                return error_io("cannot find dir name of id {}", dir_map.first);
            }
            auto components = SplitArchivePath(fs::path(dir_name_opt.value()));
            if (!components)
            {
                return std::unexpected(components.error());
            }
            dir_paths.push_back(std::move(components.value()));
        }
        std::sort(dir_paths.begin(), dir_paths.end());

        std::vector<UniqueFd> open_fds;
        std::vector<std::string> opened_components;
        std::vector<fs::path> opened_display;
        std::map<InodeIdentity, std::string> directory_identities;
        for (const auto& path : dir_paths)
        {
            size_t common = 0;
            while (common < opened_components.size() && common < path.size() &&
                   opened_components[common] == path[common])
            {
                ++common;
            }
            open_fds.resize(common);
            opened_components.resize(common);
            opened_display.resize(common);
            for (size_t i = common; i < path.size(); ++i)
            {
                const int parent_fd = open_fds.empty() ? unpack_root_fd_ : open_fds.back().Get();
                const fs::path display = (i == 0 ? out_root : opened_display.back()) / path[i];
                auto next = OpenDirectoryComponent(parent_fd, path[i], true, display,
                                                   track_created_dirs_ ? &created_dirs_ : nullptr);
                if (!next)
                {
                    return std::unexpected(next.error());
                }
                open_fds.push_back(std::move(next.value()));
                opened_components.push_back(path[i]);
                opened_display.push_back(display);
            }
            // Two archive directory paths that resolve to the same directory object
            // (case-insensitive or normalization-insensitive filesystem) would merge
            // their contents; detect the alias before any file is extracted.
            const int final_dir_fd = open_fds.empty() ? unpack_root_fd_ : open_fds.back().Get();
            const fs::path& display_path = opened_display.empty() ? out_root : opened_display.back();
            struct stat directory_stat{};
            if (::fstat(final_dir_fd, &directory_stat) != 0)
            {
                return error_io("failed to stat output directory '{}': {}", display_path.string(), strerror(errno));
            }
            if (auto status = RecordInodeIdentity(directory_identities,
                                                  {static_cast<uint64_t>(directory_stat.st_dev),
                                                   static_cast<uint64_t>(directory_stat.st_ino)},
                                                  display_path.string());
                !status)
            {
                return status;
            }
        }
        return {};
    }

    namespace
    {
        struct PreflightCreatedFile
        {
            fs::path relative_path;
            FileIdentity identity;
        };

        /// Remove files created by a failed identity preflight, but only while the
        /// path still refers to the same regular-file inode. Best effort.
        void RemovePreflightCreatedFiles(const int unpack_root_fd, const fs::path& out_root,
                                         const std::vector<PreflightCreatedFile>& created_files)
        {
            for (const PreflightCreatedFile& created_file : created_files)
            {
                try
                {
                    auto components = SplitArchivePath(created_file.relative_path);
                    if (!components || components.value().empty())
                    {
                        continue;
                    }
                    const std::string file_name = components.value().back();
                    components.value().pop_back();
                    auto parent =
                        OpenDirectoryNoFollow(unpack_root_fd, components.value(), false, nullptr, out_root);
                    if (!parent)
                    {
                        continue;
                    }
                    struct stat current_stat{};
                    if (::fstatat(parent.value().Get(), file_name.c_str(), &current_stat, AT_SYMLINK_NOFOLLOW) != 0)
                    {
                        continue;
                    }
                    if (!S_ISREG(current_stat.st_mode) ||
                        static_cast<uint64_t>(current_stat.st_dev) != created_file.identity.device ||
                        static_cast<uint64_t>(current_stat.st_ino) != created_file.identity.inode)
                    {
                        continue;
                    }
                    ::unlinkat(parent.value().Get(), file_name.c_str(), 0);
                }
                catch (...)
                {
                    // Cleanup must not hide the original preflight error.
                }
            }
        }

        /// Clean up preflight-created files on failure or exception; Release() on success.
        class CreatedFilesCleanupGuard
        {
        public:
            CreatedFilesCleanupGuard(const int unpack_root_fd, const fs::path& out_root,
                                     const std::vector<PreflightCreatedFile>& created_files) noexcept :
                unpack_root_fd_(unpack_root_fd), out_root_(out_root), created_files_(created_files)
            {
            }

            CreatedFilesCleanupGuard(const CreatedFilesCleanupGuard&) = delete;
            CreatedFilesCleanupGuard& operator=(const CreatedFilesCleanupGuard&) = delete;

            ~CreatedFilesCleanupGuard() noexcept
            {
                if (armed_)
                {
                    RemovePreflightCreatedFiles(unpack_root_fd_, out_root_, created_files_);
                }
            }

            void Release() noexcept { armed_ = false; }

        private:
            int unpack_root_fd_;
            const fs::path& out_root_;
            const std::vector<PreflightCreatedFile>& created_files_;
            bool armed_ = true;
        };
    } // namespace

    Status BlockStore::CheckOutputFileIdentityCollisions()
    {
        const fs::path out_root(target_path_);
        if (unpack_root_fd_ < 0)
        {
            return error_run_time("unpack output directory is not open");
        }
        std::map<InodeIdentity, std::string> file_identities;
        std::vector<PreflightCreatedFile> created_files;
        CreatedFilesCleanupGuard created_files_guard(unpack_root_fd_, out_root, created_files);
        const auto run_preflight = [&]() -> Status
        {
            for (const DataBlockMeta& block_meta : data_block_metas_)
            {
                const fs::path archive_dir(std::string(block_meta.dir_stats.dir_path));
                auto archive_components = SplitArchivePath(archive_dir);
                if (!archive_components)
                {
                    return std::unexpected(archive_components.error());
                }
                fs::path display_dir = out_root;
                fs::path relative_dir;
                for (const std::string& component : archive_components.value())
                {
                    display_dir /= component;
                    relative_dir /= component;
                }
                const std::string display_dir_str = display_dir.string();
                auto dir_fd_status =
                    OpenDirectoryNoFollow(unpack_root_fd_, archive_components.value(), false, nullptr, out_root);
                if (!dir_fd_status)
                {
                    return std::unexpected(dir_fd_status.error());
                }
                const int dir_fd = dir_fd_status.value().Get();
                for (const entry_id_t file_id : block_meta.file_ids)
                {
                    auto file_name_status = pack_file_handle_.GetFileNameByFileId(file_id);
                    if (!file_name_status)
                    {
                        return error_not_found("failed to find file name in block_{}", block_meta.block_id);
                    }
                    const std::string file_name(file_name_status.value());
                    const std::string display_path = display_dir_str + "/" + file_name;
                    FileIdentity file_identity;
                    bool created_new = false;
                    auto w_file_status =
                        NewPosixWriteFileAt(dir_fd, file_name, display_path, true, &file_identity, &created_new);
                    if (!w_file_status)
                    {
                        return std::unexpected(w_file_status.error());
                    }
                    // Close without truncating; the write phase truncates only after
                    // every archive file identity has been checked.
                    w_file_status.value().reset();
                    if (created_new)
                    {
                        created_files.push_back({relative_dir / file_name, file_identity});
                    }
                    if (auto status = RecordInodeIdentity(
                            file_identities, {file_identity.device, file_identity.inode}, display_path);
                        !status)
                    {
                        return status;
                    }
                }
            }
            return {};
        };

        Status preflight_status = run_preflight();
        if (preflight_status)
        {
            created_files_guard.Release();
        }
        return preflight_status;
    }

    Status BlockStore::ReadPackHeaderOnly(const std::string& pack_file_path)
    {
        packed_file_ = pack_file_path;
        auto read_file_status = NewPosixReadFile(pack_file_path);
        if (!read_file_status)
        {
            return error_io("fail to open file {}: {}", pack_file_path, strerror(errno));
        }
        auto& read_file = read_file_status.value();
        const auto file_size_status = read_file->GetFileSize();
        if (!file_size_status)
        {
            return error_io("fail to get the size of {}: {}", pack_file_path, file_size_status.error().message());
        }
        const uint64_t file_size = file_size_status.value();
        archive_size_ = file_size;
        if (file_size < LegacyPackFileHeader::kSerializedSize)
        {
            return error_corruption("'{}' is too small to be a ctar archive", pack_file_path);
        }

        std::string prefix(LegacyPackFileHeader::kSerializedSize, '\0');
        auto read_status = read_file->Read(prefix.size(), prefix.data());
        if (!read_status || read_status.value() != prefix.size())
        {
            return error_io("fail to read data from {}", pack_file_path);
        }
        const uint32_t magic = DecodeFixed32(prefix.data());
        if (magic != kMagicNumber)
        {
            return error_corruption("Invalid magic number");
        }
        const Version version = Version::Decode(DecodeFixed32(prefix.data() + sizeof(uint32_t)));
        if (version.major > kFileFormatVersion.major ||
            (version.major == kFileFormatVersion.major && version.minor > kFileFormatVersion.minor))
        {
            return error_corruption("archive format {} is newer than the supported {}",
                                    version.to_string(), kFileFormatVersion.to_string());
        }

        if (version.major == kFileFormatVersion.major && version.minor == kFileFormatVersion.minor)
        {
            // 1.1.0: fixed 4096-byte header, metadata at the end.
            if (file_size < PackFileHeader::kSerializedSize)
            {
                return error_corruption("'{}' is too small for a 1.1.0 archive", pack_file_path);
            }
            std::string header_bytes(PackFileHeader::kSerializedSize, '\0');
            read_status = read_file->RandomRead(0, header_bytes.size(), header_bytes.data());
            if (!read_status || read_status.value() != header_bytes.size())
            {
                return error_io("fail to read header from {}", pack_file_path);
            }
            PackFileHeader header;
            Status s = header.Deserialize(header_bytes.data(), header_bytes.data() + header_bytes.size());
            if (!s)
            {
                return s;
            }
            for (size_t i = PackFileHeader::kUsedSize; i < header_bytes.size(); ++i)
            {
                if (header_bytes[i] != 0)
                {
                    return error_corruption("corrupt archive '{}': header reserved bytes are not zero",
                                            pack_file_path);
                }
            }
            if (header.file_data_offset != PackFileHeader::kSerializedSize)
            {
                return error_corruption("corrupt archive '{}': file data offset {} is not {}", pack_file_path,
                                        header.file_data_offset, PackFileHeader::kSerializedSize);
            }
            if (header.metadata_offset != header.file_data_offset + header.file_data_compressed_size)
            {
                return error_corruption("corrupt archive '{}': metadata offset does not follow the file data",
                                        pack_file_path);
            }
            if (header.pack_file_size != file_size)
            {
                return error_corruption("corrupt archive '{}': header size {} does not match the file size {}",
                                        pack_file_path, header.pack_file_size, file_size);
            }
            if (header.file_data_compressed_size > file_size || header.metadata_offset > file_size ||
                file_size - header.metadata_offset < sizeof(kMagicNumber) ||
                header.metadata_compressed_size > file_size - header.metadata_offset - sizeof(kMagicNumber))
            {
                return error_corruption("corrupt archive '{}': metadata size {} exceeds the file size {}",
                                        pack_file_path, header.metadata_compressed_size, file_size);
            }
            if (header.metadata_original_size == 0 || header.metadata_compressed_size == 0)
            {
                return error_corruption("corrupt archive '{}': impossible metadata sizes", pack_file_path);
            }
            // The metadata size is untrusted: compression can amplify a small region by
            // up to 255x, and parsing allocates the full size plus the block metadata
            // vector. Refuse it before allocating anything.
            if (max_metadata_size_ > 0 && header.metadata_original_size > max_metadata_size_)
            {
                return error_corruption(
                    "archive '{}': metadata size {} exceeds the configured limit {} "
                    "(use --max-metadata-size to raise it)",
                    pack_file_path, header.metadata_original_size, max_metadata_size_);
            }
            const bool compressed_metadata =
                header.metadata_compressed_type != static_cast<uint64_t>(CompressionType::kNone);
            if (compressed_metadata)
            {
                // The stored buffer is allocated before decompression too, so it needs
                // the same budget and the same LZ4 int bound as the output.
                if (max_metadata_size_ > 0 && header.metadata_compressed_size > max_metadata_size_)
                {
                    return error_corruption(
                        "archive '{}': stored metadata size {} exceeds the configured limit {} "
                        "(use --max-metadata-size to raise it)",
                        pack_file_path, header.metadata_compressed_size, max_metadata_size_);
                }
                if (header.metadata_original_size > static_cast<uint64_t>(std::numeric_limits<int>::max()))
                {
                    return error_corruption(
                        "corrupt archive '{}': uncompressed metadata size {} exceeds the LZ4 limit", pack_file_path,
                        header.metadata_original_size);
                }
                if (header.metadata_compressed_size > static_cast<uint64_t>(std::numeric_limits<int>::max()))
                {
                    return error_corruption(
                        "corrupt archive '{}': compressed metadata size {} exceeds the LZ4 limit", pack_file_path,
                        header.metadata_compressed_size);
                }
                // Pack stores compressed metadata only when it is strictly smaller;
                // equal or larger sizes are the raw/kNone fallback.
                if (header.metadata_compressed_size >= header.metadata_original_size)
                {
                    return error_corruption(
                        "corrupt archive '{}': compressed metadata is not smaller than its original size",
                        pack_file_path);
                }
                if (header.metadata_original_size / header.metadata_compressed_size > 255)
                {
                    return error_corruption("corrupt archive '{}': impossible metadata compression ratio",
                                            pack_file_path);
                }
            }
            if (!IsValidCompressionType(header.file_data_compressed_type) ||
                !IsValidCompressionType(header.metadata_compressed_type))
            {
                return error_corruption("corrupt archive '{}': invalid compression type", pack_file_path);
            }
            if (header.metadata_compressed_type == static_cast<uint64_t>(CompressionType::kNone) &&
                header.metadata_compressed_size != header.metadata_original_size)
            {
                return error_corruption("corrupt archive '{}': uncompressed metadata size mismatch", pack_file_path);
            }
            const uint64_t expected_metadata_size = file_size - header.metadata_offset - sizeof(kMagicNumber);
            if (header.metadata_compressed_size != expected_metadata_size)
            {
                return error_corruption(
                    "corrupt archive '{}': metadata does not end at the trailing magic (gap {} bytes)", pack_file_path,
                    expected_metadata_size - header.metadata_compressed_size);
            }
            if (auto magic_status = ValidateTrailingMagic(*read_file, file_size, pack_file_path); !magic_status)
            {
                return magic_status;
            }
            legacy_layout_ = false;
            pack_file_header_ = header;
            file_data_offset_ = header.file_data_offset;
            block_region_size_ = header.file_data_compressed_size;
            metadata_original_size_ = header.metadata_original_size;
            metadata_compressed_size_ = header.metadata_compressed_size;
            metadata_compressed_type_ = header.metadata_compressed_type;
            metadata_checksum_ = header.metadata_checksum;
            return {};
        }

        // 1.0.0 and older: 16-byte header, metadata follows it.
        const char* ptr = prefix.data();
        LegacyPackFileHeader header;
        Status s = header.Deserialize(ptr, prefix.data() + prefix.size());
        if (!s)
        {
            return s;
        }
        if (header.file_meta_size > file_size - LegacyPackFileHeader::kSerializedSize)
        {
            return error_corruption("corrupt archive '{}': metadata size {} exceeds the file size {}", pack_file_path,
                                    header.file_meta_size, file_size);
        }
        if (max_metadata_size_ > 0 && header.file_meta_size > max_metadata_size_)
        {
            return error_corruption(
                "archive '{}': legacy metadata size {} exceeds the configured limit {}", pack_file_path,
                header.file_meta_size, max_metadata_size_);
        }
        if (auto magic_status = ValidateTrailingMagic(*read_file, file_size, pack_file_path); !magic_status)
        {
            return magic_status;
        }
        legacy_layout_ = true;
        pack_file_header_ = PackFileHeader{};
        legacy_file_meta_size_ = header.file_meta_size;
        meta_region_size_ = LegacyPackFileHeader::kSerializedSize + header.file_meta_size;
        file_data_offset_ = meta_region_size_;
        metadata_original_size_ = header.file_meta_size;
        metadata_compressed_size_ = header.file_meta_size;
        metadata_compressed_type_ = static_cast<uint64_t>(CompressionType::kNone);
        metadata_checksum_ = 0;
        block_region_size_ = file_size - meta_region_size_;
        return {};
    }

    Status BlockStore::RestoreBlocksFromPack(const std::string& pack_file_path,
                                             const uint64_t max_decompressed_file_size)
    {
        Status s = ReadPackHeaderOnly(pack_file_path);
        if (!s)
        {
            return s;
        }
        auto read_file_status = NewPosixReadFile(pack_file_path);
        if (!read_file_status)
        {
            return error_io("fail to open file {}: {}", pack_file_path, strerror(errno));
        }
        auto& read_file = read_file_status.value();

        std::unique_ptr<char[]> metadata_storage;
        uint64_t metadata_size = 0;
        if (legacy_layout_)
        {
            metadata_storage = std::make_unique_for_overwrite<char[]>(static_cast<size_t>(legacy_file_meta_size_));
            auto read_status =
                read_file->RandomRead(static_cast<off_t>(LegacyPackFileHeader::kSerializedSize),
                                      legacy_file_meta_size_, metadata_storage.get());
            if (!read_status || read_status.value() != static_cast<size_t>(legacy_file_meta_size_))
            {
                return error_io("fail to read metadata from {}", pack_file_path);
            }
            metadata_size = legacy_file_meta_size_;
        }
        else
        {
            // Both buffers are uninitialized: zero-filling the metadata would commit
            // its full declared size to RSS before decompression has a chance to fail.
            auto stored = std::make_unique_for_overwrite<char[]>(static_cast<size_t>(metadata_compressed_size_));
            auto read_status = read_file->RandomRead(static_cast<off_t>(pack_file_header_.metadata_offset),
                                                     metadata_compressed_size_, stored.get());
            if (!read_status || read_status.value() != static_cast<size_t>(metadata_compressed_size_))
            {
                return error_io("fail to read metadata from {}", pack_file_path);
            }
            const auto metadata_type = static_cast<CompressionType>(metadata_compressed_type_);
            if (metadata_type == CompressionType::kNone)
            {
                metadata_storage = std::move(stored);
                metadata_size = metadata_compressed_size_;
            }
            else
            {
                metadata_storage = std::make_unique_for_overwrite<char[]>(static_cast<size_t>(metadata_original_size_));
                const uint64_t decompressed_size =
                    compress::Decompress(metadata_type, stored.get(), metadata_storage.get(),
                                         metadata_compressed_size_, metadata_original_size_);
                if (decompressed_size != metadata_original_size_)
                {
                    return error_corruption("corrupt archive '{}': failed to decompress metadata", pack_file_path);
                }
                metadata_size = metadata_original_size_;
            }
            const uint64_t checksum = XXH64(metadata_storage.get(), metadata_size, kHashSeed);
            if (checksum != metadata_checksum_)
            {
                return error_corruption("corrupt archive '{}': metadata checksum mismatch", pack_file_path);
            }
        }

        const char* meta_ptr = metadata_storage.get();
        const char* const meta_end = meta_ptr + static_cast<size_t>(metadata_size);
        s = pack_file_handle_.DeserializePackFileMeta(meta_ptr, meta_end);
        if (!s)
        {
            return s;
        }
        if (auto graph_status = pack_file_handle_.ValidateDirectoryGraph(); !graph_status)
        {
            return error_corruption("corrupt archive '{}': {}", pack_file_path, graph_status.error().message());
        }
        if (static_cast<size_t>(meta_end - meta_ptr) < sizeof(uint64_t))
        {
            return error_corruption("corrupt archive '{}': missing data block count", pack_file_path);
        }
        const auto data_block_count = DecodeFixed64(meta_ptr);
        meta_ptr += sizeof(uint64_t);
        // A block must contain at least one file (ValidateDataBlockMeta rejects empty
        // blocks), and the smallest one serializes to 137 bytes: six fixed u64, six
        // vector counts, one id/size/offset/hash each, and one compression type byte.
        constexpr uint64_t kMinDataBlockMetaSize = 17 * sizeof(uint64_t) + sizeof(uint8_t);
        if (data_block_count > static_cast<uint64_t>(meta_end - meta_ptr) / kMinDataBlockMetaSize)
        {
            return error_corruption("corrupt archive '{}': data block count {} is impossible", pack_file_path,
                                    data_block_count);
        }
        // The metadata index is deserialized before the block list, so a corrupt block
        // can name the offending archive path instead of an internal id.
        const auto entry_path = [this](entry_id_t dir_id, entry_id_t file_id) -> std::string
        {
            const auto file_name = pack_file_handle_.GetFileNameByFileId(file_id);
            if (!file_name)
            {
                return {};
            }
            const auto dir_path = pack_file_handle_.GetDirPathByDirId(dir_id);
            if (!dir_path || dir_path.value().empty())
            {
                return std::string(file_name.value());
            }
            return std::format("{}/{}", dir_path.value(), file_name.value());
        };

        data_block_metas_.clear();
        // Grow with the blocks that actually parse instead of trusting the declared
        // count up front; a crafted count must not allocate the whole vector before
        // the metadata has been read.
        data_block_metas_.reserve(static_cast<size_t>(std::min<uint64_t>(data_block_count, 1024)));
        // Cross-block and cross-index checks. Together with the per-block range checks
        // this prevents a hostile archive from reusing the same compressed bytes, or the
        // same output path, through several block entries.
        std::vector<std::pair<uint64_t, uint64_t>> block_ranges;
        block_ranges.reserve(data_block_metas_.capacity());
        std::unordered_set<uint64_t> block_ids;
        const auto& file_records = pack_file_handle_.GetFileEntryRecords();
        std::vector<std::pair<entry_id_t, std::string_view>> file_names;
        file_names.reserve(file_records.size());
        for (uint64_t i = 0; i < data_block_count; ++i)
        {
            data_block_metas_.emplace_back();
            auto& block_meta = data_block_metas_.back();
            s = block_meta.Deserialize(meta_ptr, meta_end);
            if (!s)
            {
                return s;
            }
            if (block_meta.block_size > block_region_size_ ||
                block_meta.block_file_offset > block_region_size_ - block_meta.block_size)
            {
                return error_corruption("corrupt archive '{}': data block {} lies outside the block region",
                                        pack_file_path, block_meta.block_id);
            }
            if (auto valid = ValidateDataBlockMeta(block_meta, entry_path, max_decompressed_file_size); !valid)
            {
                return error_corruption("corrupt archive '{}': {}", pack_file_path, valid.error().message());
            }
            if (!block_ids.insert(block_meta.block_id).second)
            {
                return error_corruption("corrupt archive '{}': duplicate data block id {}", pack_file_path,
                                        block_meta.block_id);
            }
            block_ranges.emplace_back(block_meta.block_file_offset,
                                      block_meta.block_file_offset + block_meta.block_size);
            if (auto dir_path = pack_file_handle_.GetDirPathByDirId(block_meta.dir_id))
            {
                block_meta.dir_stats.dir_path = dir_path.value();
            }
            else
            {
                return error_io("fail to find the dir name of {}", block_meta.dir_id);
            }
        }
        std::ranges::sort(block_ranges);
        for (size_t i = 1; i < block_ranges.size(); ++i)
        {
            if (block_ranges[i].first < block_ranges[i - 1].second)
            {
                return error_corruption("corrupt archive '{}': data blocks overlap in the block region",
                                        pack_file_path);
            }
        }
        // The entry index is what ls/dump display and what UnPackTask resolves the name
        // from; it has to describe exactly the same file as every block entry.
        uint64_t referenced_files = 0;
        for (const auto& block_meta : data_block_metas_)
        {
            for (size_t f = 0; f < block_meta.file_ids.size(); ++f)
            {
                const entry_id_t file_id = block_meta.file_ids[f];
                const auto record = file_records.find(file_id);
                if (record == file_records.end())
                {
                    return error_corruption("corrupt archive '{}': data block {} references unknown file id {}",
                                            pack_file_path, block_meta.block_id, file_id);
                }
                const EntryMeta& entry = record->second.entry_meta;
                const uint64_t absolute_offset =
                    file_data_offset_ + block_meta.block_file_offset + block_meta.file_offsets[f];
                if (entry.block_id != block_meta.block_id || entry.file_orig_size != block_meta.file_orig_sizes[f] ||
                    entry.file_compressed_size != block_meta.file_compressed_sizes[f] ||
                    entry.file_offset != absolute_offset)
                {
                    return error_corruption(
                        "corrupt archive '{}': file '{}' in data block {} disagrees with the entry index",
                        pack_file_path, entry_path(block_meta.dir_id, file_id), block_meta.block_id);
                }
                const auto file_name = pack_file_handle_.GetFileNameByFileId(file_id);
                if (!file_name)
                {
                    return error_corruption("corrupt archive '{}': file id {} has no entry name", pack_file_path,
                                            file_id);
                }
                file_names.emplace_back(block_meta.dir_id, file_name.value());
                ++referenced_files;
            }
        }
        if (referenced_files != static_cast<uint64_t>(file_records.size()))
        {
            return error_corruption("corrupt archive '{}': entry index has {} files but blocks reference {}",
                                    pack_file_path, file_records.size(), referenced_files);
        }
        // The output path is the stored directory path plus the file name. A crafted
        // archive must not be able to make two entries resolve to the same path.
        std::vector<fs::path> dir_paths;
        dir_paths.reserve(pack_file_handle_.GetDirectoryCount());
        for (const auto& dir_entry : pack_file_handle_.GetDirEntryRecords())
        {
            const auto dir_path = pack_file_handle_.GetDirPathByDirId(dir_entry.first);
            if (!dir_path)
            {
                return error_corruption("corrupt archive '{}': directory {} has no entry name", pack_file_path,
                                        dir_entry.first);
            }
            dir_paths.push_back(fs::path(std::string(dir_path.value())).relative_path().lexically_normal());
        }
        std::ranges::sort(dir_paths);
        for (size_t i = 1; i < dir_paths.size(); ++i)
        {
            if (dir_paths[i] == dir_paths[i - 1])
            {
                return error_corruption("corrupt archive '{}': duplicate directory path '{}'", pack_file_path,
                                        dir_paths[i].string());
            }
        }
        std::ranges::sort(file_names);
        for (size_t i = 1; i < file_names.size(); ++i)
        {
            if (file_names[i].first == file_names[i - 1].first && file_names[i].second == file_names[i - 1].second)
            {
                return error_corruption("corrupt archive '{}': directory {} contains duplicate file name '{}'",
                                        pack_file_path, file_names[i].first, file_names[i].second);
            }
        }
        if (!legacy_layout_)
        {
            const auto stats = pack_file_handle_.GetFileStats();
            if (stats.file_count != pack_file_header_.file_count ||
                stats.file_data_original_size != pack_file_header_.file_data_original_size ||
                stats.file_data_compressed_size != pack_file_header_.file_data_compressed_size ||
                stats.block_padding_size != 0 ||
                data_block_metas_.size() != pack_file_header_.block_count ||
                pack_file_handle_.GetDirectoryCount() != pack_file_header_.directory_count)
            {
                return error_corruption("corrupt archive '{}': header summary does not match the metadata",
                                        pack_file_path);
            }
        }
        return {};
    }

    Status BlockStore::UnPackPipeline(const std::string& input_file, const std::string& output_dir, bool force)
    {
        Status status = RestoreBlocksFromPack(input_file, max_decompressed_file_size_);
        if (!status)
        {
            return status;
        }

        const fs::path out_root(output_dir);
        std::error_code ec;
        const bool target_missing = !fs::exists(out_root, ec);
        bool target_had_files = false;
        if (!target_missing)
        {
            if (!fs::is_directory(out_root, ec))
            {
                return error_io("output path '{}' is not a directory", output_dir);
            }
            auto has_files = DirectoryContainsFiles(out_root);
            if (!has_files)
            {
                return std::unexpected(has_files.error());
            }
            target_had_files = has_files.value();
            if (target_had_files && !force)
            {
                return error_io("output directory '{}' is not empty; pass --force to overwrite it", output_dir);
            }
        }

        // The root itself is user-supplied; everything below it comes from the
        // archive. When it does not exist, create it with mkdirat() through a pinned
        // parent and open that exact inode with O_NOFOLLOW, so the rollback never has
        // to reopen the root path. An existing root may itself be reached through a
        // symlink (for example /tmp on macOS).
        UniqueFd root_fd;
        UniqueFd root_parent_fd;
        std::string root_name;
        if (target_missing)
        {
            auto parts = SplitRootPath(out_root);
            if (!parts)
            {
                return std::unexpected(parts.error());
            }
            std::error_code parent_ec;
            fs::create_directories(parts.value().parent, parent_ec);
            if (parent_ec)
            {
                return error_io("failed to create output directory parent '{}': {}",
                                parts.value().parent.string(), parent_ec.message());
            }
            UniqueFd parent(::open(parts.value().parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
            if (!parent.IsValid())
            {
                return error_io("failed to open output directory parent '{}': {}",
                                parts.value().parent.string(), strerror(errno));
            }
            if (::mkdirat(parent.Get(), parts.value().name.c_str(), 0777) != 0)
            {
                return error_io("failed to create output directory '{}': {}", out_root.string(), strerror(errno));
            }
            UniqueFd created(::openat(parent.Get(), parts.value().name.c_str(),
                                      O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
            if (!created.IsValid())
            {
                // The empty directory was created, but it cannot be opened. Do not
                // path-delete it: a concurrent replacement may own that name now.
                return error_io("failed to open output directory '{}': {}", out_root.string(), strerror(errno));
            }
            root_fd = std::move(created);
            root_parent_fd = std::move(parent);
            root_name = parts.value().name;
        }
        else
        {
            auto root_fd_status = OpenOutputRoot(out_root);
            if (!root_fd_status)
            {
                return std::unexpected(root_fd_status.error());
            }
            root_fd = std::move(root_fd_status.value());
        }
        unpack_root_fd_ = root_fd.Get();
        // Clear the member before the local descriptor is closed on every exit path.
        struct ResetUnpackRootFd
        {
            int* slot;
            ~ResetUnpackRootFd() { *slot = -1; }
        } reset_unpack_root_fd{&unpack_root_fd_};

        // A BlockStore may be reused: clear cancellation left by an earlier run and
        // start a fresh aggregate budget before submitting unpack tasks.
        pack_cancelled_.store(false, std::memory_order_relaxed);
        unpack_budget_.Reset(max_unpack_memory_bytes_);
        created_dirs_.clear();
        track_created_dirs_ = !target_missing;
        // Only a non-empty destination accepted through --force may be overwritten;
        // every other file open uses O_EXCL.
        overwrite_existing_files_ = force && target_had_files;
        target_path_ = output_dir;
        status = CreateUnpackDir();
        if (status && overwrite_existing_files_)
        {
            // Validate every output file identity before the first truncate/write.
            status = CheckOutputFileIdentityCollisions();
        }
        if (status)
        {
            status = SubmitAndAwaitTasks(TaskOperation::Extract);
        }
        if (!status && !target_had_files)
        {
            // The destination had no files before this run, so everything inside it is
            // ours: remove it and leave the destination the way we found it.
            CleanupExtraction(root_fd.Get(), root_parent_fd.Get(), root_name, out_root, created_dirs_,
                              target_missing);
        }
        return status;
    }

    uint64_t BlockStore::GetRawMetaSize() const
    {
        size_t pack_file_meta_size = pack_file_handle_.PackFileMetaSerializedSize();
        size_t data_block_meta_size = 0;
        for (const auto& data_block_meta : data_block_metas_)
        {
            data_block_meta_size += data_block_meta.SerializedSize();
        }
        // use an uint64_t to store the count of blocks
        data_block_meta_size += sizeof(uint64_t);
        return pack_file_meta_size + data_block_meta_size;
    }
}; // namespace ctar
