#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <gtest/gtest.h>
#include <iterator>
#include <random>
#include <ranges>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

#include <ctar/reader.h>

#include "src/core/block_store.h"
#include "src/core/file_handle.h"
#include "src/utils/coding.h"
#include "test/tools/dir_compare.h"
#include "test/tools/file_generator.h"
#include "xxhash.h"
#include "test/tools/fixture/blob_store_fixture.h"
#include "test/tools/test_helpers.h"

namespace ctar
{

    /// @brief Verify PACK file magic‑number integrity (head & tail magic)
    /// @param pack_file path to pack file
    /// @return GTest AssertionResult, use with ASSERT_TRUE / EXPECT_TRUE
    testing::AssertionResult VerifyPACKFileIntegrity(const std::string& pack_file)
    {
        auto read_file_status = NewPosixReadFile(pack_file);
        if (!read_file_status)
        {
            return testing::AssertionFailure() << "NewPosixReadFile failed for file: " << pack_file;
        }
        auto& read_file = read_file_status.value();

        constexpr size_t magic_len = sizeof(kMagicNumber);

        // read head magic: offset 0
        std::string buf;
        buf.resize(magic_len);
        auto read_status = read_file->RandomRead(0, magic_len, buf.data());
        if (!read_status)
        {
            return testing::AssertionFailure() << "RandomRead head magic failed, file: " << pack_file;
        }
        if (read_status.value() != magic_len)
        {
            return testing::AssertionFailure() << "Head magic short‑read. expected=" << magic_len
                                               << ", actual=" << read_status.value() << ", file=" << pack_file;
        }
        uint32_t head_magic = DecodeFixed32(buf.data());
        if (head_magic != kMagicNumber)
        {
            return testing::AssertionFailure() << "Head magic mismatch! expected=0x" << std::hex << kMagicNumber
                                               << ", actual=0x" << std::hex << head_magic << ", file=" << pack_file;
        }

        // get file size for tail magic offset
        auto file_size_status = read_file->GetFileSize();
        if (!file_size_status)
        {
            return testing::AssertionFailure() << "GetFileSize failed, file: " << pack_file;
        }
        const auto file_sz = static_cast<off_t>(file_size_status.value());
        const off_t tail_magic_offset = file_sz - static_cast<off_t>(magic_len);
        if (tail_magic_offset < 0)
        {
            return testing::AssertionFailure() << "File too small for tail magic, size=" << file_sz
                                               << ", magic_len=" << magic_len << ", file=" << pack_file;
        }

        // read tail magic
        buf.resize(magic_len);
        read_status = read_file->RandomRead(tail_magic_offset, magic_len, buf.data());
        if (!read_status)
        {
            return testing::AssertionFailure()
                << "RandomRead tail magic failed, offset=" << tail_magic_offset << ", file=" << pack_file;
        }
        if (read_status.value() != magic_len)
        {
            return testing::AssertionFailure()
                << "Tail magic short‑read. expected=" << magic_len << ", actual=" << read_status.value()
                << ", offset=" << tail_magic_offset << ", file=" << pack_file;
        }
        if (uint32_t tail_magic = DecodeFixed32(buf.data()); tail_magic != kMagicNumber)
        {
            return testing::AssertionFailure()
                << "Tail magic mismatch! expected=0x" << std::hex << kMagicNumber << ", actual=0x" << std::hex
                << tail_magic << ", offset=" << tail_magic_offset << ", file=" << pack_file;
        }

        return testing::AssertionSuccess();
    }


    class BlockStorePresetFileTest : public test::PresetFileFixture
    {
    };

    class BlockStoreRandomFileTest : public ::testing::Test
    {
    public:
        fs::path source_dir_{"random_file_test_dir"};
        fs::path pack_dir_{"random_target_test_dir"};
        std::string pack_file = pack_dir_ / "random_file.ctar";
        fs::path unpack_dir_{"random_unpack_test_dir"};

        test::GeneratorOption option_;

    protected:
        void SetUp() override
        {
            if (fs::exists(source_dir_))
            {
                fs::remove_all(source_dir_);
            }

            if (fs::exists(pack_dir_))
            {
                fs::remove_all(pack_dir_);
            }

            if (fs::exists(unpack_dir_))
            {
                fs::remove_all(unpack_dir_);
            }

            fs::create_directories(source_dir_);
            fs::create_directories(pack_dir_);
            fs::create_directories(unpack_dir_);

            test::FileGenerator generator_random(source_dir_);
            option_.first_level_dir_count = 10;
            option_.max_dir_depth = 5;
            option_.file_count = 1000;
            option_.min_file_size = 128;
            option_.max_file_size = 2048000;
            option_.create_junk_file = false;

            if (auto st = generator_random.GenerateRandomFiles(option_);
                !st)
            {
                throw std::runtime_error("failed to generate preset files");
            }

            std::println(std::cout, "generator count of file: {}, file_size: {}", generator_random.file_cnt,
                         generator_random.total_file_size);
        }

        void TearDown() override
        {
            fs::remove_all(source_dir_);
            fs::remove_all(pack_dir_);
            fs::remove_all(unpack_dir_);
        }
    };


    TEST_F(BlockStorePresetFileTest, ScanDirctory)
    {
        BlockStore blob_store;
        Status status = blob_store.Scan(source_dir_);
        ASSERT_TRUE(status);
        std::ostringstream oss;
        status = blob_store.RenderDirectoryTree(oss);
        ASSERT_TRUE(status);
        std::string tree_text = oss.str();
        test::StringContainsAll(tree_text, preset_key_words);
    }

    TEST_F(BlockStorePresetFileTest, PackAndUnPack)
    {
        {
            BlockStore blob_store;
            auto status = blob_store.Scan(source_dir_);
            ASSERT_TRUE(status) << "failed to scan source directory: " << status.error().message();
            status = blob_store.PackPipeline(pack_file);
            ASSERT_TRUE(status) << "failed to save packed file: " << status.error().message();
            ASSERT_TRUE(VerifyPACKFileIntegrity(pack_file));
        }

        {
            BlockStore blob_store;
            auto status = blob_store.UnPackPipeline(pack_file, unpack_dir_);
            ASSERT_TRUE(status) << "failed to restore files: " << status.error().message();
        }
        {
            bool is_equal = test::AreDirectoriesEqual(source_dir_, unpack_dir_ / source_dir_);
            ASSERT_TRUE(is_equal) << "the dir is not match";
        }
    }


    TEST_F(BlockStoreRandomFileTest, PackAndUnPack)
    {
        {
            BlockStore blob_store;
            auto status = blob_store.Scan(source_dir_);
            ASSERT_TRUE(status) << "failed to scan source directory: " << status.error().message();
            status = blob_store.PackPipeline(pack_file);
            ASSERT_TRUE(status) << "failed to save packed file: " << status.error().message();
            ASSERT_TRUE(VerifyPACKFileIntegrity(pack_file));
        }
        {
            BlockStore blob_store;
            auto status = blob_store.UnPackPipeline(pack_file, unpack_dir_);
            ASSERT_TRUE(status) << "failed to restore files: " << status.error().message();
        }
        {
            bool is_equal = test::AreDirectoriesEqual(source_dir_, unpack_dir_ / source_dir_);
            ASSERT_TRUE(is_equal) << "the dir is not match";
        }
    }


    // Every block of this tree has a zero-length payload: the writer must treat that as
    // "nothing to write" instead of issuing a zero-length iovec.
    class BlockStoreEmptyFileTest : public ::testing::Test
    {
    public:
        fs::path source_dir_{"empty_file_test_dir"};
        fs::path pack_dir_{"empty_file_target_test_dir"};
        fs::path unpack_dir_{"empty_file_unpack_test_dir"};
        std::string pack_file = (pack_dir_ / "empty_file.ctar").string();

    protected:
        void SetUp() override
        {
            fs::remove_all(source_dir_);
            fs::remove_all(pack_dir_);
            fs::remove_all(unpack_dir_);
            fs::create_directories(source_dir_ / "nested");
            fs::create_directories(pack_dir_);
            fs::create_directories(unpack_dir_);

            for (const char* name : {"a.txt", "b.txt", "c.txt", "nested/d.bin", "nested/e.log"})
            {
                std::ofstream ofs(source_dir_ / name, std::ios::binary | std::ios::trunc);
                ASSERT_TRUE(ofs.good()) << "failed to create " << name;
            }
        }

        void TearDown() override
        {
            fs::remove_all(source_dir_);
            fs::remove_all(pack_dir_);
            fs::remove_all(unpack_dir_);
        }
    };

    TEST_F(BlockStoreEmptyFileTest, PackAndUnPackTreeOfEmptyFiles)
    {
        {
            BlockStore blob_store;
            auto status = blob_store.Scan(source_dir_);
            ASSERT_TRUE(status) << "failed to scan source directory: " << status.error().message();
            status = blob_store.PackPipeline(pack_file);
            ASSERT_TRUE(status) << "failed to pack empty files: " << status.error().message();
            ASSERT_TRUE(VerifyPACKFileIntegrity(pack_file));
        }
        {
            BlockStore blob_store;
            auto status = blob_store.UnPackPipeline(pack_file, unpack_dir_);
            ASSERT_TRUE(status) << "failed to restore empty files: " << status.error().message();
        }
        ASSERT_TRUE(test::AreDirectoriesEqual(source_dir_, unpack_dir_ / source_dir_))
            << "the dir is not match";
    }

