// A write stays private until size and digest have both been verified.
std::string PathText(const std::filesystem::path& path) {
#if defined(_WIN32)
    return WideToUtf8(path.native());
#else
    return path.string();
#endif
}

std::filesystem::path CheckedPath(std::string_view text) {
    auto path = SafeFsPath(text);
    if (!path)
        throw std::runtime_error("路径无效");
    return *path;
}

std::string ChildPath(std::string_view parent, std::string_view leaf) {
    if (!ValidLeafName(leaf))
        throw std::runtime_error("文件名无效");
    return PathText(CheckedPath(parent) / std::filesystem::path(std::u8string_view(
                                              reinterpret_cast<const char8_t*>(leaf.data()), leaf.size())));
}

class TransferFile {
public:
    TransferFile() = default;
    TransferFile(const TransferFile&) = delete;
    TransferFile& operator=(const TransferFile&) = delete;
    ~TransferFile() { Close(); }
    std::uint64_t size{};
    std::int64_t stamp{};
#if defined(_WIN32)
    struct FileSlot {
        HANDLE handle{INVALID_HANDLE_VALUE};
        bool writable{};
        std::filesystem::path target_path;
        std::filesystem::path temp_path;
        BCRYPT_HASH_HANDLE hash{};
        std::string hash_hex;
    };

    FileSlot file_;
    void Close() noexcept {
        auto& slot = file_;
        if (slot.hash) {
            BCryptDestroyHash(slot.hash);
            slot.hash = nullptr;
        }
        if (slot.handle != INVALID_HANDLE_VALUE) {
            CloseHandle(slot.handle);
            slot.handle = INVALID_HANDLE_VALUE;
        }
        slot = {};
    }

