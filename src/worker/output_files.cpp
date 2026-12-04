#include "output_files.hpp"

#include <algorithm>
#include <cstdio>
#include <cwctype>
#include <limits>

#include <objbase.h>

namespace cinemania::worker
{
namespace
{
bool is_absolute_path(const std::wstring& path)
{
    const bool drive = path.size() >= 3 && std::iswalpha(path[0]) && path[1] == L':' &&
                       (path[2] == L'\\' || path[2] == L'/');
    const bool unc = path.size() >= 5 && path[0] == L'\\' && path[1] == L'\\' && path[2] != L'?' &&
                     path[2] != L'.';
    return drive || unc;
}

bool has_mp4_extension(const std::wstring& path)
{
    if (path.size() < 4)
    {
        return false;
    }
    std::wstring extension = path.substr(path.size() - 4);
    std::transform(extension.begin(),
                   extension.end(),
                   extension.begin(),
                   [](wchar_t character)
                   {
                       return static_cast<wchar_t>(std::towlower(character));
                   });
    return extension == L".mp4";
}

DWORD utf8_path(const std::string& source, std::wstring& destination)
{
    if (source.empty() || source.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()))
    {
        return ERROR_INVALID_NAME;
    }
    const int length = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, source.data(), static_cast<int>(source.size()), nullptr, 0);
    if (length == 0)
    {
        return GetLastError();
    }
    destination.resize(static_cast<std::size_t>(length));
    if (MultiByteToWideChar(CP_UTF8,
                            MB_ERR_INVALID_CHARS,
                            source.data(),
                            static_cast<int>(source.size()),
                            destination.data(),
                            length) != length)
    {
        return GetLastError();
    }
    return ERROR_SUCCESS;
}
} // namespace

OutputFiles::~OutputFiles()
{
    static_cast<void>(cleanup());
}

DWORD OutputFiles::cleanup()
{
    DWORD first_error = ERROR_SUCCESS;
    for (const auto& path : temporary_paths_)
    {
        if (!DeleteFileW(path.c_str()))
        {
            const DWORD error = GetLastError();
            if (error != ERROR_FILE_NOT_FOUND && first_error == ERROR_SUCCESS)
            {
                first_error = error;
            }
        }
    }
    temporary_paths_.clear();
    if (reservation_ != INVALID_HANDLE_VALUE)
    {
        if (!CloseHandle(reservation_) && first_error == ERROR_SUCCESS)
        {
            first_error = GetLastError();
        }
        reservation_ = INVALID_HANDLE_VALUE;
    }
    return first_error;
}

DWORD OutputFiles::prepare(const std::string& destination_utf8, const std::wstring& scratch)
{
    DWORD error = utf8_path(destination_utf8, destination_);
    if (error != ERROR_SUCCESS)
    {
        return error;
    }
    if (!is_absolute_path(destination_) || !has_mp4_extension(destination_))
    {
        return ERROR_INVALID_NAME;
    }
    const auto slash = destination_.find_last_of(L"\\/");
    if (slash == std::wstring::npos || slash + 1 == destination_.size())
    {
        return ERROR_INVALID_NAME;
    }
    directory_ = destination_.substr(0, slash + 1);
    log_path_ = directory_ + L"progress_log.txt";
    if (!scratch.empty())
    {
        if (!is_absolute_path(scratch))
        {
            return ERROR_INVALID_NAME;
        }
        const DWORD attributes = GetFileAttributesW(scratch.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES)
        {
            return GetLastError();
        }
        if ((attributes & FILE_ATTRIBUTE_DIRECTORY) == 0 ||
            (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
        {
            return ERROR_INVALID_NAME;
        }
        directory_ = scratch + L"\\";
    }
    const std::wstring reservation_path = destination_ + L".cinemania-reservation";
    reservation_ = CreateFileW(reservation_path.c_str(),
                               GENERIC_READ | GENERIC_WRITE,
                               0,
                               nullptr,
                               CREATE_NEW,
                               FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE,
                               nullptr);
    if (reservation_ == INVALID_HANDLE_VALUE)
    {
        return GetLastError();
    }
    const DWORD attributes = GetFileAttributesW(destination_.c_str());
    if (attributes != INVALID_FILE_ATTRIBUTES)
    {
        return ERROR_FILE_EXISTS;
    }
    error = GetLastError();
    if (error != ERROR_FILE_NOT_FOUND)
    {
        return error;
    }
    return ERROR_SUCCESS;
}

DWORD OutputFiles::make_temporary(std::wstring& path)
{
    GUID identifier{};
    const HRESULT result = CoCreateGuid(&identifier);
    if (FAILED(result))
    {
        return static_cast<DWORD>(result);
    }
    wchar_t guid[40]{};
    if (StringFromGUID2(identifier, guid, static_cast<int>(std::size(guid))) == 0)
    {
        return ERROR_INVALID_DATA;
    }
    path = directory_ + L".cinemania-" + guid + L".tmp";
    temporary_paths_.push_back(path);
    const HANDLE file = CreateFileW(
        path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (file == INVALID_HANDLE_VALUE)
    {
        const DWORD error = GetLastError();
        temporary_paths_.pop_back();
        return error;
    }
    CloseHandle(file);
    return ERROR_SUCCESS;
}

std::wstring OutputFiles::part_path(std::size_t part, bool video_only) const
{
    if (part == 1 && !video_only)
    {
        return destination_;
    }
    const std::wstring number = std::to_wstring(part);
    return destination_.substr(0, destination_.size() - 4) + L".part" +
           std::wstring(number.size() < 3 ? 3 - number.size() : 0, L'0') + number +
           (video_only ? L".video-only.mp4" : L".mp4");
}

DWORD OutputFiles::publish(const std::wstring& candidate, const std::wstring& target)
{
    if (!MoveFileExW(candidate.c_str(), target.c_str(), MOVEFILE_WRITE_THROUGH))
    {
        return GetLastError();
    }
    return ERROR_SUCCESS;
}

void OutputFiles::log(std::string_view message) const noexcept
{
    if (log_path_.empty())
    {
        return;
    }
    const HANDLE file = CreateFileW(log_path_.c_str(), FILE_APPEND_DATA,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                                    FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE)
    {
        return;
    }
    BY_HANDLE_FILE_INFORMATION info{};
    if (GetFileInformationByHandle(file, &info) &&
        !(info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)))
    {
        SYSTEMTIME now{};
        GetLocalTime(&now);
        char line[3072]{};
        const int length = std::snprintf(line, sizeof(line),
            "%04u-%02u-%02u %02u:%02u:%02u %.*s\r\n",
            static_cast<unsigned>(now.wYear), static_cast<unsigned>(now.wMonth),
            static_cast<unsigned>(now.wDay), static_cast<unsigned>(now.wHour),
            static_cast<unsigned>(now.wMinute), static_cast<unsigned>(now.wSecond),
            static_cast<int>((std::min)(message.size(), std::size_t{2500})), message.data());
        if (length > 0 && static_cast<std::size_t>(length) < sizeof(line))
        {
            DWORD written = 0;
            static_cast<void>(WriteFile(file, line, static_cast<DWORD>(length), &written, nullptr));
        }
    }
    CloseHandle(file);
}
} // namespace cinemania::worker