    TEST(ArchivePath, ResolvesEntriesInsideTheOutputDirectory)
    {
        const fs::path root = "/tmp/out";

        auto inside = ResolveArchiveDirectory(root, "a/b");
        ASSERT_TRUE(inside) << inside.error().message();
        EXPECT_EQ(inside.value(), fs::path("/tmp/out/a/b"));

        // An archive that recorded an absolute path still lands inside the output dir.
        auto absolute = ResolveArchiveDirectory(root, "/data/tree");
        ASSERT_TRUE(absolute) << absolute.error().message();
        EXPECT_EQ(absolute.value(), fs::path("/tmp/out/data/tree"));

        // ".." that resolves back inside the output directory is harmless.
        auto back = ResolveArchiveDirectory(root, "a/../b");
        ASSERT_TRUE(back) << back.error().message();
        EXPECT_EQ(back.value(), fs::path("/tmp/out/b"));

        auto file = ResolveArchiveFile(root, "a", "x.txt");
        ASSERT_TRUE(file) << file.error().message();
        EXPECT_EQ(file.value(), fs::path("/tmp/out/a/x.txt"));
    }

    TEST(ArchivePath, RejectsDirectoryTraversal)
    {
        const fs::path root = "/tmp/out";
        EXPECT_FALSE(ResolveArchiveDirectory(root, "../etc"));
        EXPECT_FALSE(ResolveArchiveDirectory(root, "a/../../etc"));
        EXPECT_FALSE(ResolveArchiveDirectory(root, ""));
    }

    TEST(ArchivePath, RejectsFileNameTraversal)
    {
        const fs::path root = "/tmp/out";
        EXPECT_FALSE(ResolveArchiveFile(root, "a", ".."));
        EXPECT_FALSE(ResolveArchiveFile(root, "a", "../x"));
        EXPECT_FALSE(ResolveArchiveFile(root, "a", "/etc/passwd"));
        EXPECT_FALSE(ResolveArchiveFile(root, "a", "b/c"));
        EXPECT_FALSE(ResolveArchiveFile(root, "a", ""));
    }

    TEST(ArchivePath, RejectsEmbeddedNul)
    {
        const fs::path root = "/tmp/out";
        EXPECT_FALSE(ResolveArchiveDirectory(root, fs::path(std::string("a\0b", 3))));
        EXPECT_FALSE(ResolveArchiveFile(root, "a", std::string_view("f\0x", 3)));
    }

    TEST(ArchivePath, MapsDotToOutputRoot)
    {
        const fs::path root = "/tmp/out";
        auto dir = ResolveArchiveDirectory(root, ".");
        ASSERT_TRUE(dir) << dir.error().message();
        EXPECT_EQ(dir.value(), root);

        auto trailing = ResolveArchiveDirectory(root, "./");
        ASSERT_TRUE(trailing) << trailing.error().message();
        EXPECT_EQ(trailing.value(), root);

        auto file = ResolveArchiveFile(root, ".", "x.txt");
        ASSERT_TRUE(file) << file.error().message();
        EXPECT_EQ(file.value(), root / "x.txt");
    }

    TEST(ArchivePath, AcceptsTrailingSeparator)
    {
        const fs::path root = "/tmp/out";
        auto dir = ResolveArchiveDirectory(root, "a/b/");
        ASSERT_TRUE(dir) << dir.error().message();
        EXPECT_EQ(dir.value(), fs::path("/tmp/out/a/b"));

        auto file = ResolveArchiveFile(root, "a/", "x.txt");
        ASSERT_TRUE(file) << file.error().message();
        EXPECT_EQ(file.value(), fs::path("/tmp/out/a/x.txt"));
    }

    TEST(InodeIdentity, DetectsDifferentPathForSameInode)
    {
        std::map<InodeIdentity, std::string> identities;
        EXPECT_TRUE(RecordInodeIdentity(identities, {1, 2}, "a"));
        EXPECT_TRUE(RecordInodeIdentity(identities, {1, 2}, "a"));

        auto collision = RecordInodeIdentity(identities, {1, 2}, "A");
        EXPECT_FALSE(collision);
        if (!collision)
        {
            EXPECT_NE(collision.error().message().find("collides"), std::string::npos)
                << collision.error().message();
        }
        EXPECT_TRUE(RecordInodeIdentity(identities, {1, 3}, "A"));
    }

    TEST(BlockStoreHash, FileHashMatchesInlineHash)
    {
        const fs::path file = "hash_file_test.bin";
        const std::string content = "ctar hash test\n";
        {
            std::ofstream ofs(file, std::ios::binary | std::ios::trunc);
            ofs << content;
        }

        auto from_file = Hash(file.string());
        ASSERT_TRUE(from_file) << from_file.error().message();
        EXPECT_EQ(from_file.value(), XXH64(content.data(), content.size(), kHashSeed));

        fs::remove(file);
    }

    TEST(BlockStoreHash, EmptyAndMissingFile)
    {
        const fs::path empty = "hash_empty_test.bin";
        {
            std::ofstream ofs(empty, std::ios::binary | std::ios::trunc);
        }
        auto empty_hash = Hash(empty.string());
        ASSERT_TRUE(empty_hash) << empty_hash.error().message();
        EXPECT_EQ(empty_hash.value(), XXH64(nullptr, 0, kHashSeed));
        fs::remove(empty);

        // A missing file is reported as an error, not a crash.
        EXPECT_FALSE(Hash("hash_missing_file.bin"));
    }



    namespace
    {
        std::string ReadWholeFile(const std::string& path)
        {
            std::ifstream in(path, std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }

        void WriteWholeFile(const std::string& path, const std::string& data)
        {
            std::ofstream out(path, std::ios::binary | std::ios::trunc);
            out.write(data.data(), static_cast<std::streamsize>(data.size()));
        }

        uint64_t ReadU64At(const std::string& data, size_t offset)
        {
            uint64_t value = 0;
            std::memcpy(&value, data.data() + offset, sizeof(value));
            return value;
        }

        void WriteU64At(std::string& data, size_t offset, uint64_t value)
        {
            std::memcpy(data.data() + offset, &value, sizeof(value));
        }

        /// A tiny tree packed once, so each malformed-archive case only has to patch bytes.
        struct MalformedArchiveFixture
        {
            fs::path root{"malformed_archive_test"};
            fs::path source_dir{root / "source"};
            fs::path archive{root / "source.ctar"};
            fs::path out_dir{root / "out"};

            void Create()
            {
                fs::remove_all(root);
                fs::create_directories(source_dir / "sub");
                std::ofstream(source_dir / "a.txt") << "hello";
                std::ofstream(source_dir / "sub" / "b.bin") << "world";
                BlockStore store;
                ASSERT_TRUE(store.Scan(source_dir.string()));
                ASSERT_TRUE(store.PackPipeline(archive.string()));
            }

            [[nodiscard]] std::string Bytes() const { return ReadWholeFile(archive.string()); }

            Status Unpack(const std::string& bytes)
            {
                WriteWholeFile(archive.string(), bytes);
                fs::remove_all(out_dir);
                BlockStore store;
                return store.UnPackPipeline(archive.string(), out_dir.string());
            }

            void Cleanup() const { fs::remove_all(root); }
        };
    } // namespace

    TEST(MalformedArchive, CraftedMetadataIsRejected)
    {
        MalformedArchiveFixture fixture;
        fixture.Create();
        const std::string good = fixture.Bytes();
        ASSERT_GT(good.size(), 32U);

        // header: magic(4) version(4); 1.1.0 metadata lives at the end.
        constexpr size_t kVersionOffset = 4;
        constexpr size_t kMetadataOffsetOffset = 96;
        constexpr size_t kMetadataOriginalSizeOffset = 104;
        constexpr size_t kMetadataCompressedSizeOffset = 112;
        constexpr size_t kFileDataOffsetOffset = 64;
        const size_t metadata_offset = ReadU64At(good, kMetadataOffsetOffset);
        const size_t metadata_size = ReadU64At(good, kMetadataCompressedSizeOffset);
        const size_t file_data_offset = ReadU64At(good, kFileDataOffsetOffset);
        ASSERT_EQ(file_data_offset, PackFileHeader::kSerializedSize);
        ASSERT_EQ(metadata_offset + metadata_size + sizeof(kMagicNumber), good.size());
        const size_t dir_name_size_offset = metadata_offset + 4 * sizeof(uint64_t);
        const uint64_t dir_name_size = ReadU64At(good, dir_name_size_offset);
        const size_t file_name_size_offset = dir_name_size_offset + sizeof(uint64_t) + dir_name_size;
        const uint64_t file_name_size = ReadU64At(good, file_name_size_offset);
        const size_t first_map_count_offset = file_name_size_offset + sizeof(uint64_t) + file_name_size;
        ASSERT_LT(first_map_count_offset + sizeof(uint64_t), good.size());

        const auto expect_rejected = [&](std::string bytes, std::string_view what)
        {
            const Status status = fixture.Unpack(bytes);
            EXPECT_FALSE(status) << what << " should be rejected";
            if (!status)
            {
                EXPECT_FALSE(status.error().message().empty()) << what;
            }
        };

        {
            std::string bytes = good;
            WriteU64At(bytes, kMetadataCompressedSizeOffset, 0x7FFFFFFFFFFFFFFFULL);
            expect_rejected(bytes, "huge metadata size");
        }
        {
            std::string bytes = good;
            WriteU64At(bytes, kMetadataOriginalSizeOffset, 0);
            WriteU64At(bytes, kMetadataCompressedSizeOffset, 0);
            expect_rejected(bytes, "empty metadata size");
        }
        {
            std::string bytes = good;
            WriteU64At(bytes, first_map_count_offset, 1ULL << 40);
            expect_rejected(bytes, "huge entry count");
        }
        {
            std::string bytes = good;
            const uint32_t newer_format = Version{2, 0, 0}.Encode();
            std::memcpy(bytes.data() + kVersionOffset, &newer_format, sizeof(newer_format));
            const Status status = fixture.Unpack(bytes);
            ASSERT_FALSE(status);
            EXPECT_NE(status.error().message().find("format"), std::string::npos) << status.error().message();
        }
        fixture.Cleanup();
    }

