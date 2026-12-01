// SVKT reader: multi-stream .svkt container (PROTOCOL section 8).
//
//   "SVKTFILE" u16 version u16 reserved u32 reserved
//   repeat: u32 stream_id, <u32 size, u8 type, payload>
//
// FileReader streams the file in blocks (constant memory regardless of file size) and tolerates a truncated
// last record.  FileWriter is a buffered sequential writer.
#pragma once

#include <svkt/protocol.hpp>

#include <cstdint>
#include <cstdio>
#include <span>
#include <string>
#include <vector>

namespace svkt::reader {

struct FileMessage {
    uint32_t stream_id = 0;
    uint8_t type = 0;
    std::span<const uint8_t> payload;  // valid until the next call to next()
    std::span<const uint8_t> raw;      // framed message (u32 size, type, payload) without the stream id
};

class FileReader {
public:
    FileReader() = default;
    ~FileReader();
    FileReader(const FileReader&) = delete;
    FileReader& operator=(const FileReader&) = delete;

    // Opens and validates the header. On failure error() describes the problem.
    bool open(const std::string& path);
    // Reads from an in-memory image instead of a file (tests, embedded data). The bytes are copied.
    bool open_memory(std::span<const uint8_t> bytes);
    void close();

    // Next message.  Returns false at end of file, on a truncated tail (truncated() == true) or on a corrupt frame
    // (error() non-empty).  Data read before the problem remains valid.
    bool next(FileMessage& out);

    bool is_open() const { return file_ != nullptr || memory_mode_; }
    bool truncated() const { return truncated_; }
    const std::string& error() const { return error_; }
    uint16_t version() const { return version_; }
    uint64_t bytes_read() const { return offset_; }  // bytes consumed so far (including header)
    uint64_t file_size() const { return file_size_; }

private:
    bool fill(size_t need);  // ensure `need` bytes are buffered at pos_; false on EOF
    std::FILE* file_ = nullptr;
    bool memory_mode_ = false;
    std::vector<uint8_t> buf_;
    size_t pos_ = 0, end_ = 0;
    bool eof_ = false;
    bool truncated_ = false;
    std::string error_;
    uint16_t version_ = 0;
    uint64_t offset_ = 0, file_size_ = 0;
};

class FileWriter {
public:
    FileWriter() = default;
    ~FileWriter();
    FileWriter(const FileWriter&) = delete;
    FileWriter& operator=(const FileWriter&) = delete;

    // Creates/truncates the file and writes the header.
    bool open(const std::string& path);
    // Writes one already framed wire message (u32 size, u8 type, payload) for a stream.
    bool write_raw(uint32_t stream_id, std::span<const uint8_t> framed);
    // Frames and writes a message.
    bool write_message(uint32_t stream_id, proto::Msg type, std::span<const uint8_t> payload);
    // Writes a buffer that contains any number of complete framed messages for one stream (e.g. a Connection batch).
    // The buffer is re-framed to insert the stream id; trailing partial bytes are ignored. Returns false on I/O error.
    bool write_framed_sequence(uint32_t stream_id, std::span<const uint8_t> framed_messages);
    bool flush();
    // Flushes and closes. Returns false if any write failed.
    bool close();
    bool ok() const { return ok_; }
    uint64_t bytes_written() const { return written_; }
    const std::string& error() const { return error_; }

private:
    bool put(const void* p, size_t n);
    std::FILE* file_ = nullptr;
    std::vector<uint8_t> buf_;
    bool ok_ = false;
    uint64_t written_ = 0;
    std::string error_;
};

// Opens a file in binary mode with UTF-8 path support on Windows. The file is never inherited by a child process
// (the mode gets 'N' on Windows, 'e' / O_CLOEXEC on POSIX, unless it has it).
std::FILE* open_file_utf8(const std::string& path, const char* mode);

}  // namespace svkt::reader
