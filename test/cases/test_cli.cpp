#include <fstream>
#include <gtest/gtest.h>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>

#include "src/cli/arg_parser.h"
#include "test/tools/dir_compare.h"
#include "test/tools/fixture/blob_store_fixture.h"
#include "test/tools/test_helpers.h"
#include "xxhash.h"

namespace ctar
{
    namespace
    {
        void ExpectDefaultCommandFields(const cli::CliOption& opt)
        {
            const cli::CliOption defaults{};
            EXPECT_EQ(opt.source_path, defaults.source_path);
            EXPECT_EQ(opt.output_path, defaults.output_path);
            EXPECT_EQ(opt.pack_file_path, defaults.pack_file_path);
            EXPECT_EQ(opt.specified_path, defaults.specified_path);
            EXPECT_EQ(opt.tree_auto_detect, defaults.tree_auto_detect);
            EXPECT_EQ(opt.dump_file_path, defaults.dump_file_path);
            EXPECT_EQ(opt.comp_config.compression_type, defaults.comp_config.compression_type);
            EXPECT_EQ(opt.comp_config.compression_param, defaults.comp_config.compression_param);
            EXPECT_EQ(opt.thread_cnt, defaults.thread_cnt);
            EXPECT_EQ(opt.recursive, defaults.recursive);
            EXPECT_EQ(opt.enable_human_readable, defaults.enable_human_readable);
            EXPECT_EQ(opt.enable_dump_header, defaults.enable_dump_header);
            EXPECT_EQ(opt.force, defaults.force);
            EXPECT_EQ(opt.max_decompressed_file_size, defaults.max_decompressed_file_size);
            EXPECT_EQ(opt.max_unpack_memory_bytes, defaults.max_unpack_memory_bytes);
            EXPECT_EQ(opt.max_metadata_size, defaults.max_metadata_size);
            EXPECT_EQ(opt.input_data, defaults.input_data);
            EXPECT_EQ(opt.enable_hash_file, defaults.enable_hash_file);
        }
    } // namespace

    TEST(ArgParserTest, NoSubCommand)
    {
        cli::CliOption opt{};
        const std::vector<std::string_view> args{"ctar"};
        auto status = cli::ParseArgs(args, opt);
        EXPECT_FALSE(status);
        EXPECT_TRUE(status.error().err_message.contains("no command specified"));
    }

    TEST(ArgParserTest, HELP)
    {
        {
            cli::CliOption opt{};
            const std::vector<std::string_view> args{"ctar", "help"};
            auto status = cli::ParseArgs(args, opt);
            EXPECT_TRUE(status);
            EXPECT_EQ(opt.cmd, cli::CommandType::HELP);
        }

        {
            cli::CliOption opt{};
            const std::vector<std::string_view> args{"ctar", "--help"};
            auto status = cli::ParseArgs(args, opt);
            EXPECT_TRUE(status);
            EXPECT_EQ(opt.cmd, cli::CommandType::HELP);
        }
    }

    TEST(ArgParserTest, VERSION)
    {
        for (const std::string_view flag : {"version", "-v", "--version", "-V"})
        {
            cli::CliOption opt{};
            const std::vector<std::string_view> args{"ctar", flag};
            auto status = cli::ParseArgs(args, opt);
            ASSERT_TRUE(status) << flag;
            EXPECT_EQ(opt.cmd, cli::CommandType::VERSION);
        }
    }

    TEST(ArgParserTest, HelpMatchesParser)
    {
        std::ostringstream output;
        {
            test::CoutRedirectGuard redirect(output);
            cli::PrintHelp();
        }
        const std::string help = output.str();
        EXPECT_NE(help.find("-V, --version"), std::string::npos);
        EXPECT_NE(help.find("1..12"), std::string::npos);
        EXPECT_NE(help.find("Explicit values above 16 are clamped to 16"), std::string::npos);
        EXPECT_EQ(help.find("Run 'ctar <command> --help'"), std::string::npos);
    }

    TEST(ArgParserTest, ParseErrorGoesToStderr)
    {
        std::ostringstream out;
        std::ostringstream err;
        {
            test::CoutRedirectGuard cout_guard(out);
            test::CerrRedirectGuard cerr_guard(err);
            cli::PrintParseError(error_invalid_arg("bad option").error());
        }
        EXPECT_TRUE(out.str().empty());
        EXPECT_NE(err.str().find("bad option"), std::string::npos);
        EXPECT_NE(err.str().find("Run 'ctar --help' for usage."), std::string::npos);
    }

    TEST(ArgParserTest, UnpackCompressionWarningGoesToStderr)
    {
        std::ostringstream out;
        std::ostringstream err;
        {
            test::CoutRedirectGuard cout_guard(out);
            test::CerrRedirectGuard cerr_guard(err);
            cli::CliOption opt{};
            const std::vector<std::string_view> args{"ctar", "unpack", "-c", "lz4hc", "in.ctar", "out"};
            ASSERT_TRUE(cli::ParseArgs(args, opt));
        }
        EXPECT_TRUE(out.str().empty());
        EXPECT_NE(err.str().find("have no effect"), std::string::npos);
    }

    TEST(ArgParserTest, ExplicitThreadsAreClamped)
    {
        {
            cli::CliOption opt{};
            const std::vector<std::string_view> args{"ctar", "pack", "-t", "100", "./src", "out.ctar"};
            ASSERT_TRUE(cli::ParseArgs(args, opt));
            EXPECT_EQ(opt.thread_cnt, 16U);
        }
        {
            cli::CliOption opt{};
            const std::vector<std::string_view> args{"ctar", "unpack", "-t", "3", "in.ctar", "out"};
            ASSERT_TRUE(cli::ParseArgs(args, opt));
            EXPECT_EQ(opt.thread_cnt, 3U);
        }
    }

    TEST(ArgParserTest, HASH)
    {
        cli::CliOption opt{};
        Status status;
        {
            const std::vector<std::string_view> args{"ctar", "hash", "hello"};
            status = cli::ParseArgs(args, opt);
            ASSERT_EQ(opt.cmd, cli::CommandType::HASH);
            ASSERT_FALSE(opt.enable_hash_file);
            ASSERT_EQ(opt.input_data, "hello");
            EXPECT_TRUE(status);
        }
        {
            const std::vector<std::string_view> args{"ctar", "hash", "-f", "xx.txt"};
            status = cli::ParseArgs(args, opt);
            ASSERT_EQ(opt.cmd, cli::CommandType::HASH);
            ASSERT_TRUE(opt.enable_hash_file);
            ASSERT_EQ(opt.input_data, "xx.txt");
            EXPECT_TRUE(status);
        }
        {
            const std::vector<std::string_view> args{"ctar", "hash", "-f"};
            status = cli::ParseArgs(args, opt);
            EXPECT_FALSE(status);
            EXPECT_TRUE(status.error().err_message.contains("missing arguments"));
        }
    }