    TEST(MalformedArchive, RejectsInvalidTrailingMagic)
    {
        MalformedArchiveFixture fixture;
        fixture.Create();
        std::string bytes = fixture.Bytes();
        ASSERT_GE(bytes.size(), sizeof(kMagicNumber));
        const uint32_t invalid_magic = kMagicNumber ^ 0xFFFFFFFFU;
        std::memcpy(bytes.data() + bytes.size() - sizeof(kMagicNumber), &invalid_magic, sizeof(invalid_magic));

        const Status status = fixture.Unpack(bytes);
        ASSERT_FALSE(status);
        EXPECT_EQ(status.error().type(), ErrorType::kCorruption);
        EXPECT_NE(status.error().message().find("trailing magic"), std::string::npos) << status.error().message();
        fixture.Cleanup();
    }

    TEST(MalformedArchive, RejectsTrailingGapBeforeMagic)
    {
        MalformedArchiveFixture fixture;
        fixture.Create();
        std::string bytes = fixture.Bytes();
        const size_t original_size = bytes.size();
        // Insert a gap between metadata and the trailing magic, then update the
        // header size so the layout check is what rejects the archive.
        bytes.insert(bytes.size() - sizeof(kMagicNumber), sizeof(uint32_t), '\0');
        ASSERT_EQ(bytes.size(), original_size + sizeof(uint32_t));
        constexpr size_t kPackFileSizeOffset = 32;
        WriteU64At(bytes, kPackFileSizeOffset, bytes.size());

        const Status status = fixture.Unpack(bytes);
        ASSERT_FALSE(status);
        EXPECT_EQ(status.error().type(), ErrorType::kCorruption);
        EXPECT_NE(status.error().message().find("metadata does not end at the trailing magic"), std::string::npos)
            << status.error().message();
        fixture.Cleanup();
    }

    TEST(MalformedArchive, RejectsUnsupportedArchiveFormat)
    {
        const fs::path archive{"unsupported_format_test.ctar"};
        const auto make_versioned_archive = [](const Version version) -> std::string
        {
            std::string bytes;
            PutFixed32(&bytes, kMagicNumber);
            PutFixed32(&bytes, version.Encode());
            PutFixed64(&bytes, 0);
            PutFixed32(&bytes, kMagicNumber);
            return bytes;
        };

        for (const Version unsupported : {Version{1, 0, 0}, Version{0, 9, 0}})
        {
            WriteWholeFile(archive.string(), make_versioned_archive(unsupported));
            BlockStore store;
            const Status status = store.ReadPackHeaderOnly(archive.string());
            ASSERT_FALSE(status);
            EXPECT_EQ(status.error().type(), ErrorType::kNotSupported);
            EXPECT_NE(status.error().message().find(unsupported.to_string()), std::string::npos)
                << status.error().message();
            EXPECT_NE(status.error().message().find("no longer supported"), std::string::npos)
                << status.error().message();
        }

        WriteWholeFile(archive.string(), make_versioned_archive(Version{1, 0, 0}));
        auto reader = ArchiveReader::Open(archive.string());
        ASSERT_FALSE(reader);
        EXPECT_EQ(reader.error().code, ErrorCode::kUnsupported);
        EXPECT_NE(reader.error().message.find("no longer supported"), std::string::npos) << reader.error().message;
        fs::remove(archive);
    }

    TEST(MalformedArchive, AcceptsPatchVersion)
    {
        MalformedArchiveFixture fixture;
        fixture.Create();
        std::string bytes = fixture.Bytes();
        constexpr size_t kVersionOffset = 4;
        const uint32_t patch_format = Version{kFileFormatVersion.major, kFileFormatVersion.minor, 1}.Encode();
        std::memcpy(bytes.data() + kVersionOffset, &patch_format, sizeof(patch_format));

        const Status status = fixture.Unpack(bytes);
        ASSERT_TRUE(status) << status.error().message();
        fixture.Cleanup();
    }

    TEST(MetadataRestoreBuffer, RestoresValidMetadataAndRejectsMismatchedSize)
    {
        MalformedArchiveFixture fixture;
        fixture.Create();
        const std::string archive_bytes = fixture.Bytes();
        PackFileHeader header;
        ASSERT_TRUE(header.Deserialize(archive_bytes.data(), archive_bytes.data() + archive_bytes.size()));
        ASSERT_EQ(header.metadata_offset + header.metadata_compressed_size + sizeof(kMagicNumber),
                  archive_bytes.size());
        const char* stored_metadata = archive_bytes.data() + header.metadata_offset;
        const uint64_t stored_metadata_size = header.metadata_compressed_size;

        {
            BlockStore reader;
            reader.SetMaxMetadataSize(1ULL << 20);
            const Status status = reader.RestoreMetadataFromBuffer(header, stored_metadata, stored_metadata_size,
                                                                   kDefaultMaxDecompressedFileSize, "test");
            ASSERT_TRUE(status) << status.error().message();
            EXPECT_EQ(reader.GetFileStats().file_count, 2U);
        }
        {
            BlockStore reader;
            reader.SetMaxMetadataSize(1ULL << 20);
            const Status status = reader.RestoreMetadataFromBuffer(header, stored_metadata, stored_metadata_size - 1,
                                                                   kDefaultMaxDecompressedFileSize, "test");
            ASSERT_FALSE(status);
            EXPECT_EQ(status.error().type(), ErrorType::kCorruption);
            EXPECT_NE(status.error().message().find("stored metadata size"), std::string::npos)
                << status.error().message();
        }
        fixture.Cleanup();
    }

    TEST(MalformedArchive, SurvivesRandomMetadataMutations)
    {
        MalformedArchiveFixture fixture;
        fixture.Create();
        const std::string good = fixture.Bytes();
        const size_t metadata_offset = ReadU64At(good, 96);
        const size_t metadata_size = ReadU64At(good, 112);
        const size_t meta_end = metadata_offset + metadata_size;
        ASSERT_LT(meta_end, good.size());

        std::mt19937 rng(20261108);
        std::uniform_int_distribution<size_t> offset_dist(0, meta_end - 1);
        for (int i = 0; i < 100; ++i)
        {
            std::string bytes = good;
            const size_t offset = offset_dist(rng);
            bytes[offset] = static_cast<char>(bytes[offset] ^ 0xFF);
            try
            {
                const Status status = fixture.Unpack(bytes);
                (void)status; // success or failure is fine; crashing is not
            }
            catch (const std::exception&)
            {
                // An exception escaping the library is acceptable: the CLI catches it.
            }
        }
        fixture.Cleanup();
    }


    TEST(MalformedArchive, RejectsNoneFileWithOversizedCompressedSize)
    {
        MalformedArchiveFixture fixture;
        fixture.Create();
        std::string bytes = fixture.Bytes();

        constexpr size_t kMetadataOffsetField = 96;
        constexpr size_t kMetadataSizeField = 112;
        constexpr size_t kMetadataTypeField = 120;
        constexpr size_t kMetadataChecksumField = 128;

        const size_t metadata_offset = ReadU64At(bytes, kMetadataOffsetField);
        const size_t metadata_size = ReadU64At(bytes, kMetadataSizeField);
        ASSERT_GT(metadata_size, 0U);
        ASSERT_EQ(ReadU64At(bytes, kMetadataTypeField), static_cast<uint64_t>(CompressionType::kNone))
            << "the fixture archive is expected to store metadata raw";

        size_t pos = metadata_offset;
        const size_t metadata_end = metadata_offset + metadata_size;
        const auto read_u64 = [&]()
        {
            EXPECT_LE(pos + sizeof(uint64_t), metadata_end);
            const uint64_t value = ReadU64At(bytes, pos);
            pos += sizeof(uint64_t);
            return value;
        };

        // PackFileMeta: four scalar fields, then the two name buffers.
        for (int i = 0; i < 4; ++i)
        {
            (void)read_u64();
        }
        pos += static_cast<size_t>(read_u64()); // dir_name_data
        pos += static_cast<size_t>(read_u64()); // file_name_data

        // dir_entry_records / file_entry_records: count * (key + EntryRecord).
        constexpr size_t kEntryRecordSize = 2 * sizeof(uint64_t) + 176;
        for (int map = 0; map < 2; ++map)
        {
            const uint64_t count = read_u64();
            pos += static_cast<size_t>(count) * (sizeof(uint64_t) + kEntryRecordSize);
        }

        // The three id -> vector maps: count * (key + value_count + values).
        for (int map = 0; map < 3; ++map)
        {
            const uint64_t count = read_u64();
            for (uint64_t i = 0; i < count; ++i)
            {
                (void)read_u64(); // key
                const uint64_t value_count = read_u64();
                pos += static_cast<size_t>(value_count) * sizeof(uint64_t);
            }
        }

        const uint64_t block_count = read_u64();
        ASSERT_GE(block_count, 1U);
        (void)read_u64(); // block_id
        (void)read_u64(); // dir_id
        (void)read_u64(); // block_file_offset
        const uint64_t payload_size = read_u64();
        (void)read_u64(); // block_size
        (void)read_u64(); // hash_value
        ASSERT_GT(payload_size, 1U);

        const uint64_t file_count = read_u64();
        ASSERT_GE(file_count, 1U);
        pos += static_cast<size_t>(file_count) * sizeof(uint64_t); // file_ids

        const uint64_t orig_count = read_u64();
        ASSERT_EQ(orig_count, file_count);
        const size_t orig_sizes_offset = pos;
        pos += static_cast<size_t>(orig_count) * sizeof(uint64_t);

        const uint64_t compressed_count = read_u64();
        ASSERT_EQ(compressed_count, file_count);
        const size_t compressed_sizes_offset = pos;
        pos += static_cast<size_t>(compressed_count) * sizeof(uint64_t);

        const uint64_t type_count = read_u64();
        ASSERT_EQ(type_count, file_count);
        const size_t types_offset = pos;
        pos += static_cast<size_t>(type_count);
        ASSERT_LE(pos, metadata_end);

        // Record the first file's offset so the crafted entry cannot trip the
        // offset/payload check before the kNone size check under test.
        const uint64_t offsets_count = read_u64();
        ASSERT_EQ(offsets_count, file_count);
        ASSERT_EQ(read_u64(), 0U) << "the crafted entry must be the first file in the block";

        // First file: raw storage whose declared payload is larger than the one-byte
        // buffer unpack would allocate for it.
        WriteU64At(bytes, orig_sizes_offset, 1);
        WriteU64At(bytes, compressed_sizes_offset, payload_size);
        bytes[types_offset] = static_cast<char>(CompressionType::kNone);

        const std::string metadata = bytes.substr(metadata_offset, metadata_size);
        WriteU64At(bytes, kMetadataChecksumField, XXH64(metadata.data(), metadata.size(), kHashSeed));

        const Status status = fixture.Unpack(bytes);
        ASSERT_FALSE(status);
        EXPECT_EQ(status.error().type(), ErrorType::kCorruption);
        // Rejection has to come from the kNone cross-field check, not from the size
        // check that runs after the unsafe copy. The message names the stored path.
        EXPECT_NE(status.error().err_message.find("a.txt"), std::string::npos) << status.error().message();
        EXPECT_NE(status.error().err_message.find("raw entry stored size"), std::string::npos)
            << status.error().message();
        EXPECT_NE(status.error().err_message.find("!= original size 1"), std::string::npos)
            << status.error().message();

        fixture.Cleanup();
    }

