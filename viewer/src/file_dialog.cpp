#include "file_dialog.hpp"

#include "format.hpp"

#include <imgui.h>
#include <svkt/protocol.hpp>

#include <algorithm>
#include <climits>
#include <cstring>
#include <system_error>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace svkt::viewer {

namespace fs = std::filesystem;

// MSVC's path::u8string() and path(u8string) convert with WC_ERR_INVALID_CHARS / MB_ERR_INVALID_CHARS and throw
// std::system_error on a bad unit; nothing in the frame loop catches it. Without those flags Windows substitutes
// U+FFFD. libstdc++ / libc++ copy the bytes and do not throw.
std::string FileDialog::to_utf8(const fs::path& p) {
#ifdef _WIN32
    const std::wstring& w = p.native();
    if (w.empty() || w.size() > size_t(INT_MAX)) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(size_t(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), out.data(), n, nullptr, nullptr);
    return out;
#else
    const std::u8string u = p.u8string();
    return std::string(reinterpret_cast<const char*>(u.data()), u.size());
#endif
}

fs::path FileDialog::from_utf8(const std::string& s) {
#ifdef _WIN32
    if (s.empty() || s.size() > size_t(INT_MAX)) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), n);
    return fs::path(std::move(w));
#else
    return fs::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()));
#endif
}

void FileDialog::copy_utf8(char* dst, size_t cap, const std::string& s) {
    const size_t n = proto::Writer::utf8_truncate_len(s, cap - 1);
    std::memcpy(dst, s.data(), n);
    dst[n] = 0;
}

void FileDialog::open(Mode mode, const std::string& title, const std::string& ext, const std::string& default_name) {
    mode_ = mode;
    title_ = title;
    ext_ = ext;
    result_.clear();
    error_.clear();
    replace_.clear();
    copy_utf8(name_buf_, sizeof(name_buf_), default_name);
    if (dir_.empty()) {
        std::error_code ec;
        dir_ = fs::current_path(ec);
        if (ec) dir_ = fs::path(".");
    }
    drives_.clear();
#ifdef _WIN32
    for (char c = 'A'; c <= 'Z'; ++c) {
        std::error_code ec;
        const std::string root = std::string(1, c) + ":\\";
        if (fs::exists(fs::path(root), ec)) drives_.push_back(root);
    }
#endif
    navigate(dir_);
    request_open_ = true;
}

void FileDialog::navigate(const fs::path& dir) {
    std::error_code ec;
    fs::path d = fs::absolute(dir, ec);
    if (ec) d = dir;
    d = d.lexically_normal();
    if (!fs::is_directory(d, ec)) {
        error_ = "not a directory: " + to_utf8(d);
        return;
    }
    dir_ = d;
    copy_utf8(dir_buf_, sizeof(dir_buf_), to_utf8(dir_));
    refresh();
}

void FileDialog::refresh() {
    entries_.clear();
    error_.clear();
    std::error_code ec;
    fs::directory_iterator it(dir_, fs::directory_options::skip_permission_denied, ec);
    if (ec) {
        error_ = "cannot list directory: " + ec.message();
    } else {
        const fs::directory_iterator end;
        for (; it != end; it.increment(ec)) {
            if (ec) break;
            const fs::directory_entry& e = *it;
            Entry en;
            en.path = e.path().filename();
            en.name = to_utf8(en.path);
            std::error_code ec2;
            en.dir = e.is_directory(ec2);
            if (!en.dir) {
                if (!all_files_ && !ext_.empty()) {
                    const std::string lower = to_lower_ascii(en.name);
                    if (lower.size() < ext_.size() || lower.compare(lower.size() - ext_.size(), ext_.size(), ext_) != 0)
                        continue;
                }
                en.size = e.file_size(ec2);
                if (ec2) en.size = 0;
            }
            entries_.push_back(std::move(en));
            if (entries_.size() > 100000) break;
        }
    }
    std::sort(entries_.begin(), entries_.end(), [](const Entry& a, const Entry& b) {
        if (a.dir != b.dir) return a.dir;
        return to_lower_ascii(a.name) < to_lower_ascii(b.name);
    });
    selected_.assign(entries_.size(), 0);
    last_clicked_ = -1;
}