    TEST(ArgParserTest, STAT)
    {
        cli::CliOption opt{};
        Status status;
        {
            const std::vector<std::string_view> args{"ctar", "stat", "xx.ctar"};
            status = cli::ParseArgs(args, opt);
            ASSERT_EQ(opt.cmd, cli::CommandType::STAT);
            ASSERT_EQ(opt.pack_file_path, "xx.ctar");
            EXPECT_TRUE(status);
        }
        {
            const std::vector<std::string_view> args{"ctar", "stat"};
            status = cli::ParseArgs(args, opt);
            EXPECT_FALSE(status);
        }
        {
            const std::vector<std::string_view> args{"ctar", "stat", "xx"};
            status = cli::ParseArgs(args, opt);
            EXPECT_TRUE(status);
            ASSERT_EQ(opt.pack_file_path, "xx");
        }
    }

    TEST(ArgParserTest, CommandPackValid)
    {
        cli::CliOption opt{};
        const std::vector<std::string_view> args{"ctar", "pack", "./src", "out.ctar"};
        auto status = cli::ParseArgs(args, opt);

        EXPECT_TRUE(status);
        EXPECT_EQ(opt.cmd, cli::CommandType::PACK);
        EXPECT_EQ(opt.source_path, "./src");
        EXPECT_EQ(opt.output_path, "out.ctar");
    }

    TEST(ArgParserTest, CommandUnpackMaxDecompressedSize)
    {
        {
            cli::CliOption opt{};
            const std::vector<std::string_view> args{
                "ctar", "unpack", "--max-decompressed-size", "2G", "in.ctar", "out"};
            const auto status = cli::ParseArgs(args, opt);
            EXPECT_TRUE(status);
            EXPECT_EQ(opt.cmd, cli::CommandType::UNPACK);
            EXPECT_EQ(opt.max_decompressed_file_size, 2ULL * unit::GiB);
        }
        {
            cli::CliOption opt{};
            const std::vector<std::string_view> args{
                "ctar", "unpack", "--max-decompressed-size", "512M", "in.ctar", "out"};
            const auto status = cli::ParseArgs(args, opt);
            EXPECT_TRUE(status);
            EXPECT_EQ(opt.max_decompressed_file_size, 512ULL * unit::MiB);
        }
        {
            cli::CliOption opt{};
            const std::vector<std::string_view> args{
                "ctar", "unpack", "--max-decompressed-size", "0", "in.ctar", "out"};
            const auto status = cli::ParseArgs(args, opt);
            EXPECT_TRUE(status);
            EXPECT_EQ(opt.max_decompressed_file_size, 0U);
        }
        {
            cli::CliOption opt{};
            const std::vector<std::string_view> args{
                "ctar", "unpack", "--max-decompressed-size", "2X", "in.ctar", "out"};
            EXPECT_FALSE(cli::ParseArgs(args, opt));
        }
    }

    TEST(ArgParserTest, CommandUnpackMaxUnpackMemory)
    {
        {
            cli::CliOption opt{};
            const std::vector<std::string_view> args{"ctar", "unpack", "--max-unpack-memory", "2G", "in.ctar",
                                                     "out"};
            const auto status = cli::ParseArgs(args, opt);
            EXPECT_TRUE(status);
            EXPECT_EQ(opt.cmd, cli::CommandType::UNPACK);
            EXPECT_EQ(opt.max_unpack_memory_bytes, 2ULL * unit::GiB);
        }
        {
            cli::CliOption opt{};
            const std::vector<std::string_view> args{"ctar", "unpack", "--max-unpack-memory", "0", "in.ctar",
                                                     "out"};
            const auto status = cli::ParseArgs(args, opt);
            EXPECT_TRUE(status);
            EXPECT_EQ(opt.max_unpack_memory_bytes, 0U);
        }
        {
            cli::CliOption opt{};
            const std::vector<std::string_view> args{"ctar", "unpack", "--max-unpack-memory", "2X", "in.ctar",
                                                     "out"};
            EXPECT_FALSE(cli::ParseArgs(args, opt));
        }
    }

    TEST(ArgParserTest, CommandMaxMetadataSize)
    {
        {
            cli::CliOption opt{};
            const std::vector<std::string_view> args{"ctar", "unpack", "--max-metadata-size", "512M", "in.ctar",
                                                     "out"};
            ASSERT_TRUE(cli::ParseArgs(args, opt));
            EXPECT_EQ(opt.max_metadata_size, 512ULL * 1024 * 1024);
        }
        {
            cli::CliOption opt{};
            const std::vector<std::string_view> args{"ctar", "tree", "--max-metadata-size", "2G", "a.ctar"};
            ASSERT_TRUE(cli::ParseArgs(args, opt));
            EXPECT_EQ(opt.max_metadata_size, 2ULL * 1024 * 1024 * 1024);
            EXPECT_EQ(opt.specified_path, "a.ctar");
            EXPECT_TRUE(opt.tree_auto_detect);
            EXPECT_TRUE(opt.pack_file_path.empty());
        }
        {
            cli::CliOption opt{};
            const std::vector<std::string_view> args{"ctar", "ls", "--max-metadata-size", "0", "a.ctar"};
            ASSERT_TRUE(cli::ParseArgs(args, opt));
            EXPECT_EQ(opt.max_metadata_size, 0U);
        }
        {
            cli::CliOption opt{};
            const std::vector<std::string_view> args{"ctar", "dump", "--max-metadata-size", "1M", "a.ctar"};
            ASSERT_TRUE(cli::ParseArgs(args, opt));
            EXPECT_EQ(opt.max_metadata_size, 1ULL * 1024 * 1024);
        }
        {
            cli::CliOption opt{};
            const std::vector<std::string_view> args{"ctar", "stat", "--max-metadata-size", "1G", "a.ctar"};
            ASSERT_TRUE(cli::ParseArgs(args, opt));
            EXPECT_EQ(opt.max_metadata_size, 1ULL * 1024 * 1024 * 1024);
        }
        {
            cli::CliOption opt{};
            const std::vector<std::string_view> args{"ctar", "unpack", "--max-metadata-size", "2X", "in.ctar",
                                                     "out"};
            EXPECT_FALSE(cli::ParseArgs(args, opt));
        }
    }