    TEST(MalformedArchive, RejectsBlockMetaThatDisagreesWithEntryIndex)
    {
        MalformedArchiveFixture fixture;
        fixture.Create();
        std::string bytes = fixture.Bytes();

        constexpr size_t kMetadataOffsetField = 96;
        constexpr size_t kMetadataSizeField = 112;
        constexpr size_t kMetadataTypeField = 120;
        constexpr size_t kMetadataChecksumField = 128;

        const size_t metadata_offset = ReadU64At(bytes, kMetadataOffsetField);
        const size_t metadata_size = ReadU64At(bytes, kMetadataSizeField);
        ASSERT_GT(metadata_size, 0U);
        ASSERT_EQ(ReadU64At(bytes, kMetadataTypeField), static_cast<uint64_t>(CompressionType::kNone));

        size_t pos = metadata_offset;
        const size_t metadata_end = metadata_offset + metadata_size;
        const auto read_u64 = [&]()
        {
            EXPECT_LE(pos + sizeof(uint64_t), metadata_end);
            const uint64_t value = ReadU64At(bytes, pos);
            pos += sizeof(uint64_t);
            return value;
        };

        // PackFileMeta: four scalar fields, then the two name buffers.
        for (int i = 0; i < 4; ++i)
        {
            (void)read_u64();
        }
        pos += static_cast<size_t>(read_u64()); // dir_name_data
        pos += static_cast<size_t>(read_u64()); // file_name_data

        constexpr size_t kEntryRecordSize = 2 * sizeof(uint64_t) + 176;
        constexpr size_t kFileOrigSizeInRecord = 176;
        const uint64_t dir_count = read_u64();
        pos += static_cast<size_t>(dir_count) * (sizeof(uint64_t) + kEntryRecordSize);
        const uint64_t file_count = read_u64();
        ASSERT_GE(file_count, 1U);
        const size_t first_record_offset = pos + sizeof(uint64_t); // skip the map key
        ASSERT_LT(first_record_offset + kEntryRecordSize, metadata_end);

        // Make the entry index claim a different original size than the block metadata.
        WriteU64At(bytes, first_record_offset + kFileOrigSizeInRecord, 0xDEADBEEFULL);

        const std::string metadata = bytes.substr(metadata_offset, metadata_size);
        WriteU64At(bytes, kMetadataChecksumField, XXH64(metadata.data(), metadata.size(), kHashSeed));

        const Status status = fixture.Unpack(bytes);
        ASSERT_FALSE(status);
        EXPECT_EQ(status.error().type(), ErrorType::kCorruption);
        EXPECT_NE(status.error().err_message.find("disagrees with the entry index"), std::string::npos)
            << status.error().message();

        fixture.Cleanup();
    }

    TEST(MalformedArchive, RejectsOverlappingAndDuplicateBlocks)
    {
        MalformedArchiveFixture fixture;
        fixture.Create();
        const std::string good = fixture.Bytes();

        constexpr size_t kMetadataOffsetField = 96;
        constexpr size_t kMetadataSizeField = 112;
        constexpr size_t kMetadataTypeField = 120;
        constexpr size_t kMetadataChecksumField = 128;

        const size_t metadata_offset = ReadU64At(good, kMetadataOffsetField);
        const size_t metadata_size = ReadU64At(good, kMetadataSizeField);
        ASSERT_EQ(ReadU64At(good, kMetadataTypeField), static_cast<uint64_t>(CompressionType::kNone));

        size_t pos = metadata_offset;
        const size_t metadata_end = metadata_offset + metadata_size;
        const auto read_u64 = [&]()
        {
            EXPECT_LE(pos + sizeof(uint64_t), metadata_end);
            const uint64_t value = ReadU64At(good, pos);
            pos += sizeof(uint64_t);
            return value;
        };

        // PackFileMeta: four scalar fields, two name buffers, two entry maps, three
        // id -> vector maps.
        for (int i = 0; i < 4; ++i)
        {
            (void)read_u64();
        }
        pos += static_cast<size_t>(read_u64());
        pos += static_cast<size_t>(read_u64());

        constexpr size_t kEntryRecordSize = 2 * sizeof(uint64_t) + 176;
        size_t file_records_start = 0;
        uint64_t file_record_count = 0;
        for (int map = 0; map < 2; ++map)
        {
            if (map == 1)
            {
                file_records_start = pos;
            }
            const uint64_t count = read_u64();
            if (map == 1)
            {
                file_record_count = count;
            }
            pos += static_cast<size_t>(count) * (sizeof(uint64_t) + kEntryRecordSize);
        }
        for (int map = 0; map < 3; ++map)
        {
            const uint64_t count = read_u64();
            for (uint64_t entry = 0; entry < count; ++entry)
            {
                (void)read_u64(); // key
                const uint64_t value_count = read_u64();
                pos += static_cast<size_t>(value_count) * sizeof(uint64_t);
            }
        }

        const uint64_t block_count = read_u64();
        ASSERT_GE(block_count, 2U);

        const auto skip_block_meta = [&]()
        {
            for (int field = 0; field < 6; ++field)
            {
                (void)read_u64();
            }
            const uint64_t file_count = read_u64();
            pos += static_cast<size_t>(file_count) * sizeof(uint64_t);
            for (int vec = 0; vec < 2; ++vec) // orig sizes, compressed sizes
            {
                const uint64_t count = read_u64();
                pos += static_cast<size_t>(count) * sizeof(uint64_t);
            }
            const uint64_t type_count = read_u64();
            pos += static_cast<size_t>(type_count);
            for (int vec = 0; vec < 2; ++vec) // offsets, hashes
            {
                const uint64_t count = read_u64();
                pos += static_cast<size_t>(count) * sizeof(uint64_t);
            }
        };

        const size_t first_block_start = pos;
        const uint64_t first_block_id = ReadU64At(good, first_block_start);
        const uint64_t first_block_offset = ReadU64At(good, first_block_start + 16);
        const uint64_t first_block_size = ReadU64At(good, first_block_start + 32);
        ASSERT_GT(first_block_size, 0U);
        skip_block_meta();
        const size_t second_block_start = pos;
        ASSERT_LT(second_block_start, metadata_end);

        const auto with_metadata_checksum = [&](std::string& patched)
        {
            const std::string metadata = patched.substr(metadata_offset, metadata_size);
            WriteU64At(patched, kMetadataChecksumField, XXH64(metadata.data(), metadata.size(), kHashSeed));
        };

        {
            std::string patched = good;
            // Point the second block at the first block's start so their ranges overlap.
            WriteU64At(patched, second_block_start + 16, first_block_offset);
            with_metadata_checksum(patched);
            const Status status = fixture.Unpack(patched);
            ASSERT_FALSE(status);
            EXPECT_EQ(status.error().type(), ErrorType::kCorruption);
            EXPECT_NE(status.error().err_message.find("data blocks overlap"), std::string::npos)
                << status.error().message();
        }
        {
            std::string patched = good;
            WriteU64At(patched, second_block_start, first_block_id);
            with_metadata_checksum(patched);
            const Status status = fixture.Unpack(patched);
            ASSERT_FALSE(status);
            EXPECT_EQ(status.error().type(), ErrorType::kCorruption);
            EXPECT_NE(status.error().err_message.find("duplicate data block id"), std::string::npos)
                << status.error().message();
        }
        {
            std::string patched = good;
            // Make the second block reference the first block's file id.
            const uint64_t first_file_id = ReadU64At(good, first_block_start + sizeof(uint64_t) * 7);
            WriteU64At(patched, second_block_start + sizeof(uint64_t) * 7, first_file_id);
            with_metadata_checksum(patched);
            const Status status = fixture.Unpack(patched);
            ASSERT_FALSE(status);
            EXPECT_EQ(status.error().type(), ErrorType::kCorruption);
            EXPECT_NE(status.error().err_message.find("disagrees with the entry index"), std::string::npos)
                << status.error().message();
        }
        {
            std::string patched = good;
            // Two distinct ids sharing one directory and one file name resolve to the
            // same output path.
            ASSERT_GE(file_record_count, 2U);
            const size_t first_record = file_records_start + sizeof(uint64_t) * 2; // count + key
            const size_t second_record = first_record + sizeof(uint64_t) + kEntryRecordSize;
            const std::string first_name_handle = good.substr(first_record, sizeof(uint64_t) * 2);
            patched.replace(second_record, sizeof(uint64_t) * 2, first_name_handle);
            const uint64_t first_dir_id = ReadU64At(good, first_block_start + sizeof(uint64_t));
            WriteU64At(patched, second_block_start + sizeof(uint64_t), first_dir_id);
            with_metadata_checksum(patched);
            const Status status = fixture.Unpack(patched);
            ASSERT_FALSE(status);
            EXPECT_EQ(status.error().type(), ErrorType::kCorruption);
            EXPECT_NE(status.error().err_message.find("duplicate file name"), std::string::npos)
                << status.error().message();
        }

        fixture.Cleanup();
    }

