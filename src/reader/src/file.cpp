#include <svkt/reader/file.hpp>

#include <cerrno>
#include <cstring>

#ifdef _WIN32
#include <windows.h>
#endif

namespace svkt::reader {

namespace {
constexpr size_t kReadBlock = 4u << 20;   // read granularity
constexpr size_t kWriteBlock = 1u << 20;  // write buffer flush threshold

int64_t tell64(std::FILE* f) {
#ifdef _WIN32
    return _ftelli64(f);
#else
    return static_cast<int64_t>(ftello(f));
#endif
}
int seek64(std::FILE* f, int64_t off, int whence) {
#ifdef _WIN32
    return _fseeki64(f, off, whence);
#else
    return fseeko(f, static_cast<off_t>(off), whence);
#endif
}
}  // namespace

std::FILE* open_file_utf8(const std::string& path, const char* mode_in) {
    // Never inherited by a child process (Windows 'N', POSIX 'e' = O_CLOEXEC): the viewer and the CLI start ssh and
    // other programs while files are open, and an inherited Windows handle keeps the file locked after it is closed.
#ifdef _WIN32
    constexpr char kNoInherit = 'N';
#else
    constexpr char kNoInherit = 'e';
#endif
    std::string m(mode_in);
    if (m.find(kNoInherit) == std::string::npos) m += kNoInherit;
    const char* mode = m.c_str();
#ifdef _WIN32
    auto widen = [](const std::string& s) {
        std::wstring w;
        int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
        if (n > 0) {
            w.resize(static_cast<size_t>(n));
            MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
        }
        return w;
    };
    std::wstring wp = widen(path), wm = widen(mode);
    std::FILE* f = nullptr;
    if (_wfopen_s(&f, wp.c_str(), wm.c_str()) != 0) return nullptr;
    return f;
#else
    return std::fopen(path.c_str(), mode);
#endif
}

// ---------------------------------------------------------------------------------------------------------------
// FileReader
// ---------------------------------------------------------------------------------------------------------------
FileReader::~FileReader() { close(); }

void FileReader::close() {
    if (file_) std::fclose(file_);
    file_ = nullptr;
    memory_mode_ = false;
    std::vector<uint8_t>().swap(buf_);  // release the (up to 4 MiB) read buffer, not just its contents
    pos_ = end_ = 0;
    eof_ = false;
}

bool FileReader::fill(size_t need) {
    if (end_ - pos_ >= need) return true;
    if (memory_mode_ || eof_ || !file_) return false;
    // Move the unread tail to the front, then grow if a single message is bigger than the buffer.
    if (pos_ > 0) {
        std::memmove(buf_.data(), buf_.data() + pos_, end_ - pos_);
        end_ -= pos_;
        pos_ = 0;
    }
    size_t want = std::max(need, kReadBlock);
    if (buf_.size() < want) buf_.resize(want);
    while (end_ < need) {
        size_t got = std::fread(buf_.data() + end_, 1, buf_.size() - end_, file_);
        if (got == 0) {
            eof_ = true;
            break;
        }
        end_ += got;
    }
    return end_ - pos_ >= need;
}

bool FileReader::open(const std::string& path) {
    close();
    error_.clear();
    truncated_ = false;
    offset_ = 0;
    file_ = open_file_utf8(path, "rb");
    if (!file_) {
        error_ = "cannot open '" + path + "': " + std::strerror(errno);
        return false;
    }
    if (seek64(file_, 0, SEEK_END) == 0) {
        int64_t sz = tell64(file_);
        file_size_ = sz > 0 ? static_cast<uint64_t>(sz) : 0;
        seek64(file_, 0, SEEK_SET);
    }
    if (!fill(proto::kFileHeaderSize) || std::memcmp(buf_.data() + pos_, proto::kFileMagic, 8) != 0) {
        error_ = "not an SVKT file (bad magic)";
        close();
        return false;
    }
    std::memcpy(&version_, buf_.data() + pos_ + 8, 2);
    if (version_ != proto::kVersion) {
        error_ = "unsupported SVKT file version " + std::to_string(version_);
        close();
        return false;
    }
    pos_ += proto::kFileHeaderSize;
    offset_ = proto::kFileHeaderSize;
    return true;
}

bool FileReader::open_memory(std::span<const uint8_t> bytes) {
    close();
    error_.clear();
    truncated_ = false;
    buf_.assign(bytes.begin(), bytes.end());
    memory_mode_ = true;
    end_ = buf_.size();
    file_size_ = buf_.size();
    if (end_ < proto::kFileHeaderSize || std::memcmp(buf_.data(), proto::kFileMagic, 8) != 0) {
        error_ = "not an SVKT file (bad magic)";
        close();
        return false;
    }
    std::memcpy(&version_, buf_.data() + 8, 2);
    if (version_ != proto::kVersion) {
        error_ = "unsupported SVKT file version " + std::to_string(version_);
        close();
        return false;
    }
    pos_ = proto::kFileHeaderSize;
    offset_ = pos_;
    return true;
}

bool FileReader::next(FileMessage& out) {
    if (!is_open() || !error_.empty()) return false;
    if (!fill(8)) {
        if (end_ != pos_) truncated_ = true;  // partial stream id / size
        return false;
    }
    uint32_t sid = 0, size = 0;
    std::memcpy(&sid, buf_.data() + pos_, 4);
    std::memcpy(&size, buf_.data() + pos_ + 4, 4);
    if (size == 0 || size > proto::kMaxMessageSize) {
        error_ = "corrupt message frame at offset " + std::to_string(offset_);
        return false;
    }
    size_t total = 8 + size_t(size);
    if (!fill(total)) {
        truncated_ = true;
        return false;
    }
    const uint8_t* p = buf_.data() + pos_;
    out.stream_id = sid;
    out.type = p[8];
    out.payload = std::span<const uint8_t>(p + 9, size - 1);
    out.raw = std::span<const uint8_t>(p + 4, size_t(size) + 4);
    pos_ += total;
    offset_ += total;
    return true;
}

// ---------------------------------------------------------------------------------------------------------------
// FileWriter
// ---------------------------------------------------------------------------------------------------------------
FileWriter::~FileWriter() { close(); }

bool FileWriter::open(const std::string& path) {
    close();
    error_.clear();
    written_ = 0;
    file_ = open_file_utf8(path, "wb");
    if (!file_) {
        error_ = "cannot create '" + path + "': " + std::strerror(errno);
        ok_ = false;
        return false;
    }
    ok_ = true;
    buf_.clear();
    buf_.reserve(kWriteBlock + 64 * 1024);
    proto::write_file_header(buf_);
    written_ = buf_.size();
    return true;
}

bool FileWriter::put(const void* p, size_t n) {
    if (!ok_) return false;
    const auto* b = static_cast<const uint8_t*>(p);
    if (n >= kWriteBlock) {
        if (!flush()) return false;
        if (std::fwrite(b, 1, n, file_) != n) {
            ok_ = false;
            error_ = std::string("write failed: ") + std::strerror(errno);
            return false;
        }
    } else {
        buf_.insert(buf_.end(), b, b + n);
        if (buf_.size() >= kWriteBlock && !flush()) return false;
    }
    written_ += n;
    return true;
}

bool FileWriter::write_raw(uint32_t stream_id, std::span<const uint8_t> framed) {
    if (framed.size() < 5) return false;
    return put(&stream_id, 4) && put(framed.data(), framed.size());
}

bool FileWriter::write_message(uint32_t stream_id, proto::Msg type, std::span<const uint8_t> payload) {
    if (payload.size() + 1 > proto::kMaxMessageSize) return false;
    uint32_t size = static_cast<uint32_t>(payload.size() + 1);
    uint8_t t = static_cast<uint8_t>(type);
    return put(&stream_id, 4) && put(&size, 4) && put(&t, 1) &&
           (payload.empty() || put(payload.data(), payload.size()));
}

bool FileWriter::write_framed_sequence(uint32_t stream_id, std::span<const uint8_t> msgs) {
    size_t pos = 0;
    while (msgs.size() - pos >= 5) {
        uint32_t size = 0;
        std::memcpy(&size, msgs.data() + pos, 4);
        if (size == 0 || size > proto::kMaxMessageSize || msgs.size() - pos - 4 < size) break;
        if (!write_raw(stream_id, msgs.subspan(pos, size_t(size) + 4))) return false;
        pos += size_t(size) + 4;
    }
    return ok_;
}

bool FileWriter::flush() {
    if (!file_) return false;
    if (!buf_.empty() && ok_) {
        if (std::fwrite(buf_.data(), 1, buf_.size(), file_) != buf_.size()) {
            ok_ = false;
            error_ = std::string("write failed: ") + std::strerror(errno);
        }
        buf_.clear();
    }
    if (ok_ && std::fflush(file_) != 0) {
        ok_ = false;
        error_ = std::string("flush failed: ") + std::strerror(errno);
    }
    return ok_;
}

bool FileWriter::close() {
    if (!file_) return ok_;
    flush();
    if (std::fclose(file_) != 0 && ok_) {
        ok_ = false;
        error_ = std::string("close failed: ") + std::strerror(errno);
    }
    file_ = nullptr;
    return ok_;
}

}  // namespace svkt::reader