    TEST(ArgParserTest, CommandPackCompressNone)
    {
        cli::CliOption opt{};
        const std::vector<std::string_view> args{"ctar", "pack", "-c", "none", "./src", "out.ctar"};
        auto status = cli::ParseArgs(args, opt);

        EXPECT_TRUE(status);
        EXPECT_EQ(opt.cmd, cli::CommandType::PACK);
        EXPECT_EQ(opt.source_path, "./src");
        EXPECT_EQ(opt.output_path, "out.ctar");
        EXPECT_EQ(opt.comp_config.compression_type, CompressionType::kNone);
    }

    TEST(ArgParserTest, CommandPackCompressLZ4)
    {
        {
            cli::CliOption opt{};
            const std::vector<std::string_view> args{"ctar", "pack", "-c", "lz4", "-p", "10", "./src", "out.ctar"};
            auto status = cli::ParseArgs(args, opt);

            EXPECT_TRUE(status);
            EXPECT_EQ(opt.cmd, cli::CommandType::PACK);
            EXPECT_EQ(opt.source_path, "./src");
            EXPECT_EQ(opt.output_path, "out.ctar");
            EXPECT_EQ(opt.comp_config.compression_type, CompressionType::kLZ4);
            EXPECT_EQ(opt.comp_config.compression_param, 10);
        }

        {
            cli::CliOption opt{};
            const std::vector<std::string_view> args{"ctar", "pack", "-c", "lz4", "./src", "out.ctar"};
            auto status = cli::ParseArgs(args, opt);

            EXPECT_TRUE(status);
            EXPECT_EQ(opt.cmd, cli::CommandType::PACK);
            EXPECT_EQ(opt.source_path, "./src");
            EXPECT_EQ(opt.output_path, "out.ctar");
            EXPECT_EQ(opt.comp_config.compression_type, CompressionType::kLZ4);
            EXPECT_EQ(opt.comp_config.compression_param, kLZ4AccDefault);
        }

        {
            cli::CliOption opt{};
            std::vector<std::string_view> args{"ctar", "pack", "-p", "10", "./src", "out.ctar"};
            auto status = cli::ParseArgs(args, opt);
            ASSERT_EQ(opt.comp_config.compression_type, CompressionType::kLZ4);
            EXPECT_TRUE(status);
        }

        {
            cli::CliOption opt{};
            std::vector<std::string_view> args{"ctar", "pack", "-t", "10", "-p", "10", "./src", "out.ctar"};
            auto status = cli::ParseArgs(args, opt);
            ASSERT_EQ(opt.comp_config.compression_type, CompressionType::kLZ4);
            EXPECT_TRUE(status);
        }

        {
            cli::CliOption opt{};
            std::vector<std::string_view> args{"ctar", "pack", "-t",  "10",    "-c",
                                               "lz4",  "-p",   "100", "./src", "out.ctar"};
            auto status = cli::ParseArgs(args, opt);
            ASSERT_EQ(opt.comp_config.compression_type, CompressionType::kLZ4);
            EXPECT_TRUE(status);
        }
    }

    TEST(ArgParserTest, CommandPackCompressLZ4HC)
    {
        {
            cli::CliOption opt{};
            const std::vector<std::string_view> args{"ctar", "pack", "-c", "lz4hc", "-p", "10", "./src", "out.ctar"};
            auto status = cli::ParseArgs(args, opt);

            EXPECT_TRUE(status);
            EXPECT_EQ(opt.cmd, cli::CommandType::PACK);
            EXPECT_EQ(opt.source_path, "./src");
            EXPECT_EQ(opt.output_path, "out.ctar");
            EXPECT_EQ(opt.comp_config.compression_type, CompressionType::kLZ4HC);
            EXPECT_EQ(opt.comp_config.compression_param, 10);
        }

        {
            cli::CliOption opt{};
            const std::vector<std::string_view> args{"ctar", "pack", "-c", "lz4hc", "./src", "out.ctar"};
            auto status = cli::ParseArgs(args, opt);

            EXPECT_TRUE(status);
            EXPECT_EQ(opt.cmd, cli::CommandType::PACK);
            EXPECT_EQ(opt.source_path, "./src");
            EXPECT_EQ(opt.output_path, "out.ctar");
            EXPECT_EQ(opt.comp_config.compression_type, CompressionType::kLZ4HC);
            EXPECT_EQ(opt.comp_config.compression_param, kLZ4HCDefault);
        }

        {
            cli::CliOption opt{};
            const std::vector<std::string_view> args{"ctar", "pack", "-c", "lz4hc", "-p", "13", "./src", "out.ctar"};
            auto status = cli::ParseArgs(args, opt);
            EXPECT_FALSE(status);
            EXPECT_THROW(status.value(), std::bad_expected_access<ctar::ErrorStatus>);
            EXPECT_EQ(status.error().err_type, ErrorType::kInvalidArgument);
        }
    }

    TEST(ArgParserTest, CommandPackMissingArgument)
    {
        {
            cli::CliOption opt{};
            std::vector<std::string_view> args{"ctar", "pack", "./src"};
            auto status = cli::ParseArgs(args, opt);
            EXPECT_FALSE(status);
            EXPECT_EQ(status.error().err_type, ErrorType::kInvalidArgument);
            EXPECT_TRUE(status.error().err_message.contains("missing arguments"));
        }

        {
            cli::CliOption opt{};
            std::vector<std::string_view> args{"ctar", "pack", "out.ctar"};
            auto status = cli::ParseArgs(args, opt);
            EXPECT_FALSE(status);
            EXPECT_EQ(status.error().err_type, ErrorType::kInvalidArgument);
            EXPECT_TRUE(status.error().err_message.contains("missing arguments"));
        }

        {
            cli::CliOption opt{};
            std::vector<std::string_view> args{"ctar", "pack", "-p", "a", "input", "out.ctar"};
            auto status = cli::ParseArgs(args, opt);
            EXPECT_FALSE(status);
            EXPECT_EQ(status.error().err_type, ErrorType::kInvalidArgument);
            EXPECT_TRUE(status.error().err_message.contains("invalid compression param"));
        }
    }