    TEST(UnpackBudget, RejectsFileAboveDecompressionBudget)
    {
        MalformedArchiveFixture fixture;
        fixture.Create();
        BlockStore store;
        store.SetMaxDecompressedFileSize(1);
        const Status status = store.UnPackPipeline(fixture.archive.string(), fixture.out_dir.string(), true);
        ASSERT_FALSE(status);
        EXPECT_EQ(status.error().type(), ErrorType::kCorruption);
        EXPECT_NE(status.error().err_message.find("decompression budget"), std::string::npos)
            << status.error().message();
        fixture.Cleanup();
    }

    TEST(MetadataBudget, RejectsMetadataAboveLimit)
    {
        MalformedArchiveFixture fixture;
        fixture.Create();
        BlockStore store;
        store.SetMaxMetadataSize(1);
        const Status status = store.UnPackPipeline(fixture.archive.string(), fixture.out_dir.string(), true);
        ASSERT_FALSE(status);
        EXPECT_EQ(status.error().type(), ErrorType::kCorruption);
        EXPECT_NE(status.error().err_message.find("metadata size"), std::string::npos)
            << status.error().message();
        fixture.Cleanup();
    }

    TEST(MetadataBudget, ZeroDisablesLimit)
    {
        MalformedArchiveFixture fixture;
        fixture.Create();
        BlockStore store;
        store.SetMaxMetadataSize(0);
        EXPECT_TRUE(store.UnPackPipeline(fixture.archive.string(), fixture.out_dir.string(), true));
        fixture.Cleanup();
    }

    TEST(MetadataBudget, RejectsUncompressedMetadataAboveLz4Limit)
    {
        MalformedArchiveFixture fixture;
        fixture.Create();
        std::string bytes = fixture.Bytes();
        constexpr size_t kMetadataOriginalSizeOffset = 104;
        constexpr size_t kMetadataCompressedSizeOffset = 112;
        constexpr size_t kMetadataCompressedTypeOffset = 120;
        WriteU64At(bytes, kMetadataOriginalSizeOffset, 0x80000000ULL);
        WriteU64At(bytes, kMetadataCompressedSizeOffset, 1);
        WriteU64At(bytes, kMetadataCompressedTypeOffset, static_cast<uint64_t>(CompressionType::kLZ4));
        WriteWholeFile(fixture.archive.string(), bytes);

        BlockStore store;
        store.SetMaxMetadataSize(0);
        const Status status = store.ReadPackHeaderOnly(fixture.archive.string());
        ASSERT_FALSE(status);
        EXPECT_EQ(status.error().type(), ErrorType::kCorruption);
        EXPECT_NE(status.error().err_message.find("LZ4 limit"), std::string::npos)
            << status.error().message();
        fixture.Cleanup();
    }

    TEST(MetadataBudget, RejectsStoredMetadataAboveBudget)
    {
        MalformedArchiveFixture fixture;
        fixture.Create();
        std::string bytes = fixture.Bytes();
        constexpr size_t kMetadataOriginalSizeOffset = 104;
        constexpr size_t kMetadataCompressedSizeOffset = 112;
        constexpr size_t kMetadataCompressedTypeOffset = 120;
        WriteU64At(bytes, kMetadataOriginalSizeOffset, 100);
        WriteU64At(bytes, kMetadataCompressedSizeOffset, 150);
        WriteU64At(bytes, kMetadataCompressedTypeOffset, static_cast<uint64_t>(CompressionType::kLZ4));
        WriteWholeFile(fixture.archive.string(), bytes);

        BlockStore store;
        store.SetMaxMetadataSize(120);
        const Status status = store.ReadPackHeaderOnly(fixture.archive.string());
        ASSERT_FALSE(status);
        EXPECT_EQ(status.error().type(), ErrorType::kCorruption);
        EXPECT_NE(status.error().err_message.find("stored metadata size"), std::string::npos)
            << status.error().message();
        fixture.Cleanup();
    }

    TEST(MetadataBudget, RejectsCompressedMetadataNotSmallerThanOriginal)
    {
        MalformedArchiveFixture fixture;
        fixture.Create();
        std::string bytes = fixture.Bytes();
        constexpr size_t kMetadataOriginalSizeOffset = 104;
        constexpr size_t kMetadataCompressedSizeOffset = 112;
        constexpr size_t kMetadataCompressedTypeOffset = 120;
        WriteU64At(bytes, kMetadataOriginalSizeOffset, 100);
        WriteU64At(bytes, kMetadataCompressedSizeOffset, 100);
        WriteU64At(bytes, kMetadataCompressedTypeOffset, static_cast<uint64_t>(CompressionType::kLZ4));
        WriteWholeFile(fixture.archive.string(), bytes);

        BlockStore store;
        store.SetMaxMetadataSize(0);
        const Status status = store.ReadPackHeaderOnly(fixture.archive.string());
        ASSERT_FALSE(status);
        EXPECT_EQ(status.error().type(), ErrorType::kCorruption);
        EXPECT_NE(status.error().err_message.find("not smaller"), std::string::npos)
            << status.error().message();
        fixture.Cleanup();
    }


    TEST(MalformedArchive, RejectsCyclicDirectoryGraph)
    {
        MalformedArchiveFixture fixture;
        fixture.Create();
        std::string bytes = fixture.Bytes();

        constexpr size_t kMetadataOffsetField = 96;
        constexpr size_t kMetadataSizeField = 112;
        constexpr size_t kMetadataTypeField = 120;
        constexpr size_t kMetadataChecksumField = 128;
        constexpr size_t kEntryRecordSize = 2 * sizeof(uint64_t) + 176;

        const size_t metadata_offset = ReadU64At(bytes, kMetadataOffsetField);
        const size_t metadata_size = ReadU64At(bytes, kMetadataSizeField);
        ASSERT_GT(metadata_size, 0U);
        ASSERT_EQ(ReadU64At(bytes, kMetadataTypeField), static_cast<uint64_t>(CompressionType::kNone));

        size_t pos = metadata_offset;
        const size_t metadata_end = metadata_offset + metadata_size;
        const auto read_u64 = [&]()
        {
            EXPECT_LE(pos + sizeof(uint64_t), metadata_end);
            const uint64_t value = ReadU64At(bytes, pos);
            pos += sizeof(uint64_t);
            return value;
        };

        // PackFileMeta: four scalars, two name buffers, then the two entry maps.
        for (int i = 0; i < 4; ++i)
        {
            (void)read_u64();
        }
        pos += static_cast<size_t>(read_u64()); // dir_name_data
        pos += static_cast<size_t>(read_u64()); // file_name_data
        for (int map = 0; map < 2; ++map)
        {
            const uint64_t count = read_u64();
            pos += static_cast<size_t>(count) * (sizeof(uint64_t) + kEntryRecordSize);
        }

        // Patch the root's first child into a self-cycle, then make the checksum valid
        // so the archive reaches the directory-graph validation.
        const uint64_t map_count = read_u64();
        bool patched = false;
        for (uint64_t entry = 0; entry < map_count; ++entry)
        {
            const entry_id_t parent = read_u64();
            const uint64_t child_count = read_u64();
            if (parent == kRootDirId && child_count > 0)
            {
                WriteU64At(bytes, pos, kRootDirId);
                patched = true;
                break;
            }
            pos += static_cast<size_t>(child_count) * sizeof(uint64_t);
        }
        ASSERT_TRUE(patched);

        const std::string metadata = bytes.substr(metadata_offset, metadata_size);
        WriteU64At(bytes, kMetadataChecksumField, XXH64(metadata.data(), metadata.size(), kHashSeed));

        const Status status = fixture.Unpack(bytes);
        ASSERT_FALSE(status);
        EXPECT_EQ(status.error().type(), ErrorType::kCorruption);
        EXPECT_NE(status.error().err_message.find("directory graph"), std::string::npos)
            << status.error().message();
        fixture.Cleanup();
    }

    TEST(DirectoryGraph, DeepTreeUnpacksButDoesNotRender)
    {
        const fs::path root{"deep_directory_graph_test"};
        const fs::path source = root / "source";
        const fs::path archive = root / "deep.ctar";
        const fs::path out = root / "out";
        fs::remove_all(root);
        fs::create_directories(source);
        fs::path deep = source;
        for (size_t i = 0; i < kMaxDirectoryDepth + 2; ++i)
        {
            deep /= "d";
            fs::create_directory(deep);
        }
        std::ofstream(deep / "f.txt") << "x";

        BlockStore packer;
        ASSERT_TRUE(packer.Scan(source.string()));
        ASSERT_TRUE(packer.PackPipeline(archive.string()));

        // Depth is not an archive invariant: unpack must restore the valid tree.
        BlockStore unpacker;
        ASSERT_TRUE(unpacker.UnPackPipeline(archive.string(), out.string(), true));
        EXPECT_TRUE(fs::exists(out / source / fs::relative(deep, source) / "f.txt"));

        // The recursive renderer rejects the deep tree instead of overflowing.
        BlockStore reader;
        ASSERT_TRUE(reader.RestoreBlocksFromPack(archive.string()));
        std::ostringstream rendered;
        const Status status = reader.RenderDirectoryTree(rendered);
        ASSERT_FALSE(status);
        EXPECT_EQ(status.error().type(), ErrorType::kCorruption);
        EXPECT_NE(status.error().err_message.find("depth"), std::string::npos);

        fs::remove_all(root);
    }

