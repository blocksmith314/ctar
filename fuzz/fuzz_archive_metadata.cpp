#include <cstddef>
#include <cstdint>

#include <xxhash.h>

#include "src/core/block_store.h"
#include "src/core/file_format.h"

namespace
{
    constexpr uint64_t kFuzzMetadataLimitBytes = 1UL * 1024 * 1024;
    constexpr uint64_t kFuzzDecompressedFileLimitBytes = 1UL * 1024 * 1024;
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, const size_t size)
{
    if (data == nullptr || size == 0)
    {
        return 0;
    }

    const char* const begin = reinterpret_cast<const char*>(data);
    const char* const end = begin + size;

    {
        ctar::PackFileHeader header;
        header.Deserialize(begin, end);
    }

    {
        const char* metadata_ptr = begin;
        ctar::PackFileHandle handle;
        if (handle.DeserializePackFileMeta(metadata_ptr, end))
        {
            (void)handle.ValidateDirectoryGraph();
        }
    }

    {
        const char* block_ptr = begin;
        ctar::DataBlockMeta block_meta;
        if (block_meta.Deserialize(block_ptr, end))
        {
            (void)ctar::ValidateDataBlockMeta(block_meta);
        }
    }

    if (size > ctar::PackFileHeader::kSerializedSize)
    {
        const char* const header_end = begin + ctar::PackFileHeader::kSerializedSize;
        ctar::PackFileHeader header;
        if (header.Deserialize(begin, header_end))
        {
            const char* const stored_metadata = header_end;
            const uint64_t stored_metadata_size = static_cast<uint64_t>(size - ctar::PackFileHeader::kSerializedSize);

            // Real header-driven path: exercises compression type, size,
            // decompression, checksum and header summary validation.
            {
                ctar::BlockStore store;
                store.SetMaxMetadataSize(kFuzzMetadataLimitBytes);
                (void)store.RestoreMetadataFromBuffer(header, stored_metadata, stored_metadata_size,
                                                      kFuzzDecompressedFileLimitBytes, "fuzz");
            }

            // Deep restore-validation path: treat the stored bytes as uncompressed
            // metadata with a matching checksum so arbitrary mutations reach the
            // parser and cross-block/index validation instead of stopping at checksum.
            {
                ctar::PackFileHeader deep_header = header;
                deep_header.metadata_original_size = stored_metadata_size;
                deep_header.metadata_compressed_size = stored_metadata_size;
                deep_header.metadata_compressed_type = static_cast<uint64_t>(ctar::CompressionType::kNone);
                deep_header.metadata_checksum =
                    XXH64(stored_metadata, static_cast<size_t>(stored_metadata_size), ctar::kHashSeed);

                ctar::BlockStore store;
                store.SetMaxMetadataSize(kFuzzMetadataLimitBytes);
                (void)store.RestoreMetadataFromBuffer(deep_header, stored_metadata, stored_metadata_size,
                                                      kFuzzDecompressedFileLimitBytes, "fuzz");
            }
        }
    }

    return 0;
}