    TEST(ArgParserTest, CommandUnpackValid)
    {
        {
            cli::CliOption opt{};
            std::vector<std::string_view> args{"ctar", "unpack", "xxx.ctar", "./outdir"};
            auto status = cli::ParseArgs(args, opt);

            EXPECT_TRUE(status);
            EXPECT_EQ(opt.cmd, cli::CommandType::UNPACK);
            EXPECT_EQ(opt.source_path, "xxx.ctar");
            EXPECT_EQ(opt.output_path, "./outdir");
        }

        {
            cli::CliOption opt{};
            std::vector<std::string_view> args{"ctar", "unpack", "-t", "10", "xxx.ctar", "./outdir"};
            auto status = cli::ParseArgs(args, opt);
            EXPECT_TRUE(status);
            EXPECT_EQ(opt.thread_cnt, 10);
            EXPECT_EQ(opt.cmd, cli::CommandType::UNPACK);
            EXPECT_EQ(opt.source_path, "xxx.ctar");
            EXPECT_EQ(opt.output_path, "./outdir");
        }
    }

    TEST(ArgParserTest, TreeLocalDirectory)
    {
        cli::CliOption opt{};
        std::vector<std::string_view> args{"ctar", "tree", "docs"};
        auto status = cli::ParseArgs(args, opt);

        EXPECT_TRUE(status);
        EXPECT_EQ(opt.cmd, cli::CommandType::TREE);
        EXPECT_EQ(opt.specified_path, "docs");
        EXPECT_TRUE(opt.pack_file_path.empty());
        EXPECT_TRUE(opt.tree_auto_detect);
    }

    TEST(ArgParserTest, TreePathTrailingSlashTrimmed)
    {
        cli::CliOption opt{};
        std::vector<std::string_view> args{"ctar", "tree", "docs/"};
        auto status = cli::ParseArgs(args, opt);

        EXPECT_TRUE(status);
        EXPECT_EQ(opt.specified_path, "docs");
        EXPECT_TRUE(opt.tree_auto_detect);
    }

    TEST(ArgParserTest, TreeSingleArgumentDoesNotUseSuffix)
    {
        cli::CliOption opt{};
        std::vector<std::string_view> args{"ctar", "tree", "archive.ctar"};
        auto status = cli::ParseArgs(args, opt);

        ASSERT_TRUE(status);
        EXPECT_EQ(opt.specified_path, "archive.ctar");
        EXPECT_TRUE(opt.pack_file_path.empty());
        EXPECT_TRUE(opt.tree_auto_detect);
    }

    TEST(ArgParserTest, ArchivePathsWithoutSuffixAreAccepted)
    {
        {
            cli::CliOption opt{};
            const std::vector<std::string_view> args{"ctar", "stat", "archive_without_suffix"};
            ASSERT_TRUE(cli::ParseArgs(args, opt));
            EXPECT_EQ(opt.pack_file_path, "archive_without_suffix");
        }
        {
            cli::CliOption opt{};
            const std::vector<std::string_view> args{"ctar", "ls", "archive_without_suffix"};
            ASSERT_TRUE(cli::ParseArgs(args, opt));
            EXPECT_EQ(opt.pack_file_path, "archive_without_suffix");
        }
        {
            cli::CliOption opt{};
            const std::vector<std::string_view> args{"ctar", "dump", "archive_without_suffix"};
            ASSERT_TRUE(cli::ParseArgs(args, opt));
            EXPECT_EQ(opt.pack_file_path, "archive_without_suffix");
        }
        {
            cli::CliOption opt{};
            const std::vector<std::string_view> args{"ctar", "tree", "archive_without_suffix", "inner"};
            ASSERT_TRUE(cli::ParseArgs(args, opt));
            EXPECT_EQ(opt.pack_file_path, "archive_without_suffix");
            EXPECT_EQ(opt.specified_path, "inner");
            EXPECT_FALSE(opt.tree_auto_detect);
        }
    }

    TEST(ArgParserTest, TreeAutoDetectFlagResetsOnReuse)
    {
        cli::CliOption opt{};
        const std::vector<std::string_view> single_args{"ctar", "tree", "archive"};
        ASSERT_TRUE(cli::ParseArgs(single_args, opt));
        ASSERT_TRUE(opt.tree_auto_detect);

        const std::vector<std::string_view> two_args{"ctar", "tree", "archive", "inner"};
        ASSERT_TRUE(cli::ParseArgs(two_args, opt));
        EXPECT_FALSE(opt.tree_auto_detect);

        ASSERT_TRUE(cli::ParseArgs(single_args, opt));
        ASSERT_TRUE(opt.tree_auto_detect);
        const std::vector<std::string_view> ls_args{"ctar", "ls", "archive"};
        ASSERT_TRUE(cli::ParseArgs(ls_args, opt));
        EXPECT_FALSE(opt.tree_auto_detect);
    }

    TEST(ArgParserTest, ReuseResetsAllCommandFields)
    {
        cli::CliOption opt{};
        opt.cmd = cli::CommandType::UNPACK;
        opt.source_path = "old_source";
        opt.output_path = "old_output";
        opt.pack_file_path = "old_archive";
        opt.specified_path = "old_inner";
        opt.tree_auto_detect = true;
        opt.dump_file_path = "old_dump.tsv";
        opt.comp_config.compression_type = CompressionType::kLZ4HC;
        opt.comp_config.compression_param = 7;
        opt.thread_cnt = 9;
        opt.recursive = false;
        opt.enable_human_readable = true;
        opt.enable_dump_header = true;
        opt.force = true;
        opt.max_decompressed_file_size = 123;
        opt.max_unpack_memory_bytes = 456;
        opt.max_metadata_size = 789;
        opt.input_data = "old_input";
        opt.enable_hash_file = true;

        const std::vector<std::string_view> help_args{"ctar", "help"};
        ASSERT_TRUE(cli::ParseArgs(help_args, opt));
        EXPECT_EQ(opt.cmd, cli::CommandType::HELP);
        ExpectDefaultCommandFields(opt);
    }

