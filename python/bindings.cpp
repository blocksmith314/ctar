#include <pybind11/buffer_info.h>
#include <pybind11/pybind11.h>
#include <pybind11/stl/filesystem.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <limits>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <ctar/ctar.h>

namespace py = pybind11;

namespace
{

    struct Info
    {
        std::string path;
        bool is_dir = false;
        uint64_t size = 0;
        int64_t mtime_ms = 0;
        uint32_t permissions = 0;
        std::string owner;
        std::string group;
    };

    Info ToInfo(const ctar::Entry& entry)
    {
        return Info{entry.path,   entry.kind == ctar::EntryKind::kDirectory, entry.size,
                    entry.mtime_ms, entry.permissions,                      entry.owner,
                    entry.group};
    }

    struct PackStats
    {
        uint64_t file_count = 0;
        uint64_t directory_count = 0;
        uint64_t block_count = 0;
        uint64_t original_bytes = 0;
        uint64_t stored_bytes = 0;
    };

    struct PyFile
    {
        ctar::File file;
        uint64_t pos = 0;
        bool closed = false;
    };

    struct PyArchive
    {
        ctar::ArchiveReader reader;
        bool closed = false;

        explicit PyArchive(ctar::ArchiveReader value) : reader(std::move(value)) {}
    };

    enum ExceptionIndex : int
    {
        kBaseError = 0,
        kNotFoundError,
        kInvalidArgumentError,
        kCorruptionError,
        kIoError,
        kTooLargeError,
        kUnsupportedError,
        kExceptionCount,
    };

    PyObject* g_exceptions[kExceptionCount] = {};

    int ExceptionIndexFor(const ctar::ErrorCode code) noexcept
    {
        switch (code)
        {
        case ctar::ErrorCode::kNotFound:
            return kNotFoundError;
        case ctar::ErrorCode::kInvalidArgument:
            return kInvalidArgumentError;
        case ctar::ErrorCode::kCorruption:
            return kCorruptionError;
        case ctar::ErrorCode::kIo:
            return kIoError;
        case ctar::ErrorCode::kTooLarge:
            return kTooLargeError;
        case ctar::ErrorCode::kUnsupported:
            return kUnsupportedError;
        case ctar::ErrorCode::kRuntimeError:
            break;
        }
        return kBaseError;
    }

    [[noreturn]] void Throw(const ctar::Error& error)
    {
        PyObject* exception = g_exceptions[ExceptionIndexFor(error.code)];
        PyErr_SetString(exception != nullptr ? exception : PyExc_RuntimeError, error.message.c_str());
        throw py::error_already_set();
    }

    py::object CreateException(py::module_& module, const char* name, PyObject* base)
    {
        const std::string qualified = std::string("ctar.") + name;
        PyObject* exception = PyErr_NewException(qualified.c_str(), base, nullptr);
        if (exception == nullptr)
        {
            throw py::error_already_set();
        }
        py::object object = py::reinterpret_steal<py::object>(exception);
        module.attr(name) = object;
        return object;
    }

    // Buffer objects returned by the C++ API hold a shared_ptr<const Buffer>.
    // The Python wrapper stores the same control block, so a memoryview created
    // from it keeps the bytes alive without copying.
    py::object BufferObject(const std::shared_ptr<const ctar::Buffer>& buffer)
    {
        return py::cast(std::const_pointer_cast<ctar::Buffer>(buffer));
    }

    py::object MemoryViewOf(const std::shared_ptr<const ctar::Buffer>& buffer)
    {
        py::object object = BufferObject(buffer);
        PyObject* view = PyMemoryView_FromObject(object.ptr());
        if (view == nullptr)
        {
            throw py::error_already_set();
        }
        return py::reinterpret_steal<py::object>(view);
    }

    void EnsureOpen(const PyArchive& archive)
    {
        if (archive.closed)
        {
            throw py::value_error("archive is closed");
        }
    }

    void EnsureOpen(const PyFile& file)
    {
        if (file.closed)
        {
            throw py::value_error("I/O operation on closed file");
        }
    }

    bool IsCContiguous(const py::buffer_info& info)
    {
        ssize_t stride = static_cast<ssize_t>(info.itemsize);
        for (ssize_t i = info.ndim - 1; i >= 0; --i)
        {
            if (info.shape[i] > 1 && info.strides[i] != stride)
            {
                return false;
            }
            stride *= info.shape[i];
        }
        return true;
    }