    TEST(MalformedArchive, ArchiveReaderRejectsFileNameWithSeparator)
    {
        MalformedArchiveFixture fixture;
        fixture.Create();
        std::string bytes = fixture.Bytes();

        constexpr size_t kMetadataOffsetField = 96;
        constexpr size_t kMetadataSizeField = 112;
        constexpr size_t kMetadataTypeField = 120;
        constexpr size_t kMetadataChecksumField = 128;
        const size_t metadata_offset = ReadU64At(bytes, kMetadataOffsetField);
        const size_t metadata_size = ReadU64At(bytes, kMetadataSizeField);
        ASSERT_EQ(ReadU64At(bytes, kMetadataTypeField), static_cast<uint64_t>(CompressionType::kNone));

        // PackFileMeta: four scalars, dir_name_data, file_name_data.
        size_t pos = metadata_offset;
        for (int i = 0; i < 4; ++i)
        {
            pos += sizeof(uint64_t);
        }
        const uint64_t dir_len = ReadU64At(bytes, pos);
        pos += sizeof(uint64_t) + static_cast<size_t>(dir_len);
        const uint64_t file_len = ReadU64At(bytes, pos);
        pos += sizeof(uint64_t);
        const size_t file_data_start = pos;

        const size_t dot = bytes.find('.', file_data_start);
        ASSERT_LT(dot, file_data_start + static_cast<size_t>(file_len));
        bytes[dot] = '/';

        const std::string metadata = bytes.substr(metadata_offset, metadata_size);
        WriteU64At(bytes, kMetadataChecksumField, XXH64(metadata.data(), metadata.size(), kHashSeed));
        WriteWholeFile(fixture.archive.string(), bytes);

        auto reader = ArchiveReader::Open(fixture.archive.string());
        ASSERT_FALSE(reader);
        EXPECT_EQ(reader.error().code, ErrorCode::kCorruption);
        EXPECT_NE(reader.error().message.find("invalid file name"), std::string::npos) << reader.error().message;

        fixture.Cleanup();
    }

    TEST(MalformedArchive, ArchiveReaderRejectsDirectoryEscapingRoot)
    {
        MalformedArchiveFixture fixture;
        fixture.Create();
        std::string bytes = fixture.Bytes();

        constexpr size_t kMetadataOffsetField = 96;
        constexpr size_t kMetadataSizeField = 112;
        constexpr size_t kMetadataTypeField = 120;
        constexpr size_t kMetadataChecksumField = 128;
        const size_t metadata_offset = ReadU64At(bytes, kMetadataOffsetField);
        const size_t metadata_size = ReadU64At(bytes, kMetadataSizeField);
        ASSERT_EQ(ReadU64At(bytes, kMetadataTypeField), static_cast<uint64_t>(CompressionType::kNone));

        size_t pos = metadata_offset;
        for (int i = 0; i < 4; ++i)
        {
            pos += sizeof(uint64_t);
        }
        const uint64_t dir_len = ReadU64At(bytes, pos);
        pos += sizeof(uint64_t);
        const size_t dir_data_start = pos;
        ASSERT_GE(dir_len, 3U);

        // The last directory name is "sub"; make the stored path end in "/../".
        ASSERT_EQ(bytes.substr(dir_data_start + static_cast<size_t>(dir_len) - 3, 3), "sub");
        bytes[dir_data_start + static_cast<size_t>(dir_len) - 3] = '.';
        bytes[dir_data_start + static_cast<size_t>(dir_len) - 2] = '.';
        bytes[dir_data_start + static_cast<size_t>(dir_len) - 1] = '/';

        const std::string metadata = bytes.substr(metadata_offset, metadata_size);
        WriteU64At(bytes, kMetadataChecksumField, XXH64(metadata.data(), metadata.size(), kHashSeed));
        WriteWholeFile(fixture.archive.string(), bytes);

        auto reader = ArchiveReader::Open(fixture.archive.string());
        ASSERT_FALSE(reader);
        EXPECT_EQ(reader.error().code, ErrorCode::kCorruption);
        EXPECT_NE(reader.error().message.find("escapes the archive root"), std::string::npos)
            << reader.error().message;

        fixture.Cleanup();
    }

    namespace
    {
        struct AtomicPackFixture
        {
            fs::path root{"atomic_pack_test"};
            fs::path source{root / "source"};
            fs::path empty{root / "empty"};
            fs::path archive{root / "out.ctar"};

            void Create()
            {
                fs::remove_all(root);
                fs::create_directories(source);
                fs::create_directories(empty);
                WriteWholeFile((source / "a.txt").string(), "hello");

                BlockStore store;
                ASSERT_TRUE(store.Scan(source.string()));
                ASSERT_TRUE(store.PackPipeline(archive.string()));
            }

            [[nodiscard]] std::vector<std::string> TempFiles() const
            {
                std::vector<std::string> temps;
                for (const auto& entry : fs::directory_iterator(root))
                {
                    if (entry.path().filename().string().find(".tmp.") != std::string::npos)
                    {
                        temps.push_back(entry.path().string());
                    }
                }
                return temps;
            }

            void Cleanup() const { fs::remove_all(root); }
        };
    } // namespace

    TEST(AtomicPack, ManyWorkersFailureReturnsAndLeavesNoArchive)
    {
        const fs::path root{"atomic_pack_many_workers"};
        const fs::path source = root / "source";
        const fs::path archive = root / "out.ctar";
        fs::remove_all(root);
        fs::create_directories(source);
        // One block per directory, so the 64 workers compete for the 32 pooled
        // buffers and cancellation has to wake the blocked ones.
        for (int i = 0; i < 64; ++i)
        {
            const fs::path dir = source / std::format("d{}", i);
            fs::create_directory(dir);
            std::ofstream(dir / "a.txt") << "hello";
        }

        BlockStore store(64, CompressionConfig{});
        ASSERT_TRUE(store.Scan(source.string()));
        fs::remove(source / "d0" / "a.txt");
        const Status status = store.PackPipeline(archive.string(), true);
        ASSERT_FALSE(status);
        EXPECT_FALSE(fs::exists(archive));

        fs::remove_all(root);
    }

    TEST(AtomicPack, FailingPackKeepsExistingArchive)
    {
        AtomicPackFixture fixture;
        fixture.Create();
        const std::string before = ReadWholeFile(fixture.archive.string());

        // An empty tree fails before any block is written.
        BlockStore store;
        ASSERT_TRUE(store.Scan(fixture.empty.string()));
        const Status status = store.PackPipeline(fixture.archive.string(), true);
        ASSERT_FALSE(status);

        EXPECT_EQ(ReadWholeFile(fixture.archive.string()), before);
        EXPECT_TRUE(fixture.TempFiles().empty());

        fixture.Cleanup();
    }

    TEST(AtomicPack, MidPackFailureKeepsExistingArchive)
    {
        AtomicPackFixture fixture;
        fixture.Create();
        const std::string before = ReadWholeFile(fixture.archive.string());

        // Scan records the file, then it disappears before the pack task reads it.
        BlockStore store;
        ASSERT_TRUE(store.Scan(fixture.source.string()));
        fs::remove(fixture.source / "a.txt");
        const Status status = store.PackPipeline(fixture.archive.string(), true);
        ASSERT_FALSE(status);

        EXPECT_EQ(ReadWholeFile(fixture.archive.string()), before);
        EXPECT_TRUE(fixture.TempFiles().empty());

        fixture.Cleanup();
    }

    TEST(AtomicPack, NoForceDoesNotReplaceExistingArchive)
    {
        AtomicPackFixture fixture;
        fixture.Create();
        const std::string before = ReadWholeFile(fixture.archive.string());

        BlockStore store;
        ASSERT_TRUE(store.Scan(fixture.source.string()));
        const Status status = store.PackPipeline(fixture.archive.string(), false);
        ASSERT_FALSE(status);

        EXPECT_EQ(ReadWholeFile(fixture.archive.string()), before);
        EXPECT_TRUE(fixture.TempFiles().empty());

        fixture.Cleanup();
    }

    TEST(AtomicPack, SuccessfulPackReplacesExistingArchive)
    {
        AtomicPackFixture fixture;
        fixture.Create();
        WriteWholeFile((fixture.source / "a.txt").string(), "replaced");

        BlockStore store;
        ASSERT_TRUE(store.Scan(fixture.source.string()));
        ASSERT_TRUE(store.PackPipeline(fixture.archive.string(), true));

        auto reader = ArchiveReader::Open(fixture.archive.string());
        ASSERT_TRUE(reader) << reader.error().message;
        auto data = reader->ReadFile("/a.txt");
        ASSERT_TRUE(data);
        EXPECT_EQ(data.value()->view(), "replaced");
        EXPECT_TRUE(fixture.TempFiles().empty());

        fixture.Cleanup();
    }

    TEST(AtomicPack, BrokenSymlinkRequiresForce)
    {
        AtomicPackFixture fixture;
        fixture.Create();
        fs::remove(fixture.archive);
        fs::create_symlink(fixture.root / "missing-target", fixture.archive);

        BlockStore store;
        ASSERT_TRUE(store.Scan(fixture.source.string()));
        const Status status = store.PackPipeline(fixture.archive.string(), false);
        ASSERT_FALSE(status);
        EXPECT_TRUE(fs::is_symlink(fixture.archive));
        EXPECT_TRUE(fixture.TempFiles().empty());

        // --force replaces the symlink itself, not the file it pointed at.
        BlockStore forced;
        ASSERT_TRUE(forced.Scan(fixture.source.string()));
        ASSERT_TRUE(forced.PackPipeline(fixture.archive.string(), true));
        EXPECT_FALSE(fs::is_symlink(fixture.archive));
        EXPECT_FALSE(fs::exists(fixture.root / "missing-target"));
        EXPECT_TRUE(fixture.TempFiles().empty());

        fixture.Cleanup();
    }

    namespace
    {
        struct UnpackPolicyFixture
        {
            fs::path root{"unpack_policy_test"};
            fs::path source_dir{root / "source"};
            fs::path archive{root / "source.ctar"};
            fs::path out_dir{root / "out"};

            void Create()
            {
                fs::remove_all(root);
                fs::create_directories(source_dir);
                std::ofstream(source_dir / "a.txt") << "hello";
                BlockStore store;
                ASSERT_TRUE(store.Scan(source_dir.string()));
                ASSERT_TRUE(store.PackPipeline(archive.string()));
            }

