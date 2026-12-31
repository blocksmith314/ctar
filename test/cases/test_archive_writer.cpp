#include <fstream>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include <ctar/reader.h>
#include <ctar/writer.h>

#include "src/core/api_error.h"
#include "src/core/block_store.h"
#include "src/core/options.h"

namespace ctar
{

    namespace
    {
        void WriteTestFile(const std::string& path, const std::string& data)
        {
            std::ofstream out(path, std::ios::binary | std::ios::trunc);
            out.write(data.data(), static_cast<std::streamsize>(data.size()));
        }

        struct ArchiveWriterFixture
        {
            fs::path root{"archive_writer_test"};
            fs::path source{root / "source"};
            fs::path empty{root / "empty"};
            fs::path archive{root / "out.ctar"};

            void Create()
            {
                fs::remove_all(root);
                fs::create_directories(source / "sub");
                fs::create_directories(empty);
                WriteTestFile((source / "a.txt").string(), "hello");
                WriteTestFile((source / "empty.bin").string(), "");
                WriteTestFile((source / "sub" / "b.txt").string(), "world");
                WriteTestFile((source / ".DS_Store").string(), "junk");
            }

            void Cleanup() const { fs::remove_all(root); }
        };
    } // namespace

    TEST(ArchiveWriter, PacksTreeAndStatsMatchHeader)
    {
        ArchiveWriterFixture fixture;
        fixture.Create();

        WriterOptions options;
        options.threads = 2;
        auto stats = Pack(fixture.source.string(), fixture.archive.string(), options);
        ASSERT_TRUE(stats) << stats.error().message;
        EXPECT_EQ(stats->file_count, 3U);
        EXPECT_EQ(stats->directory_count, 2U);
        EXPECT_EQ(stats->block_count, 2U);
        EXPECT_EQ(stats->original_bytes, 10U);
        EXPECT_EQ(stats->stored_bytes, fs::file_size(fixture.archive));

        auto reader = ArchiveReader::Open(fixture.archive.string());
        ASSERT_TRUE(reader) << reader.error().message;
        auto entries = reader->List("/", true);
        ASSERT_TRUE(entries) << entries.error().message;
        std::vector<std::string> paths;
        for (const auto& entry : entries.value())
        {
            paths.push_back(entry.path);
        }
        EXPECT_EQ(paths, (std::vector<std::string>{"/a.txt", "/empty.bin", "/sub", "/sub/b.txt"}));

        auto data = reader->ReadFile("/a.txt");
        ASSERT_TRUE(data) << data.error().message;
        EXPECT_EQ(data.value()->view(), "hello");

        fixture.Cleanup();
    }

    TEST(ArchiveWriter, IncludesJunkWhenFilterDisabled)
    {
        ArchiveWriterFixture fixture;
        fixture.Create();

        WriterOptions options;
        options.threads = 2;
        options.filter_junk = false;
        auto stats = Pack(fixture.source.string(), fixture.archive.string(), options);
        ASSERT_TRUE(stats) << stats.error().message;
        EXPECT_EQ(stats->file_count, 4U);

        auto reader = ArchiveReader::Open(fixture.archive.string());
        ASSERT_TRUE(reader) << reader.error().message;
        auto data = reader->ReadFile("/.DS_Store");
        ASSERT_TRUE(data) << data.error().message;
        EXPECT_EQ(data.value()->view(), "junk");

        fixture.Cleanup();
    }

    TEST(ArchiveWriter, ForceSemantics)
    {
        ArchiveWriterFixture fixture;
        fixture.Create();

        WriterOptions options;
        options.threads = 2;
        ASSERT_TRUE(Pack(fixture.source.string(), fixture.archive.string(), options));

        auto again = Pack(fixture.source.string(), fixture.archive.string(), options);
        ASSERT_FALSE(again);
        EXPECT_EQ(again.error().code, ErrorCode::kIo);

        WriteTestFile((fixture.source / "a.txt").string(), "replaced");
        options.force = true;
        ASSERT_TRUE(Pack(fixture.source.string(), fixture.archive.string(), options));

        auto reader = ArchiveReader::Open(fixture.archive.string());
        ASSERT_TRUE(reader) << reader.error().message;
        auto data = reader->ReadFile("/a.txt");
        ASSERT_TRUE(data) << data.error().message;
        EXPECT_EQ(data.value()->view(), "replaced");

        fixture.Cleanup();
    }

    TEST(ArchiveWriter, CompressionOptions)
    {
        ArchiveWriterFixture fixture;
        fixture.Create();

        for (const Compression compression : {Compression::kNone, Compression::kLz4, Compression::kLz4Hc})
        {
            WriterOptions options;
            options.threads = 2;
            options.compression = compression;
            options.force = true;
            auto stats = Pack(fixture.source.string(), fixture.archive.string(), options);
            ASSERT_TRUE(stats) << stats.error().message;

            auto reader = ArchiveReader::Open(fixture.archive.string());
            ASSERT_TRUE(reader) << reader.error().message;
            auto data = reader->ReadFile("/sub/b.txt");
            ASSERT_TRUE(data) << data.error().message;
            EXPECT_EQ(data.value()->view(), "world");
        }

        fixture.Cleanup();
    }

