English | [中文](./README_CN.md)

# ctar - an extremely fast packing tool

ctar (Cloud-era Tar) is a modern archiving tool inspired by traditional tar.
It is designed for workloads with huge numbers of small files.
Packing is fully multithreaded, making it faster than traditional tar, and the resulting archive is optimized for cloud object storage.
It is a good fit for industries such as AI and autonomous driving that process large volumes of multimodal data.

## Core features

- **Multithreaded packing and unpacking** — uses all CPU cores by default; the thread count can be configured, and the more files there are the bigger the win
- **Per-file random access** — every file's offset is recorded in the index, so a single file or a batch of files can be read without downloading or extracting the whole archive
- **A layout built for cloud object storage** — the files of one directory are stored together, which makes block-level fetching and parallel reads cheap
- **Optional compression** — `lz4` (default, favours speed), `lz4hc` (favours ratio) or `none`; already-compressed formats such as `jpeg`, `png` and `parquet` are skipped
- **Tunable compression** — the lz4 acceleration factor or the lz4hc compression level can be set
- **Metadata indexing** — the 9 rwx permission bits, owner, group and modification time are recorded in the index and shown by `ls` / `dump`; `unpack` does not restore them yet
- **Inspect archives and local directories alike** — `tree` prints the directory tree, `ls` lists metadata, `dump` exports a filterable TSV index

Run `ctar --help` for the rest.

## Limitations

- Symlinks, FIFOs, sockets and device nodes are **skipped silently** during `pack` (and when `tree`
  scans a local directory); only regular files and directories are archived.
- `unpack` never follows symlinks inside the destination directory, even with `--force`: an archive
  path whose directory or file component is a symlink fails instead of writing through it. `--force`
  overwrites existing regular files only. The output directory path itself is supplied by the user
  and may be reached through a symlink (for example `/tmp` on macOS).
- On case-insensitive or normalization-insensitive filesystems, `unpack` detects when two archive
  entries resolve to the same output object (same device and inode) and fails instead of merging
  them. This also covers Unicode case and normalization aliases.
- Packing a tree that contains no regular files fails with a non-zero exit status and leaves the
  destination untouched: no archive is created, and an existing archive is not modified.