    TEST(ArgParserTest, ReusePackToUnpackDoesNotLeakOptions)
    {
        cli::CliOption opt{};
        const std::vector<std::string_view> pack_args{"ctar",  "pack", "-f", "-t",  "4",       "-c",
                                                      "lz4hc", "-p",   "5",  "src", "out.ctar"};
        ASSERT_TRUE(cli::ParseArgs(pack_args, opt));
        ASSERT_TRUE(opt.force);
        ASSERT_EQ(opt.thread_cnt, 4U);
        ASSERT_EQ(opt.comp_config.compression_type, CompressionType::kLZ4HC);
        ASSERT_EQ(opt.comp_config.compression_param, 5);

        const std::vector<std::string_view> unpack_args{"ctar", "unpack", "in.ctar", "out"};
        ASSERT_TRUE(cli::ParseArgs(unpack_args, opt));
        EXPECT_EQ(opt.cmd, cli::CommandType::UNPACK);
        EXPECT_EQ(opt.source_path, "in.ctar");
        EXPECT_EQ(opt.output_path, "out");
        EXPECT_FALSE(opt.force);
        EXPECT_EQ(opt.thread_cnt, 0U);
        const cli::CliOption defaults{};
        EXPECT_EQ(opt.comp_config.compression_type, defaults.comp_config.compression_type);
        EXPECT_EQ(opt.comp_config.compression_param, defaults.comp_config.compression_param);
        EXPECT_TRUE(opt.pack_file_path.empty());
        EXPECT_TRUE(opt.specified_path.empty());
        EXPECT_FALSE(opt.tree_auto_detect);
        EXPECT_TRUE(opt.dump_file_path.empty());
        EXPECT_FALSE(opt.enable_human_readable);
        EXPECT_FALSE(opt.enable_dump_header);
    }

    TEST(ArgParserTest, TreeFromArchiveFile)
    {
        cli::CliOption opt{};
        std::vector<std::string_view> args{
            "ctar",
            "tree",
            "test.ctar",
            "inner_dir",
        };
        auto status = cli::ParseArgs(args, opt);

        EXPECT_TRUE(status);
        EXPECT_EQ(opt.cmd, cli::CommandType::TREE);
        EXPECT_EQ(opt.specified_path, "inner_dir");
        EXPECT_EQ(opt.pack_file_path, "test.ctar");
        EXPECT_FALSE(opt.tree_auto_detect);
    }

    TEST(ArgParserTest, TreeUnknownOption)
    {
        cli::CliOption opt{};
        std::vector<std::string_view> args{"ctar", "tree", "-z"};
        auto status = cli::ParseArgs(args, opt);
        EXPECT_FALSE(status);
    }

    TEST(ArgParserTest, TreeRemovedOptionsRejected)
    {
        for (const std::string_view option : {"-d", "-s"})
        {
            cli::CliOption opt{};
            const std::vector<std::string_view> args{"ctar", "tree", option, "docs"};
            auto status = cli::ParseArgs(args, opt);
            ASSERT_FALSE(status) << option;
            EXPECT_NE(status.error().err_message.find("unknown option for tree"), std::string::npos)
                << status.error().message();
        }
    }

    TEST(HasCtarMagicTest, ReadsMagicOnlyFromRegularFiles)
    {
        const fs::path archive_file{"has_ctar_magic_archive_test"};
        const fs::path minimal_file{"has_ctar_magic_minimal_test"};
        const fs::path head_only_file{"has_ctar_magic_head_only_test"};
        const fs::path tail_only_file{"has_ctar_magic_tail_only_test"};
        const fs::path plain_file{"has_ctar_magic_plain_test"};
        const fs::path short_file{"has_ctar_magic_short_test"};
        const fs::path four_byte_file{"has_ctar_magic_four_byte_test"};
        const fs::path seven_byte_file{"has_ctar_magic_seven_byte_test"};
        const fs::path missing_file{"has_ctar_magic_missing_test"};
        {
            std::ofstream output(archive_file, std::ios::binary);
            output << "CTAR" << "payload" << "CTAR";
        }
        {
            std::ofstream output(minimal_file, std::ios::binary);
            output << "CTARCTAR";
        }
        {
            std::ofstream output(head_only_file, std::ios::binary);
            output << "CTAR" << "payload";
        }
        {
            std::ofstream output(tail_only_file, std::ios::binary);
            output << "payload" << "CTAR";
        }
        {
            std::ofstream output(plain_file, std::ios::binary);
            output << "hello";
        }
        {
            std::ofstream output(short_file, std::ios::binary);
            output << "CTA";
        }
        {
            std::ofstream output(four_byte_file, std::ios::binary);
            output << "CTAR";
        }
        {
            std::ofstream output(seven_byte_file, std::ios::binary);
            output << "CTARXYZ";
        }
        fs::remove(missing_file);

        const auto archive_magic = cli::detail::HasCtarMagic(archive_file);
        ASSERT_TRUE(archive_magic);
        EXPECT_TRUE(archive_magic.value());

        const auto minimal_magic = cli::detail::HasCtarMagic(minimal_file);
        ASSERT_TRUE(minimal_magic);
        EXPECT_TRUE(minimal_magic.value());

        for (const fs::path& non_archive :
             {head_only_file, tail_only_file, plain_file, short_file, four_byte_file, seven_byte_file})
        {
            const auto non_archive_magic = cli::detail::HasCtarMagic(non_archive);
            ASSERT_TRUE(non_archive_magic) << non_archive;
            EXPECT_FALSE(non_archive_magic.value()) << non_archive;
        }

        const auto missing_magic = cli::detail::HasCtarMagic(missing_file);
        ASSERT_FALSE(missing_magic);
        EXPECT_NE(missing_magic.error().message().find("fail to open"), std::string::npos);

        fs::remove(archive_file);
        fs::remove(minimal_file);
        fs::remove(head_only_file);
        fs::remove(tail_only_file);
        fs::remove(plain_file);
        fs::remove(short_file);
        fs::remove(four_byte_file);
        fs::remove(seven_byte_file);
    }

    TEST(HasCtarMagicTest, RejectsFifoWithoutBlocking)
    {
        const fs::path fifo_path{"has_ctar_magic_fifo_test"};
        fs::remove(fifo_path);
        ASSERT_EQ(::mkfifo(fifo_path.c_str(), 0600), 0);
        const auto fifo_magic = cli::detail::HasCtarMagic(fifo_path);
        ASSERT_TRUE(fifo_magic);
        EXPECT_FALSE(fifo_magic.value());
        fs::remove(fifo_path);
    }

    TEST(ArgParserTest, LsArchiveOnly)
    {
        cli::CliOption opt{};
        std::vector<std::string_view> args{"ctar", "ls", "demo.ctar"};
        auto status = cli::ParseArgs(args, opt);

        EXPECT_TRUE(status);
        EXPECT_EQ(opt.cmd, cli::CommandType::LS);
        EXPECT_EQ(opt.pack_file_path, "demo.ctar");
        EXPECT_FALSE(opt.enable_human_readable);
    }

