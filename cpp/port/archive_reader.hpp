#pragma once
#include <archive.h>
#include <archive_entry.h>
#include <filesystem>
#include <locale.h>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

namespace mktpack::port {

class ArchiveReader {
    std::unique_ptr<archive, decltype(&archive_read_free)> reader{archive_read_new(), archive_read_free};
    archive_entry* entry = nullptr;

    void check(int status) const {
        if (status == ARCHIVE_OK) return;
        const char* message = archive_error_string(reader.get());
        throw std::runtime_error(message ? message : "读取压缩包失败");
    }

public:
    enum class Format { Zip, TarGzip };

    ArchiveReader(const void* data, size_t size, Format format = Format::Zip) {
        if (format == Format::Zip) check(archive_read_support_format_zip_seekable(reader.get()));
        else {
            check(archive_read_support_filter_gzip(reader.get()));
            check(archive_read_support_format_tar(reader.get()));
        }
        check(archive_read_open_memory(reader.get(), data, size));
    }

    explicit ArchiveReader(const std::filesystem::path& zip) {
        check(archive_read_support_format_zip_seekable(reader.get()));
#ifdef _WIN32
        check(archive_read_open_filename_w(reader.get(), zip.c_str(), 64 * 1024));
#else
        check(archive_read_open_filename(reader.get(), zip.c_str(), 64 * 1024));
#endif
    }

    bool next() {
#ifdef __linux__
        // libarchive 按当前字符集转换成员名。仅在读头时切换本线程，保留调用方的 locale。
        static const locale_t utf8 = newlocale(LC_CTYPE_MASK, "C.UTF-8", nullptr);
        const auto previous = uselocale(utf8);
#endif
        const int status = archive_read_next_header(reader.get(), &entry);
#ifdef __linux__
        uselocale(previous);
#endif
        if (status == ARCHIVE_EOF) return false;
        check(status);
        return true;
    }

    std::string_view name() const {
#ifdef _WIN32
        const char* path = archive_entry_pathname_utf8(entry);
#else
        const char* path = archive_entry_pathname(entry);
#endif
        if (!path) throw std::runtime_error("无法读取压缩包成员名");
        return path;
    }

    bool regular() const { return archive_entry_filetype(entry) == AE_IFREG; }
    bool directory() const { return archive_entry_filetype(entry) == AE_IFDIR; }
    la_int64_t position() const { return archive_filter_bytes(reader.get(), 0); }

    template<class Visit>
    void read(Visit visit) {
        for (;;) {
            const void* data;
            size_t size;
            la_int64_t offset;
            const int status = archive_read_data_block(reader.get(), &data, &size, &offset);
            if (status == ARCHIVE_EOF) return;
            check(status);
            if (size) visit(std::string_view(static_cast<const char*>(data), size));
        }
    }

    std::string text() {
        std::string result;
        read([&](std::string_view part) { result.append(part); });
        return result;
    }
};
}
