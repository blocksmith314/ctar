#include <cstddef>
#include <cstdint>

#include "src/core/file_format.h"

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

    {
        const char* legacy_ptr = begin;
        ctar::LegacyPackFileHeader legacy_header;
        legacy_header.Deserialize(legacy_ptr, end);
    }

    return 0;
}
