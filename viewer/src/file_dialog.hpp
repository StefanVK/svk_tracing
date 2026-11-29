// SVKT viewer: a small, dependency-free file dialog (Dear ImGui modal + std::filesystem).
// Open mode supports selecting several files (Ctrl/Shift+click); Save mode takes a file name.
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace svkt::viewer {

class FileDialog {
public:
    enum class Mode { Open, Save };
    // ext: preferred extension filter, e.g. ".svkt" (empty = all files).
    void open(Mode mode, const std::string& title, const std::string& ext, const std::string& default_name = {});
    // Draws the modal while open. Returns true once when the user confirmed; the result is in paths().
    bool draw();
    bool is_open() const { return open_ || request_open_; }
    const std::vector<std::string>& paths() const { return result_; }
    // What the Open / Save button does: true when the result is in paths(). In Save mode a file that exists is only
    // replaced at the second press (the first asks: replace_asked()).
    bool submit();
    bool replace_asked() const { return !replace_.empty(); }
    // The caller cannot use the confirmed result (e.g. a save over a file that is still loading): shows the dialog
    // again, with the reason, the directory and the name kept.
    void reject(const std::string& why);

    // UTF-8 <-> filesystem path helpers (also used elsewhere in the viewer).
    static std::string to_utf8(const std::filesystem::path& p);
    static std::filesystem::path from_utf8(const std::string& s);

private:
    struct Entry {
        std::string name;
        bool dir = false;
        uint64_t size = 0;
    };
    void refresh();
    void navigate(const std::filesystem::path& dir);
    std::string save_target() const;  // Save mode: the path the name field names (empty: none)

    Mode mode_ = Mode::Open;
    std::string title_, ext_;
    bool open_ = false, request_open_ = false;
    bool all_files_ = false;
    std::filesystem::path dir_;
    std::vector<Entry> entries_;
    std::vector<uint8_t> selected_;
    int last_clicked_ = -1;
    char name_buf_[512] = "";
    char dir_buf_[1024] = "";
    std::string error_;
    std::string replace_;  // Save mode: the existing file the next press replaces (asked once)
    std::vector<std::string> result_;
    std::vector<std::string> drives_;
};

}  // namespace svkt::viewer