    ctar::Compression ParseCompression(std::string value)
    {
        std::ranges::transform(value, value.begin(),
                               [](const unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (value == "none")
        {
            return ctar::Compression::kNone;
        }
        if (value == "lz4")
        {
            return ctar::Compression::kLz4;
        }
        if (value == "lz4hc" || value == "lz4_hc")
        {
            return ctar::Compression::kLz4Hc;
        }
        throw py::value_error("compression must be 'none', 'lz4' or 'lz4hc'");
    }

    py::bytes ToBytes(const std::shared_ptr<const ctar::Buffer>& buffer)
    {
        if (buffer->size() == 0)
        {
            return py::bytes("", 0);
        }
        return py::bytes(buffer->data(), static_cast<py::ssize_t>(buffer->size()));
    }

    py::bytes Read(PyFile& self, const py::ssize_t size)
    {
        EnsureOpen(self);
        const uint64_t total = self.file.Size();
        const uint64_t remaining = total - std::min<uint64_t>(self.pos, total);
        const uint64_t wanted = size < 0 ? remaining : std::min<uint64_t>(static_cast<uint64_t>(size), remaining);
        std::string data(static_cast<size_t>(wanted), '\0');
        if (wanted > 0)
        {
            auto read = self.file.ReadAt(self.pos, std::span<char>(data.data(), data.size()));
            if (!read)
            {
                Throw(read.error());
            }
            self.pos += read.value();
            data.resize(read.value());
        }
        return py::bytes(data.data(), static_cast<py::ssize_t>(data.size()));
    }

    py::ssize_t ReadInto(PyFile& self, py::buffer buffer)
    {
        EnsureOpen(self);
        py::buffer_info info = buffer.request();
        if (info.readonly)
        {
            throw py::value_error("readinto() argument must be writable");
        }
        if (!IsCContiguous(info))
        {
            throw py::value_error("readinto() argument must be C-contiguous");
        }
        const uint64_t total = self.file.Size();
        const uint64_t remaining = total - std::min<uint64_t>(self.pos, total);
        const size_t capacity = static_cast<size_t>(info.size) * static_cast<size_t>(info.itemsize);
        const size_t wanted = static_cast<size_t>(std::min<uint64_t>(capacity, remaining));
        if (wanted > 0)
        {
            auto read = self.file.ReadAt(self.pos, std::span<char>(static_cast<char*>(info.ptr), wanted));
            if (!read)
            {
                Throw(read.error());
            }
            self.pos += read.value();
            return static_cast<py::ssize_t>(read.value());
        }
        return 0;
    }

    uint64_t Seek(PyFile& self, const int64_t offset, const int whence)
    {
        EnsureOpen(self);
        constexpr int64_t kMaxSeek = std::numeric_limits<int64_t>::max();
        int64_t base = 0;
        switch (whence)
        {
        case 0:
            base = 0;
            break;
        case 1:
            base = static_cast<int64_t>(self.pos);
            break;
        case 2:
            if (self.file.Size() > static_cast<uint64_t>(kMaxSeek))
            {
                throw std::overflow_error("file is too large to seek");
            }
            base = static_cast<int64_t>(self.file.Size());
            break;
        default:
            throw py::value_error("invalid whence");
        }
        if (offset > 0 && base > kMaxSeek - offset)
        {
            throw std::overflow_error("seek position is too large");
        }
        const int64_t target = base + offset;
        if (target < 0)
        {
            throw py::value_error("negative seek position");
        }
        self.pos = static_cast<uint64_t>(target);
        return self.pos;
    }

} // namespace

PYBIND11_MODULE(ctar, m)
{
    m.doc() = "Read and write ctar archives without extracting them to disk.";

    py::object base = CreateException(m, "Error", PyExc_Exception);
    g_exceptions[kBaseError] = base.ptr();
    g_exceptions[kNotFoundError] = CreateException(m, "NotFoundError", base.ptr()).ptr();
    g_exceptions[kInvalidArgumentError] = CreateException(m, "InvalidArgumentError", base.ptr()).ptr();
    g_exceptions[kCorruptionError] = CreateException(m, "CorruptArchiveError", base.ptr()).ptr();
    g_exceptions[kIoError] = CreateException(m, "ArchiveIOError", base.ptr()).ptr();
    g_exceptions[kTooLargeError] = CreateException(m, "TooLargeError", base.ptr()).ptr();
    g_exceptions[kUnsupportedError] = CreateException(m, "UnsupportedError", base.ptr()).ptr();

    m.attr("__version__") = ctar::VersionString();

    py::class_<Info>(m, "Info")
        .def_readonly("path", &Info::path)
        .def_readonly("is_dir", &Info::is_dir)
        .def_property_readonly("is_file", [](const Info& self) { return !self.is_dir; })
        .def_readonly("size", &Info::size)
        .def_readonly("mtime_ms", &Info::mtime_ms)
        .def_readonly("permissions", &Info::permissions)
        .def_readonly("owner", &Info::owner)
        .def_readonly("group", &Info::group)
        .def("__repr__",
             [](const Info& self)
             {
                 return std::string("<ctar.Info path='") + self.path + "'" + (self.is_dir ? " dir" : " file") +
                     " size=" + std::to_string(self.size) + ">";
             });

    py::class_<PackStats>(m, "PackStats")
        .def_readonly("file_count", &PackStats::file_count)
        .def_readonly("directory_count", &PackStats::directory_count)
        .def_readonly("block_count", &PackStats::block_count)
        .def_readonly("original_bytes", &PackStats::original_bytes)
        .def_readonly("stored_bytes", &PackStats::stored_bytes)
        .def("__repr__",
             [](const PackStats& self)
             {
                 return std::string("<ctar.PackStats files=") + std::to_string(self.file_count) +
                     " bytes=" + std::to_string(self.stored_bytes) + ">";
             });

    py::class_<ctar::Buffer, std::shared_ptr<ctar::Buffer>>(m, "Buffer", py::buffer_protocol())
        .def_buffer(
            [](const ctar::Buffer& self)
            {
                char* data = self.size() == 0 ? const_cast<char*>("") : const_cast<char*>(self.data());
                return py::buffer_info(data, 1, "B", 1, {static_cast<py::ssize_t>(self.size())}, {1}, true);
            })
        .def_property_readonly("size", &ctar::Buffer::size)
        .def("tobytes",
             [](const ctar::Buffer& self)
             {
                 return self.size() == 0 ? py::bytes("", 0)
                                         : py::bytes(self.data(), static_cast<py::ssize_t>(self.size()));
             });

    py::class_<PyFile>(m, "File")
        .def_property_readonly("size",
                               [](const PyFile& self)
                               {
                                   EnsureOpen(self);
                                   return self.file.Size();
                               })
        .def_property_readonly("closed", [](const PyFile& self) { return self.closed; })
        .def("readable",
             [](const PyFile& self)
             {
                 EnsureOpen(self);
                 return true;
             })
        .def("seekable",
             [](const PyFile& self)
             {
                 EnsureOpen(self);
                 return true;
             })
        .def("tell", [](const PyFile& self)
             {
        EnsureOpen(self);
        return self.pos; })
        .def("seek", &Seek, py::arg("offset"), py::arg("whence") = 0)
        .def("read", &Read, py::arg("size") = -1)
        .def("readinto", &ReadInto, py::arg("buffer"))
        .def("readall", [](PyFile& self)
             {
        EnsureOpen(self);
        return ToBytes(self.file.ReadAll()); })
        .def("readbuffer", [](PyFile& self)
             {
        EnsureOpen(self);
        return MemoryViewOf(self.file.ReadAll()); })
        .def("close", [](PyFile& self) { self.closed = true; })
        .def("__enter__", [](PyFile& self) -> PyFile& { return self; }, py::return_value_policy::reference_internal)
        .def("__exit__",
             [](PyFile& self, const py::object&, const py::object&, const py::object&)
             {
                 self.closed = true;
                 return false;
             });

    py::class_<PyArchive>(m, "Archive")
        .def_property_readonly("closed", [](const PyArchive& self) { return self.closed; })
        .def("namelist",
             [](PyArchive& self, const std::filesystem::path& path, const bool recursive)
             {
                 EnsureOpen(self);
                 ctar::Result<std::vector<ctar::Entry>> result;
                 {
                     py::gil_scoped_release release;
                     result = self.reader.List(path.string(), recursive);
                 }
                 if (!result)
                 {
                     Throw(result.error());
                 }
                 py::list names;
                 for (const auto& entry : result.value())
                 {
                     names.append(py::str(entry.path));
                 }
                 return names;
             },
             py::arg("path") = "/", py::arg("recursive") = false)
        .def("getinfo",
             [](PyArchive& self, const std::filesystem::path& path)
             {
                 EnsureOpen(self);
                 ctar::Result<ctar::Entry> result;
                 {
                     py::gil_scoped_release release;
                     result = self.reader.Stat(path.string());
                 }
                 if (!result)
                 {
                     Throw(result.error());
                 }
                 return ToInfo(result.value());
             },
             py::arg("path"))
        .def("read",
             [](PyArchive& self, const std::filesystem::path& path)
             {
                 EnsureOpen(self);
                 ctar::Result<std::shared_ptr<const ctar::Buffer>> result;
                 {
                     py::gil_scoped_release release;
                     result = self.reader.ReadFile(path.string());
                 }
                 if (!result)
                 {
                     Throw(result.error());
                 }
                 return ToBytes(result.value());
             },
             py::arg("path"))
        .def("readbuffer",
             [](PyArchive& self, const std::filesystem::path& path)
             {
                 EnsureOpen(self);
                 ctar::Result<std::shared_ptr<const ctar::Buffer>> result;
                 {
                     py::gil_scoped_release release;
                     result = self.reader.ReadFile(path.string());
                 }
                 if (!result)
                 {
                     Throw(result.error());
                 }
                 return MemoryViewOf(result.value());
             },
             py::arg("path"))
        .def("open",
             [](PyArchive& self, const std::filesystem::path& path)
             {
                 EnsureOpen(self);
                 ctar::Result<ctar::File> result;
                 {
                     py::gil_scoped_release release;
                     result = self.reader.OpenFile(path.string());
                 }
                 if (!result)
                 {
                     Throw(result.error());
                 }
                 return PyFile{std::move(result.value()), 0, false};
             },
             py::arg("path"))
        .def("close", [](PyArchive& self) { self.closed = true; })
        .def("__enter__", [](PyArchive& self) -> PyArchive& { return self; },
             py::return_value_policy::reference_internal)
        .def("__exit__",
             [](PyArchive& self, const py::object&, const py::object&, const py::object&)
             {
                 self.closed = true;
                 return false;
             });

    m.def(
        "open",
        [](const std::filesystem::path& path, const uint64_t max_metadata_size, const uint64_t max_file_size)
        {
            ctar::ReaderOptions options;
            options.max_metadata_size = max_metadata_size;
            options.max_file_size = max_file_size;
            ctar::Result<ctar::ArchiveReader> result;
            {
                py::gil_scoped_release release;
                result = ctar::ArchiveReader::Open(path.string(), options);
            }
            if (!result)
            {
                Throw(result.error());
            }
            return std::make_unique<PyArchive>(std::move(result.value()));
        },
        py::arg("path"), py::arg("max_metadata_size") = 1ULL << 30, py::arg("max_file_size") = 1ULL << 30);

    m.def(
        "pack",
        [](const std::filesystem::path& source, const std::filesystem::path& archive, const std::string& compression, const int level,
           const unsigned threads, const bool force, const bool filter_junk)
        {
            ctar::WriterOptions options;
            options.compression = ParseCompression(compression);
            options.level = level;
            options.threads = threads;
            options.force = force;
            options.filter_junk = filter_junk;
            ctar::Result<ctar::WriteStats> result;
            {
                py::gil_scoped_release release;
                result = ctar::Pack(source.string(), archive.string(), options);
            }
            if (!result)
            {
                Throw(result.error());
            }
            PackStats stats;
            stats.file_count = result->file_count;
            stats.directory_count = result->directory_count;
            stats.block_count = result->block_count;
            stats.original_bytes = result->original_bytes;
            stats.stored_bytes = result->stored_bytes;
            return stats;
        },
        py::arg("source"), py::arg("archive"), py::arg("compression") = "lz4", py::arg("level") = 0,
        py::arg("threads") = 0, py::arg("force") = false, py::arg("filter_junk") = true);
}
