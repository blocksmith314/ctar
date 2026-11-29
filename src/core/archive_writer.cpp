#include <ctar/writer.h>

#include <algorithm>
#include <format>
#include <string>
#include <thread>
#include <utility>

#include "api_error.h"
#include "block_store.h"
#include "options.h"

namespace ctar
{

namespace
{
    using detail::FromStatus;
    using detail::MakeError;

    // Matches the CLI's -t clamp; an unbounded explicit value would let a caller
    // create thousands of workers.
    constexpr unsigned kMaxPackThreads = 16;

    bool IsSameOrInside(const fs::path& parent, const fs::path& child)
    {
        auto p = parent.begin();
        auto c = child.begin();
        for (; p != parent.end(); ++p, ++c)
        {
            if (c == child.end() || *p != *c)
            {
                return false;
            }
        }
        return true;
    }

    Result<fs::path> CanonicalPath(const std::string_view path, const std::string_view what)
    {
        std::error_code ec;
        auto canonical = fs::weakly_canonical(fs::path(std::string(path)), ec);
        if (ec)
        {
            return std::unexpected(MakeError(ErrorCode::kInvalidArgument,
                                             std::format("cannot resolve {} '{}': {}", what, path, ec.message())));
        }
        return canonical;
    }

    CompressionType ToInternal(const Compression compression) noexcept
    {
        switch (compression)
        {
        case Compression::kNone:
            return CompressionType::kNone;
        case Compression::kLz4:
            return CompressionType::kLZ4;
        case Compression::kLz4Hc:
            return CompressionType::kLZ4HC;
        }
        return CompressionType::kLZ4;
    }

    Result<int> ResolveLevel(const Compression compression, const int level)
    {
        switch (compression)
        {
        case Compression::kNone:
            return 0;
        case Compression::kLz4:
            if (level == 0)
            {
                return kLZ4AccDefault;
            }
            if (level < 1 || level > kLZ4AccMax)
            {
                return std::unexpected(MakeError(
                    ErrorCode::kInvalidArgument,
                    std::format("LZ4 acceleration must be between 1 and {}, got {}", kLZ4AccMax, level)));
            }
            return level;
        case Compression::kLz4Hc:
            if (level == 0)
            {
                return kLZ4HCDefault;
            }
            if (level < kLZ4HCMin || level > kLZ4HCMax)
            {
                return std::unexpected(MakeError(
                    ErrorCode::kInvalidArgument,
                    std::format("LZ4HC level must be between {} and {}, got {}", kLZ4HCMin, kLZ4HCMax, level)));
            }
            return level;
        }
        return std::unexpected(MakeError(ErrorCode::kInvalidArgument, "unknown compression"));
    }
} // namespace

Result<WriteStats> Pack(const std::string_view source_dir, const std::string_view archive_path,
                        const WriterOptions& options)
{
    auto level = ResolveLevel(options.compression, options.level);
    if (!level)
    {
        return std::unexpected(level.error());
    }

    if (source_dir.empty() || archive_path.empty())
    {
        return std::unexpected(
            MakeError(ErrorCode::kInvalidArgument, "source directory and archive path must not be empty"));
    }

    // Writing the archive inside the tree it archives would include the previous
    // archive in the next pack (and make repeated packs non-idempotent).
    auto source_canonical = CanonicalPath(source_dir, "source directory");
    if (!source_canonical)
    {
        return std::unexpected(source_canonical.error());
    }
    auto archive_canonical = CanonicalPath(archive_path, "archive path");
    if (!archive_canonical)
    {
        return std::unexpected(archive_canonical.error());
    }
    if (IsSameOrInside(source_canonical.value(), archive_canonical.value()))
    {
        return std::unexpected(
            MakeError(ErrorCode::kInvalidArgument, "archive path must be outside the source directory"));
    }

    // Fail before scanning the tree when the destination exists and force is off.
    if (auto destination = BlockStore::CheckPackDestination(std::string(archive_path), options.force); !destination)
    {
        return std::unexpected(FromStatus(destination.error()));
    }

    unsigned threads = options.threads;
    if (threads == 0)
    {
        threads = std::thread::hardware_concurrency();
        if (threads == 0)
        {
            threads = 1;
        }
    }
    else
    {
        threads = std::min(threads, kMaxPackThreads);
    }

    BlockStore store(threads, CompressionConfig{ToInternal(options.compression), level.value()});
    if (auto status = store.Scan(std::string(source_dir), true, options.filter_junk); !status)
    {
        return std::unexpected(FromStatus(status.error()));
    }
    if (auto status = store.PackPipeline(std::string(archive_path), options.force); !status)
    {
        return std::unexpected(FromStatus(status.error()));
    }

    const FileStats stats = store.GetFileStats();
    WriteStats result;
    result.file_count = stats.file_count;
    result.directory_count = store.GetDirectoryCount();
    result.block_count = store.GetBlockCount();
    result.original_bytes = stats.file_data_original_size;
    result.stored_bytes = store.GetPackFileSize();
    return result;
}

} // namespace ctar
