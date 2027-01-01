中文 | [English](./README.md)

# ctar - 非常快速的打包工具

ctar（Cloud-era Tar）是一款受传统 tar 启发的现代归档工具，主要面向海量小文件的使用场景，充分利用多线程进行打包，相比传统 tar 有更快的打包速度，并针对云对象存储的使用场景进行了优化，特别适用于 AI、自动驾驶等需要处理海量多模态数据的行业。

## 核心功能

- **多线程打包与解包** —— 默认使用全部 CPU 核心，可以指定线程数，文件越多收益越明显
- **按文件随机读取** —— 归档内每个文件的偏移都记录在索引中，可以只读取单个文件或一批文件，无需下载或解压整个归档
- **面向云对象存储的布局** —— 同一目录的文件集中存放，便于按块拉取与并发读取
- **可选压缩** —— `lz4`（默认，偏向速度）、`lz4hc`（偏向压缩率）、`none`（不压缩）；`jpeg`、`png`、`parquet` 等已压缩格式自动跳过
- **可调的压缩参数** —— 可以控制 lz4 加速因子或 lz4hc 压缩级别
- **元数据索引** —— 权限（9 位 rwx）、属主、属组和修改时间会记录在索引中，可通过 `ls` / `dump` 查看；`unpack` 暂不恢复这些元数据
- **归档与本地目录皆可查看** —— `tree` 打印目录树，`ls` 列出元信息，`dump` 导出可过滤的 TSV 索引

更多功能可用 `--help` 查看。

## 限制

- `pack`（以及 `tree` 扫描本地目录时）会**静默跳过**符号链接、FIFO、socket 和设备节点；
  只有普通文件和目录会被归档。
- `unpack` 不会跟随目标目录中的符号链接（即使指定 `--force`）：归档路径的目录或文件组件是
  符号链接时会报错，而不是穿过它写入；`--force` 只覆盖已有的普通文件。输出目录路径本身由用户
  指定，允许经过符号链接（例如 macOS 的 `/tmp`）。
- 在大小写不敏感或 Unicode 规范化不敏感的文件系统上，`unpack` 会检测两个归档条目是否落到
  同一个输出对象（相同的 device 和 inode），发现冲突时报错而不是合并写入。这也覆盖 Unicode
  大小写和规范化别名。
- 打包不含任何普通文件的目录会以非零状态失败，且目标路径保持不变：
  不会创建新归档，也不会修改已有归档。

