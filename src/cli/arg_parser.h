#ifndef CTAR_ARG_PARSER_H
#define CTAR_ARG_PARSER_H
#include <filesystem>
#include <iostream>
#include <ostream>
#include <string>
#include "src/core/file_format.h"
#include "src/core/options.h"
#include "src/utils/status.h"

namespace ctar::cli
{
    enum class CommandType : uint8_t
    {
        UNKNOWN = 0,
        HELP,
        VERSION,
        PACK,
        UNPACK,
        TREE,
        LS,
        DUMP,
        HASH,
        STAT
    };

    [[nodiscard]] constexpr CommandType GetCommandType(std::string_view arg) noexcept
    {
        if (arg == "--help" || arg == "help")
            return CommandType::HELP;
        if (arg == "--version" || arg == "-v" || arg == "-V" || arg == "version")
            return CommandType::VERSION;
        if (arg == "pack")
            return CommandType::PACK;
        if (arg == "unpack")
            return CommandType::UNPACK;
        if (arg == "tree")
            return CommandType::TREE;
        if (arg == "ls")
            return CommandType::LS;
        if (arg == "dump")
            return CommandType::DUMP;
        if (arg == "hash")
            return CommandType::HASH;
        if (arg == "stat")
            return CommandType::STAT;
        return CommandType::UNKNOWN;
    }

    struct CliOption
    {
        CommandType cmd{CommandType::UNKNOWN};
        std::string source_path;
        std::string output_path;
        std::string pack_file_path;
        std::string specified_path;
        // Set for a one-argument `tree <path>`; RunCommand decides whether the path
        // is a local directory or an archive by inspecting it, not by its suffix.
        bool tree_auto_detect = false;
        std::string dump_file_path;
        CompressionConfig comp_config;
        unsigned thread_cnt = 0;
        bool recursive{true};
        bool enable_human_readable = false;
        bool enable_dump_header = false;
        // Allow replacing existing entries (unpack) or an existing archive (pack).
        bool force = false;
        // Per-file decompressed-size limit for unpack; 0 disables the limit.
        uint64_t max_decompressed_file_size = kDefaultMaxDecompressedFileSize;
        // Aggregate transient-memory limit for concurrent unpack tasks; 0 disables it.
        uint64_t max_unpack_memory_bytes = kDefaultMaxUnpackMemoryBytes;
        // Per-archive uncompressed metadata limit for archive readers; 0 disables it.
        uint64_t max_metadata_size = kDefaultMaxMetadataSize;

        std::string input_data;
        bool enable_hash_file = false;
    };


    void PrintHelp();
    void PrintHelp(std::ostream& out);

    /// @brief Report a command-line parse error on stderr with a short usage hint.
    void PrintParseError(const ErrorStatus& status);

    std::string TrimTrailingSlash(std::string_view path);

    Status ParseCommonOptions(int argc, char** argv, int& pos, CliOption& opt, std::string_view subcommand_name);

    /// @brief Parse a command line into @p opt. All command-specific fields start
    /// from their default values, so a previously used CliOption can be reused.
    Status ParseArgs(int argc, char** argv, CliOption& opt);
    [[nodiscard]] Status ParseArgs(const std::vector<std::string_view>& args, CliOption& opt);

    namespace detail
    {
        /// @brief Probe whether @p path is a regular file whose first and last
        /// four bytes are the ctar magic number. Returns true for a ctar archive,
        /// false for a readable non-archive or non-regular file, and an error
        /// when the file cannot be opened, inspected or read.
        ResultStatus<bool> HasCtarMagic(const std::filesystem::path& path);
    } // namespace detail

    void PrintStats(const FileStats& file_stats, uint64_t pack_file_bytes, int64_t elapsed_time,
                    std::ostream& out = std::cout);

    Status RunCommand(const CliOption& opt);


} // namespace ctar::cli
#endif // CTAR_ARG_PARSER_H