    void OpenRead(std::string_view name) {
        Close();
        const auto path = SafeFsPath(name);
        auto* slot = &file_;
        if (!path)
            throw std::runtime_error("路径无效");
        if (!PlainAncestors(*path))
            throw std::runtime_error("路径包含重解析点或无法访问");
        const auto attrs = GetFileAttributesW(path->c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES)
            throw std::runtime_error(Win32ErrorUtf8(GetLastError()));
        if ((attrs & FILE_ATTRIBUTE_DIRECTORY) || (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) {
            throw std::runtime_error("只能读取普通文件");
        }
        HANDLE file =
            CreateFileW(path->c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (file == INVALID_HANDLE_VALUE)
            throw std::runtime_error(Win32ErrorUtf8(GetLastError()));
        LARGE_INTEGER length{};
        if (!GetFileSizeEx(file, &length)) {
            const DWORD err = GetLastError();
            CloseHandle(file);
            throw std::runtime_error(Win32ErrorUtf8(err));
        }
        BY_HANDLE_FILE_INFORMATION info{};
        if (!GetFileInformationByHandle(file, &info) || GetFileType(file) != FILE_TYPE_DISK ||
            (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) {
            CloseHandle(file);
            throw std::runtime_error("只能读取普通文件");
        }
        slot->handle = file;
        slot->writable = false;
        slot->target_path = *path;
        slot->temp_path.clear();
        slot->hash_hex.clear();
        if (BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, &slot->hash, nullptr, 0, nullptr, 0, 0) < 0) {
            slot->hash = nullptr;
        }

        size = length.QuadPart;
        stamp = FileTimeStamp(info.ftLastWriteTime);
    }
    void OpenWrite(std::string_view name) {
        Close();
        const auto path = SafeFsPath(name);
        auto* slot = &file_;
        if (!path || path->filename().empty())
            throw std::runtime_error("目标路径无效");
        const auto attrs = GetFileAttributesW(path->c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES &&
            ((attrs & FILE_ATTRIBUTE_DIRECTORY) || (attrs & FILE_ATTRIBUTE_REPARSE_POINT))) {
            throw std::runtime_error("目标路径不可写入");
        }
        std::array<UCHAR, 12> random{};
        if (BCryptGenRandom(nullptr, random.data(), static_cast<ULONG>(random.size()),
                            BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) {
            throw std::runtime_error("无法生成临时文件名");
        }
        std::wstring temp_name = L".p2ptmp.";
        constexpr wchar_t hex[] = L"0123456789abcdef";
        for (const auto byte : random) {
            temp_name += hex[byte >> 4];
            temp_name += hex[byte & 0xf];
        }
        const auto temp_path = path->parent_path() / temp_name;
        HANDLE file = CreateFileW(temp_path.c_str(), GENERIC_WRITE | DELETE, 0, nullptr, CREATE_NEW,
                                  FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (file == INVALID_HANDLE_VALUE)
            throw std::runtime_error(Win32ErrorUtf8(GetLastError()));
        FILE_DISPOSITION_INFO disposition{TRUE};
        if (!SetFileInformationByHandle(file, FileDispositionInfo, &disposition, sizeof(disposition))) {
            const auto error = GetLastError();
            CloseHandle(file);
            DeleteFileW(temp_path.c_str());
            throw std::runtime_error(Win32ErrorUtf8(error));
        }
        slot->handle = file;
        slot->writable = true;
        slot->target_path = *path;
        slot->temp_path = temp_path;
        slot->hash_hex.clear();
        if (BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, &slot->hash, nullptr, 0, nullptr, 0, 0) < 0) {
            slot->hash = nullptr;
        }
    }
    void Seek(std::int64_t position) {
        LARGE_INTEGER offset{};
        offset.QuadPart = position;
        auto* slot = &file_;
        if (!SetFilePointerEx(slot->handle, offset, nullptr, FILE_BEGIN))
            throw std::runtime_error(Win32ErrorUtf8(GetLastError()));
        if (slot->hash) {
            BCryptDestroyHash(slot->hash);
            slot->hash = nullptr;
        }
        slot->hash_hex.clear();
    }
    std::string Read(std::size_t requested) {
        auto* slot = &file_;
        const auto chunk =
            static_cast<DWORD>(std::min<std::int64_t>(requested, static_cast<std::int64_t>(max_fs_read_chunk)));
        std::string buffer(chunk, '\0');
        DWORD read{};
        if (!::ReadFile(slot->handle, buffer.data(), chunk, &read, nullptr)) {
            throw std::runtime_error(Win32ErrorUtf8(GetLastError()));
        }
        if (read > 0 && slot->hash) {
            if (BCryptHashData(slot->hash, reinterpret_cast<PUCHAR>(buffer.data()), read, 0) < 0) {
                BCryptDestroyHash(slot->hash);
                slot->hash = nullptr;
            }
        }

        buffer.resize(read);
        return buffer;
    }
    void Write(std::string_view data) {
        auto* slot = &file_;
        std::size_t written_total = 0;
        while (written_total < data.size()) {
            DWORD written{};
            const auto to_write = static_cast<DWORD>(std::min<std::size_t>(data.size() - written_total, 64 * 1024));
            if (!WriteFile(slot->handle, data.data() + written_total, to_write, &written, nullptr) || written == 0) {
                throw std::runtime_error(Win32ErrorUtf8(GetLastError()));
            }
            if (slot->hash) {
                if (BCryptHashData(slot->hash, reinterpret_cast<PUCHAR>(const_cast<char*>(data.data() + written_total)),
                                   written, 0) < 0) {
                    BCryptDestroyHash(slot->hash);
                    slot->hash = nullptr;
                }
            }
            written_total += written;
        }
    }
    std::string Digest() {
        auto* slot = &file_;
        if (slot->hash_hex.empty() && slot->hash) {
            std::array<UCHAR, 32> digest{};
            const auto status = BCryptFinishHash(slot->hash, digest.data(), static_cast<ULONG>(digest.size()), 0);
            BCryptDestroyHash(slot->hash);
            slot->hash = nullptr;
            if (status >= 0) {
                constexpr char hex[] = "0123456789abcdef";
                slot->hash_hex.resize(64);
                for (std::size_t i = 0; i < digest.size(); ++i) {
                    slot->hash_hex[i * 2] = hex[digest[i] >> 4];
                    slot->hash_hex[i * 2 + 1] = hex[digest[i] & 0xf];
                }
            }
        }

        return slot->hash_hex;
    }
    void Commit() {
        auto* slot = &file_;
        if (slot->hash) {
            BCryptDestroyHash(slot->hash);
            slot->hash = nullptr;
        }
        FILE_DISPOSITION_INFO disposition{FALSE};
        if (!FlushFileBuffers(slot->handle) ||
            !SetFileInformationByHandle(slot->handle, FileDispositionInfo, &disposition, sizeof(disposition))) {
            const auto error = GetLastError();
            Close();
            throw std::runtime_error(Win32ErrorUtf8(error));
        }
        CloseHandle(slot->handle);
        slot->handle = INVALID_HANDLE_VALUE;
        const auto temp = std::move(slot->temp_path);
        const auto target = std::move(slot->target_path);
        *slot = {};
        if (!MoveFileExW(temp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            const DWORD err = GetLastError();
            DeleteFileW(temp.c_str());
            throw std::runtime_error(Win32ErrorUtf8(err));
        }
    }
#else
    LinuxPluginFile file_;
    void Close() noexcept { file_.clear(); }
    void OpenRead(std::string_view name) {
        Close();
        struct stat info {};
        if (!file_.openRead(CheckedPath(name), info))
            throw std::runtime_error("无法打开文件");
        size = info.st_size;
        stamp = static_cast<std::int64_t>(info.st_mtim.tv_sec) * 1000000000 + info.st_mtim.tv_nsec;
    }
    void OpenWrite(std::string_view name) {
        Close();
        if (!file_.openWrite(CheckedPath(name)))
            throw std::runtime_error("无法创建临时文件");
    }
    void Seek(std::int64_t position) {
        if (!file_.seek(position))
            throw std::runtime_error("文件定位失败");
    }
    std::string Read(std::size_t count) {
        auto data = file_.read(count);
        if (!data)
            throw std::runtime_error("读取失败");
        return data->toStdString();
    }
    void Write(std::string_view data) {
        if (!file_.write(data))
            throw std::runtime_error("写入失败");
    }
    std::string Digest() { return file_.hashResult().toStdString(); }
    void Commit() {
        if (!file_.commit())
            throw std::runtime_error("保存文件失败");
    }
#endif
};

bool PlainEntry(const std::filesystem::path& path, bool dir) {
#if defined(_WIN32)
    return IsPlainPath(path, dir) && PlainAncestors(path);
#else
    if (path == path.root_path())
        return dir && path == "/";
    struct stat info {};
    DirectoryHandle parent(path.parent_path());
    return parent.get() >= 0 && !fstatat(parent.get(), path.filename().c_str(), &info, AT_SYMLINK_NOFOLLOW) &&
           (dir ? S_ISDIR(info.st_mode) : S_ISREG(info.st_mode));
#endif
}

template <class T> void Pack(std::string& data, T value) {
    static_assert(std::endian::native == std::endian::little);
    data.append(reinterpret_cast<const char*>(&value), sizeof(value));
}

template <class T = std::uint32_t> T Unpack(std::string_view data, size_t offset = 0) {
    if (offset > data.size() || data.size() - offset < sizeof(T))
        throw std::runtime_error("数据包不完整");
    T value{};
    std::memcpy(&value, data.data() + offset, sizeof(value));
    return value;
}
std::string PackId(std::uint32_t id) {
    std::string result;
    Pack(result, id);
    return result;
}