## 基准测试
测试环境：Apple Silicon macOS  
测试数据集：[linux](https://github.com/torvalds/linux.git) 源码目录, 文件数量约 10 万，大小约 2G   
使用 hyperfine 工具，每组运行10次。  

| 命令                                                                   | 平均耗时  | 峰值内存 | 压缩后文件大小 |
|----------------------------------------------------------------------|-------|---|---------|
| `./ctar pack -t 8 linux linux.ctar`                                  | 6 秒   | 861.1 MiB | 810M    |
| `tar -cf - linux                   \| lz4 -T8 -c -f > linux.tar.lz4` | 104 秒 | 31.3 MiB | 736M    |

在此数据集上，`ctar` 的打包速度比 `tar + lz4` **快 17 倍**。

### 取舍说明
- `tar + lz4`：流式流水线设计，内存占用低。性能受磁盘 IO 限制，测试结果波动较大。
- `ctar`：先将数据集加载至内存再执行并行压缩。压缩速度大幅提升，但峰值内存开销显著更高。

> 注意：本次基准测试在**热页缓存**条件下执行。结果会随硬件、数据集大小以及冷存储读取场景发生变化。

## 安装

### 预编译二进制
项目提供静态独立可执行文件，无需本地编译，下载后即可直接使用。

| 平台 | 独立可执行文件 |
|---|---|
| Linux x86_64 | `ctar-<版本>-linux-x86_64` |
| macOS arm64 | `ctar-<版本>-macos-arm64` |

> **macOS 要求**：需要 macOS **13.3 及以上**，且必须为 Apple Silicon。

#### 方法一：手动下载
访问 [Releases](https://github.com/blocksmith314/ctar/releases) 页面，根据操作系统选择对应的二进制文件下载。赋予执行权限后，即可直接运行。

#### 方法二：命令行一键安装
在终端执行以下脚本，自动下载、部署并将程序安装到系统 PATH：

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
# 验证安装
ctar --help
```

> **macOS 用户注意**：浏览器下载的二进制会被 Gatekeeper 拦截，提示「Apple 无法验证……是否包含恶意软件」。这不是病毒告警，而是该产物未做 Apple 开发者签名与公证。清除隔离标记即可：
>
> ```shell
> xattr -d com.apple.quarantine ./ctar-$VERSION-macos-arm64
> ```
>
> 或者改用 `curl` 下载 —— 它不会写入隔离标记。

## 常用命令

```shell
# 打包文件
ctar pack input_dir pack_file.ctar

# 解包文件
ctar unpack pack_file.ctar output_dir

# 以目录树的形式查看已打包的目录
ctar tree pack_file.ctar

# 显示文件的元信息
ctar ls pack_file.ctar

# 显示文件元信息和索引信息，索引信息可以用来快速读取单个文件或者一批文件
ctar dump pack_file.ctar
```

归档按内容（文件头与文件尾的 magic）识别，而不是按文件名识别：`.ctar` 只是命名约定，
`pack`、`unpack`、`tree`、`ls`、`dump` 和 `stat` 都接受任意文件名。单参数的 `tree`
会根据路径判断：目录按本地目录显示，首尾 magic 都匹配的文件按归档显示。

`pack` 先写入目标目录下的临时文件，只有归档完整写入并同步后才发布到最终路径，因此失败或中断
不会在最终文件名下留下半成品归档。未指定 `--force` 时最后一步使用硬链接，已有归档不会被覆盖；
文件系统不支持硬链接时打包会失败并提示使用 `--force`。

`unpack` 默认将单个文件的解压大小限制为 1 GiB；可用
`--max-decompressed-size SIZE` 调整（`0` 表示不限制）。超过预算的文件会被拒绝，
在分块支持（#38）落地前需要显式调大预算。

解包还会把并发任务的临时缓冲总量限制在 1 GiB；可用
`--max-unpack-memory SIZE` 调整（`0` 表示不限制）。超过总预算的单个 block 可以独占运行，
因此大文件仍可解包，但恶意归档无法再按线程数放大内存占用。

归档读取命令（`unpack`、`tree`、`ls`、`dump`、`stat`）还会把存储和未压缩 metadata
都限制为 1 GiB；可用 `--max-metadata-size SIZE` 调整（`0` 表示不限制）。这样小的
恶意归档无法膨胀成数 GiB 的 metadata 缓冲区。

一般情况下，使用 `pack` 和 `unpack` 命令即可满足大部分的需求，文件越多收益越明显。如果有其他需求，如将打包后的文件放在云端，但只想获取打包文件中的部分数据时，可参考下面的简短教程。

## 简短教程

假设一个目录下有如下文件：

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

### 打包

```shell
> ctar pack input_dir pack_file.ctar
file count: 10, original bytes: 630
pack file bytes: 10201 (compressed payload bytes: 190)
elapsed time: 10 ms, compression size percent: 30.16%, Throughput: 61.5K/s
```

- 利用多线程将指定文件夹下的指定文件进行打包
- `file count` 打包的文件总数
- `original bytes` 目录下原始文件的字节总数
- `pack file bytes` 生成归档文件的实际大小
- `compressed payload bytes` 压缩后的文件 payload 总大小；不包含元数据区、块间 padding 和尾部 magic
- `elapsed time` 总耗时，单位总是毫秒
- `compression size percent` 压缩率，计算公式 `compressed payload bytes`/`original bytes`
- `Throughput` 吞吐，计算公式 `original bytes`/`elapsed time`

归档大小可以这样核对：

```
pack file bytes = header + file data + metadata (compressed) + 4
```

metadata 只有达到 1 MiB 才会压缩；低于阈值时 compressed 和 original 两个值相等。`stat` 对 1.0.0 旧归档
会回退到旧布局。

### 解包

```shell
> ctar unpack pack_file.ctar output_dir
file count: 10, original bytes: 630
pack file bytes: 10201 (compressed payload bytes: 190)
elapsed time: 1 ms, compression size percent: 30.16%, Throughput: 615.2K/s
```

- 利用多线程进行解包，会将打包的整个目录解压到 `output_dir` 中
- 字段含义与 `pack` 相同；`pack file bytes` 是输入归档文件的大小
- 旧归档如果存在块间 padding，第二行会额外显示 `padding bytes`

### 归档统计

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

- `directories` 包含根目录
- `file data` 是压缩后的文件 payload 总大小
- `metadata (compressed)` 是存储的 metadata 大小；`metadata (original)` 是压缩前大小
- metadata 只有达到 1 MiB 才压缩，所以小归档两个值相等
- 1.0.0 旧归档会回退到旧布局（`header`、`metadata`、`compressed data`、`tail magic`）

### 查看目录树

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

### 查看文件元信息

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

- 第 1 列：权限位
- 第 2 列：owner，文件属主
- 第 3 列：group，文件属组
- 第 4 列：文件大小
- 第 5 列：文件最后修改时间
- 第 6 列：文件路径

#### 查看指定目录的文件元信息

```shell
> ctar ls pack_file.ctar input_dir/log
-rw-r--r--  odyssey  staff  63  Oct 04 22:27  input_dir/log/file0.txt
-rw-r--r--  odyssey  staff  63  Oct 04 22:27  input_dir/log/file1.txt
```

### 查看文件的元信息和文件的索引信息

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

- 第 1 列：文件所属 block 的 id，打包时会根据文件夹中文件的分布来将文件打包到不同的 block 中，block 的 id 从 0 开始自增
- 第 2 列：文件所属目录的 id，对打包文件夹进行扫描时，会为每个文件夹分配一个 id, 从 1 开始自增
- 第 3 列：文件的 id，对打包文件夹进行扫描时，会为每个文件分配一个 id, 从 1 开始自增
- 第 4 列：文件的权限值，Unix 文件权限模型
- 第 5 列：owner，文件属主
- 第 6 列：group，文件属组
- 第 7 列：文件最后修改的时间戳
- 第 8 列：文件相对于整个打包文件的索引，可用于读取单个文件
- 第 9 列：原始文件大小
- 第 10 列：压缩后的文件大小
- 第 11 列：目录名
- 第 12 列：文件名

注意：输出按 `block_id` 排序，与各 block 在打包文件中的物理顺序不一定一致。

#### 注意

1. 可以根据 block_id 的所有文件计算出整个 block 的开始位置和大小，从而一次性的读取整个 block，如果将打包文件存储在云端，这种方法可以加快获取文件的速度
2. 默认压缩算法为 `lz4`，偏向于更快的处理速度。如果希望更高的压缩率，可以用 `ctar pack -c lz4hc` 指定 `lz4hc`，并通过 `-p` 调整压缩级别
3. 压缩文件时，对于常见的已压缩的文件不会进行压缩，如 `parquet`、`jpeg` 等

#### 查看指定目录的文件的元信息和文件的索引信息

```shell
> ctar dump -H pack_file.ctar input_dir/log
block_id	dir_id	file_id	permissions	owner	group	modify_time	offset	original_size	compressed_size	dir_name	file_name
2	5	4	420	odyssey	staff	1791124062503	12288	63	19	input_dir/log	file0.txt
2	5	5	420	odyssey	staff	1791124062503	12307	63	19	input_dir/log	file1.txt
```

### 将 dump 结果写到文件中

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

## 文件格式设计

如果你想了解打包文件的格式设计，请参考[文件格式设计](./doc/file_format_CN.md)。

## 从源码构建

| 依赖 | 要求 |
|---|---|
| CMake | **3.20** 及以上 |
| 编译器 | **GCC 14+** 或 **Clang 18+** |
| git | 任意较新版本 |

```shell
git clone -b main --single-branch --depth 1 https://github.com/blocksmith314/ctar.git
cd ctar
mkdir build
cd build
cmake .. -DCMAKE_BUILD_TYPE=Release
cmake --build .
cmake --install . # --prefix ./user_defined_install_path
```

### 在 CMake 项目中使用安装的库

```cmake
find_package(ctar CONFIG REQUIRED)
target_link_libraries(app PRIVATE ctar::ctar)
```

```cpp
#include <ctar/ctar.h>
```

安装的 `libctar.a` 已内置 LZ4 和 xxhash，不需要额外安装压缩库。只有 `include/ctar/` 下的头文件是公共的；
`src/` 下的头文件属于内部实现，不会安装。
内置的 `LZ4_*`/`XXH*` 符号属于 `libctar.a`，可能与使用方自己的同名库冲突。

### 在 C++ 中读取归档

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

读取单个文件只访问该文件自身存储的字节；`.parquet`、`.jpeg` 等后缀列表中的文件以原始形式存储，
返回时无需解压。压缩文件会解压并按归档中的 XXH64 校验后再返回。`ReaderOptions` 可限制 metadata
大小和单文件大小（`0` 表示不限制）。整个过程不会解压到磁盘。

### 在 C++ 中创建归档

```cpp
#include <ctar/ctar.h>

ctar::WriterOptions options;
options.compression = ctar::Compression::kLz4; // kNone / kLz4 / kLz4Hc
options.level       = 0;                       // 0 表示算法默认值
options.threads     = 0;                       // 0 表示硬件并发数

auto stats = ctar::Pack("some/dir", "out.ctar", options);
if (!stats)
{
    // stats.error().code, stats.error().message
}
// stats->file_count、directory_count、block_count、original_bytes、stored_bytes
```

`Pack` 是原子写入：失败时目标路径不变，也不会留下临时文件。`force` 覆盖已有归档；
`filter_junk` 会跳过 `.DS_Store` 等垃圾文件。`threads = 0` 使用硬件并发数，显式值会截断到
16（与 CLI 一致）。归档路径必须位于源目录之外，否则后续打包会把上一次的归档也打进去。

### Python 绑定

```shell
python -m pip install .
```

```python
import ctar

stats = ctar.pack("some/dir", "out.ctar", compression="lz4", level=0, threads=0)
with ctar.open("out.ctar") as archive:
    print(archive.namelist("/"))            # 直接子项
    print(archive.namelist("/", recursive=True))
    info = archive.getinfo("/sub/a.txt")    # path、size、mtime_ms、permissions、owner、group、is_dir
    data = archive.read("/sub/a.jpg")       # bytes
    view = archive.readbuffer("/a.parquet") # memoryview，零拷贝
    with archive.open("/a.parquet") as handle:  # 文件对象：read/readinto/seek/tell
        ...
```

`ctar.open` 和 `ctar.pack` 接受 `str` 或 `os.PathLike`。返回 buffer 的调用会在 I/O 和解压期间释放
GIL；`readbuffer()` 返回由内存归档缓冲区支撑的 `memoryview`，pyarrow/PIL 可直接使用而无需拷贝。
错误以 `ctar.Error` 子类抛出（`NotFoundError`、`InvalidArgumentError`、`CorruptArchiveError`、
`ArchiveIOError`、`TooLargeError`、`UnsupportedError`）。wheel 只包含 Python 扩展；C++ SDK 需通过
`cmake --install` 单独安装。macOS 上 Python 构建默认使用 13.3 部署目标（可用
`-DCMAKE_OSX_DEPLOYMENT_TARGET` 覆盖）；纯 C++ 构建仍需显式传入该参数。发布 wheel 时目标为
macOS 13.3+ arm64 和 Linux x86_64。cibuildwheel 轮子留作后续。

**暂不支持**：Windows、Intel Mac、arm64 Linux、glibc 低于 2.28 的系统（如 CentOS 7），以及使用 musl 的系统（如 Alpine）。

### Sanitizer 构建

`BUILD_ASAN=ON` 会为库、CLI 和测试启用 AddressSanitizer 与 UBSan，并把未定义行为当作硬失败
（`-fno-sanitize-recover=undefined`）：

```shell
cmake -S . -B build-asan -G Ninja -DCMAKE_BUILD_TYPE=Debug -DBUILD_ASAN=ON
cmake --build build-asan
(cd build-asan && ctest --output-on-failure)
```

支持 GCC 和 Clang（含 AppleClang）。不要用于发布构建；CI 在每个 PR 上运行同样的配置
（`Linux / GCC 14 (ASan + UBSan)`）。

`BUILD_TSAN=ON` 会为库、CLI 和测试启用 ThreadSanitizer，用于检查线程池和并发解包路径；
它不能与 `BUILD_ASAN` 同时启用。CI 在每个 PR 上运行该配置（`Linux / GCC 14 (TSan)`）。

`BUILD_FUZZERS=ON` 会使用 Clang 构建 libFuzzer 目标 `fuzz_archive_metadata`，并启用 ASan 和 UBSan；
它需要 Clang，且不能与 `BUILD_ASAN` 或 `BUILD_TSAN` 同时启用。CI 任务 `Linux / Clang 19 (libFuzzer)`
会在每个 PR 上运行一次短时 smoke：

```shell
cmake -S . -B build-fuzz -G Ninja -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
  -DBUILD_TEST=OFF -DBUILD_CLI=OFF -DBUILD_FUZZERS=ON
cmake --build build-fuzz --target fuzz_archive_metadata fuzz_seed_corpus
./build-fuzz/fuzz_seed_corpus /tmp/ctar-fuzz-corpus
./build-fuzz/fuzz_archive_metadata /tmp/ctar-fuzz-corpus -max_len=65536 -timeout=10 -runs=2000
```

seed corpus 由当前序列化结构生成；如果归档格式发生变化，重新运行 `fuzz_seed_corpus` 即可刷新。

## License

`ctar` 遵循 Apache License (Version 2.0) 开源许可证。`ctar` 包含的部分第三方组件可能遵循其它开源许可证。相关详细信息可以查看 NOTICE 文件。