## Benchmark
Benchmark environment: Apple Silicon macOS  
Test dataset: [linux](https://github.com/torvalds/linux.git) source directory, ~100k files, approximately 2G in size.  
Hyperfine, 10 runs each.  

| Command                                                              | Mean Wall Time | Peak Memory | Compressed Size |
|----------------------------------------------------------------------|----------------|-------------|-----------------|
| `./ctar pack -t 8 linux linux.ctar`                                  | 6 s            | 861.1 MiB   | 810M            |
| `tar -cf - linux \| lz4 -T8 -c -f > linux.tar.lz4`                   | 104 s          | 31.3 MiB    | 736M            |

`ctar` is **17× faster** than `tar + lz4` on this dataset.

### Tradeoffs
- `tar + lz4`: Streaming pipeline design with low memory footprint. Performance is heavily bounded by disk I/O and shows large variance between runs.
- `ctar`: Loads the dataset into memory before parallel compression. It achieves drastically faster packing at the cost of much higher peak memory usage.

> Note: This benchmark uses hot page cache. Results may vary depending on hardware, dataset size, and cold storage access scenarios.

## Installation

### Prebuilt Binaries
Static standalone binaries are provided. No local compilation required; you can run the program directly after download.

| Platform | Standalone Executable |
|---|---|
| Linux x86_64 | `ctar-<version>-linux-x86_64` |
| macOS arm64 | `ctar-<version>-macos-arm64` |

> **macOS Requirement**: macOS **13.3 or newer**, Apple Silicon only.

#### Method 1: Manual Download  

Visit the [Releases](https://github.com/blocksmith314/ctar/releases) page and download the binary matching your operating system. Grant execute permission and run it directly.

#### Method 2: CLI One-Liner Installation

Run the script below in your terminal to download, deploy and install the binary to system PATH automatically:
```shell
VERSION=v1.1.1
BASE=https://github.com/blocksmith314/ctar/releases/download/$VERSION
# Linux x86_64
curl -sSL -O "$BASE/ctar-$VERSION-linux-x86_64"
chmod +x ctar-$VERSION-linux-x86_64
sudo mv ctar-$VERSION-linux-x86_64 /usr/local/bin/ctar
# macOS arm64 (Apple Silicon)
curl -sSL -O "$BASE/ctar-$VERSION-macos-arm64"
chmod +x ctar-$VERSION-macos-arm64
sudo mv ctar-$VERSION-macos-arm64 /usr/local/bin/ctar
# Verify installation
ctar --help
```

> **macOS**: a binary downloaded through a browser is blocked by Gatekeeper with
> "Apple cannot check it for malicious software". That is not a malware warning —
> the artifact is simply not signed with an Apple Developer ID or notarized.
> Clear the quarantine attribute to run it:
>
> ```shell
> xattr -d com.apple.quarantine ./ctar-$VERSION-macos-arm64
> ```
>
> Downloading with `curl` instead avoids the attribute altogether.

## Common commands

```shell
# Pack files
ctar pack input_dir pack_file.ctar

# Unpack files
ctar unpack pack_file.ctar output_dir

# View the packed directory as a directory tree
ctar tree pack_file.ctar

# Show file metadata
ctar ls pack_file.ctar

# Show file metadata and index information; the index information can be used to
# quickly read a single file or a batch of files
ctar dump pack_file.ctar
```

Archives are identified by their content (the leading and trailing magic), not by their file name:
`.ctar` is only a naming convention, so `pack`, `unpack`, `tree`, `ls`, `dump` and `stat` accept any
file name. A single-argument `tree` treats a directory as a local folder and a file whose leading and
trailing magic both match the ctar magic as an archive.

`pack` writes to a temporary file in the destination directory and publishes it only after the archive is
complete and synced, so a failed or interrupted pack never leaves a partial archive under the final name.
Without `--force` the final step uses a hard link, so an existing archive is never overwritten; on a
filesystem that cannot create hard links the pack fails and asks for `--force`.

`unpack` limits each file's decompressed size to 1 GiB by default; use
`--max-decompressed-size SIZE` to change it (`0` disables the limit). Larger files
are rejected until chunked unpacking (#38) lands.

It also limits the aggregate transient buffers held by concurrent unpack tasks to
1 GiB by default; use `--max-unpack-memory SIZE` to change it (`0` disables the
limit). A single block larger than the limit may run alone, so one large file still
unpacks, but a crafted archive cannot multiply memory by the thread count.

Archive readers (`unpack`, `tree`, `ls`, `dump`, `stat`) also limit the stored
and uncompressed metadata regions to 1 GiB by default; use
`--max-metadata-size SIZE` to change it (`0` disables the limit). This keeps a
small crafted archive from expanding into a multi-gigabyte metadata buffer.

In most cases the `pack` and `unpack` commands are all you need, and the more files there are, the more noticeable
the benefit. If you have other requirements — for example, storing the packed file in the cloud but wanting to
retrieve only part of the data inside it — refer to the short tutorial below.

## Short tutorial

Suppose a directory contains the following files:

```shell
input_dir/config/device/file2.txt
input_dir/config/device/file3.txt
input_dir/config/network/file4.txt
input_dir/log/file0.txt
input_dir/log/file1.txt
input_dir/media/sensor/1/file7.bin
input_dir/media/sensor/1/file8.bin
input_dir/media/sensor/1/file9.bin
input_dir/resource/bin/file5.bin
input_dir/resource/bin/file6.bin
```

### Packing

```shell
> ctar pack input_dir pack_file.ctar
file count: 10, original bytes: 630
pack file bytes: 10201 (compressed payload bytes: 190)
elapsed time: 10 ms, compression size percent: 30.16%, Throughput: 61.5K/s
```

- Packs the specified files under the specified directory using multiple threads
- `file count`: the total number of files packed
- `original bytes`: the total number of bytes of the original files in the directory
- `pack file bytes`: the actual size of the generated archive file
- `compressed payload bytes`: the total size of the compressed file payloads; excludes the metadata region,
  block padding and the trailing magic
- `elapsed time`: total elapsed time; the unit is always milliseconds
- `compression size percent`: compression ratio, computed as `compressed payload bytes` / `original bytes`
- `Throughput`: throughput, computed as `original bytes` / `elapsed time`

The archive size can be accounted for as:

```
pack file bytes = header + file data + metadata (compressed) + 4
```

Metadata is compressed only when it reaches 1 MiB; below that, the compressed and original metadata sizes are
equal. `stat` still reports the 1.0.0 layout for older archives.

### Unpacking

```shell
> ctar unpack pack_file.ctar output_dir
file count: 10, original bytes: 630
pack file bytes: 10201 (compressed payload bytes: 190)
elapsed time: 1 ms, compression size percent: 30.16%, Throughput: 615.2K/s
```

- Unpacks using multiple threads, restoring the entire packed directory into `output_dir`
- The fields have the same meaning as for `pack`; `pack file bytes` is the size of the input archive
- Older archives with per-block padding also show `padding bytes` in the second line

### Archive statistics

```shell
> ctar stat pack_file.ctar
file count: 10, directories: 10, blocks: 5
original bytes: 630
compression size percent: 30.16%

layout (bytes):
  pack file bytes:            10201
    header:                    4096
    file data:                  190
    metadata (compressed):     5911
    metadata (original):       5911
    tail magic:                   4
```

- `directories` includes the root directory
- `file data` is the compressed file payload total
- `metadata (compressed)` is the stored metadata size; `metadata (original)` is its size before compression
- metadata is compressed only when it reaches 1 MiB, so small archives show equal values
- 1.0.0 archives fall back to the old layout (`header`, `metadata`, `compressed data`, `tail magic`)

### Viewing the directory tree

```shell
> ctar tree pack_file.ctar
input_dir
├── config
│   ├── device
│   │   ├── file2.txt
│   │   └── file3.txt
│   └── network
│       └── file4.txt
├── log
│   ├── file0.txt
│   └── file1.txt
├── media
│   └── sensor
│       └── 1
│           ├── file7.bin
│           ├── file8.bin
│           └── file9.bin
└── resource
    └── bin
        ├── file5.bin
        └── file6.bin
```

### Viewing file metadata

```shell
> ctar ls pack_file.ctar
-rw-r--r--  odyssey  staff  63  Oct 04 22:27  input_dir/config/device/file2.txt
-rw-r--r--  odyssey  staff  63  Oct 04 22:27  input_dir/config/device/file3.txt
-rw-r--r--  odyssey  staff  63  Oct 04 22:27  input_dir/config/network/file4.txt
-rw-r--r--  odyssey  staff  63  Oct 04 22:27  input_dir/log/file0.txt
-rw-r--r--  odyssey  staff  63  Oct 04 22:27  input_dir/log/file1.txt
-rw-r--r--  odyssey  staff  63  Oct 04 22:27  input_dir/media/sensor/1/file7.bin
-rw-r--r--  odyssey  staff  63  Oct 04 22:27  input_dir/media/sensor/1/file8.bin
-rw-r--r--  odyssey  staff  63  Oct 04 22:27  input_dir/media/sensor/1/file9.bin
-rw-r--r--  odyssey  staff  63  Oct 04 22:27  input_dir/resource/bin/file5.bin
-rw-r--r--  odyssey  staff  63  Oct 04 22:27  input_dir/resource/bin/file6.bin
```

- Column 1: permission bits
- Column 2: owner, the file's owning user
- Column 3: group, the file's owning group
- Column 4: file size
- Column 5: file last modification time
- Column 6: file path

#### Viewing file metadata for a specified directory

```shell
> ctar ls pack_file.ctar input_dir/log
-rw-r--r--  odyssey  staff  63  Oct 04 22:27  input_dir/log/file0.txt
-rw-r--r--  odyssey  staff  63  Oct 04 22:27  input_dir/log/file1.txt
```

### Viewing file metadata and file index information

```shell
> ctar dump -H pack_file.ctar
block_id	dir_id	file_id	permissions	owner	group	modify_time	offset	original_size	compressed_size	dir_name	file_name
0	3	1	420	odyssey	staff	1791124062503	20480	63	19	input_dir/config/device	file2.txt
0	3	2	420	odyssey	staff	1791124062504	20499	63	19	input_dir/config/device	file3.txt
1	4	3	420	odyssey	staff	1791124062504	16384	63	19	input_dir/config/network	file4.txt
2	5	4	420	odyssey	staff	1791124062503	12288	63	19	input_dir/log	file0.txt
2	5	5	420	odyssey	staff	1791124062503	12307	63	19	input_dir/log	file1.txt
3	8	6	420	odyssey	staff	1791124062504	24576	63	19	input_dir/media/sensor/1	file7.bin
3	8	7	420	odyssey	staff	1791124062504	24595	63	19	input_dir/media/sensor/1	file8.bin
3	8	8	420	odyssey	staff	1791124062504	24614	63	19	input_dir/media/sensor/1	file9.bin
4	10	9	420	odyssey	staff	1791124062504	8192	63	19	input_dir/resource/bin	file5.bin
4	10	10	420	odyssey	staff	1791124062504	8211	63	19	input_dir/resource/bin	file6.bin
```

- Column 1: the id of the block the file belongs to. During packing, files are distributed into different blocks according to how they are laid out across directories; block ids start at 0 and increase
- Column 2: the id of the directory the file belongs to. When scanning the packed directory, each directory is assigned an id, starting at 1 and increasing
- Column 3: the file id. When scanning the packed directory, each file is assigned an id, starting at 1 and increasing
- Column 4: the file's permission value, using the Unix file permission model
- Column 5: owner, the file's owning user
- Column 6: group, the file's owning group
- Column 7: the file's last modification timestamp
- Column 8: the file's index relative to the whole pack file, usable for reading a single file
- Column 9: original file size
- Column 10: compressed file size
- Column 11: directory name
- Column 12: file name

Note that rows are sorted by `block_id`, which is not necessarily the physical order of the blocks within the
pack file.

#### Notes

1. The start position and size of an entire block can be worked out from all the files sharing a `block_id`, so the
   whole block can be read in one shot. If the pack file is stored in the cloud, this approach speeds up file retrieval
2. The default compression algorithm is `lz4`, which favors faster processing speed. If a higher compression ratio is
   desired, pass `ctar pack -c lz4hc` to use `lz4hc` and tune the level with `-p`
3. When compressing files, commonly seen already-compressed files such as `parquet` and `jpeg` are left uncompressed

#### Viewing metadata and index information for files in a specified directory

```shell
> ctar dump -H pack_file.ctar input_dir/log
block_id	dir_id	file_id	permissions	owner	group	modify_time	offset	original_size	compressed_size	dir_name	file_name
2	5	4	420	odyssey	staff	1791124062503	12288	63	19	input_dir/log	file0.txt
2	5	5	420	odyssey	staff	1791124062503	12307	63	19	input_dir/log	file1.txt
```

### Writing dump output to a file

```shell
> ctar dump -o pack_file_meta.tsv pack_file.ctar
> cat pack_file_meta.tsv
0	3	1	420	odyssey	staff	1791124062503	20480	63	19	input_dir/config/device	file2.txt
0	3	2	420	odyssey	staff	1791124062504	20499	63	19	input_dir/config/device	file3.txt
1	4	3	420	odyssey	staff	1791124062504	16384	63	19	input_dir/config/network	file4.txt
2	5	4	420	odyssey	staff	1791124062503	12288	63	19	input_dir/log	file0.txt
2	5	5	420	odyssey	staff	1791124062503	12307	63	19	input_dir/log	file1.txt
3	8	6	420	odyssey	staff	1791124062504	24576	63	19	input_dir/media/sensor/1	file7.bin
3	8	7	420	odyssey	staff	1791124062504	24595	63	19	input_dir/media/sensor/1	file8.bin
3	8	8	420	odyssey	staff	1791124062504	24614	63	19	input_dir/media/sensor/1	file9.bin
4	10	9	420	odyssey	staff	1791124062504	8192	63	19	input_dir/resource/bin	file5.bin
4	10	10	420	odyssey	staff	1791124062504	8211	63	19	input_dir/resource/bin	file6.bin
```

## File format design

If you want to understand the design of the pack file format, see [File format design](./doc/file_format.md).

## Building from source

| Dependency | Requirement |
|---|---|
| CMake | **3.20** or newer |
| Compiler | **GCC 14+** or **Clang 18+** |
| git | any recent version |

```shell
git clone -b main --single-branch --depth 1 https://github.com/blocksmith314/ctar.git
cd ctar
mkdir build
cd build
cmake .. -DCMAKE_BUILD_TYPE=Release
cmake --build .
cmake --install . # --prefix ./user_defined_install_path
```

### Using the installed library

```cmake
find_package(ctar CONFIG REQUIRED)
target_link_libraries(app PRIVATE ctar::ctar)
```

```cpp
#include <ctar/ctar.h>
```

The installed `libctar.a` bundles LZ4 and xxhash, so no separate compression library is needed. Only the
headers under `include/ctar/` are public; `src/` headers are internal and are not installed. The
bundled `LZ4_*`/`XXH*` symbols are part of `libctar.a` and may collide with a consumer's own copies of those
libraries.

### Reading an archive from C++

```cpp
#include <ctar/ctar.h>

auto reader = ctar::ArchiveReader::Open("pack_file.ctar");
if (!reader)
{
    // reader.error().code, reader.error().message
}

auto entries = reader->List("/", /*recursive=*/true);
auto info    = reader->Stat("/hello.txt");
auto data    = reader->ReadFile("/image.jpg");   // std::shared_ptr<const ctar::Buffer>
auto file    = reader->OpenFile("/data.parquet");
char         buf[4096];
file->ReadAt(0, buf);
```

Reading one file touches only that file's stored bytes; `.parquet`, `.jpeg` and other suffix-listed entries
are stored raw and are returned without decompression. Compressed files are decompressed and verified
against the archive's XXH64 before being returned. `ReaderOptions` bounds the metadata size and the
per-file size (`0` disables the limit). Nothing is extracted to disk.

### Creating an archive from C++

```cpp
#include <ctar/ctar.h>

ctar::WriterOptions options;
options.compression = ctar::Compression::kLz4; // kNone / kLz4 / kLz4Hc
options.level       = 0;                       // 0 = algorithm default
options.threads     = 0;                       // 0 = hardware concurrency

auto stats = ctar::Pack("some/dir", "out.ctar", options);
if (!stats)
{
    // stats.error().code, stats.error().message
}
// stats->file_count, stats->directory_count, stats->block_count,
// stats->original_bytes, stats->stored_bytes
```

`Pack` is atomic: on failure the destination is untouched and no temporary file remains. `force`
replaces an existing archive; `filter_junk` skips `.DS_Store` and friends. `threads = 0` uses the hardware
concurrency, while an explicit value is clamped to 16 (CLI parity). The archive path must be outside the
source directory, otherwise a later pack would archive the previous archive.

### Python bindings

```shell
python -m pip install .
```

```python
import ctar

stats = ctar.pack("some/dir", "out.ctar", compression="lz4", level=0, threads=0)
with ctar.open("out.ctar") as archive:
    print(archive.namelist("/"))            # direct children
    print(archive.namelist("/", recursive=True))
    info = archive.getinfo("/sub/a.txt")    # path, size, mtime_ms, permissions, owner, group, is_dir
    data = archive.read("/sub/a.jpg")       # bytes
    view = archive.readbuffer("/a.parquet") # memoryview, no copy
    with archive.open("/a.parquet") as handle:  # file-like: read/readinto/seek/tell
        ...
```

`ctar.open` and `ctar.pack` accept `str` or `os.PathLike`. Buffer-returning calls release the GIL around
I/O and decompression; `readbuffer()` returns a `memoryview` backed by the in-memory archive buffer, so
pyarrow/PIL can consume it without copying. Errors raise `ctar.Error` subclasses (`NotFoundError`,
`InvalidArgumentError`, `CorruptArchiveError`, `ArchiveIOError`, `TooLargeError`, `UnsupportedError`).
The wheel contains only the Python extension; install the C++ SDK separately with `cmake --install`.
On macOS, Python builds default to a 13.3 deployment target (override with
`-DCMAKE_OSX_DEPLOYMENT_TARGET`); a plain C++ build still needs that flag explicitly. Published wheels,
when available, will target macOS 13.3+ arm64 and Linux x86_64. Wheels via cibuildwheel are a follow-up.

**Not supported**: Windows, Intel Macs, arm64 Linux, systems with glibc older than 2.28 (such as CentOS 7), and
musl-based distributions such as Alpine.

### Sanitizer build

`BUILD_ASAN=ON` instruments the library, the CLI and the tests with AddressSanitizer and UBSan, and turns
undefined behaviour into a hard failure (`-fno-sanitize-recover=undefined`):

```shell
cmake -S . -B build-asan -G Ninja -DCMAKE_BUILD_TYPE=Debug -DBUILD_ASAN=ON
cmake --build build-asan
(cd build-asan && ctest --output-on-failure)
```

GCC and Clang (including AppleClang) are supported. Do not use it for release builds; the CI job
`Linux / GCC 14 (ASan + UBSan)` runs this configuration on every pull request.

`BUILD_TSAN=ON` instruments the library, CLI and tests with ThreadSanitizer for the thread pool and
concurrent unpack paths. It cannot be combined with `BUILD_ASAN`; the CI job `Linux / GCC 14 (TSan)`
runs this configuration on every pull request.

`BUILD_FUZZERS=ON` builds the Clang libFuzzer target `fuzz_archive_metadata` with ASan and UBSan
instrumentation. It requires Clang and cannot be combined with `BUILD_ASAN` or `BUILD_TSAN`. The CI job
`Linux / Clang 19 (libFuzzer)` runs a short smoke run on every pull request:

```shell
cmake -S . -B build-fuzz -G Ninja -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
  -DBUILD_TEST=OFF -DBUILD_CLI=OFF -DBUILD_FUZZERS=ON
cmake --build build-fuzz --target fuzz_archive_metadata fuzz_seed_corpus
./build-fuzz/fuzz_seed_corpus /tmp/ctar-fuzz-corpus
./build-fuzz/fuzz_archive_metadata /tmp/ctar-fuzz-corpus -max_len=65536 -timeout=10 -runs=2000
```

The seed corpus is generated from the current serialization structs; rerun `fuzz_seed_corpus` if the archive format changes.

## License

`ctar` is released under the Apache License (Version 2.0). Some of the third-party components included in `ctar` may
be covered by other open-source licenses. See the NOTICE file for details.