    TEST(ArchiveWriter, RejectsInvalidLevel)
    {
        ArchiveWriterFixture fixture;
        fixture.Create();

        WriterOptions options;
        options.threads = 2;
        options.compression = Compression::kLz4;
        options.level = -1;
        auto invalid_lz4 = Pack(fixture.source.string(), fixture.archive.string(), options);
        ASSERT_FALSE(invalid_lz4);
        EXPECT_EQ(invalid_lz4.error().code, ErrorCode::kInvalidArgument);

        options.compression = Compression::kLz4;
        options.level = kLZ4AccMax + 1;
        EXPECT_FALSE(Pack(fixture.source.string(), fixture.archive.string(), options));

        options.compression = Compression::kLz4Hc;
        options.level = kLZ4HCMax + 1;
        EXPECT_FALSE(Pack(fixture.source.string(), fixture.archive.string(), options));

        fixture.Cleanup();
    }

    TEST(ArchiveWriter, RejectsArchiveInsideSource)
    {
        ArchiveWriterFixture fixture;
        fixture.Create();

        WriterOptions options;
        options.threads = 2;
        options.force = true;
        auto inside = Pack(fixture.source.string(), (fixture.source / "out.ctar").string(), options);
        ASSERT_FALSE(inside);
        EXPECT_EQ(inside.error().code, ErrorCode::kInvalidArgument);
        EXPECT_FALSE(fs::exists(fixture.source / "out.ctar"));

        auto nested = Pack(fixture.source.string(), (fixture.source / "sub" / "out.ctar").string(), options);
        ASSERT_FALSE(nested);
        EXPECT_EQ(nested.error().code, ErrorCode::kInvalidArgument);
        EXPECT_FALSE(fs::exists(fixture.source / "sub" / "out.ctar"));

        fixture.Cleanup();
    }

    TEST(ArchiveWriter, ClampsExcessiveThreadCount)
    {
        ArchiveWriterFixture fixture;
        fixture.Create();

        WriterOptions options;
        options.threads = 1000;
        auto stats = Pack(fixture.source.string(), fixture.archive.string(), options);
        ASSERT_TRUE(stats) << stats.error().message;
        EXPECT_EQ(stats->file_count, 3U);

        fixture.Cleanup();
    }

    TEST(ArchiveWriter, EmptyTreeFailsWithoutArchive)
    {
        ArchiveWriterFixture fixture;
        fixture.Create();

        WriterOptions options;
        options.threads = 2;
        auto stats = Pack(fixture.empty.string(), fixture.archive.string(), options);
        ASSERT_FALSE(stats);
        EXPECT_FALSE(fs::exists(fixture.archive));

        fixture.Cleanup();
    }

    TEST(ApiErrorHelpers, ReturnCategorySpecificUnexpected)
    {
        EXPECT_EQ(detail::ApiError::NotFound("not found").error().code, ErrorCode::kNotFound);
        EXPECT_EQ(detail::ApiError::InvalidArgument("invalid").error().code, ErrorCode::kInvalidArgument);
        EXPECT_EQ(detail::ApiError::Corruption("corrupt").error().code, ErrorCode::kCorruption);
        EXPECT_EQ(detail::ApiError::Io("io").error().code, ErrorCode::kIo);
        EXPECT_EQ(detail::ApiError::TooLarge("large").error().code, ErrorCode::kTooLarge);
        EXPECT_EQ(detail::ApiError::Unsupported("unsupported").error().code, ErrorCode::kUnsupported);
        EXPECT_EQ(detail::ApiError::Runtime("runtime").error().code, ErrorCode::kRuntimeError);
        EXPECT_EQ(detail::ApiError::Runtime("runtime").error().message, "runtime");
    }

    TEST(ApiErrorHelpers, MapInternalStatusTypes)
    {
        EXPECT_EQ(detail::FromStatus(ErrorStatus(ErrorType::kNotFound, "x")).error().code, ErrorCode::kNotFound);
        EXPECT_EQ(detail::FromStatus(ErrorStatus(ErrorType::kCorruption, "x")).error().code, ErrorCode::kCorruption);
        EXPECT_EQ(detail::FromStatus(ErrorStatus(ErrorType::kNotSupported, "x")).error().code, ErrorCode::kUnsupported);
        EXPECT_EQ(detail::FromStatus(ErrorStatus(ErrorType::kInvalidArgument, "x")).error().code,
                  ErrorCode::kInvalidArgument);
        EXPECT_EQ(detail::FromStatus(ErrorStatus(ErrorType::kIoError, "x")).error().code, ErrorCode::kIo);
        EXPECT_EQ(detail::FromStatus(ErrorStatus(ErrorType::kRuntimeError, "x")).error().code,
                  ErrorCode::kRuntimeError);
        EXPECT_EQ(detail::FromStatus(ErrorStatus(ErrorType::kIoError, "message")).error().message, "message");
    }

} // namespace ctar

int main(int argc, char** argv)
{
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