    TEST(ArgParserTest, LsHumanReadableFlag)
    {
        cli::CliOption opt{};
        std::vector<std::string_view> args{"ctar", "ls", "-h", "demo.ctar"};
        auto status = cli::ParseArgs(args, opt);

        EXPECT_TRUE(status);
        EXPECT_TRUE(opt.enable_human_readable);
        EXPECT_EQ(opt.pack_file_path, "demo.ctar");
    }

    TEST(ArgParserTest, LsInnerPathWithTrailingSlash)
    {
        cli::CliOption opt{};
        std::vector<std::string_view> args{"ctar", "ls", "demo.ctar", "data/"};
        auto status = cli::ParseArgs(args, opt);

        EXPECT_TRUE(status);
        EXPECT_EQ(opt.specified_path, "data");
        EXPECT_EQ(opt.pack_file_path, "demo.ctar");
    }

    TEST(ArgParserTest, DumpStdout)
    {
        cli::CliOption opt{};
        std::vector<std::string_view> args{"ctar", "dump", "demo.ctar"};
        auto status = cli::ParseArgs(args, opt);

        EXPECT_TRUE(status);
        EXPECT_EQ(opt.cmd, cli::CommandType::DUMP);
        EXPECT_TRUE(opt.dump_file_path.empty());
    }

    TEST(ArgParserTest, DumpOutputFileOption)
    {
        cli::CliOption opt{};
        std::vector<std::string_view> args{"ctar", "dump", "-o", "out.tsv", "demo.ctar"};
        auto status = cli::ParseArgs(args, opt);

        EXPECT_TRUE(status);
        EXPECT_EQ(opt.dump_file_path, "out.tsv");
        EXPECT_EQ(opt.pack_file_path, "demo.ctar");
    }

    TEST(ArgParserTest, DumpMissingPathAfterO)
    {
        cli::CliOption opt{};
        std::vector<std::string_view> args{"ctar", "dump", "-o"};
        auto status = cli::ParseArgs(args, opt);
        EXPECT_FALSE(status);
    }

    TEST(ArgParserTest, UnknownCommand)
    {
        cli::CliOption opt{};
        std::vector<std::string_view> args{"ctar", "foobar"};
        auto status = cli::ParseArgs(args, opt);
        EXPECT_FALSE(status);
    }


    class CommandPresetFileTest : public test::PresetFileFixture
    {
    protected:
        void SetUp() override
        {
            bytes_per_file_ = 256;
            bytes_per_line_ = 64;
            PresetFileFixture::SetUp();
        }

    public:
        std::string arg_source = source_dir_;
        std::string arg_pack_file = pack_file;
        std::string arg_unpack_dir = unpack_dir_;
    };

    TEST(CommandTest, Version)
    {
        cli::CliOption opt{};
        std::vector<std::string_view> args{"ctar", "version"};
        auto status = ParseArgs(args, opt);
        EXPECT_TRUE(status);
        std::ostringstream output_buf;
        {
            test::CoutRedirectGuard redirect(output_buf);
            auto result_status = cli::RunCommand(opt);
            EXPECT_TRUE(result_status);
        }
        std::string version = output_buf.str();
        ASSERT_TRUE(version.contains("ctar"));
        ASSERT_TRUE(version.contains(kToolVersion.to_string()));
        ASSERT_TRUE(version.contains("file format"));
        ASSERT_TRUE(version.contains(kFileFormatVersion.to_string()));
    }

    TEST(CommandTest, HASH)
    {
        cli::CliOption opt{};
        std::string input_data = "hello";
        std::vector<std::string_view> args{"ctar", "hash", input_data};
        auto status = ParseArgs(args, opt);
        EXPECT_TRUE(status);
        std::ostringstream output_buf;
        {
            test::CoutRedirectGuard redirect(output_buf);
            auto result_status = cli::RunCommand(opt);
            EXPECT_TRUE(result_status);
        }
        auto result = XXH64(input_data.data(), input_data.size(), kHashSeed);
        std::string hash_value = output_buf.str();
        std::string target_result = std::format("0x{:016x}\n", result);
        ASSERT_EQ(hash_value, target_result);
    }

    TEST(CommandTest, TreeAutoDetectDirectoryWithArchiveSuffix)
    {
        const fs::path root{"tree_auto_detect_dir_test"};
        fs::remove_all(root);
        const fs::path archive_named_dir = root / "x.ctar";
        fs::create_directories(archive_named_dir);
        std::ofstream(archive_named_dir / "inside.txt") << "inside";
        const std::string tree_path = archive_named_dir.string();

        cli::CliOption opt{};
        std::vector<std::string_view> args{"ctar", "tree", tree_path};
        ASSERT_TRUE(ParseArgs(args, opt));
        ASSERT_TRUE(opt.tree_auto_detect);
        std::ostringstream output;
        {
            test::CoutRedirectGuard redirect(output);
            const Status status = cli::RunCommand(opt);
            EXPECT_TRUE(status) << (status ? "" : status.error().message());
        }
        EXPECT_NE(output.str().find("inside.txt"), std::string::npos);
        fs::remove_all(root);
    }

    TEST(CommandTest, TreeAutoDetectRejectsNonArchiveFile)
    {
        const fs::path file{"tree_auto_detect_not_archive.txt"};
        std::ofstream(file) << "hello";
        const std::string tree_path = file.string();

        cli::CliOption opt{};
        std::vector<std::string_view> args{"ctar", "tree", tree_path};
        ASSERT_TRUE(ParseArgs(args, opt));
        const Status status = cli::RunCommand(opt);
        ASSERT_FALSE(status);
        EXPECT_NE(status.error().message().find("neither a directory nor a ctar archive"), std::string::npos)
            << status.error().message();
        fs::remove(file);
    }

    TEST(CommandTest, TreeAutoDetectReportsUnreadableFile)
    {
        if (::geteuid() == 0)
        {
            GTEST_SKIP() << "permission checks are bypassed for root";
        }
        const fs::path file{"tree_auto_detect_unreadable.txt"};
        std::ofstream(file) << "hello";
        std::error_code ec;
        fs::permissions(file, fs::perms::none, ec);
        ASSERT_FALSE(ec) << ec.message();
        const std::string tree_path = file.string();

        cli::CliOption opt{};
        std::vector<std::string_view> args{"ctar", "tree", tree_path};
        ASSERT_TRUE(ParseArgs(args, opt));
        const Status status = cli::RunCommand(opt);
        ASSERT_FALSE(status);
        EXPECT_NE(status.error().message().find("fail to open"), std::string::npos) << status.error().message();
        EXPECT_EQ(status.error().message().find("neither a directory"), std::string::npos)
            << status.error().message();

        fs::permissions(file, fs::perms::owner_all, ec);
        fs::remove(file);
    }

