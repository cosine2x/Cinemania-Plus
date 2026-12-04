#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include <windows.h>

namespace cinemania::worker
{
class OutputFiles
{
public:
    OutputFiles() = default;
    ~OutputFiles();
    OutputFiles(const OutputFiles&) = delete;
    OutputFiles& operator=(const OutputFiles&) = delete;

    [[nodiscard]] DWORD prepare(const std::string& destination_utf8, const std::wstring& scratch);
    [[nodiscard]] DWORD make_temporary(std::wstring& path);
    [[nodiscard]] std::wstring part_path(std::size_t part, bool video_only) const;
    [[nodiscard]] DWORD publish(const std::wstring& candidate, const std::wstring& target);
    [[nodiscard]] DWORD cleanup();
    void log(std::string_view message) const noexcept;

private:
    std::wstring destination_;
    std::wstring directory_;
    std::wstring log_path_;
    HANDLE reservation_ = INVALID_HANDLE_VALUE;
    std::vector<std::wstring> temporary_paths_;
};
} // namespace cinemania::worker