bool FileDialog::draw() {
    if (request_open_) {
        ImGui::OpenPopup(title_.c_str());
        request_open_ = false;
        open_ = true;
    }
    if (!open_) return false;
    bool confirmed = false;
    const float fs = ImGui::GetFontSize();
    ImGui::SetNextWindowSize(ImVec2(fs * 46, fs * 32), ImGuiCond_Appearing);
    bool keep = true;
    if (!ImGui::BeginPopupModal(title_.c_str(), &keep)) {
        open_ = false;
        return false;
    }
    // Directory bar.
    if (ImGui::Button("Up")) navigate(dir_.parent_path());
    ImGui::SetItemTooltip("Go to the parent directory.");
    ImGui::SameLine();
    if (!drives_.empty()) {
        ImGui::SetNextItemWidth(fs * 4);
        if (ImGui::BeginCombo("##drive", to_utf8(dir_.root_name()).c_str())) {
            for (const auto& d : drives_)
                if (ImGui::Selectable(d.c_str())) navigate(from_utf8(d));
            ImGui::EndCombo();
        }
        ImGui::SetItemTooltip("Drive");
        ImGui::SameLine();
    }
    ImGui::SetNextItemWidth(-fs * 10);
    if (ImGui::InputText("##dir", dir_buf_, sizeof(dir_buf_), ImGuiInputTextFlags_EnterReturnsTrue))
        navigate(from_utf8(dir_buf_));
    ImGui::SetItemTooltip("Current directory: type or paste a path and press Enter to go there.");
    ImGui::SameLine();
    if (ImGui::Button("Refresh")) refresh();
    ImGui::SetItemTooltip("Read the directory again.");
    ImGui::SameLine();
    if (ImGui::Checkbox("all files", &all_files_)) refresh();
    ImGui::SetItemTooltip("List every file, not only *%s.", ext_.c_str());
    if (!error_.empty()) ImGui::TextColored(ImVec4(1, 0.4f, 0.4f, 1), "%s", error_.c_str());

    // Listing.
    const float footer = ImGui::GetFrameHeightWithSpacing() * 2.2f;
    fs::path enter_dir;
    bool open_now = false;
    if (ImGui::BeginTable("##files", 2, ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersOuter,
                          ImVec2(0, -footer))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Size", ImGuiTableColumnFlags_WidthFixed, fs * 7);
        ImGui::TableHeadersRow();
        ImGuiListClipper clip;
        clip.Begin(static_cast<int>(entries_.size()));
        while (clip.Step()) {
            for (int i = clip.DisplayStart; i < clip.DisplayEnd; ++i) {
                const Entry& e = entries_[size_t(i)];
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::PushID(i);
                std::string label = e.dir ? "[" + e.name + "]" : e.name;
                if (ImGui::Selectable(label.c_str(), selected_[size_t(i)] != 0,
                                      ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowDoubleClick)) {
                    const ImGuiIO& io = ImGui::GetIO();
                    if (e.dir) {
                        if (ImGui::IsMouseDoubleClicked(0)) enter_dir = dir_ / e.path;
                    } else {
                        if (mode_ == Mode::Open && io.KeyShift && last_clicked_ >= 0) {
                            const int a = std::min(last_clicked_, i), b = std::max(last_clicked_, i);
                            for (int k = a; k <= b; ++k)
                                if (!entries_[size_t(k)].dir) selected_[size_t(k)] = 1;
                        } else if (mode_ == Mode::Open && io.KeyCtrl) {
                            selected_[size_t(i)] ^= 1;
                        } else {
                            std::fill(selected_.begin(), selected_.end(), uint8_t(0));
                            selected_[size_t(i)] = 1;
                        }
                        last_clicked_ = i;
                        if (mode_ == Mode::Save) copy_utf8(name_buf_, sizeof(name_buf_), e.name);
                        if (ImGui::IsMouseDoubleClicked(0)) open_now = true;
                    }
                }
                ImGui::PopID();
                ImGui::TableNextColumn();
                if (!e.dir) ImGui::TextDisabled("%s", format_bytes(e.size).c_str());
            }
        }
        ImGui::EndTable();
    }
    if (!enter_dir.empty()) navigate(enter_dir);

    // Footer.
    if (mode_ == Mode::Save) {
        ImGui::SetNextItemWidth(-fs * 12);
        if (ImGui::InputText("file name", name_buf_, sizeof(name_buf_), ImGuiInputTextFlags_EnterReturnsTrue))
            open_now = true;
        ImGui::SetItemTooltip(
            "Name of the file, in the directory above (or a full path). Selecting a file fills it in.");
    } else {
        ImGui::SetNextItemWidth(-fs * 12);
        ImGui::InputText("or path", name_buf_, sizeof(name_buf_));
        ImGui::SetItemTooltip("Used when no file is selected: a file name in the directory above, or a full path.");
    }
    const char* ok_label = mode_ == Mode::Open ? "Open" : "Save";
    const bool ok_clicked = ImGui::Button(ok_label, ImVec2(fs * 6, 0));
    ImGui::SetItemTooltip("%s", mode_ == Mode::Open
                                    ? "Open the selected files (Ctrl+click or Shift+click selects several;\n"
                                      "double-click opens one directly)."
                                    : "Save (a missing extension is added).");
    if ((ok_clicked || open_now) && submit()) {
        confirmed = true;
        keep = false;
    }
    ImGui::SameLine();
    if (ImGui::Button("Cancel", ImVec2(fs * 6, 0)) || ImGui::IsKeyPressed(ImGuiKey_Escape)) keep = false;
    if (keep && !replace_.empty() && replace_ == save_target()) {
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.4f, 1), "%s exists: Save again to replace it.",
                           to_utf8(from_utf8(replace_).filename()).c_str());
    }
    if (!keep) {
        ImGui::CloseCurrentPopup();
        open_ = false;
    }
    ImGui::EndPopup();
    return confirmed;
}

std::string FileDialog::save_target() const {
    if (!name_buf_[0]) return {};
    fs::path p = from_utf8(name_buf_);
    if (!ext_.empty() && !p.has_extension()) p += from_utf8(ext_);
    return to_utf8(p.is_absolute() ? p : dir_ / p);
}

bool FileDialog::submit() {
    result_.clear();
    if (mode_ == Mode::Open) {
        for (size_t i = 0; i < entries_.size(); ++i)
            if (selected_[i] && !entries_[i].dir) result_.push_back(to_utf8(dir_ / entries_[i].path));
        if (result_.empty() && name_buf_[0]) {
            fs::path p = from_utf8(name_buf_);
            result_.push_back(to_utf8(p.is_absolute() ? p : dir_ / p));
        }
    } else if (std::string target = save_target(); !target.empty()) {
        // A click on a file fills in its name: replacing it takes a second press.
        std::error_code ec;
        const fs::path tp = from_utf8(target);
        if (target != replace_ && fs::exists(tp, ec) && !fs::is_directory(tp, ec)) {
            replace_ = std::move(target);
            return false;
        }
        result_.push_back(std::move(target));
    }
    replace_.clear();
    return !result_.empty();
}

void FileDialog::reject(const std::string& why) {
    error_ = why;
    result_.clear();
    replace_.clear();
    request_open_ = true;
}

}  // namespace svkt::viewer