            [[nodiscard]] fs::path ExtractedFile() const
            {
                // The archive stores the path that was passed to Scan, relative to out_dir.
                return out_dir / source_dir / "a.txt";
            }

            void Cleanup() const { fs::remove_all(root); }
        };

        struct UnpackSymlinkFixture
        {
            fs::path root{"unpack_symlink_test"};
            fs::path source_dir{root / "source"};
            fs::path archive{root / "source.ctar"};
            fs::path out_dir{root / "out"};
            fs::path victim_dir{root / "victim"};

            void Create()
            {
                fs::remove_all(root);
                fs::create_directories(source_dir / "sub");
                std::ofstream(source_dir / "sub" / "f.txt") << "hello";
                std::ofstream(source_dir / "top.txt") << "top";
                BlockStore store;
                ASSERT_TRUE(store.Scan(source_dir.string()));
                ASSERT_TRUE(store.PackPipeline(archive.string()));
                fs::create_directories(victim_dir);
            }

            // The archive records source_dir as it was passed to Scan; extraction
            // mirrors that path below out_dir.
            [[nodiscard]] fs::path OutSourceDir() const { return out_dir / source_dir; }

            void Cleanup() const { fs::remove_all(root); }
        };

        struct PreflightCleanupFixture
        {
            fs::path root{"preflight_cleanup_test"};
            fs::path source_dir{root / "source"};
            fs::path archive{root / "source.ctar"};
            fs::path out_dir{root / "out"};
            fs::path common_file{root / "common.txt"};

            void Create()
            {
                fs::remove_all(root);
                fs::create_directories(source_dir);
                std::ofstream(source_dir / "a_extra.txt") << "extra";
                std::ofstream(source_dir / "middle.txt") << "middle";
                std::ofstream(source_dir / "z_collide.txt") << "collide";
                BlockStore store;
                ASSERT_TRUE(store.Scan(source_dir.string()));
                ASSERT_TRUE(store.PackPipeline(archive.string()));
                std::ofstream(common_file) << "old";
            }

            [[nodiscard]] fs::path OutSourceDir() const { return out_dir / source_dir; }

            void Cleanup() const { fs::remove_all(root); }
        };
    } // namespace

    TEST(UnpackPolicy, RefusesNonEmptyOutputWithoutForce)
    {
        UnpackPolicyFixture fixture;
        fixture.Create();
        fs::create_directories(fixture.out_dir);
        std::ofstream(fixture.out_dir / "mine.txt") << "keep me";

        {
            BlockStore store;
            const Status status = store.UnPackPipeline(fixture.archive.string(), fixture.out_dir.string());
            EXPECT_FALSE(status);
            if (!status)
            {
                EXPECT_NE(status.error().message().find("not empty"), std::string::npos);
            }
        }
        EXPECT_TRUE(fs::exists(fixture.out_dir / "mine.txt"));
        EXPECT_FALSE(fs::exists(fixture.ExtractedFile()));

        // With --force the same destination is allowed, and a conflicting file is replaced.
        fs::create_directories(fixture.ExtractedFile().parent_path());
        std::ofstream(fixture.ExtractedFile()) << "old";
        {
            BlockStore store;
            ASSERT_TRUE(store.UnPackPipeline(fixture.archive.string(), fixture.out_dir.string(), /*force=*/true));
        }
        EXPECT_TRUE(fs::exists(fixture.out_dir / "mine.txt"));
        EXPECT_EQ(ReadWholeFile(fixture.ExtractedFile().string()), "hello");
        fixture.Cleanup();
    }

    TEST(UnpackPolicy, AllowsEmptyOutputWithoutForce)
    {
        UnpackPolicyFixture fixture;
        fixture.Create();
        // Only empty directories: they do not count as content and must survive.
        fs::create_directories(fixture.out_dir / "pre_existing_empty_dir");

        {
            BlockStore store;
            ASSERT_TRUE(store.UnPackPipeline(fixture.archive.string(), fixture.out_dir.string()));
        }
        EXPECT_TRUE(fs::is_directory(fixture.out_dir / "pre_existing_empty_dir"));
        EXPECT_EQ(ReadWholeFile(fixture.ExtractedFile().string()), "hello");
        fixture.Cleanup();
    }

    TEST(UnpackPolicy, CleansUpAfterFailure)
    {
        UnpackPolicyFixture fixture;
        fixture.Create();

        // Corrupt the first payload byte so the per-file hash check fails.
        std::string bytes = ReadWholeFile(fixture.archive.string());
        const size_t payload_offset = ReadU64At(bytes, 64);
        ASSERT_LT(payload_offset, bytes.size());
        bytes[payload_offset] = static_cast<char>(bytes[payload_offset] ^ 0xFF);
        WriteWholeFile(fixture.archive.string(), bytes);

        // (a) destination absent: stays absent
        {
            BlockStore store;
            EXPECT_FALSE(store.UnPackPipeline(fixture.archive.string(), fixture.out_dir.string()));
        }
        EXPECT_FALSE(fs::exists(fixture.out_dir));

        // (b) destination exists with an empty directory: the directory survives,
        //     nothing else is left behind
        fs::create_directories(fixture.out_dir / "pre_existing_empty_dir");
        {
            BlockStore store;
            EXPECT_FALSE(store.UnPackPipeline(fixture.archive.string(), fixture.out_dir.string()));
        }
        EXPECT_TRUE(fs::is_directory(fixture.out_dir / "pre_existing_empty_dir"));
        EXPECT_FALSE(fs::exists(fixture.out_dir / fixture.source_dir));
        EXPECT_FALSE(fs::exists(fixture.ExtractedFile()));
        fixture.Cleanup();
    }

    TEST(UnpackSymlink, RefusesDirectoryComponentSymlink)
    {
        UnpackSymlinkFixture fixture;
        fixture.Create();
        fs::create_directories(fixture.OutSourceDir());
        std::error_code ec;
        fs::create_directory_symlink(fs::absolute(fixture.victim_dir), fixture.OutSourceDir() / "sub", ec);
        ASSERT_FALSE(ec) << ec.message();

        {
            BlockStore store;
            const Status status =
                store.UnPackPipeline(fixture.archive.string(), fixture.out_dir.string(), /*force=*/true);
            EXPECT_FALSE(status);
            if (!status)
            {
                EXPECT_NE(status.error().message().find("symlink"), std::string::npos) << status.error().message();
            }
        }
        EXPECT_FALSE(fs::exists(fixture.victim_dir / "f.txt"));
        EXPECT_TRUE(fs::is_symlink(fixture.OutSourceDir() / "sub"));
        fixture.Cleanup();
    }

    TEST(UnpackSymlink, RefusesFileSymlink)
    {
        UnpackSymlinkFixture fixture;
        fixture.Create();
        fs::create_directories(fixture.OutSourceDir());
        const fs::path victim_file = fixture.victim_dir / "top.txt";
        std::ofstream(victim_file) << "safe";
        std::error_code ec;
        fs::create_symlink(fs::absolute(victim_file), fixture.OutSourceDir() / "top.txt", ec);
        ASSERT_FALSE(ec) << ec.message();

        {
            BlockStore store;
            const Status status =
                store.UnPackPipeline(fixture.archive.string(), fixture.out_dir.string(), /*force=*/true);
            EXPECT_FALSE(status);
            if (!status)
            {
                EXPECT_NE(status.error().message().find("symlink"), std::string::npos) << status.error().message();
            }
        }
        EXPECT_EQ(ReadWholeFile(victim_file.string()), "safe");
        fixture.Cleanup();
    }

    TEST(UnpackSymlink, AllowsSymlinkedOutputRoot)
    {
        UnpackSymlinkFixture fixture;
        fixture.Create();
        const fs::path real_out = fixture.root / "real_out";
        const fs::path out_link = fixture.root / "out_link";
        fs::create_directories(real_out);
        std::error_code ec;
        fs::create_directory_symlink(fs::absolute(real_out), out_link, ec);
        ASSERT_FALSE(ec) << ec.message();

        {
            BlockStore store;
            ASSERT_TRUE(store.UnPackPipeline(fixture.archive.string(), out_link.string()));
        }
        EXPECT_EQ(ReadWholeFile((real_out / fixture.source_dir / "top.txt").string()), "top");
        fixture.Cleanup();
    }

    TEST(UnpackSymlink, RefusesFifoWithForce)
    {
        UnpackSymlinkFixture fixture;
        fixture.Create();
        fs::create_directories(fixture.OutSourceDir());
        const fs::path fifo = fixture.OutSourceDir() / "top.txt";
        ASSERT_EQ(::mkfifo(fifo.c_str(), 0600), 0);
        // A reader makes O_WRONLY|O_NONBLOCK succeed; the fstat() regular-file check
        // must reject the FIFO instead of writing into it.
        const int reader = ::open(fifo.c_str(), O_RDONLY | O_NONBLOCK);
        ASSERT_GE(reader, 0);

        // A blocking regression terminates the test instead of hanging the suite.
        ::alarm(10);
        {
            BlockStore store;
            const Status status =
                store.UnPackPipeline(fixture.archive.string(), fixture.out_dir.string(), /*force=*/true);
            EXPECT_FALSE(status);
            if (!status)
            {
                EXPECT_NE(status.error().message().find("non-regular"), std::string::npos) << status.error().message();
            }
        }
        ::alarm(0);
        ASSERT_EQ(::close(reader), 0);
        fixture.Cleanup();
    }

    TEST(UnpackPolicy, CreatesMissingOutputParents)
    {
        UnpackSymlinkFixture fixture;
        fixture.Create();
        const fs::path out = fixture.root / "nested" / "out";

        {
            BlockStore store;
            ASSERT_TRUE(store.UnPackPipeline(fixture.archive.string(), out.string()));
        }
        EXPECT_EQ(ReadWholeFile((out / fixture.source_dir / "top.txt").string()), "top");
        fixture.Cleanup();
    }

