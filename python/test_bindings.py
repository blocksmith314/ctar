"""Smoke test for the ctar Python bindings.

Run after `pip install .`, or point PYTHONPATH at a CMake build configured with
-DBUILD_PYTHON=ON.
"""

import pathlib
import tempfile

import ctar


def expect(condition, message):
    if not condition:
        raise AssertionError(message)


def test_round_trip(tmp):
    root = pathlib.Path(tmp) / "source"
    (root / "sub").mkdir(parents=True)
    (root / "a.txt").write_text("hello")
    (root / "empty.bin").write_bytes(b"")
    (root / "sub" / "b.bin").write_bytes(bytes(range(256)))

    archive = pathlib.Path(tmp) / "out.ctar"
    stats = ctar.pack(root, archive)
    expect(stats.file_count == 3, f"file_count={stats.file_count}")
    expect(stats.directory_count == 2, f"directory_count={stats.directory_count}")
    expect(stats.block_count == 2, f"block_count={stats.block_count}")
    expect(stats.original_bytes == 5 + 0 + 256, f"original_bytes={stats.original_bytes}")
    expect(stats.stored_bytes == archive.stat().st_size, "stored_bytes must match the archive size")

    surviving_view = None
    surviving_file = None
    with ctar.open(archive) as reader:
        expect(reader.namelist("/") == ["/a.txt", "/empty.bin", "/sub"], reader.namelist("/"))
        expect(
            reader.namelist("/", recursive=True)
            == ["/a.txt", "/empty.bin", "/sub", "/sub/b.bin"],
            "recursive namelist",
        )

        info = reader.getinfo("/a.txt")
        expect(info.path == "/a.txt" and not info.is_dir and info.is_file, "file info")
        expect(info.size == 5, f"info.size={info.size}")
        expect(reader.getinfo("/sub").is_dir, "directory info")

        expect(reader.read("/a.txt") == b"hello", "read bytes")
        expect(reader.read("/empty.bin") == b"", "empty file")
        expect(reader.read("/sub/b.bin") == bytes(range(256)), "binary file")

        view = reader.readbuffer("/a.txt")
        expect(isinstance(view, memoryview), f"readbuffer returned {type(view)}")
        expect(bytes(view) == b"hello", "memoryview contents")
        surviving_view = view
        surviving_file = reader.open("/a.txt")

        with reader.open("/a.txt") as handle:
            expect(handle.size == 5, f"file size={handle.size}")
            expect(handle.read(2) == b"he", "read(2)")
            expect(handle.tell() == 2, "tell after read")
            expect(handle.read() == b"llo", "read rest")
            expect(handle.read() == b"", "read at EOF")
            handle.seek(0)
            buffer = bytearray(5)
            expect(handle.readinto(buffer) == 5, "readinto count")
            expect(bytes(buffer) == b"hello", "readinto contents")
            handle.seek(-2, 2)
            expect(handle.read() == b"lo", "seek from end")
            handle.seek(2**62)
            expect(handle.read() == b"", "seek past end")
            try:
                handle.seek(-1)
            except ValueError:
                pass
            else:
                raise AssertionError("negative seek must raise ValueError")
            try:
                handle.seek(2**63)
            except (OverflowError, TypeError):
                pass
            else:
                raise AssertionError("huge seek must raise OverflowError")
            handle.seek(0)
            try:
                handle.readinto(memoryview(bytearray(8))[::2])
            except ValueError:
                pass
            else:
                raise AssertionError("strided readinto must raise ValueError")
            expect(handle.readall() == b"hello", "readall")

        try:
            reader.read("/missing")
        except ctar.NotFoundError:
            pass
        else:
            raise AssertionError("missing path must raise NotFoundError")

        try:
            reader.read("/../etc/passwd")
        except ctar.InvalidArgumentError:
            pass
        else:
            raise AssertionError("traversal must raise InvalidArgumentError")

    try:
        reader.namelist("/")
    except ValueError:
        pass
    else:
        raise AssertionError("a closed archive must raise ValueError")

    # Buffers and file handles own their data; closing the archive is enough.
    expect(bytes(surviving_view) == b"hello", "memoryview must outlive the archive")
    expect(surviving_file.read() == b"hello", "file handle must outlive the archive")
    surviving_file.close()
    for attribute in ("size",):
        try:
            getattr(surviving_file, attribute)
        except ValueError:
            pass
        else:
            raise AssertionError(f"closed file must raise ValueError for {attribute}")
    try:
        surviving_file.readable()
    except ValueError:
        pass
    else:
        raise AssertionError("closed file must raise ValueError for readable()")

    # Error mapping.
    try:
        ctar.open(pathlib.Path(tmp) / "missing.ctar")
    except ctar.ArchiveIOError:
        pass
    else:
        raise AssertionError("missing archive must raise ArchiveIOError")

    corrupt = pathlib.Path(tmp) / "corrupt.ctar"
    corrupt.write_bytes(b"not an archive")
    try:
        ctar.open(corrupt)
    except ctar.CorruptArchiveError:
        pass
    else:
        raise AssertionError("corrupt archive must raise CorruptArchiveError")

    with ctar.open(archive, max_file_size=1) as small:
        try:
            small.read("/a.txt")
        except ctar.TooLargeError:
            pass
        else:
            raise AssertionError("file budget must raise TooLargeError")

    try:
        ctar.open(archive, max_metadata_size=1)
    except ctar.CorruptArchiveError:
        pass
    else:
        raise AssertionError("metadata budget must raise CorruptArchiveError")

    # Write options and safety checks.
    forced = ctar.pack(root, archive, compression="lz4hc", level=9, threads=2, force=True)
    expect(forced.file_count == 3, "forced repack")

    try:
        ctar.pack(root, root / "inside.ctar")
    except ctar.InvalidArgumentError:
        pass
    else:
        raise AssertionError("archive inside the source must raise InvalidArgumentError")

    try:
        ctar.pack(root, pathlib.Path(tmp) / "bad.ctar", compression="zstd")
    except ValueError:
        pass
    else:
        raise AssertionError("unknown compression must raise ValueError")


def test_version():
    expect(bool(ctar.__version__), "ctar.__version__ must be set")
    try:
        from importlib.metadata import PackageNotFoundError, version
    except ImportError:  # pragma: no cover - Python < 3.8 fallback
        return
    try:
        installed = version("ctar")
    except PackageNotFoundError:
        return
    expect(installed == ctar.__version__, f"package version {installed} != module {ctar.__version__}")


def test_wheel_contents():
    try:
        from importlib.metadata import PackageNotFoundError, files
    except ImportError:  # pragma: no cover - Python < 3.8 fallback
        return
    try:
        entries = files("ctar")
    except PackageNotFoundError:
        return
    if entries is None:
        return
    bad = []
    for entry in entries:
        name = str(entry)
        if (
            name.endswith((".a", ".pc"))
            or "/include/" in name
            or "/lib/" in name
            or "/cmake/" in name
        ):
            bad.append(name)
    expect(not bad, f"wheel contains C++ SDK files: {bad}")


def main():
    test_version()
    test_wheel_contents()
    with tempfile.TemporaryDirectory() as tmp:
        test_round_trip(tmp)
    print("python bindings: ok")


if __name__ == "__main__":
    main()
