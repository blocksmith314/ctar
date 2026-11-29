#ifndef CTAR_WRITER_H
#define CTAR_WRITER_H

#include <cstdint>
#include <string>
#include <string_view>

#include <ctar/error.h>

namespace ctar
{

    /// Compression used for file data.
    enum class Compression : uint8_t
    {
        kNone = 0,
        kLz4,
        kLz4Hc,
    };

    struct WriterOptions
    {
        Compression compression = Compression::kLz4;
        /// Algorithm-specific parameter: LZ4 acceleration (1..65537) or LZ4HC
        /// level (1..12). 0 selects the algorithm default (1 or 9).
        int level = 0;
        /// Worker threads; 0 uses the hardware concurrency. An explicit value is
        /// clamped to 16, matching the CLI's -t.
        unsigned threads = 0;
        /// Replace an existing archive at the destination.
        bool force = false;
        /// Skip junk files such as .DS_Store during the scan.
        bool filter_junk = true;
    };

    /// What Pack wrote. Counts and sizes match the archive header; stored_bytes is
    /// the final archive size (header + data blocks + metadata + trailing magic).
    struct WriteStats
    {
        uint64_t file_count = 0;
        uint64_t directory_count = 0;
        uint64_t block_count = 0;
        uint64_t original_bytes = 0;
        uint64_t stored_bytes = 0;
    };

    /// Packs one directory tree as the archive root.
    ///
    /// The archive path must be outside @p source_dir: otherwise a later pack
    /// would archive the previous archive. The archive is published atomically:
    /// a failure leaves the destination untouched and removes any temporary
    /// file. Errors use the same ErrorCode/Result types as the read API.
    [[nodiscard]] Result<WriteStats> Pack(std::string_view source_dir, std::string_view archive_path,
                                          const WriterOptions& options = {});

} // namespace ctar

#endif // CTAR_WRITER_H