    TEST(UnpackSymlink, LeavesBrokenOutputSymlinkAlone)
    {
        UnpackSymlinkFixture fixture;
        fixture.Create();
        const fs::path out_link = fixture.root / "out_link";
        std::error_code ec;
        fs::create_symlink(fs::absolute(fixture.root / "missing"), out_link, ec);
        ASSERT_FALSE(ec) << ec.message();

        {
            BlockStore store;
            EXPECT_FALSE(store.UnPackPipeline(fixture.archive.string(), out_link.string()));
        }
        EXPECT_TRUE(fs::is_symlink(out_link));
        fixture.Cleanup();
    }

    TEST(UnpackMemoryBudget, TinyBudgetStillUnpacks)
    {
        UnpackSymlinkFixture fixture;
        fixture.Create();
        {
            BlockStore store;
            // Every block is larger than the budget, so each one must run alone.
            store.SetMaxUnpackMemory(1);
            ASSERT_TRUE(store.UnPackPipeline(fixture.archive.string(), fixture.out_dir.string()));
        }
        EXPECT_EQ(ReadWholeFile((fixture.out_dir / fixture.source_dir / "top.txt").string()), "top");
        EXPECT_EQ(ReadWholeFile((fixture.out_dir / fixture.source_dir / "sub" / "f.txt").string()), "hello");
        fixture.Cleanup();
    }

    TEST(UnpackIdentity, DetectsHardLinkedOutputPaths)
    {
        UnpackSymlinkFixture fixture;
        fixture.Create();
        fs::create_directories(fixture.OutSourceDir() / "sub");

        const fs::path common_file = fixture.root / "common.txt";
        std::ofstream(common_file) << "old";
        std::error_code link_ec;
        fs::create_hard_link(common_file, fixture.OutSourceDir() / "top.txt", link_ec);
        ASSERT_FALSE(link_ec) << link_ec.message();
        fs::create_hard_link(common_file, fixture.OutSourceDir() / "sub" / "f.txt", link_ec);
        ASSERT_FALSE(link_ec) << link_ec.message();

        BlockStore store;
        const Status status = store.UnPackPipeline(fixture.archive.string(), fixture.out_dir.string(), true);
        EXPECT_FALSE(status);
        if (!status)
        {
            EXPECT_NE(status.error().message().find("collides"), std::string::npos) << status.error().message();
        }
        // The preflight must reject the collision before truncating or writing either
        // path, so the pre-existing hard-linked content is unchanged.
        EXPECT_EQ(ReadWholeFile(common_file.string()), "old");
        fixture.Cleanup();
    }

    TEST(UnpackIdentity, CleansFilesCreatedByPreflightOnFailure)
    {
        PreflightCleanupFixture fixture;
        fixture.Create();
        fs::create_directories(fixture.OutSourceDir());

        std::error_code link_ec;
        fs::create_hard_link(fixture.common_file, fixture.OutSourceDir() / "middle.txt", link_ec);
        ASSERT_FALSE(link_ec) << link_ec.message();
        fs::create_hard_link(fixture.common_file, fixture.OutSourceDir() / "z_collide.txt", link_ec);
        ASSERT_FALSE(link_ec) << link_ec.message();

        BlockStore store;
        const Status status = store.UnPackPipeline(fixture.archive.string(), fixture.out_dir.string(), true);
        EXPECT_FALSE(status);
        if (!status)
        {
            EXPECT_NE(status.error().message().find("collides"), std::string::npos) << status.error().message();
        }
        EXPECT_EQ(ReadWholeFile(fixture.common_file.string()), "old");
        // a_extra.txt was missing before the run; the failed preflight created it and
        // must remove it again.
        EXPECT_FALSE(fs::exists(fixture.OutSourceDir() / "a_extra.txt"));
        fixture.Cleanup();
    }

    TEST(ArchivePath, PacksAndUnpacksDotRoot)
    {
        struct CwdGuard
        {
            fs::path original;
            ~CwdGuard()
            {
                std::error_code ec;
                fs::current_path(original, ec);
            }
        } cwd_guard{fs::current_path()};

        const fs::path root{"dot_root_test"};
        const fs::path source = root / "source";
        const fs::path archive = fs::absolute(root / "dot.ctar");
        const fs::path out = fs::absolute(root / "out");
        fs::remove_all(root);
        fs::create_directories(source / "sub");
        std::ofstream(source / "top.txt") << "top";
        std::ofstream(source / "sub" / "f.txt") << "hello";

        std::error_code chdir_ec;
        fs::current_path(source, chdir_ec);
        ASSERT_FALSE(chdir_ec) << chdir_ec.message();
        {
            BlockStore store;
            ASSERT_TRUE(store.Scan("."));
            ASSERT_TRUE(store.PackPipeline(archive.string()));
        }
        fs::current_path(cwd_guard.original, chdir_ec);
        ASSERT_FALSE(chdir_ec) << chdir_ec.message();

        {
            BlockStore store;
            ASSERT_TRUE(store.UnPackPipeline(archive.string(), out.string()));
        }
        EXPECT_EQ(ReadWholeFile((out / "top.txt").string()), "top");
        EXPECT_EQ(ReadWholeFile((out / "sub" / "f.txt").string()), "hello");
        fs::remove_all(root);
    }

    TEST(PackPolicy, RefusesToOverwriteArchiveWithoutForce)
    {
        UnpackPolicyFixture fixture;
        fs::remove_all(fixture.root);
        fs::create_directories(fixture.source_dir);
        std::ofstream(fixture.source_dir / "a.txt") << "hello";
        std::ofstream(fixture.archive) << "old archive";

        {
            BlockStore store;
            ASSERT_TRUE(store.Scan(fixture.source_dir.string()));
            const Status status = store.PackPipeline(fixture.archive.string());
            EXPECT_FALSE(status);
            if (!status)
            {
                EXPECT_NE(status.error().message().find("already exists"), std::string::npos);
            }
        }
        EXPECT_EQ(ReadWholeFile(fixture.archive.string()), "old archive");

        {
            BlockStore store;
            ASSERT_TRUE(store.Scan(fixture.source_dir.string()));
            ASSERT_TRUE(store.PackPipeline(fixture.archive.string(), /*force=*/true));
        }
        EXPECT_GT(ReadWholeFile(fixture.archive.string()).size(), 16U);
        fixture.Cleanup();
    }


    TEST(PackLayout, BlocksAreNotPadded)
    {
        const fs::path root("pack_layout_test");
        const fs::path tree = root / "tree";
        fs::remove_all(root);
        for (int i = 0; i < 200; ++i)
        {
            const fs::path dir = tree / ("d" + std::to_string(i));
            fs::create_directories(dir);
            std::ofstream(dir / "f.txt") << "x";
        }
        const fs::path archive = root / "tree.ctar";
        {
            BlockStore store;
            ASSERT_TRUE(store.Scan(tree.string()));
            ASSERT_TRUE(store.PackPipeline(archive.string()));
        }
        // 200 blocks with a 1-byte payload. Padding every block to 4 KiB would add
        // ~800 KiB; the metadata itself is only ~124 KiB.
        EXPECT_LT(fs::file_size(archive), 200 * 1024);
        fs::remove_all(root);
    }

    TEST(PackLayout, CompressesMetadataAboveThreshold)
    {
        const fs::path root("metadata_compression_test");
        const fs::path tree = root / "tree";
        fs::remove_all(root);
        fs::create_directories(tree);
        for (int i = 0; i < 5000; ++i)
        {
            std::ofstream(tree / ("file_" + std::to_string(i) + ".txt")) << "x";
        }
        const fs::path archive = root / "tree.ctar";
        {
            BlockStore store;
            ASSERT_TRUE(store.Scan(tree.string()));
            ASSERT_TRUE(store.PackPipeline(archive.string()));
        }
        {
            BlockStore reader;
            ASSERT_TRUE(reader.ReadPackHeaderOnly(archive.string()));
            const auto& header = reader.GetPackHeader();
            EXPECT_GT(header.metadata_original_size, kMetadataCompressionThreshold);
            EXPECT_EQ(header.metadata_compressed_type, static_cast<uint64_t>(CompressionType::kLZ4));
            EXPECT_LT(header.metadata_compressed_size, header.metadata_original_size);
        }
        const fs::path out = root / "out";
        {
            BlockStore reader;
            ASSERT_TRUE(reader.UnPackPipeline(archive.string(), out.string()));
        }
        EXPECT_TRUE(fs::exists(out / tree / "file_0.txt"));
        EXPECT_TRUE(fs::exists(out / tree / "file_4999.txt"));
        fs::remove_all(root);
    }

    TEST(PackMetadata, PlanUsesCompressedOnlyWhenSmaller)
    {
        constexpr uint64_t kRaw = 4 * 1024 * 1024;
        constexpr uint64_t kLz4 = static_cast<uint64_t>(CompressionType::kLZ4);
        constexpr uint64_t kNone = static_cast<uint64_t>(CompressionType::kNone);

        const auto compressed = PlanMetadataStorage(kRaw, kRaw - 1, kLz4);
        EXPECT_TRUE(compressed.use_compressed);
        EXPECT_EQ(compressed.stored_size, kRaw - 1);
        EXPECT_EQ(compressed.header_size, kRaw - 1);
        EXPECT_EQ(compressed.header_type, kLz4);

        // Compression failure (0) and no-shrink results fall back to the raw bytes.
        for (const uint64_t size : {uint64_t{0}, kRaw, kRaw + 1})
        {
            const auto fallback = PlanMetadataStorage(kRaw, size, kLz4);
            EXPECT_FALSE(fallback.use_compressed);
            EXPECT_EQ(fallback.stored_size, kRaw);
            EXPECT_EQ(fallback.header_size, kRaw);
            EXPECT_EQ(fallback.header_type, kNone);
        }
    }

} // namespace ctar

int main(int argc, char** argv)
{
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
