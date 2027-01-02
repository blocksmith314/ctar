#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <print>
#include <string>
#include <string_view>

#include <xxhash.h>

#include "src/core/compress.h"
#include "src/core/file_format.h"
#include "src/utils/coding.h"

namespace
{
    namespace fs = std::filesystem;

    bool WriteSeed(const fs::path& output_dir, const std::string_view file_name, const std::string& bytes)
    {
        const fs::path path = output_dir / file_name;
        std::ofstream output(path, std::ios::binary | std::ios::trunc);
        if (!output)
        {
            std::println(std::cerr, "failed to open fuzz seed '{}'", path.string());
            return false;
        }
        output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        if (!output)
        {
            std::println(std::cerr, "failed to write fuzz seed '{}'", path.string());
            return false;
        }
        return true;
    }
} // namespace

int main(int argc, char** argv)
{
    if (argc != 2)
    {
        std::println(std::cerr, "usage: {} <output-directory>", argc > 0 ? argv[0] : "fuzz_seed_corpus");
        return 1;
    }

    const fs::path output_dir = argv[1];
    std::error_code ec;
    fs::create_directories(output_dir, ec);
    if (ec)
    {
        std::println(std::cerr, "failed to create seed corpus directory '{}': {}", output_dir.string(), ec.message());
        return 1;
    }

    ctar::PackFileHeader header;
    header.file_count = 1;
    header.directory_count = 1;
    header.block_count = 1;
    header.file_data_offset = ctar::PackFileHeader::kSerializedSize;
    header.file_data_original_size = 5;
    header.file_data_compressed_size = 5;
    header.file_data_compressed_type = static_cast<uint64_t>(ctar::CompressionType::kNone);
    header.metadata_offset = ctar::PackFileHeader::kSerializedSize + 5;
    header.metadata_original_size = 0;
    header.metadata_compressed_size = 0;
    header.metadata_compressed_type = static_cast<uint64_t>(ctar::CompressionType::kNone);
    std::string header_bytes;
    header.Serialize(&header_bytes);
    if (!WriteSeed(output_dir, "pack_file_header.seed", header_bytes))
    {
        return 1;
    }

    ctar::PackFileMeta meta;
    meta.file_count = 1;
    meta.file_data_original_size = 5;
    meta.file_data_compressed_size = 5;
    meta.block_padding_size = 0;
    meta.dir_name_data = "/";
    meta.file_name_data = "a.txt";

    ctar::EntryRecord root_record{};
    root_record.name_handle = ctar::Handle{0, meta.dir_name_data.size()};
    root_record.entry_meta.entry_type = ctar::EntryType::DIRECTORY;
    root_record.entry_meta.permissions = 0755;
    meta.dir_entry_records.put(ctar::kRootDirId, root_record);

    ctar::EntryRecord file_record{};
    file_record.name_handle = ctar::Handle{0, meta.file_name_data.size()};
    file_record.entry_meta.entry_type = ctar::EntryType::REGULAR;
    file_record.entry_meta.permissions = 0644;
    file_record.entry_meta.block_id = 0;
    file_record.entry_meta.file_offset = ctar::PackFileHeader::kSerializedSize;
    file_record.entry_meta.file_orig_size = 5;
    file_record.entry_meta.file_compressed_size = 5;
    meta.file_entry_records.put(1, file_record);

    meta.dir_id_to_child_dir_ids.put(ctar::kRootDirId, {});
    meta.dir_id_to_child_file_ids.put(ctar::kRootDirId, {1});
    meta.dir_id_to_child_file_sizes.put(ctar::kRootDirId, {5});
    std::string meta_bytes;
    meta.Serialize(&meta_bytes);
    if (!WriteSeed(output_dir, "pack_file_meta.seed", meta_bytes))
    {
        return 1;
    }

    ctar::DataBlockMeta block_meta;
    block_meta.block_id = 0;
    block_meta.dir_id = ctar::kRootDirId;
    block_meta.block_file_offset = 0;
    block_meta.payload_size = 5;
    block_meta.block_size = 5;
    block_meta.hash_value = 0;
    block_meta.file_ids = {1};
    block_meta.file_orig_sizes = {5};
    block_meta.file_compressed_sizes = {5};
    block_meta.file_compressed_types = {ctar::CompressionType::kNone};
    block_meta.file_offsets = {0};
    block_meta.file_hashes = {0};
    std::string block_bytes;
    block_meta.Serialize(&block_bytes);
    if (!WriteSeed(output_dir, "data_block_meta.seed", block_bytes))
    {
        return 1;
    }

    std::string restore_metadata = meta_bytes;
    ctar::PutFixed64(&restore_metadata, 1);
    restore_metadata += block_bytes;

    const auto write_restore_seed = [&](const std::string_view file_name, const ctar::CompressionType compression_type,
                                        const std::string& stored_bytes) -> bool
    {
        ctar::PackFileHeader restore_header;
        restore_header.file_count = 1;
        restore_header.directory_count = 1;
        restore_header.block_count = 1;
        restore_header.file_data_offset = ctar::PackFileHeader::kSerializedSize;
        restore_header.file_data_original_size = 5;
        restore_header.file_data_compressed_size = 5;
        restore_header.file_data_compressed_type = static_cast<uint64_t>(ctar::CompressionType::kNone);
        restore_header.metadata_offset = restore_header.file_data_offset + restore_header.file_data_compressed_size;
        restore_header.metadata_original_size = restore_metadata.size();
        restore_header.metadata_compressed_size = stored_bytes.size();
        restore_header.metadata_compressed_type = static_cast<uint64_t>(compression_type);
        restore_header.metadata_checksum = XXH64(restore_metadata.data(), restore_metadata.size(), ctar::kHashSeed);
        restore_header.pack_file_size =
            restore_header.metadata_offset + stored_bytes.size() + sizeof(ctar::kMagicNumber);
        std::string seed_bytes;
        restore_header.Serialize(&seed_bytes);
        seed_bytes += stored_bytes;
        return WriteSeed(output_dir, file_name, seed_bytes);
    };

    if (!write_restore_seed("restore_raw.seed", ctar::CompressionType::kNone, restore_metadata))
    {
        return 1;
    }

    const auto write_compressed_restore_seed = [&](const std::string_view file_name,
                                                   const ctar::CompressionType compression_type,
                                                   const int compression_param) -> bool
    {
        const uint64_t max_compressed_size =
            ctar::compress::MaxCompressBufferSize(compression_type, restore_metadata.size());
        std::string compressed(static_cast<size_t>(max_compressed_size), '\0');
        const uint64_t compressed_size = ctar::compress::Compress(
            compression_type, restore_metadata.data(), compressed.data(), restore_metadata.size(), compression_param);
        if (compressed_size == 0 || compressed_size >= restore_metadata.size() ||
            restore_metadata.size() / compressed_size > 255)
        {
            std::println(std::cerr, "failed to compress restore seed '{}'", file_name);
            return false;
        }
        compressed.resize(static_cast<size_t>(compressed_size));
        return write_restore_seed(file_name, compression_type, compressed);
    };

    if (!write_compressed_restore_seed("restore_lz4.seed", ctar::CompressionType::kLZ4, ctar::kLZ4AccDefault) ||
        !write_compressed_restore_seed("restore_lz4hc.seed", ctar::CompressionType::kLZ4HC, ctar::kLZ4HCDefault))
    {
        return 1;
    }

    return 0;
}
