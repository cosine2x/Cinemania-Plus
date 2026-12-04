#include "worker_session.hpp"

#include "../common/protocol.hpp"
#include "output_files.hpp"
#include "session_input.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cwchar>
#include <limits>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace cinemania::worker
{
namespace
{
constexpr std::uint32_t kMaxVideoFilterThreads = 4;
constexpr std::uint64_t kMiB = 1024 * 1024;
constexpr std::uint64_t kDefaultSplitMiB = 3840;
constexpr wchar_t kAudioBitrate[] = L"512k";
constexpr wchar_t kVideoFilter[] =
    L"vflip,scale=in_range=full:out_range=limited:out_color_matrix=bt709,format=yuv420p,"
    L"setparams=range=limited:color_primaries=bt709:color_trc=bt709:colorspace=bt709";

Deadline deadline()
{
    return std::chrono::steady_clock::now() + std::chrono::seconds(30);
}

NativeError failure(DWORD code, const char* message)
{
    return {code, message};
}

const char* stage_name(protocol::Stage stage)
{
    switch (stage)
    {
        case protocol::Stage::protocol: return "protocol";
        case protocol::Stage::preflight: return "preflight";
        case protocol::Stage::video: return "video";
        case protocol::Stage::audio: return "audio";
        case protocol::Stage::mux: return "mux";
        case protocol::Stage::publish: return "publish";
        case protocol::Stage::control: return "control";
    }
    return "unknown";
}

std::uint64_t split_bytes()
{
    wchar_t value[24]{};
    const DWORD count = GetEnvironmentVariableW(L"CINEMANIA_SPLIT_MIB", value,
                                                static_cast<DWORD>(std::size(value)));
    if (count != 0 && count < std::size(value) && value[0] >= L'0' && value[0] <= L'9')
    {
        wchar_t* end = nullptr;
        const auto mib = std::wcstoull(value, &end, 10);
        if (end == value + count && mib <= 1024 * 1024)
        {
            return mib * kMiB;
        }
    }
    return kDefaultSplitMiB * kMiB;
}

std::uint64_t size_of(const std::wstring& path)
{
    WIN32_FILE_ATTRIBUTE_DATA file{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &file))
    {
        return 0;
    }
    return (static_cast<std::uint64_t>(file.nFileSizeHigh) << 32) | file.nFileSizeLow;
}

std::uint64_t sample_at(std::uint64_t frame,
                        const SessionFormat& format,
                        std::uint32_t rate,
                        std::uint64_t limit)
{
    const std::uint64_t scale = static_cast<std::uint64_t>(rate) * format.fps_denominator;
    const std::uint64_t whole = frame / format.fps_numerator;
    const std::uint64_t tail = (frame % format.fps_numerator) * scale / format.fps_numerator;
    if (whole > limit / scale)
    {
        return limit;
    }
    return (std::min)(limit, whole * scale + tail);
}

enum class EncoderMode
{
    automatic,
    cpu,
    gpu
};

// CINEMANIA_ENCODER=cpu forces x264, =gpu forces NVENC (it fails if it's unavailable),
// anything else (or unset) tries NVENC first and falls back to x264
EncoderMode requested_encoder()
{
    wchar_t value[16]{};
    const DWORD length = GetEnvironmentVariableW(L"CINEMANIA_ENCODER", value, 16);
    if (length == 0 || length >= 16)
    {
        return EncoderMode::automatic;
    }
    const std::wstring text(value, length);
    if (_wcsicmp(text.c_str(), L"cpu") == 0)
    {
        return EncoderMode::cpu;
    }
    if (_wcsicmp(text.c_str(), L"gpu") == 0 || _wcsicmp(text.c_str(), L"nvenc") == 0)
    {
        return EncoderMode::gpu;
    }
    return EncoderMode::automatic;
}

std::vector<std::wstring> preflight_arguments(const std::wstring& path,
                                              bool audio_expected,
                                              bool nvenc)
{
    std::vector<std::wstring> arguments = {L"-hide_banner",
                                           L"-loglevel",
                                           L"warning",
                                           L"-nostdin",
                                           L"-filter_threads",
                                           L"1",
                                           L"-y",
                                           L"-f",
                                           L"lavfi",
                                           L"-i",
                                           // NVENC rejects frames below its hardware minimum size
                                           nvenc ? L"color=size=256x256:rate=1"
                                                 : L"color=size=2x2:rate=1"};
    if (audio_expected)
    {
        arguments.insert(arguments.end(), {L"-f", L"lavfi", L"-i", L"anullsrc=r=48000:cl=stereo"});
    }
    arguments.insert(arguments.end(), {L"-frames:v", L"1", L"-t", L"1"});
    if (nvenc)
    {
        arguments.insert(arguments.end(),
                         {L"-c:v", L"h264_nvenc", L"-preset", L"p5", L"-pix_fmt", L"yuv420p"});
    }
    else
    {
        arguments.insert(arguments.end(),
                         {L"-c:v",
                          L"libx264",
                          L"-threads:v",
                          L"1",
                          L"-preset",
                          L"veryfast",
                          L"-crf",
                          L"18",
                          L"-pix_fmt",
                          L"yuv420p"});
    }
    if (audio_expected)
    {
        arguments.insert(arguments.end(),
                         {L"-c:a", L"aac", L"-threads:a", L"1", L"-b:a", kAudioBitrate});
    }
    arguments.insert(arguments.end(), {L"-progress", L"pipe:2", L"-f", L"mp4", path});
    return arguments;
}

std::vector<std::wstring>
video_arguments(const SessionFormat& format, const std::wstring& path, bool nvenc)
{
    // TESTING BIT: NVENC's -cq is not on the same scale as x264's CRF:
    // at an equal number NVENC produces a file about 2.4x larger !
    // CRF 0 is lossless for x264 but "automatic" for NVENC, so NVENC always stays at 1 or above
    // But keep this here so I can always come back to it if I wanna change it
    const std::uint32_t nvenc_cq = (std::min)(format.crf + 8u, 51u);
    const std::vector<std::wstring> encoder =
        nvenc ? std::vector<std::wstring>{L"-c:v",
                                          L"h264_nvenc",
                                          L"-preset",
                                          L"p5",
                                          L"-tune",
                                          L"hq",
                                          L"-rc",
                                          L"vbr",
                                          L"-cq",
                                          std::to_wstring(nvenc_cq),
                                          L"-b:v",
                                          L"0",
                                          L"-profile:v",
                                          L"high"}
              : std::vector<std::wstring>{L"-c:v",
                                          L"libx264",
                                          L"-preset",
                                          L"veryfast",
                                          L"-crf",
                                          std::to_wstring(format.crf),
                                          L"-threads",
                                          std::to_wstring(format.threads)};
    std::vector<std::wstring> arguments = {L"-hide_banner",
            L"-loglevel",
            L"warning",
            L"-nostdin",
            L"-filter_threads",
            std::to_wstring((std::min)(format.threads, kMaxVideoFilterThreads)),
            L"-y",
            L"-f",
            L"rawvideo",
            L"-pixel_format",
            L"bgr24",
            L"-video_size",
            std::to_wstring(format.width) + L"x" + std::to_wstring(format.height),
            L"-framerate",
            std::to_wstring(format.fps_numerator) + L"/" + std::to_wstring(format.fps_denominator),
            L"-i",
            L"pipe:0",
            L"-vf",
            kVideoFilter};
    arguments.insert(arguments.end(), encoder.begin(), encoder.end());
    arguments.insert(arguments.end(),
           {L"-color_range",
            L"tv",
            L"-colorspace",
            L"bt709",
            L"-color_primaries",
            L"bt709",
            L"-color_trc",
            L"bt709",
            L"-progress",
            L"pipe:2",
            L"-f",
            L"mp4",
            path});
    return arguments;
}

std::vector<std::wstring> mux_arguments(const SessionFormat& format,
                                        const std::wstring& video,
                                        const std::wstring& audio,
                                        const std::wstring& candidate)
{
    std::vector<std::wstring> arguments = {L"-hide_banner",
                                           L"-loglevel",
                                           L"warning",
                                           L"-nostdin",
                                           L"-filter_threads",
                                           L"1",
                                           L"-y",
                                           L"-i",
                                           video};
    if (format.audio_expected)
    {
        const std::vector<std::wstring> input = {
            L"-f",         L"s16le",
            L"-ar",        std::to_wstring(format.sample_rate),
            L"-ac",        std::to_wstring(format.channels),
            L"-i",         audio,
            L"-map",       L"0:v:0",
            L"-map",       L"1:a:0",
            L"-c:v",       L"copy",
            L"-c:a",       L"aac",
            L"-threads:a", L"1",
            L"-ar",        std::to_wstring(format.sample_rate),
            L"-b:a",       kAudioBitrate,
            L"-af",        L"asetpts=PTS+" + std::to_wstring(format.audio_offset) + L"/SR/TB"};
        arguments.insert(arguments.end(), input.begin(), input.end());
    }
    else
    {
        arguments.insert(arguments.end(), {L"-map", L"0:v:0", L"-c:v", L"copy"});
    }
    arguments.insert(
        arguments.end(),
        {L"-movflags", L"+faststart", L"-progress", L"pipe:2", L"-f", L"mp4", candidate});
    return arguments;
}

NativeError run_finished_process(const std::wstring& executable,
                                 const std::vector<std::wstring>& arguments,
                                 StopState& stop,
                                 const std::function<NativeError()>& progress = {},
                                 EncoderProgress mode = EncoderProgress::media)
{
    EncoderProcess process;
    auto error = process.start(executable, arguments, stop);
    if (error)
    {
        return error;
    }
    process.close_stdin();
    const auto result = process.finish(stop, deadline(), progress, mode);
    if (result.error)
    {
        return result.error;
    }
    if (result.exit_code != 0)
    {
        return {result.exit_code, result.stderr_tail};
    }
    return {};
}

void control_loop(PipeChannel& channel, StopState& stop, std::uint64_t session)
{
    std::array<std::byte, protocol::kHeaderBytes> bytes{};
    const auto error = channel.read_exact(bytes, stop, Deadline::max());
    if (error)
    {
        if (!stop.stopped())
        {
            stop.request(error, StopReason::failure, StopOrigin::control);
        }
        return;
    }
    protocol::Header header{};
    if (!protocol::decode_header(bytes, header) || header.session != session ||
        header.sequence != 0 || header.type != protocol::MessageType::cancel ||
        header.payload_bytes != 0)
    {
        stop.request(failure(ERROR_INVALID_DATA, "invalid control message"),
                     StopReason::failure,
                     StopOrigin::control);
        return;
    }
    stop.request(failure(ERROR_CANCELLED, "cancelled"), StopReason::cancelled, StopOrigin::control);
}

class ControlJoin
{
public:
    ControlJoin(StopState& stop, std::thread& thread) : stop_(stop), thread_(thread)
    {
    }

    ~ControlJoin()
    {
        join();
    }

    void join()
    {
        if (thread_.joinable())
        {
            stop_.wake();
            thread_.join();
        }
    }

private:
    StopState& stop_;
    std::thread& thread_;
};

class Session
{
public:
    Session(const WorkerOptions& options, StopState& stop, PipeChannel& status)
        : options_(options), stop_(stop), status_(status), input_(options.session)
    {
    }

    [[nodiscard]] NativeError run(PipeChannel& data);
    [[nodiscard]] NativeError
    send_result(const NativeError& error, bool cancelled, StopOrigin origin);
    [[nodiscard]] NativeError send_progress();
    [[nodiscard]] NativeError cleanup();

private:
    struct VideoPart
    {
        std::wstring path;
        std::uint64_t first = 0;
        std::uint64_t end = 0;
        bool kept_video_only = false;
        bool published = false;
    };

    [[nodiscard]] NativeError
    read_message(PipeChannel& channel, protocol::Header& header, std::vector<std::byte>& payload);
    [[nodiscard]] NativeError handle_message(const protocol::Header& header,
                                             std::span<const std::byte> payload);
    [[nodiscard]] NativeError begin();
    [[nodiscard]] NativeError finish();
    [[nodiscard]] NativeError start_video();
    [[nodiscard]] NativeError close_video(bool keep);
    [[nodiscard]] NativeError mux_part(std::size_t index, const std::function<NativeError()>& progress);
    [[nodiscard]] NativeError slice_audio(std::uint64_t first, std::uint64_t end, std::wstring& path);
    void log(const std::string& message) const;
    [[nodiscard]] NativeError send_status(protocol::MessageType type,
                                          std::span<const std::byte> payload,
                                          StopState& stop,
                                          Deadline write_deadline);

    const WorkerOptions& options_;
    StopState& stop_;
    PipeChannel& status_;
    SessionInput input_;
    OutputFiles output_;
    EncoderProcess video_;
    OwnedHandle audio_;
    std::wstring video_path_;
    std::wstring audio_path_;
    std::vector<VideoPart> parts_;
    std::uint64_t video_start_ = 0;
    std::size_t active_part_ = 0;
    std::uint64_t split_limit_ = split_bytes();
    std::uint64_t audio_bytes_ = 0;
    std::uint64_t accepted_frames_ = 0;
    std::uint64_t accepted_samples_ = 0;
    std::uint64_t status_sequence_ = 0;
    protocol::Stage stage_ = protocol::Stage::protocol;
    bool video_input_open_ = false;
    bool use_nvenc_ = false;
    bool split_ = false;
    bool rotate_video_ = false;
    Deadline next_size_check_{};
    Deadline next_log_{};
};

void Session::log(const std::string& message) const
{
    output_.log("session=" + std::to_string(options_.session) + " " + message);
}

NativeError Session::send_status(protocol::MessageType type,
                                 std::span<const std::byte> payload,
                                 StopState& stop,
                                 Deadline write_deadline)
{
    auto header = protocol::encode_header(
        {type, options_.session, status_sequence_, static_cast<std::uint32_t>(payload.size())});
    header.insert(header.end(), payload.begin(), payload.end());
    auto error = status_.write_all(header, stop, write_deadline);
    if (!error)
    {
        ++status_sequence_;
    }
    return error;
}

NativeError Session::send_progress()
{
    const auto now = std::chrono::steady_clock::now();
    if (now >= next_log_)
    {
        next_log_ = now + std::chrono::seconds(5);
        log(std::string("progress stage=") + stage_name(stage_) +
            " part=" + std::to_string(active_part_) + " frames=" + std::to_string(accepted_frames_) +
            " audio_samples=" + std::to_string(accepted_samples_) +
            " current_video_bytes=" + std::to_string(video_input_open_ ? size_of(video_path_) : 0));
    }
    std::vector<std::byte> payload;
    protocol::append_u64(payload, accepted_frames_);
    protocol::append_u64(payload, accepted_samples_);
    return send_status(protocol::MessageType::progress, payload, stop_, deadline());
}

NativeError Session::read_message(PipeChannel& channel,
                                  protocol::Header& header,
                                  std::vector<std::byte>& payload)
{
    std::array<std::byte, protocol::kHeaderBytes> bytes{};
    auto error = channel.read_exact(
        bytes, stop_, deadline(), video_input_open_ ? video_.process_handle() : nullptr);
    if (error)
    {
        return error;
    }
    if (!protocol::decode_header(bytes, header) || !input_.validate_header(header))
    {
        stage_ = protocol::Stage::protocol;
        return failure(ERROR_INVALID_DATA, "invalid data header");
    }
    payload.resize(header.payload_bytes);
    error = channel.read_exact(
        payload, stop_, deadline(), video_input_open_ ? video_.process_handle() : nullptr);
    if (error)
    {
        return error;
    }
    if (!input_.accept(header, payload))
    {
        stage_ = protocol::Stage::protocol;
        return failure(ERROR_INVALID_DATA, "invalid data payload or order");
    }
    return {};
}

NativeError Session::begin()
{
    stage_ = protocol::Stage::preflight;
    DWORD code = output_.prepare(input_.format().destination, options_.scratch);
    if (code != ERROR_SUCCESS)
    {
        return failure(code, "cannot reserve destination");
    }
    log("start destination=" + input_.format().destination +
        " split_target_bytes=" + std::to_string(split_limit_));
    std::wstring preflight_path;
    code = output_.make_temporary(preflight_path);
    if (code != ERROR_SUCCESS)
    {
        return failure(code, "cannot create preflight file");
    }
    const EncoderMode mode = requested_encoder();
    use_nvenc_ = false;
    NativeError error;
    if (mode != EncoderMode::cpu)
    {
        error = run_finished_process(
            options_.ffmpeg,
            preflight_arguments(preflight_path, input_.format().audio_expected, true),
            stop_);
        if (!error)
        {
            use_nvenc_ = true;
        }
        else if (mode == EncoderMode::gpu || stop_.stopped())
        {
            return error; // GPU was explicitly requested, so report why it failed
        }
    }
    if (!use_nvenc_)
    {
        error = run_finished_process(
            options_.ffmpeg,
            preflight_arguments(preflight_path, input_.format().audio_expected, false),
            stop_);
        if (error)
        {
            return error;
        }
    }
    log(use_nvenc_ ? "encoder=NVENC" : "encoder=x264");
    error = start_video();
    if (error)
    {
        return error;
    }
    error = send_status(protocol::MessageType::ready, {}, stop_, deadline());
    if (!error)
    {
        stage_ = protocol::Stage::video;
    }
    return error;
}

NativeError Session::start_video()
{
    const DWORD code = output_.make_temporary(video_path_);
    if (code != ERROR_SUCCESS)
    {
        return failure(code, "cannot create video file");
    }
    auto error = video_.start(options_.ffmpeg, video_arguments(input_.format(), video_path_, use_nvenc_), stop_);
    if (error)
    {
        return error;
    }
    video_input_open_ = true;
    active_part_ = parts_.size() + 1;
    video_start_ = accepted_frames_;
    rotate_video_ = false;
    next_size_check_ = {};
    return {};
}

NativeError Session::close_video(bool keep)
{
    video_input_open_ = false;
    const auto result = video_.finish(stop_, deadline(), [this]() { return send_progress(); });
    if (result.error)
    {
        return result.error;
    }
    if (result.exit_code != 0)
    {
        return {result.exit_code, result.stderr_tail};
    }
    if (!result.frame_count || *result.frame_count != accepted_frames_ - video_start_)
    {
        return failure(ERROR_INVALID_DATA, "encoded frame count mismatch");
    }
    VideoPart part{video_path_, video_start_, accepted_frames_};
    const auto bytes = size_of(video_path_);
    if (keep)
    {
        if (stop_.stopped())
        {
            return stop_.error();
        }
        part.kept_video_only = input_.format().audio_expected;
        part.path = output_.part_path(parts_.size() + 1, part.kept_video_only);
        const DWORD code = output_.publish(video_path_, part.path);
        if (code != ERROR_SUCCESS)
        {
            return failure(code, "cannot publish completed video part");
        }
        part.published = !part.kept_video_only;
    }
    parts_.push_back(std::move(part));
    log("closed video part=" + std::to_string(parts_.size()) + " bytes=" + std::to_string(bytes) +
        (keep ? (input_.format().audio_expected ? " saved=video-only" : " saved=final") : ""));
    return {};
}

NativeError Session::handle_message(const protocol::Header& header,
                                    std::span<const std::byte> payload)
{
    switch (header.type)
    {
        case protocol::MessageType::begin_session:
            return begin();
        case protocol::MessageType::video_frame:
        {
            stage_ = protocol::Stage::video;
            if (rotate_video_)
            {
                split_ = true;
                auto result = close_video(true);
                if (result)
                {
                    return result;
                }
                result = start_video();
                if (result)
                {
                    return result;
                }
            }
            auto error = video_.write(payload.subspan(8), stop_, deadline());
            if (!error)
            {
                ++accepted_frames_;
                const auto now = std::chrono::steady_clock::now();
                if (split_limit_ && now >= next_size_check_)
                {
                    next_size_check_ = now + std::chrono::milliseconds(100);
                    const auto& format = input_.format();
                    const auto audio_estimate = format.audio_expected
                        ? sample_at(accepted_frames_ - video_start_, format, 64000, split_limit_)
                        : 0;
                    rotate_video_ = size_of(video_path_) >= split_limit_ - audio_estimate;
                }
            }
            return error;
        }
        case protocol::MessageType::end_video:
            stage_ = protocol::Stage::video;
            return close_video(split_);
        case protocol::MessageType::audio_format:
        {
            stage_ = protocol::Stage::audio;
            const DWORD code = output_.make_temporary(audio_path_);
            if (code != ERROR_SUCCESS)
            {
                return failure(code, "cannot create audio spool");
            }
            audio_.reset(CreateFileW(audio_path_.c_str(),
                                     GENERIC_WRITE,
                                     0,
                                     nullptr,
                                     OPEN_EXISTING,
                                     FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_OVERLAPPED,
                                     nullptr));
            if (audio_.get() == INVALID_HANDLE_VALUE)
            {
                return failure(GetLastError(), "cannot open audio spool");
            }
            return {};
        }
        case protocol::MessageType::audio_samples:
        {
            stage_ = protocol::Stage::audio;
            const auto samples = payload.subspan(12);
            auto error = file_write_all(audio_.get(), samples, audio_bytes_, stop_, deadline());
            if (!error)
            {
                audio_bytes_ += samples.size();
                accepted_samples_ += samples.size() / input_.format().block_alignment;
            }
            return error;
        }
        case protocol::MessageType::end_audio:
            audio_.reset();
            return {};
        case protocol::MessageType::finish:
            return finish();
        default:
            return failure(ERROR_INVALID_DATA, "unexpected message");
    }
}

NativeError Session::finish()
{
    if (parts_.empty() || parts_.back().end != accepted_frames_)
    {
        return failure(ERROR_INVALID_DATA, "missing completed video parts");
    }
    const auto progress = [this]()
    {
        return send_progress();
    };
    for (std::size_t index = 0; index < parts_.size(); ++index)
    {
        if (!parts_[index].published)
        {
            const auto error = mux_part(index, progress);
            if (error)
            {
                return error;
            }
        }
    }
    if (split_ && !input_.format().audio_expected)
    {
        return stop_.commit_if_running([]() { return NativeError{}; });
    }
    return {};
}

NativeError Session::slice_audio(std::uint64_t first, std::uint64_t end, std::wstring& path)
{
    const auto& format = input_.format();
    const auto alignment = format.block_alignment;
    const DWORD code = output_.make_temporary(path);
    if (code != ERROR_SUCCESS)
    {
        return failure(code, "cannot create part audio");
    }
    OwnedHandle source(CreateFileW(audio_path_.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                  OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
    if (source.get() == INVALID_HANDLE_VALUE)
    {
        return failure(GetLastError(), "cannot read audio spool");
    }
    OwnedHandle target(CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                  FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_OVERLAPPED, nullptr));
    if (target.get() == INVALID_HANDLE_VALUE)
    {
        return failure(GetLastError(), "cannot open part audio");
    }
    LARGE_INTEGER start{};
    start.QuadPart = static_cast<LONGLONG>((first - format.audio_offset) * alignment);
    if (!SetFilePointerEx(source.get(), start, nullptr, FILE_BEGIN))
    {
        return failure(GetLastError(), "cannot seek in audio spool");
    }
    const std::uint64_t length = (end - first) * alignment;
    std::vector<std::byte> buffer(1024 * 1024);
    auto next_update = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    for (std::uint64_t offset = 0; offset < length;)
    {
        if (stop_.stopped())
        {
            return stop_.error();
        }
        const auto count = static_cast<DWORD>((std::min)(length - offset,
                                                        static_cast<std::uint64_t>(buffer.size())));
        DWORD read = 0;
        if (!ReadFile(source.get(), buffer.data(), count, &read, nullptr))
        {
            return failure(GetLastError(), "cannot read part audio");
        }
        if (read == 0)
        {
            return failure(ERROR_HANDLE_EOF, "audio spool ended before part boundary");
        }
        auto error = file_write_all(target.get(), std::span(buffer.data(), read), offset, stop_, deadline());
        if (error)
        {
            return error;
        }
        offset += read;
        const auto now = std::chrono::steady_clock::now();
        if (now >= next_update)
        {
            next_update = now + std::chrono::seconds(1);
            error = send_progress();
            if (error)
            {
                return error;
            }
        }
    }
    return {};
}

NativeError Session::mux_part(std::size_t index, const std::function<NativeError()>& progress)
{
    auto& part = parts_[index];
    active_part_ = index + 1;
    auto format = input_.format();
    const bool last = index + 1 == parts_.size();
    std::wstring part_audio = audio_path_;
    const bool sliced = split_ && format.audio_expected;
    if (sliced)
    {
        stage_ = protocol::Stage::audio;
        const auto available_end = format.audio_offset + accepted_samples_;
        const auto from = sample_at(part.first, format, format.sample_rate, available_end);
        const auto to = last ? available_end : sample_at(part.end, format, format.sample_rate, available_end);
        const auto first = (std::max)(from, format.audio_offset);
        format.audio_expected = to > first;
        if (format.audio_expected)
        {
            const auto error = slice_audio(first, to, part_audio);
            if (error)
            {
                return error;
            }
            format.audio_offset = first - from;
        }
    }
    stage_ = protocol::Stage::mux;
    log("muxing part=" + std::to_string(index + 1) + "/" + std::to_string(parts_.size()));
    auto error = send_progress();
    if (error)
    {
        return error;
    }
    std::wstring candidate;
    DWORD code = output_.make_temporary(candidate);
    if (code != ERROR_SUCCESS)
    {
        return failure(code, "cannot create final candidate");
    }
    error =
        run_finished_process(options_.ffmpeg,
                             mux_arguments(format, part.path, part_audio, candidate),
                             stop_,
                             progress,
                             EncoderProgress::media_or_file_reads);
    if (error)
    {
        if (error.code == ERROR_TIMEOUT)
        {
            return failure(ERROR_TIMEOUT, "MP4 finalization timed out; check the destination drive");
        }
        return error;
    }
    stage_ = protocol::Stage::publish;
    error = send_progress();
    if (error)
    {
        return error;
    }
    const auto publish = [&]()
        {
            const DWORD publish_code = output_.publish(candidate, output_.part_path(index + 1, false));
            if (publish_code != ERROR_SUCCESS)
            {
                return failure(publish_code, "cannot publish destination");
            }
            return NativeError{};
        };
    if (stop_.stopped())
    {
        return stop_.error();
    }
    error = last ? stop_.commit_if_running(publish) : publish();
    if (!error)
    {
        log("published part=" + std::to_string(index + 1));
        if (part.kept_video_only && !DeleteFileW(part.path.c_str()))
        {
            log("could not remove superseded video-only part=" + std::to_string(index + 1));
        }
        if (sliced && format.audio_expected)
        {
            static_cast<void>(DeleteFileW(part_audio.c_str()));
        }
    }
    return error;
}

NativeError Session::run(PipeChannel& data)
{
    std::vector<std::byte> payload;
    for (;;)
    {
        protocol::Header header{};
        auto error = read_message(data, header, payload);
        if (error)
        {
            return error;
        }
        error = handle_message(header, payload);
        if (error)
        {
            return error;
        }
        if (header.type == protocol::MessageType::finish)
        {
            return {};
        }
        if (header.type == protocol::MessageType::video_frame ||
            header.type == protocol::MessageType::audio_samples ||
            header.type == protocol::MessageType::end_video ||
            header.type == protocol::MessageType::end_audio)
        {
            error = send_progress();
            if (error)
            {
                return error;
            }
        }
    }
}

NativeError Session::cleanup()
{
    audio_.reset();
    const auto process_error = video_.close();
    const DWORD code = output_.cleanup();
    if (process_error)
    {
        return process_error;
    }
    if (code != ERROR_SUCCESS)
    {
        return failure(code, "failed to remove owned temporary files");
    }
    return {};
}

NativeError Session::send_result(const NativeError& error, bool cancelled, StopOrigin origin)
{
    std::vector<std::byte> payload;
    protocol::Outcome outcome = protocol::Outcome::success;
    if (error)
    {
        outcome = cancelled ? protocol::Outcome::cancelled : protocol::Outcome::failure;
    }
    auto stage = stage_;
    if (origin == StopOrigin::control)
    {
        stage = protocol::Stage::control;
    }
    else if (origin == StopOrigin::encoder && stage == protocol::Stage::audio)
    {
        stage = protocol::Stage::video;
    }
    log(std::string("result=") + (error ? (cancelled ? "cancelled" : "failed") : "success") +
        " stage=" + stage_name(stage) + " part=" + std::to_string(active_part_) +
        " code=" + std::to_string(error.code) + (error.message.empty() ? "" : " " + error.message));
    protocol::append_u32(payload, static_cast<std::uint32_t>(outcome));
    protocol::append_u32(payload, static_cast<std::uint32_t>(stage));
    protocol::append_u32(payload, error.code);
    protocol::append_u64(payload, accepted_frames_);
    protocol::append_u64(payload, accepted_samples_);
    const std::string message = error.message.substr(0, 4096);
    protocol::append_u32(payload, static_cast<std::uint32_t>(message.size()));
    for (const unsigned char character : message)
    {
        const unsigned char safe_character = character == 0 || character >= 0x80 ? '?' : character;
        payload.push_back(static_cast<std::byte>(safe_character));
    }
    StopState terminal_stop;
    return send_status(protocol::MessageType::result,
                       payload,
                       terminal_stop,
                       std::chrono::steady_clock::now() + std::chrono::seconds(2));
}
} // namespace

int run_session(const WorkerOptions& options)
{
    StopState stop;
    PipeChannel data(options.data);
    PipeChannel control(options.control);
    PipeChannel status(options.status);
    Session session(options, stop, status);
    if (!stop.event())
    {
        return 1;
    }
    std::thread control_thread(
        [&control, &stop, &options]()
        {
            try
            {
                control_loop(control, stop, options.session);
            }
            catch (...)
            {
                stop.request(failure(ERROR_NOT_ENOUGH_MEMORY, "control thread failed"),
                             StopReason::failure,
                             StopOrigin::control);
            }
        });
    ControlJoin control_join(stop, control_thread);
    NativeError error;
    try
    {
        error = session.run(data);
    }
    catch (...)
    {
        error = failure(ERROR_NOT_ENOUGH_MEMORY, "session failed unexpectedly");
    }
    if (error)
    {
        stop.request(error);
        error = stop.error();
    }
    control_join.join();
    const bool cancelled = error && stop.stopped() && stop.reason() == StopReason::cancelled;
    const StopOrigin origin = stop.stopped() ? stop.origin() : StopOrigin::operation;
    const auto cleanup_error = session.cleanup();
    if (cleanup_error)
    {
        if (error)
        {
            if (error.message.size() > 3072)
            {
                error.message.resize(3072);
            }
            error.message += "; cleanup: " + cleanup_error.message + " (code " +
                             std::to_string(cleanup_error.code) + ")";
        }
        else
        {
            error = cleanup_error;
        }
    }
    const auto status_error = session.send_result(error, cancelled, origin);
    if (status_error)
    {
        return 1;
    }
    if (!error)
    {
        return 0;
    }
    return cancelled ? 2 : 1;
}
} // namespace cinemania::worker