    TEST_F(CommandPresetFileTest, STAT)
    {
        {
            cli::CliOption opt{};
            std::vector<std::string_view> args{"ctar", "pack", arg_source, arg_pack_file};
            auto status = ParseArgs(args, opt);

            EXPECT_TRUE(status);
            auto result_status = cli::RunCommand(opt);
            EXPECT_TRUE(result_status);
        }
        {
            cli::CliOption opt{};
            std::vector<std::string_view> args{"ctar", "stat", arg_pack_file};
            auto status = ParseArgs(args, opt);
            EXPECT_TRUE(status);
            std::ostringstream output_buf;
            {
                test::CoutRedirectGuard redirect(output_buf);
                auto result_status = cli::RunCommand(opt);
                ASSERT_TRUE(result_status) << "stat command run failed";
            }
            std::string stat_text = output_buf.str();
            ASSERT_TRUE(stat_text.contains(std::format("file count: {}",generator_file_cnt)));
            ASSERT_TRUE(stat_text.contains(std::format("original bytes: {}",generator_file_size)));
            ASSERT_TRUE(stat_text.contains("layout (bytes):"));
            const auto stat_value = [&stat_text](std::string_view label) -> uint64_t
            {
                const auto pos = stat_text.find(label);
                if (pos == std::string::npos)
                {
                    return 0;
                }
                std::istringstream stream(stat_text.substr(pos + label.size()));
                uint64_t value = 0;
                stream >> value;
                return value;
            };
            const uint64_t pack_bytes = stat_value("pack file bytes:");
            const uint64_t header_bytes = stat_value("header:");
            const uint64_t metadata_bytes = stat_value("metadata (compressed):");
            const uint64_t metadata_original_bytes = stat_value("metadata (original):");
            const uint64_t compressed_bytes = stat_value("file data:");
            const uint64_t padding_bytes = stat_value("block padding:");
            const uint64_t magic_bytes = stat_value("tail magic:");
            EXPECT_EQ(header_bytes, 4096U);
            EXPECT_EQ(metadata_bytes, metadata_original_bytes);  // small fixture metadata is below 1 MiB
            EXPECT_EQ(pack_bytes, fs::file_size(arg_pack_file));
            EXPECT_EQ(header_bytes + metadata_bytes + compressed_bytes + padding_bytes + magic_bytes, pack_bytes);
        }
    }

    TEST_F(CommandPresetFileTest, Pack)
    {
        cli::CliOption opt{};
        std::vector<std::string_view> args{"ctar", "pack", arg_source, arg_pack_file};
        auto status = ParseArgs(args, opt);

        EXPECT_TRUE(status);
        auto result_status = cli::RunCommand(opt);
        EXPECT_TRUE(result_status);
        fs::path file_path{arg_pack_file};
        const size_t size_bytes = fs::file_size(file_path);
        EXPECT_GT(size_bytes, 0);
    }

    TEST_F(CommandPresetFileTest, PackWithoutCompress)
    {
        cli::CliOption opt{};
        std::vector<std::string_view> args{"ctar", "pack", "-c", "none", arg_source, arg_pack_file};
        auto status = ParseArgs(args, opt);
        EXPECT_TRUE(status);
        std::ostringstream output_buf;
        {
            test::CoutRedirectGuard redirect(output_buf);
            auto result_status = cli::RunCommand(opt);
            EXPECT_TRUE(result_status);
        }
        std::string pack_text = output_buf.str();
        ASSERT_TRUE(pack_text.contains(std::format("file count: {}",generator_file_cnt)));
        ASSERT_TRUE(pack_text.contains(std::format("original bytes: {}",generator_file_size)));
        ASSERT_TRUE(pack_text.contains("compressed payload bytes: "));
        ASSERT_TRUE(pack_text.contains(std::format("pack file bytes: {}", fs::file_size(arg_pack_file))));
    }

    TEST_F(CommandPresetFileTest, UnPack)
    {
        cli::CliOption pack_opt{};
        std::vector<std::string_view> pack_args{"ctar", "pack", arg_source, arg_pack_file};
        auto status = ParseArgs(pack_args, pack_opt);
        EXPECT_TRUE(status) << "failed to parse arg of ctar";
        auto result_status = cli::RunCommand(pack_opt);
        EXPECT_TRUE(result_status) << "failed to execute ctar command";

        fs::path archive_path{arg_pack_file};
        ASSERT_TRUE(fs::exists(archive_path)) << "archive file was not created";

        const size_t size_bytes = fs::file_size(archive_path);
        EXPECT_GT(size_bytes, 0) << "archive file size should > 0";

        cli::CliOption unpack_opt{};
        std::vector<std::string_view> unpack_args{"CTAR_cli", "unpack", arg_pack_file, arg_unpack_dir};
        status = ParseArgs(unpack_args, unpack_opt);
        EXPECT_TRUE(status) << "failed to parse arg of unpack";
        std::ostringstream output_buf;
        {
            test::CoutRedirectGuard redirect(output_buf);
            result_status = cli::RunCommand(unpack_opt);
        }
        ASSERT_TRUE(result_status) << "failed to execute unpack command";
        ASSERT_TRUE(output_buf.str().contains(std::format("pack file bytes: {}", size_bytes)));

        const bool is_equal = test::AreDirectoriesEqual(source_dir_, unpack_dir_ / source_dir_);
        EXPECT_TRUE(is_equal) << "the dir is not match";
    }

    TEST_F(CommandPresetFileTest, TreeArchiveContent)
    {
        cli::CliOption pack_opt{};
        std::vector<std::string_view> pack_args{"ctar", "pack", arg_source, arg_pack_file};
        auto status = ParseArgs(pack_args, pack_opt);
        ASSERT_TRUE(status) << "ctar parse failed";
        auto result_status = cli::RunCommand(pack_opt);
        ASSERT_TRUE(result_status) << "ctar run failed";

        cli::CliOption tree_opt{};
        std::vector<std::string_view> tree_args{"ctar", "tree", arg_pack_file};
        status = ParseArgs(tree_args, tree_opt);
        ASSERT_TRUE(status) << "tree parse failed";

        std::ostringstream output_buf;
        {
            test::CoutRedirectGuard redirect(output_buf);
            result_status = cli::RunCommand(tree_opt);
            ASSERT_TRUE(result_status) << "tree command run failed";
        }

        std::string tree_text = output_buf.str();

        for (const auto& keyword : preset_key_words)
        {
            EXPECT_NE(tree_text.find(keyword), std::string::npos) << "tree output missing keyword: " << keyword;
        }
    }

    TEST_F(CommandPresetFileTest, SuffixlessArchiveAcceptedByReadCommands)
    {
        const std::string suffixless_archive = (pack_dir_ / "archive_without_suffix").string();
        {
            cli::CliOption opt{};
            std::vector<std::string_view> args{"ctar", "pack", arg_source, suffixless_archive};
            ASSERT_TRUE(ParseArgs(args, opt));
            ASSERT_TRUE(cli::RunCommand(opt));
        }
        {
            cli::CliOption opt{};
            std::vector<std::string_view> args{"ctar", "stat", suffixless_archive};
            ASSERT_TRUE(ParseArgs(args, opt));
            std::ostringstream output;
            {
                test::CoutRedirectGuard redirect(output);
                ASSERT_TRUE(cli::RunCommand(opt));
            }
            EXPECT_NE(output.str().find("file count:"), std::string::npos);
        }
        {
            cli::CliOption opt{};
            std::vector<std::string_view> args{"ctar", "ls", suffixless_archive};
            ASSERT_TRUE(ParseArgs(args, opt));
            std::ostringstream output;
            {
                test::CoutRedirectGuard redirect(output);
                ASSERT_TRUE(cli::RunCommand(opt));
            }
            EXPECT_FALSE(output.str().empty());
        }
        {
            cli::CliOption opt{};
            std::vector<std::string_view> args{"ctar", "dump", suffixless_archive};
            ASSERT_TRUE(ParseArgs(args, opt));
            std::ostringstream output;
            {
                test::CoutRedirectGuard redirect(output);
                ASSERT_TRUE(cli::RunCommand(opt));
            }
            EXPECT_FALSE(output.str().empty());
        }
        {
            cli::CliOption opt{};
            std::vector<std::string_view> args{"ctar", "tree", suffixless_archive};
            ASSERT_TRUE(ParseArgs(args, opt));
            ASSERT_TRUE(opt.tree_auto_detect);
            std::ostringstream output;
            {
                test::CoutRedirectGuard redirect(output);
                ASSERT_TRUE(cli::RunCommand(opt));
            }
            ASSERT_FALSE(preset_key_words.empty());
            EXPECT_NE(output.str().find(preset_key_words.front()), std::string::npos);
        }
        {
            cli::CliOption opt{};
            std::vector<std::string_view> args{"ctar", "tree", suffixless_archive, arg_source};
            ASSERT_TRUE(ParseArgs(args, opt));
            std::ostringstream output;
            {
                test::CoutRedirectGuard redirect(output);
                ASSERT_TRUE(cli::RunCommand(opt));
            }
            ASSERT_FALSE(preset_key_words.empty());
            EXPECT_NE(output.str().find(preset_key_words.front()), std::string::npos);
        }
    }

    TEST_F(CommandPresetFileTest, DumpMetadataToStdout)
    {
        cli::CliOption pack_opt{};
        std::vector<std::string_view> pack_args{"ctar", "pack", arg_source, arg_pack_file};
        auto status = ParseArgs(pack_args, pack_opt);
        ASSERT_TRUE(status);
        auto result_status = cli::RunCommand(pack_opt);
        ASSERT_TRUE(result_status);

        cli::CliOption dump_opt{};
        std::vector<std::string_view> dump_args{"ctar", "dump", arg_pack_file};
        status = ParseArgs(dump_args, dump_opt);
        ASSERT_TRUE(status);

        std::ostringstream output_buf;
        {
            test::CoutRedirectGuard redirect(output_buf);
            result_status = cli::RunCommand(dump_opt);
            ASSERT_TRUE(result_status);
        }

        std::string dump_text = output_buf.str();
        for (const auto& keyword : preset_key_words)
        {
            EXPECT_NE(dump_text.find(keyword), std::string::npos) << "dump output missing keyword: " << keyword;
        }
    }

    TEST_F(CommandPresetFileTest, DumpMetadataWithTitleToStdout)
    {
        cli::CliOption pack_opt{};
        std::vector<std::string_view> pack_args{"ctar", "pack", arg_source, arg_pack_file};
        auto status = ParseArgs(pack_args, pack_opt);
        ASSERT_TRUE(status);
        auto result_status = cli::RunCommand(pack_opt);
        ASSERT_TRUE(result_status);

        cli::CliOption dump_opt{};
        std::vector<std::string_view> dump_args{"ctar", "dump", "-H", arg_pack_file};
        status = ParseArgs(dump_args, dump_opt);
        ASSERT_TRUE(status);

        std::ostringstream output_buf;
        {
            test::CoutRedirectGuard redirect(output_buf);
            result_status = cli::RunCommand(dump_opt);
            ASSERT_TRUE(result_status);
        }
        ASSERT_TRUE(status);

        std::string dump_text = output_buf.str();
        for (const auto& keyword : preset_key_words)
        {
            EXPECT_NE(dump_text.find(keyword), std::string::npos) << "dump output missing keyword: " << keyword;
        }
        EXPECT_NE(dump_text.find(tsv::kTsvHeaderName), std::string::npos) << "Dump output missing TSV header";
    }


    TEST_F(CommandPresetFileTest, DumpMetadataToTsv)
    {
        cli::CliOption pack_opt{};
        std::vector<std::string_view> pack_args{"ctar", "pack", arg_source, arg_pack_file};
        auto status = ParseArgs(pack_args, pack_opt);
        ASSERT_TRUE(status);
        auto result_status = cli::RunCommand(pack_opt);
        ASSERT_TRUE(result_status);

        std::string tsv_output_path = unpack_dir_ / "meta_export.tsv";

        // dump -o xxx.tsv archive.ctar
        cli::CliOption dump_opt{};
        std::vector<std::string_view> dump_args{"ctar", "dump", "-o", tsv_output_path, arg_pack_file};
        status = ParseArgs(dump_args, dump_opt);
        ASSERT_TRUE(status);
        result_status = cli::RunCommand(dump_opt);
        ASSERT_TRUE(result_status);

        ASSERT_TRUE(fs::exists(tsv_output_path));
        const auto tsv_size = fs::file_size(tsv_output_path);
        EXPECT_GT(tsv_size, 0);
    }


} // namespace ctar

int main(int argc, char** argv)
{
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
// test_cli.cpp
